#include "parser.h"
#include "check.h"
#include "own.h"
#include "codegen.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *cmd;
    const char *file;
    bool json;
    bool report_autofix;
    bool strict_ownership; /* S5 interface; tier2 -> error (SPEC §7.1) */
    int autofix_budget;    /* -1 = unlimited; tier2 count cap (E0508) */
    bool dump_ast;
    bool emit_c;      /* build: print generated C to stdout instead of compiling */
    const char *out;  /* -o path for build */
} Opts;

static void usage(void) {
    fprintf(stderr,
        "usage: heng <check|build|run> [--diagnostics=json] [--report-autofix] "
        "[--strict-ownership] [--autofix-budget=N] "
        "[--dump-ast] [--emit-c] [-o out] <file.heng>\n"
        "       heng --version\n");
}

/* Compile pipeline shared by check/build/run. Returns module or NULL on IO error.
   Stage reached is reported via *stage (parse/resolve/check/codegen). */
static HgNode *compile_front(HgArena *arena, Opts *o, HgDiags *diags, char **src_out) {
    size_t len;
    char *src = hg_read_file(o->file, &len);
    if (!src) { fprintf(stderr, "heng: cannot read %s\n", o->file); return NULL; }
    *src_out = src;
    hg_diags_init(diags, arena, src);
    diags->main_file = o->file;
    HgNode *mod = hg_parse(arena, o->file, src, len, diags);
    /* S3 std layer: lib/std Heng wrappers merged when std.io/std.fs imported
       (full module compilation lands in S8; API surface is SPEC §12.3). */
    bool want_std = false;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_IMPORT && item->name &&
            (strcmp(item->name, "std.io") == 0 || strcmp(item->name, "std.fs") == 0))
            want_std = true;
    }
    if (want_std && !hg_diags_has_errors(diags)) {
        const char *env_dir = getenv("HENG_LIB_DIR");
        const char *candidates[] = { env_dir, "lib/std", "../lib/std", "seed/../lib/std", NULL };
        const char *lib_dir = NULL;
        for (int i = 0; i < 4; i++) {
            if (!candidates[i]) continue;
            char probe[1024];
            snprintf(probe, sizeof probe, "%s/io.heng", candidates[i]);
            if (access(probe, R_OK) == 0) { lib_dir = candidates[i]; break; }
        }
        if (!lib_dir) {
            hg_diag_add(diags, "E0901", mod->span,
                        "找不到 std 源码层 lib/std（设置 HENG_LIB_DIR）");
        } else {
            const char *names[] = { "fs.heng", "io.heng", NULL };
            HgVec merged = {0};
            for (int i = 0; names[i]; i++) {
                char path[1024];
                snprintf(path, sizeof path, "%s/%s", lib_dir, names[i]);
                size_t llen; char *lsrc = hg_read_file(path, &llen);
                if (!lsrc) continue;
                HgNode *lmod = hg_parse(arena, hg_arena_strdup(arena, path), lsrc, llen, diags);
                for (size_t j = 0; j < lmod->kids.len; j++) {
                    HgNode *item = hg_node_kid(lmod, j);
                    if (item->kind != ND_IMPORT) hg_vec_push(&merged, item);
                }
                free(lsrc); /* literal text duplicated into arena by parser */
            }
            for (size_t i = 0; i < mod->kids.len; i++) hg_vec_push(&merged, hg_node_kid(mod, i));
            hg_vec_free(&mod->kids);
            mod->kids = merged;
        }
    }
    if (o->dump_ast) hg_ast_print(mod, stdout, 0);
    if (!hg_diags_has_errors(diags)) {
        hg_resolve(arena, mod, diags);
        if (!hg_diags_has_errors(diags)) hg_check(arena, mod, diags);
        if (!hg_diags_has_errors(diags))
            hg_analyze_ownership(arena, mod, diags, o->file,
                                 o->strict_ownership, o->autofix_budget);
    }
    return mod;
}

/* Print diags[from..]; autofix records only under --report-autofix,
   otherwise one summary line (docs/AUTOFIX-REPORT.md). Returns new from. */
static size_t print_diags(Opts *o, HgDiags *d, size_t from) {
    hg_diags_print_range(d, from, o->json, o->report_autofix, stderr);
    if (!o->report_autofix && !o->json && from == 0) {
        int n = hg_diags_autofix_count(d, 0);
        if (n > 0)
            fprintf(stderr, "autofix: %d 处自动修（档① %d，档② %d）；"
                            "--report-autofix 查看详情\n",
                    n, hg_diags_autofix_count(d, 1), hg_diags_autofix_count(d, 2));
    }
    return d->diags.len;
}

int hg_driver_main(int argc, char **argv) {
    if (argc < 3) { usage(); return 2; }
    Opts o = {0};
    o.autofix_budget = -1;
    o.cmd = argv[1];
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--diagnostics=json") == 0) o.json = true;
        else if (strcmp(argv[i], "--report-autofix") == 0) o.report_autofix = true;
        else if (strcmp(argv[i], "--strict-ownership") == 0) o.strict_ownership = true;
        else if (strncmp(argv[i], "--autofix-budget=", 17) == 0)
            o.autofix_budget = atoi(argv[i] + 17);
        else if (strcmp(argv[i], "--dump-ast") == 0) o.dump_ast = true;
        else if (strcmp(argv[i], "--emit-c") == 0) o.emit_c = true;
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) o.out = argv[++i];
        else if (argv[i][0] == '-') { fprintf(stderr, "heng: unknown flag %s\n", argv[i]); return 2; }
        else o.file = argv[i];
    }
    if (!o.file) { usage(); return 2; }
    bool is_check = strcmp(o.cmd, "check") == 0;
    bool is_build = strcmp(o.cmd, "build") == 0;
    bool is_run = strcmp(o.cmd, "run") == 0;
    if (!is_check && !is_build && !is_run) { usage(); return 2; }

    HgArena *arena = hg_arena_new();
    HgDiags diags; char *src = NULL;
    HgNode *mod = compile_front(arena, &o, &diags, &src);
    if (!mod) { hg_arena_free(arena); return 2; }
    size_t printed = print_diags(&o, &diags, 0);
    int rc = hg_diags_has_errors(&diags) ? 1 : 0;

    if (rc == 0 && (is_build || is_run)) {
        char *c_src = hg_codegen_c(arena, mod, &diags);
        print_diags(&o, &diags, printed);
        if (hg_diags_has_errors(&diags) || !c_src) rc = 1;
        else if (o.emit_c) { fputs(c_src, stdout); }
        else {
            rc = hg_build_native(o.file, c_src, is_run ? NULL : o.out, is_run);
        }
    }
    hg_vec_free(&diags.diags);
    free(src);
    hg_arena_free(arena);
    return rc;
}
