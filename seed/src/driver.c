#include "parser.h"
#include "check.h"
#include "own.h"
#include "codegen.h"
#include "fmt.h"
#include "ssa.h"
#include "driver.h"
#include "tools.h"
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>


static void usage(void) {
    fprintf(stderr,
        "usage: heng <check|build|run|test> [flags] <file.heng>\n"
        "       heng fmt [--check] [-w|--write] <file.heng>...\n"
        "       heng lint [flags] <file.heng>...   heng doc [flags] <file.heng>\n"
        "       heng new <name> [--lib]            heng pkg <cmd> [args]\n"
        "       heng bindgen <header.h> [-o out]   heng lsp\n"
        "       heng explain [E0501|A1]            heng --version\n"
        "flags: [--diagnostics=json] [--report-autofix] [--strict-ownership] "
        "[--autofix-budget=N] [--dump-ast] [--emit-c] [--lib] "
        "[--emit-header=path] [--backend=fast|c] [--target=x86_64|aarch64] "
        "[--emit-ssa] [--filter=substr] [--watch] [-o out]\n");
}

/* Compile pipeline shared by check/build/run. Returns module or NULL on IO error.
   Stage reached is reported via *stage (parse/resolve/check/codegen). */
HgNode *hg_compile_front(HgArena *arena, HgOpts *o, HgDiags *diags, char **src_out) {
    size_t len;
    char *src;
    if (o->src_override) {
        src = (char *)o->src_override;
        len = strlen(src);
        *src_out = NULL;
    } else {
        src = hg_read_file(o->file, &len);
        if (!src) { fprintf(stderr, "heng: cannot read %s\n", o->file); return NULL; }
        *src_out = src;
    }
    hg_diags_init(diags, arena, src);
    diags->main_file = o->file;
    /* pkg passes a pre-merged module (entry + local/dep modules renamed
       into one unit, tools.c); its parse diags are already in diags via
       hg_diags_init-compatible pre-seeding by the caller. */
    HgNode *mod = o->mod_override ? o->mod_override
                                  : hg_parse(arena, o->file, src, len, diags);
    /* S3 std layer: lib/std Heng wrappers merged when a std module with
       a Heng layer is imported (io/fs/time/process; SPEC §12.3). */
    bool want_std = false;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_IMPORT && item->name &&
            (strcmp(item->name, "std.io") == 0 || strcmp(item->name, "std.fs") == 0 ||
             strcmp(item->name, "std.time") == 0 ||
             strcmp(item->name, "std.process") == 0))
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
            const char *names[] = { "fs.heng", "io.heng", "time.heng", "process.heng", NULL };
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
size_t hg_print_diags(HgOpts *o, HgDiags *d, size_t from) {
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

/* heng fmt: token-stream formatting (fmt.h). Parse first: lex/parse
   errors (incl. old [] generics E0300) refuse output, exit 1. */
static int fmt_main(int argc, char **argv) {
    bool check = false, write = false;
    const char *files[256]; int nfiles = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) check = true;
        else if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--write") == 0) write = true;
        else if (argv[i][0] == '-') {
            fprintf(stderr, "heng fmt: unknown flag %s\n", argv[i]);
            return 2;
        } else if (nfiles < 256) files[nfiles++] = argv[i];
    }
    if (nfiles == 0) { usage(); return 2; }
    if (!check && !write && nfiles > 1) {
        fprintf(stderr, "heng fmt: stdout mode takes one file (use -w for many)\n");
        return 2;
    }
    int rc = 0;
    for (int fi = 0; fi < nfiles; fi++) {
        size_t len;
        char *src = hg_read_file(files[fi], &len);
        if (!src) {
            fprintf(stderr, "heng: cannot read %s\n", files[fi]);
            return 2;
        }
        HgArena *arena = hg_arena_new();
        HgDiags diags;
        hg_diags_init(&diags, arena, src);
        diags.main_file = files[fi];
        hg_parse(arena, files[fi], src, len, &diags);
        if (hg_diags_has_errors(&diags)) {
            hg_diags_print_range(&diags, 0, false, false, stderr);
            rc = 1;
        } else {
            char *out = hg_fmt_source(src, len);
            if (check) {
                if (strcmp(out, src) != 0) {
                    fprintf(stderr, "%s: not formatted\n", files[fi]);
                    rc = 1;
                }
            } else if (write) {
                if (strcmp(out, src) != 0) {
                    FILE *f = fopen(files[fi], "wb");
                    if (!f) {
                        fprintf(stderr, "heng: cannot write %s\n", files[fi]);
                        rc = 2;
                    } else {
                        fputs(out, f);
                        fclose(f);
                    }
                }
            } else {
                fputs(out, stdout);
            }
            free(out);
        }
        hg_vec_free(&diags.diags);
        hg_arena_free(arena);
        free(src);
    }
    return rc;
}

int hg_driver_execute(HgOpts *op) {
    HgOpts o = *op;
    bool is_check = strcmp(o.cmd, "check") == 0;
    bool is_build = strcmp(o.cmd, "build") == 0;
    bool is_run = strcmp(o.cmd, "run") == 0;
    bool is_test = strcmp(o.cmd, "test") == 0;
    if (!is_check && !is_build && !is_run && !is_test) { usage(); return 2; }
    HgArena *arena = hg_arena_new();
    HgDiags diags; char *src = NULL;
    HgNode *mod = hg_compile_front(arena, &o, &diags, &src);
    if (!mod) { hg_arena_free(arena); return 2; }
    size_t printed = hg_print_diags(&o, &diags, 0);
    int rc = hg_diags_has_errors(&diags) ? 1 : 0;

    if (rc == 0 && o.emit_header) {
        char *hdr = hg_emit_header(arena, mod, &diags, o.emit_header);
        FILE *hf = fopen(o.emit_header, "w");
        if (!hf) {
            fprintf(stderr, "heng: cannot write header %s\n", o.emit_header);
            rc = 2;
        } else {
            fputs(hdr, hf);
            fclose(hf);
        }
    }
    if (rc == 0 && (o.backend_fast || o.emit_ssa) &&
        (is_build || is_run || is_test)) {
        if (o.lib || o.emit_header) {
            fprintf(stderr, "heng: --lib/--emit-header 只支持 C 后端\n");
            rc = 2;
        } else if (is_run && o.target != 0) {
            fprintf(stderr, "heng: run 只支持宿主目标 x86_64\n");
            rc = 2;
        } else if (is_test && o.target != 0 && !o.out) {
            fprintf(stderr, "heng: test 交叉目标需 -o 只链接不运行\n");
            rc = 2;
        } else {
            SsaLowerOpts sopts = { .require_main = !is_test,
                                   .test_mode = is_test,
                                   .test_filter = o.filter,
                                   .main_file = o.file };
            SsaModule *ssa = hg_ssa_lower(arena, mod, &diags, &sopts);
            hg_print_diags(&o, &diags, printed);
            if (!ssa || hg_diags_has_errors(&diags)) {
                rc = 1;
            } else if (o.emit_ssa) {
                hg_ssa_dump(ssa, stdout);
            } else {
                const char *out = o.out;
                char tmp_out[1024];
                bool cross_test = is_test && o.target != 0;
                if ((is_run || is_test) && !cross_test) {
                    snprintf(tmp_out, sizeof tmp_out,
                             "/tmp/heng-fast-%ld", (long)getpid());
                    out = tmp_out;
                } else if (!out) {
                    /* default: source basename without .heng */
                    const char *base = strrchr(o.file, '/');
                    base = base ? base + 1 : o.file;
                    snprintf(tmp_out, sizeof tmp_out, "%s", base);
                    char *dot = strrchr(tmp_out, '.');
                    if (dot) *dot = 0;
                    out = tmp_out;
                }
                rc = hg_ssa_link_executable(arena, ssa, o.target, out);
                if (rc == 0 && cross_test)
                    fprintf(stderr, "heng: 交叉测试二进制已链接 %s（未运行）\n",
                            out);
                if (rc == 0 && (is_run || is_test) && !cross_test) {
                    /* exec the produced binary, propagate exit code */
                    char cmd[1200];
                    snprintf(cmd, sizeof cmd, "'%s'", out);
                    int status = system(cmd);
                    unlink(out);
                    rc = status == -1 ? 2
                       : WIFEXITED(status) ? WEXITSTATUS(status) : 2;
                }
            }
        }
    } else if (rc == 0 && (is_build || is_run || is_test) &&
        !(o.emit_header && is_build && !o.out && !o.lib && !o.emit_c)) {
        HgCodegenOpts copts = { .require_main = !(o.lib || is_test),
                                .test_mode = is_test,
                                .test_filter = o.filter };
        char *c_src = hg_codegen_c_opts(arena, mod, &diags, &copts);
        hg_print_diags(&o, &diags, printed);
        if (hg_diags_has_errors(&diags) || !c_src) rc = 1;
        else if (o.emit_c) { fputs(c_src, stdout); }
        else {
            /* collect #[link] libs from extern blocks / declarations */
            const char *libs[64]; int nlibs = 0;
            for (size_t i = 0; i < mod->kids.len && nlibs < 64; i++) {
                HgNode *item = hg_node_kid(mod, i);
                HgNode *holders[65]; int nh = 0;
                if (item->kind == ND_EXTERN_BLOCK) {
                    holders[nh++] = item;
                    for (size_t j = 0; j < item->kids.len && nh < 65; j++)
                        holders[nh++] = hg_node_kid(item, j);
                } else if (item->kind == ND_FN &&
                           (item->flags & HG_FLAG_EXTERN)) {
                    holders[nh++] = item;
                }
                for (int h = 0; h < nh && nlibs < 64; h++) {
                    HgNode *a = hg_node_attr(holders[h], "link");
                    if (!a) continue;
                    const char *lib = hg_attr_arg(arena, a);
                    if (!lib) continue;
                    bool dup = false;
                    for (int q = 0; q < nlibs; q++)
                        if (strcmp(libs[q], lib) == 0) dup = true;
                    if (!dup) libs[nlibs++] = lib;
                }
            }
            rc = hg_build_native_opts(o.file, c_src,
                                      (is_run || is_test) ? NULL : o.out,
                                      is_run || is_test, o.lib,
                                      libs, nlibs);
        }
    }
    hg_vec_free(&diags.diags);
    free(src);
    hg_arena_free(arena);
    return rc;
}

int hg_driver_main(int argc, char **argv) {
    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 ||
                      strcmp(argv[1], "-h") == 0 ||
                      strcmp(argv[1], "help") == 0)) {
        usage();
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "fmt") == 0) return fmt_main(argc, argv);
    if (argc >= 2 && hg_tools_is_cmd(argv[1])) return hg_tools_main(argc, argv);
    if (argc < 3) { usage(); return 2; }
    HgOpts o = {0};
    o.autofix_budget = -1;
    o.watch_interval_ms = 300;
    o.cmd = argv[1];
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--diagnostics=json") == 0) o.json = true;
        else if (strcmp(argv[i], "--report-autofix") == 0) o.report_autofix = true;
        else if (strcmp(argv[i], "--strict-ownership") == 0) o.strict_ownership = true;
        else if (strncmp(argv[i], "--autofix-budget=", 17) == 0)
            o.autofix_budget = atoi(argv[i] + 17);
        else if (strcmp(argv[i], "--dump-ast") == 0) o.dump_ast = true;
        else if (strcmp(argv[i], "--emit-c") == 0) o.emit_c = true;
        else if (strcmp(argv[i], "--backend=fast") == 0) o.backend_fast = true;
        else if (strcmp(argv[i], "--backend=c") == 0) o.backend_fast = false;
        else if (strcmp(argv[i], "--emit-ssa") == 0) o.emit_ssa = true;
        else if (strcmp(argv[i], "--target=x86_64") == 0) o.target = 0;
        else if (strcmp(argv[i], "--target=aarch64") == 0) o.target = 1;
        else if (strncmp(argv[i], "--emit-header=", 14) == 0) o.emit_header = argv[i] + 14;
        else if (strcmp(argv[i], "--lib") == 0) o.lib = true;
        else if (strncmp(argv[i], "--filter=", 9) == 0) o.filter = argv[i] + 9;
        else if (strcmp(argv[i], "--watch") == 0) o.watch = true;
        else if (strncmp(argv[i], "--watch-max=", 12) == 0)
            o.watch_max = atoi(argv[i] + 12);
        else if (strncmp(argv[i], "--watch-interval-ms=", 20) == 0)
            o.watch_interval_ms = atoi(argv[i] + 20);
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) o.out = argv[++i];
        else if (argv[i][0] == '-') { fprintf(stderr, "heng: unknown flag %s\n", argv[i]); return 2; }
        else o.file = argv[i];
    }
    if (!o.file) { usage(); return 2; }
    if (o.watch) {
        if (strcmp(o.cmd, "check") != 0) {
            fprintf(stderr, "heng: --watch 只支持 check\n");
            return 2;
        }
        /* Poll mtime+size; rerun check on change (DESIGN \u00a79.1
           check --watch). --watch-max caps runs for scripts/tests. */
        int runs = 0, rc = 0;
        long long last_mtime = -1;
        long last_size = -1;
        for (;;) {
            struct stat st;
            long long mt = -1;
            long sz = -1;
            if (stat(o.file, &st) == 0) {
                /* Nanosecond mtime: second granularity misses
                   same-second same-size edits. */
#if defined(__APPLE__)
                mt = (long long)st.st_mtimespec.tv_sec * 1000000000LL +
                     st.st_mtimespec.tv_nsec;
#else
                mt = (long long)st.st_mtim.tv_sec * 1000000000LL +
                     st.st_mtim.tv_nsec;
#endif
                sz = (long)st.st_size;
            }
            if (runs == 0 || mt != last_mtime || sz != last_size) {
                last_mtime = mt; last_size = sz;
                rc = hg_driver_execute(&o);
                runs++;
                fprintf(stderr, "watch: check #%d rc=%d\n", runs, rc);
                fflush(stderr);
                if (o.watch_max > 0 && runs >= o.watch_max) return rc;
            }
            struct timespec ts = { o.watch_interval_ms / 1000,
                                   (long)(o.watch_interval_ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }
    }
    return hg_driver_execute(&o);
}

