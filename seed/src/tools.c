/* M3-c toolchain subcommands (DESIGN §9.1, SPEC §10.2/§11.3):
   lint / doc / pkg / bindgen / lsp / explain / new.
   Built on the driver pipeline (driver.h); no checker/codegen changes
   except where a batch explicitly extends the language surface
   (bindgen variadic/extern-static). */
#include "tools.h"
#include "parser.h"
#include "check.h"
#include "codegen.h"
#include "fmt.h"
#include "lexer.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------- small utilities ---------- */

typedef struct { char *buf; size_t len, cap; } SBuf;
static void sb_putn(SBuf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (b->len + n + 1 > nc) nc *= 2;
        b->buf = realloc(b->buf, nc);
        b->cap = nc;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}
static void sb_puts(SBuf *b, const char *s) { if (s) sb_putn(b, s, strlen(s)); }
static void sb_putc(SBuf *b, char c) { sb_putn(b, &c, 1); }
static void sb_printf(SBuf *b, const char *fmt, ...) {
    char tmp[4096];
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    sb_puts(b, tmp);
}
__attribute__((unused)) static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    memcpy(p, s, n);
    return p;
}
static char *path_join(const char *a, const char *b) {
    SBuf s = {0};
    sb_puts(&s, a);
    if (s.len && s.buf[s.len - 1] != '/') sb_putc(&s, '/');
    sb_puts(&s, b);
    return s.buf;
}
static bool mkdir_p(const char *path) {
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    return mkdir(tmp, 0777) == 0 || errno == EEXIST;
}
static bool write_file(const char *path, const char *data) {
    /* create parent dirs */
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s", path);
    char *slash = strrchr(tmp, '/');
    if (slash && slash != tmp) { *slash = 0; mkdir_p(tmp); }
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fputs(data, f);
    return fclose(f) == 0;
}
static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}
static void json_escape_sb(SBuf *b, const char *s) {
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"') sb_puts(b, "\\\"");
        else if (c == '\\') sb_puts(b, "\\\\");
        else if (c == '\n') sb_puts(b, "\\n");
        else if (c == '\r') sb_puts(b, "\\r");
        else if (c == '\t') sb_puts(b, "\\t");
        else if (c < 0x20) sb_printf(b, "\\u%04x", c);
        else sb_putc(b, (char)c);
    }
}
static bool starts_with(const char *s, const char *pre) {
    return strncmp(s, pre, strlen(pre)) == 0;
}
__attribute__((unused)) static bool ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

/* ---------- signature rendering (doc / LSP hover) ---------- */

static void pretty_type(SBuf *b, const char *ty) {
    for (const char *p = ty; *p; p++) {
        if (*p == ',') sb_puts(b, ", ");
        else if (*p == ';') sb_puts(b, "; ");
        else if (p[0] == '-' && p[1] == '>') { sb_puts(b, " -> "); p++; }
        else sb_putc(b, *p);
    }
}
static void render_generics(SBuf *b, HgArena *arena, HgNode *n) {
    bool first = true;
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind != ND_GENERIC) continue;
        sb_puts(b, first ? "<" : ", ");
        first = false;
        sb_puts(b, k->name);
        for (size_t j = 0; j < k->kids.len; j++) {
            sb_puts(b, j == 0 ? ": " : " + ");
            pretty_type(b, hg_type_string(arena, hg_node_kid(k, j)));
        }
    }
    if (!first) sb_putc(b, '>');
}
static void render_attrs(SBuf *b, HgNode *n) {
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind != ND_ATTR) continue;
        sb_printf(b, "#[%s", k->name);
        if (k->aux && k->aux[0]) {
            /* aux is space-joined tokens with trailing space */
            char tmp[512];
            snprintf(tmp, sizeof tmp, "%s", k->aux);
            size_t L = strlen(tmp);
            while (L && tmp[L - 1] == ' ') tmp[--L] = 0;
            sb_printf(b, "(%s)", tmp);
        }
        sb_puts(b, "] ");
    }
}
static const char *vis_prefix(HgNode *n) {
    if (n->flags & HG_FLAG_PUB_CRATE) return "pub(crate) ";
    if (n->flags & HG_FLAG_PUB) return "pub ";
    return "";
}
static void render_fn_sig(SBuf *b, HgArena *arena, HgNode *fn) {
    render_attrs(b, fn);
    sb_puts(b, vis_prefix(fn));
    if (fn->aux && strcmp(fn->aux, "const") == 0) sb_puts(b, "const ");
    if ((fn->flags & HG_FLAG_MUT) && !(fn->flags & HG_FLAG_EXTERN))
        sb_puts(b, "mut ");
    if (fn->flags & HG_FLAG_UNSAFE) sb_puts(b, "unsafe ");
    if (fn->flags & HG_FLAG_EXTERN) sb_puts(b, "extern \"C\" ");
    sb_printf(b, "fn %s", fn->name ? fn->name : "?");
    render_generics(b, arena, fn);
    sb_putc(b, '(');
    bool first = true;
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM) continue;
        if (!first) sb_puts(b, ", ");
        first = false;
        if (k->name && strcmp(k->name, "...") == 0) { sb_puts(b, "..."); continue; }
        if (k->flags & HG_FLAG_MUT) sb_puts(b, "mut ");
        if (k->flags & HG_FLAG_TAKE) sb_puts(b, "take ");
        sb_puts(b, k->name ? k->name : "_");
        if (k->kids.len) {
            sb_puts(b, ": ");
            pretty_type(b, hg_type_string(arena, hg_node_kid(k, 0)));
        }
    }
    sb_putc(b, ')');
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "return") == 0) {
            sb_puts(b, " -> ");
            pretty_type(b, hg_type_string(arena, k));
        }
    }
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_EFFECT) sb_printf(b, " !%s", k->name);
    }
}
char *hg_sig_render(HgArena *arena, HgNode *n, const char *parent) {
    SBuf b = {0};
    (void)parent;
    switch (n->kind) {
    case ND_FN:
        render_fn_sig(&b, arena, n);
        break;
    case ND_STRUCT: {
        render_attrs(&b, n);
        sb_printf(&b, "%sstruct %s", vis_prefix(n), n->name);
        render_generics(&b, arena, n);
        if (n->aux && strcmp(n->aux, "tuple") == 0) {
            sb_putc(&b, '(');
            bool first = true;
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *k = hg_node_kid(n, i);
                if (k->kind != ND_FIELD) continue;
                if (!first) sb_puts(&b, ", ");
                first = false;
                if (k->kids.len)
                    pretty_type(&b, hg_type_string(arena, hg_node_kid(k, 0)));
            }
            sb_putc(&b, ')');
        } else {
            bool any = false;
            for (size_t i = 0; i < n->kids.len; i++)
                if (hg_node_kid(n, i)->kind == ND_FIELD) any = true;
            if (any) {
                sb_puts(&b, " { ");
                bool first = true;
                for (size_t i = 0; i < n->kids.len; i++) {
                    HgNode *k = hg_node_kid(n, i);
                    if (k->kind != ND_FIELD) continue;
                    if (!first) sb_puts(&b, ", ");
                    first = false;
                    sb_printf(&b, "%s%s: ", vis_prefix(k), k->name);
                    if (k->kids.len)
                        pretty_type(&b, hg_type_string(arena, hg_node_kid(k, 0)));
                }
                sb_puts(&b, " }");
            }
        }
        break;
    }
    case ND_ENUM: {
        render_attrs(&b, n);
        sb_printf(&b, "%senum %s", vis_prefix(n), n->name);
        render_generics(&b, arena, n);
        sb_puts(&b, " { ");
        bool first = true;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *v = hg_node_kid(n, i);
            if (v->kind != ND_VARIANT) continue;
            if (!first) sb_puts(&b, ", ");
            first = false;
            sb_puts(&b, v->name);
            if (v->aux && strcmp(v->aux, "tuple") == 0) {
                sb_putc(&b, '(');
                bool f2 = true;
                for (size_t j = 0; j < v->kids.len; j++) {
                    HgNode *k = hg_node_kid(v, j);
                    if (k->kind != ND_FIELD) continue;
                    if (!f2) sb_puts(&b, ", ");
                    f2 = false;
                    if (k->kids.len)
                        pretty_type(&b, hg_type_string(arena, hg_node_kid(k, 0)));
                }
                sb_putc(&b, ')');
            } else if (v->aux && strcmp(v->aux, "named") == 0) {
                sb_puts(&b, " { ");
                bool f2 = true;
                for (size_t j = 0; j < v->kids.len; j++) {
                    HgNode *k = hg_node_kid(v, j);
                    if (k->kind != ND_FIELD) continue;
                    if (!f2) sb_puts(&b, ", ");
                    f2 = false;
                    sb_printf(&b, "%s: ", k->name);
                    if (k->kids.len)
                        pretty_type(&b, hg_type_string(arena, hg_node_kid(k, 0)));
                }
                sb_puts(&b, " }");
            } else if (v->aux) {
                sb_printf(&b, " = %s", v->aux);
            }
        }
        sb_puts(&b, " }");
        break;
    }
    case ND_TRAIT: {
        sb_printf(&b, "%strait %s", vis_prefix(n), n->name);
        render_generics(&b, arena, n);
        bool first = true;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind != ND_TYPE) continue;
            sb_puts(&b, first ? ": " : " + ");
            first = false;
            pretty_type(&b, hg_type_string(arena, k));
        }
        break;
    }
    case ND_IMPL: {
        sb_puts(&b, "impl");
        render_generics(&b, arena, n);
        sb_putc(&b, ' ');
        HgNode *target = NULL;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                target = k;
        }
        if (n->name) sb_printf(&b, "%s for ", n->name);
        if (target) pretty_type(&b, hg_type_string(arena, target));
        break;
    }
    case ND_CONST:
    case ND_STATIC: {
        render_attrs(&b, n);
        sb_printf(&b, "%s%s%s %s: ", vis_prefix(n),
                  (n->flags & HG_FLAG_EXTERN) ? "extern \"C\" " : "",
                  n->kind == ND_CONST ? "const" : "static", n->name);
        if (n->kids.len)
            pretty_type(&b, hg_type_string(arena, hg_node_kid(n, 0)));
        break;
    }
    case ND_TYPE_ALIAS: {
        sb_printf(&b, "%stype %s", vis_prefix(n), n->name);
        render_generics(&b, arena, n);
        if (n->kids.len) {
            sb_puts(&b, " = ");
            pretty_type(&b, hg_type_string(arena, hg_node_kid(n, 0)));
        }
        break;
    }
    case ND_IMPORT:
        sb_printf(&b, "%simport %s", vis_prefix(n), n->name);
        if (n->aux) sb_printf(&b, " as %s", n->aux);
        break;
    case ND_TEST:
        sb_printf(&b, "test \"%s\"", n->name ? n->name : "");
        break;
    default:
        sb_printf(&b, "%s %s", hg_node_kind_name(n->kind),
                  n->name ? n->name : "");
        break;
    }
    char *out = hg_arena_strdup(arena, b.buf ? b.buf : "");
    free(b.buf);
    return out;
}

/* ---------- AST walk helpers ---------- */

typedef void (*WalkFn)(HgNode *n, void *ctx);
static void walk(HgNode *n, WalkFn fn, void *ctx) {
    if (!n) return;
    fn(n, ctx);
    for (size_t i = 0; i < n->kids.len; i++) walk(hg_node_kid(n, i), fn, ctx);
}

/* ---------- lint (DESIGN §9.1: unsafe 面积/效应审计/自动化解预算) ---------- */

typedef struct {
    HgDiags *diags;
    int unsafe_blocks, unsafe_fns, extern_decls, unsafe_lines;
    char effects[16][32];
    int neffects;
    const char *deny_effects[16];
    int ndeny_effects;
    HgHash *refs; /* referenced root names */
    HgNode *skip; /* subtree excluded from ref scan (own body) */
} LintCtx;

static void lint_note_effect(LintCtx *c, const char *e) {
    for (int i = 0; i < c->neffects; i++)
        if (strcmp(c->effects[i], e) == 0) return;
    if (c->neffects < 16)
        snprintf(c->effects[c->neffects++], 32, "%s", e);
}
static bool is_snake(const char *s) {
    if (!s || !*s) return true;
    if (s[0] == '_') s++;
    if (!*s) return true;
    if (!(s[0] >= 'a' && s[0] <= 'z')) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_'))
            return false;
    return true;
}
static bool is_pascal(const char *s) {
    if (!s || !(s[0] >= 'A' && s[0] <= 'Z')) return false;
    for (const char *p = s; *p; p++)
        if (!isalnum((unsigned char)*p)) return false;
    return true;
}
static void ref_scan(HgNode *n, void *vctx) {
    LintCtx *c = vctx;
    if (n == c->skip) return;
    const char *name = NULL;
    if (n->kind == ND_PATH || n->kind == ND_STRUCT_LIT ||
        n->kind == ND_TYPE || n->kind == ND_PATTERN)
        name = n->name;
    else if (n->kind == ND_IMPL)
        name = n->name;
    if (name && name[0]) {
        char root[128];
        snprintf(root, sizeof root, "%s", name);
        char *dot = strchr(root, '.');
        if (dot) *dot = 0;
        char *lt = strchr(root, '<');
        if (lt) *lt = 0;
        if (root[0]) hg_hash_put(c->refs, hg_arena_strdup(c->diags->arena, root),
                                 (void *)1);
    }
    /* impl target type is an ND_TYPE kid, covered above */
}
static void lint_walk(HgNode *n, void *vctx) {
    LintCtx *c = vctx;
    HgDiags *d = c->diags;
    switch (n->kind) {
    case ND_UNSAFE:
        c->unsafe_blocks++;
        if (n->span.end_line >= n->span.line)
            c->unsafe_lines += n->span.end_line - n->span.line + 1;
        lint_note_effect(c, "unsafe");
        break;
    case ND_CALL: {
        HgNode *callee = hg_node_kid(n, 0);
        if (callee && callee->kind == ND_FIELD_ACCESS && callee->name &&
            (strcmp(callee->name, "unwrap") == 0 ||
             strcmp(callee->name, "expect") == 0))
            hg_diag_add_fix(d, "W0201", n->span,
                            "改用 match/if let/? 处理 None/Err，或在确信不变量处加注释说明",
                            ".%s() 可能 panic（lint，DESIGN §4）", callee->name);
        break;
    }
    case ND_FN: {
        if (n->flags & HG_FLAG_UNSAFE) {
            if (!(n->flags & HG_FLAG_EXTERN)) c->unsafe_fns++;
            lint_note_effect(c, "unsafe");
        }
        if ((n->flags & HG_FLAG_EXTERN) && !hg_node_attr(n, "owned") &&
            !hg_node_attr(n, "borrowed")) {
            /* only declarations (no body) need the ownership audit mark */
            bool has_body = false;
            for (size_t i = 0; i < n->kids.len; i++)
                if (hg_node_kid(n, i)->kind == ND_BLOCK) has_body = true;
            if (!has_body)
                hg_diag_add_fix(d, "W0703", n->span,
                                "核对 C 侧所有权后标 #[borrowed]（调用期间有效）或 #[owned]",
                                "extern 声明 '%s' 未标 #[owned]/#[borrowed]，默认 borrowed 须核对（SPEC §11.3）",
                                n->name);
        }
        if (!(n->flags & HG_FLAG_EXTERN) && n->name &&
            strcmp(n->name, "main") != 0 && !is_snake(n->name))
            hg_diag_add(d, "W0204", n->span,
                        "函数名 '%s' 应为 snake_case", n->name);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_EFFECT && strcmp(k->name, "pure") != 0) {
                lint_note_effect(c, k->name);
                for (int j = 0; j < c->ndeny_effects; j++)
                    if (strcmp(c->deny_effects[j], k->name) == 0)
                        hg_diag_add(d, "E0602", n->span,
                                    "函数 '%s' 标注效应 !%s，被 lint --deny-effect=%s 拒绝（SPEC §8.2）",
                                    n->name, k->name, k->name);
            }
            if (k->kind == ND_PARAM && k->name &&
                strcmp(k->name, "self") != 0 && strcmp(k->name, "...") != 0 &&
                !is_snake(k->name))
                hg_diag_add(d, "W0204", k->span,
                            "参数名 '%s' 应为 snake_case", k->name);
        }
        break;
    }
    case ND_STRUCT:
    case ND_ENUM:
    case ND_TRAIT:
    case ND_TYPE_ALIAS:
        if (n->name && !is_pascal(n->name))
            hg_diag_add(d, "W0204", n->span,
                        "类型名 '%s' 应为 PascalCase", n->name);
        break;
    case ND_PATTERN:
        if (n->aux && strcmp(n->aux, "binding") == 0 && n->name &&
            !is_snake(n->name))
            hg_diag_add(d, "W0204", n->span,
                        "变量名 '%s' 应为 snake_case", n->name);
        break;
    case ND_EXTERN_BLOCK:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_FN || k->kind == ND_STATIC) c->extern_decls++;
        }
        break;
    default:
        break;
    }
}

typedef struct {
    bool json, report_autofix, strict, effects_report, fmt_check;
    int budget, max_unsafe;
    const char *deny[32]; int ndeny;
    const char *allow[32]; int nallow;
    const char *deny_effects[16]; int ndeny_effects;
    const char *files[256]; int nfiles;
} LintOpts;

static bool code_in(const char **list, int n, const char *code) {
    for (int i = 0; i < n; i++)
        if (strcmp(list[i], code) == 0) return true;
    return false;
}

static int lint_one(LintOpts *lo, const char *file) {
    HgOpts o = {0};
    o.cmd = "check";
    o.file = file;
    o.json = lo->json;
    o.report_autofix = lo->report_autofix;
    o.strict_ownership = lo->strict;
    o.autofix_budget = lo->budget;
    HgArena *arena = hg_arena_new();
    HgDiags diags;
    char *src = NULL;
    HgNode *mod = hg_compile_front(arena, &o, &diags, &src);
    if (!mod) { hg_arena_free(arena); return 2; }
    LintCtx c = {0};
    c.diags = &diags;
    c.ndeny_effects = lo->ndeny_effects;
    for (int i = 0; i < lo->ndeny_effects; i++)
        c.deny_effects[i] = lo->deny_effects[i];
    if (!hg_diags_has_errors(&diags)) {
        /* only the main file's own items: std-layer merged decls are
           not the user's lint surface */
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *item = hg_node_kid(mod, i);
            if (item->span.file && strcmp(item->span.file, file) != 0)
                continue;
            walk(item, lint_walk, &c);
        }
        /* unused import / unused private declaration */
        c.refs = hg_hash_new();
        c.skip = NULL;
        walk(mod, ref_scan, &c);
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *item = hg_node_kid(mod, i);
            if (item->kind == ND_IMPORT && item->name &&
                strncmp(item->name, "std", 3) == 0) {
                const char *alias = item->aux;
                if (!alias) {
                    const char *dot = strrchr(item->name, '.');
                    alias = dot ? dot + 1 : item->name;
                }
                if (!hg_hash_get(c.refs, alias))
                    hg_diag_add(&diags, "W0202", item->span,
                                "import '%s' 未使用", item->name);
            } else if (item->name && item->span.file &&
                       strcmp(item->span.file, file) == 0 &&
                       !(item->flags & HG_FLAG_PUB) &&
                       !(item->flags & HG_FLAG_EXTERN) &&
                       (item->kind == ND_FN || item->kind == ND_STRUCT ||
                        item->kind == ND_ENUM || item->kind == ND_TRAIT ||
                        item->kind == ND_CONST || item->kind == ND_TYPE_ALIAS) &&
                       strcmp(item->name, "main") != 0) {
                /* refs excluding the declaration's own subtree */
                LintCtx c2 = c;
                c2.refs = hg_hash_new();
                c2.skip = item;
                walk(mod, ref_scan, &c2);
                bool used = hg_hash_get(c2.refs, item->name) != NULL;
                hg_hash_free(c2.refs);
                if (!used)
                    hg_diag_add(&diags, "W0203", item->span,
                                "私有声明 '%s' 未使用", item->name);
            }
        }
        hg_hash_free(c.refs);
        if (lo->max_unsafe >= 0) {
            int area = c.unsafe_blocks + c.unsafe_fns + c.extern_decls;
            if (area > lo->max_unsafe)
                hg_diag_add_fix(&diags, "E0705", mod->span,
                                "缩小 unsafe 面或调高 --max-unsafe",
                                "unsafe 面积 %d（块 %d + unsafe fn %d + extern %d）超过预算 %d",
                                area, c.unsafe_blocks, c.unsafe_fns,
                                c.extern_decls, lo->max_unsafe);
        }
        if (lo->fmt_check && src) {
            char *fmt = hg_fmt_source(src, strlen(src));
            if (strcmp(fmt, src) != 0)
                hg_diag_add_fix(&diags, "W0205", mod->span,
                                "运行 heng fmt -w",
                                "%s 未按 heng fmt 格式化", file);
            free(fmt);
        }
    }
    /* --allow filtering (warnings only) */
    if (lo->nallow) {
        HgVec kept = {0};
        for (size_t i = 0; i < diags.diags.len; i++) {
            HgDiag *g = diags.diags.items[i];
            if (g->severity == 1 && code_in(lo->allow, lo->nallow, g->code))
                continue;
            hg_vec_push(&kept, g);
        }
        hg_vec_free(&diags.diags);
        diags.diags = kept;
    }
    hg_print_diags(&o, &diags, 0);
    int errors = 0, warnings = 0;
    bool denied = false;
    for (size_t i = 0; i < diags.diags.len; i++) {
        HgDiag *g = diags.diags.items[i];
        if (g->severity == 0) errors++;
        else if (g->severity == 1) {
            warnings++;
            if (code_in(lo->deny, lo->ndeny, g->code) ||
                code_in(lo->deny, lo->ndeny, "warnings"))
                denied = true;
        }
    }
    int t1 = hg_diags_autofix_count(&diags, 1);
    int t2 = hg_diags_autofix_count(&diags, 2);
    if (lo->json) {
        SBuf b = {0};
        sb_puts(&b, "{\"lint\":{\"file\":\"");
        json_escape_sb(&b, file);
        sb_printf(&b, "\",\"errors\":%d,\"warnings\":%d,\"autofix_tier1\":%d,"
                      "\"autofix_tier2\":%d,\"unsafe_blocks\":%d,"
                      "\"unsafe_fns\":%d,\"extern_decls\":%d,"
                      "\"unsafe_lines\":%d,\"effects\":[",
                  errors, warnings, t1, t2, c.unsafe_blocks, c.unsafe_fns,
                  c.extern_decls, c.unsafe_lines);
        for (int i = 0; i < c.neffects; i++)
            sb_printf(&b, "%s\"%s\"", i ? "," : "", c.effects[i]);
        sb_puts(&b, "]}}\n");
        fputs(b.buf, stdout);
        free(b.buf);
    } else {
        fprintf(stderr,
                "lint: %s: errors=%d warnings=%d autofix=%d+%d "
                "unsafe_blocks=%d unsafe_fns=%d extern=%d unsafe_lines=%d",
                file, errors, warnings, t1, t2, c.unsafe_blocks,
                c.unsafe_fns, c.extern_decls, c.unsafe_lines);
        if (lo->effects_report || c.neffects) {
            fprintf(stderr, " effects=");
            for (int i = 0; i < c.neffects; i++)
                fprintf(stderr, "%s%s", i ? "," : "", c.effects[i]);
            if (!c.neffects) fprintf(stderr, "none");
        }
        fputc('\n', stderr);
    }
    hg_vec_free(&diags.diags);
    free(src);
    hg_arena_free(arena);
    return (errors > 0 || denied) ? 1 : 0;
}

static int lint_main(int argc, char **argv) {
    LintOpts lo = {0};
    lo.budget = -1;
    lo.max_unsafe = -1;
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--diagnostics=json") == 0) lo.json = true;
        else if (strcmp(a, "--report-autofix") == 0) lo.report_autofix = true;
        else if (strcmp(a, "--strict-ownership") == 0) lo.strict = true;
        else if (starts_with(a, "--autofix-budget="))
            lo.budget = atoi(a + 17);
        else if (starts_with(a, "--max-unsafe="))
            lo.max_unsafe = atoi(a + 13);
        else if (strcmp(a, "--effects") == 0) lo.effects_report = true;
        else if (starts_with(a, "--deny-effect=")) {
            if (lo.ndeny_effects < 16)
                lo.deny_effects[lo.ndeny_effects++] = a + 14;
        } else if (starts_with(a, "--deny=")) {
            if (lo.ndeny < 32) lo.deny[lo.ndeny++] = a + 7;
        } else if (starts_with(a, "--allow=")) {
            if (lo.nallow < 32) lo.allow[lo.nallow++] = a + 8;
        } else if (strcmp(a, "--fmt-check") == 0) lo.fmt_check = true;
        else if (a[0] == '-') {
            fprintf(stderr, "heng lint: unknown flag %s\n", a);
            return 2;
        } else if (lo.nfiles < 256) lo.files[lo.nfiles++] = a;
    }
    if (!lo.nfiles) {
        fprintf(stderr, "usage: heng lint [--deny=CODE|warnings] [--allow=CODE] "
                        "[--max-unsafe=N] [--autofix-budget=N] [--effects] "
                        "[--deny-effect=io] [--fmt-check] [--report-autofix] "
                        "[--strict-ownership] [--diagnostics=json] <file.heng>...\n");
        return 2;
    }
    int rc = 0;
    for (int i = 0; i < lo.nfiles; i++) {
        int r = lint_one(&lo, lo.files[i]);
        if (r > rc) rc = r;
    }
    return rc;
}

/* ---------- explain (DESIGN §7.4: 错误码 + heng explain) ---------- */

typedef struct { const char *code, *title, *why, *fix, *spec; } Explain;
static const Explain EXPLAINS[] = {
    {"E0101","词法：非法字符/UTF-8","源文件含非法 UTF-8 字节或无法识别的字符","删除或替换该字符；源文件须为 UTF-8","SPEC §2.1"},
    {"E0102","保留字作标识符","async/await/comptime/macro/yield 为保留字","换一个名字","SPEC §2.2"},
    {"E0103","字面量未闭合/非法转义","字符串、字符或插值未闭合，或转义序列非法","补齐闭合引号/括号，修正转义","SPEC §2.4"},
    {"E0104","块注释未闭合","/* ... */ 可嵌套，须逐层闭合","补齐 */","SPEC §2.5"},
    {"E0200","类型不匹配","期望类型与实际类型不兼容，无隐式转换","显式 as 转换或改标注/表达式类型","SPEC §5.2"},
    {"E0202","未定义或重复定义的名字","名字未声明、未导入，或同一模块重复定义","检查拼写与 import；重命名重复声明","SPEC §10.1"},
    {"E0205","match 不穷尽","未覆盖全部变体（守卫不计入穷尽性）","补齐缺失变体臂或加通配臂","SPEC §5.5"},
    {"E0206","泛型约束不满足","类型实参不满足 trait 约束","换满足约束的类型或为其 impl 该 trait","SPEC §5.6"},
    {"E0207","孤儿 impl","impl 的 trait 与类型均非本地定义","在定义 trait 或类型的包内写 impl","SPEC §5.6"},
    {"E0300","语法结构错误","不符合 EBNF（含旧 [] 泛型、条件位 struct 字面量）","按诊断改写；泛型用 <>","SPEC §3"},
    {"E0302","缺少 main","可执行目标须有 fn main","添加 main，或用 --lib 构建库","SPEC §12.1"},
    {"E0303","非法 as 转换","该类型对之间不允许 as","用构造/解析函数转换","SPEC §4.5"},
    {"E0304","? 用于非 Result/Option","? 只能传播 Result/Option","改用 match/if let","SPEC §5.5"},
    {"E0401","Span 存入字段","Span 是借用视图，不能存入 struct 字段","改存拥有容器（List/String）","SPEC §6.3"},
    {"E0402","static/const 规则违反","static 须不可变标量/String 或同步句柄；const/static 不可赋值","改类型或去掉赋值","SPEC §5.9"},
    {"E0403","引用类型","&T 不是一等类型，引用只存在于参数约定","改借用参数或拥有值","SPEC §6.3"},
    {"E0404","资源逃逸捕获","闭包逃逸捕获资源类型无法自动修","先 Shared.new 包装或改参数传入","SPEC §7.2 A5"},
    {"E0405","直接自包含","类型直接包含自身尺寸无限","经 Option/List/Shared 间接持有","SPEC §7.2 A6"},
    {"E0406","非 Send 跨任务","非 Send 值跨 spawn/channel 边界","改 Send 类型或 SyncShared 包装","SPEC §7.2 A8"},
    {"E0500","自动化解档③（通用）","语义无法自动决定","按诊断的一键修复建议改写","SPEC §7.1"},
    {"E0501","use-after-take 不可克隆","值交出所有权后又使用且类型不可克隆（A1/A10）","提前完成使用、改借用参数或 Shared","SPEC §7.2 A1"},
    {"E0502","借用冲突须见实时改动","只读侧须观察 mut 借用的实时改动，快照不成立（A2）","串行化访问或改显式索引/分段","SPEC §7.2 A2"},
    {"E0503","可变别名须互相可见","两个 mut 借用改动须互相可见（A3）","拆分字段或串行化","SPEC §7.2 A3"},
    {"E0504","返回局部不可提升","返回借用别名无法提升为拥有值（A4）","返回拥有值或克隆","SPEC §7.2 A4"},
    {"E0505","闭包捕获档②严格报错","逃逸闭包克隆捕获在严格模式转报错（A5）","显式 .copy() 后捕获","SPEC §7.2 A5"},
    {"E0506","Shared 包装档②严格报错","自动装箱/Shared 包装在严格模式转报错（A6）","显式写 Shared<T>","SPEC §7.2 A6"},
    {"E0507","迭代修改档②严格报错","迭代快照复制在严格模式转报错（A7）","改显式索引循环","SPEC §7.2 A7"},
    {"E0508","自动化解预算超限","档②自动修处数超过 --autofix-budget","显式 .copy() 降处数或调高预算","SPEC §7.1"},
    {"E0509","借用逃逸不可转移","资源借用逃逸且不可转移（A9）","转移所有权或 Shared 包装","SPEC §7.2 A9"},
    {"E0601","效应未覆盖","调用方效应不覆盖被调用方，或 pub fn 未标注效应","给函数加 !io/!alloc 等标注或 pure","SPEC §8.2"},
    {"E0602","效应被 lint 拒绝","函数标注了 --deny-effect 指定的效应","去掉该效应或放宽 lint 断言","SPEC §8.2"},
    {"E0701","unsafe 操作在 unsafe 外","裸指针/extern/unsafe fn 调用须在 unsafe 块内","包进 unsafe { ... } 并确认不变量","SPEC §11.1"},
    {"E0703","safe struct 含裸指针字段","*T 字段只许 repr(C) struct","改 repr(C) 或用 CBox/句柄","SPEC §11.3"},
    {"E0704","FFI 签名/布局不合法","extern 签名含非 FFI 安全类型、mut/take 约定或非法 link","改标量/*T/repr(C)/fn 指针类型","SPEC §11.3"},
    {"E0705","unsafe 面积预算超限","unsafe 块+unsafe fn+extern 超过 --max-unsafe","缩小 unsafe 面或调高预算","DESIGN §9.1"},
    {"E0901","子集外/未实现","跨模块 import（单文件模式）、std 源码层缺失或代码生成未支持","用 heng pkg 构建包；设置 HENG_LIB_DIR","SPEC §12.4"},
    {"E0902","后端不支持","所选后端不支持该构造（如快速后端变参/extern static）","改用 C 后端","SPEC §12.4"},
    {"W0201","unwrap/expect 可能 panic","Option/Result unwrap 在 None/Err 时 panic","改 match/if let/? 处理","DESIGN §4"},
    {"W0202","未使用的 import","导入的模块别名从未引用","删除该 import","M3-c lint"},
    {"W0203","未使用的私有声明","私有 fn/类型/const 从未引用","删除或标 pub","M3-c lint"},
    {"W0204","命名风格","函数/变量 snake_case，类型 PascalCase","按风格重命名","DESIGN §4"},
    {"W0205","未格式化","文件与 heng fmt 输出不一致","运行 heng fmt -w","DECISIONS §13"},
    {"W0501","档②有成本自动修","深克隆/Shared/锁包装已自动插入","--report-autofix 查看详情；严格模式转报错","SPEC §7.1"},
    {"W0507","迭代修改建议索引循环","边改边见新元素时快照语义可能不符合预期","改显式索引循环","SPEC §7.2 A7"},
    {"W0702","unsafe fn 缺 # Safety 文档","unsafe fn 必须带含 # Safety 小节的文档注释","添加 /// # Safety 小节","SPEC §11.2"},
    {"W0703","extern 未标所有权约定","extern 声明默认 borrowed，须逐项核对","标 #[borrowed] 或 #[owned]","SPEC §11.3"},
    {"A1","自动化解：use-after-take","take 后再用：借用别名①或克隆①②","资源不可克隆时 E0501","SPEC §7.2"},
    {"A2","自动化解：借用冲突","mut 与只读借用重叠：缩短/拆分/重排①或快照①②","须见实时改动时 E0502","SPEC §7.2"},
    {"A3","自动化解：可变别名","两 mut 借用重叠：拆分/串行化①或快照②","须互相可见时 E0503","SPEC §7.2"},
    {"A4","自动化解：返回局部","返回借用别名提升为拥有值①②","—","SPEC §7.2"},
    {"A5","自动化解：闭包捕获","借/克隆/共享单元推断①②，环 Shared②","资源逃逸 E0404","SPEC §7.2"},
    {"A6","自动化解：自引用/图","自动装箱①，Shared+回边弱化②","直接自包含 E0405","SPEC §7.2"},
    {"A7","自动化解：迭代时修改","快照迭代 COW①/复制②","建议索引循环 W0507","SPEC §7.2"},
    {"A8","自动化解：跨任务共享","SyncShared 升级②，共享可变锁包装②","非 Send E0406","SPEC §7.2"},
    {"A9","自动化解：借用逃逸","提升克隆/转移/装箱/Shared①②","资源不可转移 E0509","SPEC §7.2"},
    {"A10","自动化解：部分移动后整体使用","已移动字段克隆补齐①②","字段为资源 E0501","SPEC §7.2"},
    {NULL,NULL,NULL,NULL,NULL}
};

static int explain_main(int argc, char **argv) {
    if (argc < 3) {
        for (int i = 0; EXPLAINS[i].code; i++)
            printf("%s  %s\n", EXPLAINS[i].code, EXPLAINS[i].title);
        return 0;
    }
    /* normalize case: e0501 -> E0501, a1 -> A1 */
    char code[16];
    snprintf(code, sizeof code, "%s", argv[2]);
    for (char *p = code; *p; p++) *p = toupper((unsigned char)*p);
    for (int i = 0; EXPLAINS[i].code; i++) {
        if (strcmp(EXPLAINS[i].code, code) == 0) {
            printf("%s: %s\n为什么: %s\n怎么改: %s\n依据: %s\n",
                   EXPLAINS[i].code, EXPLAINS[i].title, EXPLAINS[i].why,
                   EXPLAINS[i].fix, EXPLAINS[i].spec);
            return 0;
        }
    }
    fprintf(stderr, "heng explain: 未知诊断码 '%s'（heng explain 列全部）\n",
            argv[2]);
    return 2;
}

/* ---------- new (DESIGN §9.1) ---------- */

static bool valid_pkg_name(const char *s) {
    if (!s || !(s[0] >= 'a' && s[0] <= 'z')) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
              *p == '_' || *p == '-'))
            return false;
    return true;
}

static int new_main(int argc, char **argv) {
    const char *name = NULL, *path = NULL;
    bool lib = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--lib") == 0) lib = true;
        else if (starts_with(argv[i], "--path=")) path = argv[i] + 7;
        else if (argv[i][0] == '-') {
            fprintf(stderr, "heng new: unknown flag %s\n", argv[i]);
            return 2;
        } else name = argv[i];
    }
    if (!name || !valid_pkg_name(name)) {
        fprintf(stderr, "usage: heng new <name> [--lib] [--path=dir]  "
                        "(name: [a-z][a-z0-9_-]*)\n");
        return 2;
    }
    const char *dir = path ? path : name;
    char *toml = path_join(dir, "heng.toml");
    if (file_exists(toml)) {
        fprintf(stderr, "heng new: %s 已存在\n", toml);
        free(toml);
        return 2;
    }
    SBuf t = {0};
    sb_printf(&t, "[package]\nname = \"%s\"\nversion = \"0.1.0\"\n"
                  "edition = \"0.1\"\nstrict-ownership = false\n\n"
                  "[dependencies]\n", name);
    bool ok = write_file(toml, t.buf);
    free(t.buf);
    free(toml);
    char *src = path_join(dir, lib ? "src/lib.heng" : "src/main.heng");
    SBuf s = {0};
    if (lib) {
        sb_printf(&s, "//! %s 库。\n\n/// 返回问候语。\npub fn greet(name: String) -> String !alloc {\n"
                      "    \"你好，{name}！\"\n}\n\ntest \"greet\" {\n"
                      "    assert(greet(\"衡\") == \"你好，衡！\");\n}\n", name);
    } else {
        sb_printf(&s, "//! %s。\n\nimport std.io;\n\nfn main() !io {\n"
                      "    io.println(\"你好，衡！\");\n}\n\ntest \"smoke\" {\n"
                      "    assert(1 + 1 == 2);\n}\n", name);
    }
    ok = write_file(src, s.buf) && ok;
    free(s.buf);
    free(src);
    char *gi = path_join(dir, ".gitignore");
    ok = write_file(gi, "/target/\n*.hengi\n") && ok;
    free(gi);
    if (!ok) {
        fprintf(stderr, "heng new: 写入 %s 失败\n", dir);
        return 2;
    }
    printf("created %s package '%s' in %s/\n", lib ? "library" : "binary",
           name, dir);
    printf("next: cd %s && heng pkg %s\n", dir, lib ? "test" : "run");
    return 0;
}


/* ---------- doc (DESIGN §9.1; /// + //! SPEC §2.5) ---------- */

typedef struct {
    const char *format; /* md | html | json */
    bool priv;          /* include private + pub(crate) */
    const char *out;
    const char *out_dir;
    const char *files[256];
    int nfiles;
} DocOpts;

static bool doc_visible(DocOpts *o, HgNode *n) {
    if (o->priv) return true;
    return (n->flags & HG_FLAG_PUB) && !(n->flags & HG_FLAG_PUB_CRATE);
}
static const char *kind_label(HgNodeKind k) {
    switch (k) {
    case ND_FN: return "fn";
    case ND_STRUCT: return "struct";
    case ND_ENUM: return "enum";
    case ND_TRAIT: return "trait";
    case ND_IMPL: return "impl";
    case ND_CONST: return "const";
    case ND_STATIC: return "static";
    case ND_TYPE_ALIAS: return "type";
    case ND_EXTERN_BLOCK: return "extern";
    case ND_TEST: return "test";
    default: return hg_node_kind_name(k);
    }
}
static void html_escape_sb(SBuf *b, const char *s) {
    for (; s && *s; s++) {
        if (*s == '&') sb_puts(b, "&amp;");
        else if (*s == '<') sb_puts(b, "&lt;");
        else if (*s == '>') sb_puts(b, "&gt;");
        else if (*s == '"') sb_puts(b, "&quot;");
        else sb_putc(b, *s);
    }
}
/* doc text -> html: paragraphs, # headings, ``` fences, `code` inline */
static void doc_html(SBuf *b, const char *doc) {
    if (!doc) return;
    bool in_code = false, in_p = false;
    const char *p = doc;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char line[4096];
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n);
        line[n] = 0;
        if (starts_with(line, "```")) {
            if (in_p) { sb_puts(b, "</p>\n"); in_p = false; }
            sb_puts(b, in_code ? "</code></pre>\n" : "<pre><code>");
            in_code = !in_code;
        } else if (in_code) {
            html_escape_sb(b, line);
            sb_putc(b, '\n');
        } else if (line[0] == 0) {
            if (in_p) { sb_puts(b, "</p>\n"); in_p = false; }
        } else if (line[0] == '#') {
            if (in_p) { sb_puts(b, "</p>\n"); in_p = false; }
            int lvl = 0;
            while (line[lvl] == '#') lvl++;
            const char *t = line + lvl;
            while (*t == ' ') t++;
            sb_printf(b, "<h%d>", lvl + 3 > 6 ? 6 : lvl + 3);
            html_escape_sb(b, t);
            sb_printf(b, "</h%d>\n", lvl + 3 > 6 ? 6 : lvl + 3);
        } else {
            if (!in_p) { sb_puts(b, "<p>"); in_p = true; }
            else sb_putc(b, ' ');
            /* inline `code` */
            bool code = false;
            for (const char *q = line; *q; q++) {
                if (*q == '`') {
                    sb_puts(b, code ? "</code>" : "<code>");
                    code = !code;
                } else {
                    char ch[2] = { *q, 0 };
                    html_escape_sb(b, ch);
                }
            }
            if (code) sb_puts(b, "</code>");
        }
        if (!e) break;
        p = e + 1;
    }
    if (in_code) sb_puts(b, "</code></pre>\n");
    if (in_p) sb_puts(b, "</p>\n");
}
static void doc_effects(HgNode *fn, char *buf, size_t cap) {
    buf[0] = 0;
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_EFFECT) continue;
        if (buf[0]) strncat(buf, ",", cap - strlen(buf) - 1);
        strncat(buf, k->name, cap - strlen(buf) - 1);
    }
}
/* struct signature without leaking private fields in public docs */
static char *doc_sig(HgArena *arena, DocOpts *o, HgNode *n) {
    if (n->kind == ND_STRUCT && !o->priv &&
        !(n->aux && strcmp(n->aux, "tuple") == 0)) {
        SBuf b = {0};
        render_attrs(&b, n);
        sb_printf(&b, "%sstruct %s", vis_prefix(n), n->name);
        render_generics(&b, arena, n);
        char *out = hg_arena_strdup(arena, b.buf ? b.buf : "");
        free(b.buf);
        return out;
    }
    return hg_sig_render(arena, n, NULL);
}

static void doc_item_md(SBuf *b, HgArena *arena, DocOpts *o, HgNode *n,
                        int level);
static void doc_methods_md(SBuf *b, HgArena *arena, DocOpts *o, HgNode *impl) {
    for (size_t i = 0; i < impl->kids.len; i++) {
        HgNode *m = hg_node_kid(impl, i);
        if (m->kind == ND_FN && doc_visible(o, m))
            doc_item_md(b, arena, o, m, 4);
        else if (m->kind == ND_TYPE_ALIAS)
            doc_item_md(b, arena, o, m, 4);
    }
}
static void doc_item_md(SBuf *b, HgArena *arena, DocOpts *o, HgNode *n,
                        int level) {
    for (int i = 0; i < level; i++) sb_putc(b, '#');
    sb_printf(b, " %s `%s`\n\n", kind_label(n->kind),
              n->name ? n->name : "");
    sb_printf(b, "```heng\n%s\n```\n\n", doc_sig(arena, o, n));
    if (n->doc) sb_printf(b, "%s\n\n", n->doc);
    if (n->kind == ND_STRUCT) {
        bool any = false;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *f = hg_node_kid(n, i);
            if (f->kind != ND_FIELD || !doc_visible(o, f)) continue;
            if (!any) { sb_puts(b, "| 字段 | 类型 |\n|---|---|\n"); any = true; }
            sb_printf(b, "| `%s` | `%s` |\n", f->name,
                      f->kids.len ? hg_type_string(arena, hg_node_kid(f, 0)) : "?");
        }
        if (any) sb_putc(b, '\n');
    }
    if (n->span.file)
        sb_printf(b, "_%s:%d_\n\n", n->span.file, n->span.line);
}

static char *doc_render_md(HgArena *arena, DocOpts *o, HgNode *mod,
                           const char *title) {
    SBuf b = {0};
    sb_printf(&b, "# %s\n\n", title);
    if (mod->doc) sb_printf(&b, "%s\n\n", mod->doc);
    static const struct { HgNodeKind k; const char *h; } SECS[] = {
        {ND_STRUCT, "Structs"}, {ND_ENUM, "Enums"}, {ND_TRAIT, "Traits"},
        {ND_FN, "Functions"}, {ND_CONST, "Constants"},
        {ND_STATIC, "Statics"}, {ND_TYPE_ALIAS, "Type aliases"},
        {0, NULL}
    };
    for (int s = 0; SECS[s].h; s++) {
        bool any = false;
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *n = hg_node_kid(mod, i);
            if (n->kind != SECS[s].k || !doc_visible(o, n)) continue;
            if (n->kind == ND_FN && (n->flags & HG_FLAG_EXTERN)) continue;
            if (!any) { sb_printf(&b, "## %s\n\n", SECS[s].h); any = true; }
            doc_item_md(&b, arena, o, n, 3);
            /* inherent + trait impl methods under their type */
            if (n->kind == ND_STRUCT || n->kind == ND_ENUM) {
                for (size_t j = 0; j < mod->kids.len; j++) {
                    HgNode *im = hg_node_kid(mod, j);
                    if (im->kind != ND_IMPL) continue;
                    HgNode *target = NULL;
                    for (size_t q = 0; q < im->kids.len; q++) {
                        HgNode *k = hg_node_kid(im, q);
                        if (k->kind == ND_TYPE && k->aux &&
                            strcmp(k->aux, "target") == 0)
                            target = k;
                    }
                    if (!target) continue;
                    char base[128];
                    hg_type_base(hg_type_string(arena, target), base, sizeof base);
                    if (strcmp(base, n->name) != 0) continue;
                    sb_printf(&b, "#### %s\n\n", hg_sig_render(arena, im, NULL));
                    doc_methods_md(&b, arena, o, im);
                }
            }
            if (n->kind == ND_TRAIT) {
                for (size_t j = 0; j < n->kids.len; j++) {
                    HgNode *m = hg_node_kid(n, j);
                    if (m->kind == ND_FN || m->kind == ND_TYPE_ALIAS)
                        doc_item_md(&b, arena, o, m, 4);
                }
            }
        }
    }
    /* extern declarations */
    bool any_ext = false;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *n = hg_node_kid(mod, i);
        if (n->kind == ND_EXTERN_BLOCK) {
            for (size_t j = 0; j < n->kids.len; j++) {
                HgNode *m = hg_node_kid(n, j);
                if (!any_ext) { sb_puts(&b, "## Extern \"C\"\n\n"); any_ext = true; }
                doc_item_md(&b, arena, o, m, 3);
            }
        } else if (n->kind == ND_FN && (n->flags & HG_FLAG_EXTERN) &&
                   doc_visible(o, n)) {
            if (!any_ext) { sb_puts(&b, "## Extern \"C\"\n\n"); any_ext = true; }
            doc_item_md(&b, arena, o, n, 3);
        }
    }
    if (o->priv) {
        bool any = false;
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *n = hg_node_kid(mod, i);
            if (n->kind != ND_TEST) continue;
            if (!any) { sb_puts(&b, "## Tests\n\n"); any = true; }
            doc_item_md(&b, arena, o, n, 3);
        }
    }
    return b.buf ? b.buf : xstrdup("");
}

static void doc_item_json(SBuf *b, HgArena *arena, DocOpts *o, HgNode *n,
                          bool *first);
static void doc_item_json(SBuf *b, HgArena *arena, DocOpts *o, HgNode *n,
                          bool *first) {
    if (!*first) sb_putc(b, ',');
    *first = false;
    sb_printf(b, "{\"kind\":\"%s\",\"name\":\"", kind_label(n->kind));
    if (n->kind == ND_IMPL && !n->name) {
        /* inherent impl: name = target type base */
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE && k->aux &&
                strcmp(k->aux, "target") == 0) {
                char base[128];
                hg_type_base(hg_type_string(arena, k), base, sizeof base);
                json_escape_sb(b, base);
            }
        }
    } else {
        json_escape_sb(b, n->name ? n->name : "");
    }
    sb_puts(b, "\",\"signature\":\"");
    json_escape_sb(b, doc_sig(arena, o, n));
    sb_puts(b, "\",\"doc\":");
    if (n->doc) { sb_putc(b, '"'); json_escape_sb(b, n->doc); sb_putc(b, '"'); }
    else sb_puts(b, "null");
    sb_printf(b, ",\"visibility\":\"%s\",\"unsafe\":%s",
              (n->flags & HG_FLAG_PUB_CRATE) ? "pub(crate)"
              : (n->flags & HG_FLAG_PUB) ? "pub" : "private",
              (n->flags & HG_FLAG_UNSAFE) ? "true" : "false");
    if (n->kind == ND_FN) {
        char eff[256];
        doc_effects(n, eff, sizeof eff);
        sb_puts(b, ",\"effects\":[");
        if (eff[0]) {
            char *save = NULL;
            for (char *t = strtok_r(eff, ",", &save); t;
                 t = strtok_r(NULL, ",", &save))
                sb_printf(b, "%s\"%s\"", save && t != eff ? "," : "", t);
        }
        sb_putc(b, ']');
    }
    sb_printf(b, ",\"span\":{\"file\":\"");
    json_escape_sb(b, n->span.file ? n->span.file : "");
    sb_printf(b, "\",\"line\":%d,\"col\":%d}", n->span.line, n->span.col);
    if (n->kind == ND_STRUCT || n->kind == ND_ENUM ||
        n->kind == ND_TRAIT || n->kind == ND_IMPL) {
        sb_puts(b, ",\"children\":[");
        bool cf = true;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_FIELD || k->kind == ND_VARIANT) {
                if (k->kind == ND_FIELD && !doc_visible(o, k)) continue;
                if (!cf) sb_putc(b, ',');
                cf = false;
                sb_printf(b, "{\"kind\":\"%s\",\"name\":\"",
                          kind_label(k->kind));
                json_escape_sb(b, k->name ? k->name : "");
                sb_puts(b, "\",\"type\":\"");
                if (k->kids.len && hg_node_kid(k, 0)->kind == ND_TYPE)
                    json_escape_sb(b, hg_type_string(arena, hg_node_kid(k, 0)));
                sb_puts(b, "\"}");
            } else if (k->kind == ND_FN || k->kind == ND_TYPE_ALIAS) {
                if (n->kind == ND_IMPL && k->kind == ND_FN &&
                    !doc_visible(o, k))
                    continue;
                doc_item_json(b, arena, o, k, &cf);
            }
        }
        sb_putc(b, ']');
    }
    sb_putc(b, '}');
}
static char *doc_render_json(HgArena *arena, DocOpts *o, HgNode *mod,
                             const char *title) {
    SBuf b = {0};
    sb_puts(&b, "{\"module\":\"");
    json_escape_sb(&b, title);
    sb_puts(&b, "\",\"doc\":");
    if (mod->doc) { sb_putc(&b, '"'); json_escape_sb(&b, mod->doc); sb_putc(&b, '"'); }
    else sb_puts(&b, "null");
    sb_puts(&b, ",\"items\":[");
    bool first = true;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *n = hg_node_kid(mod, i);
        if (n->kind == ND_IMPORT) continue;
        if (n->kind == ND_EXTERN_BLOCK) {
            for (size_t j = 0; j < n->kids.len; j++)
                doc_item_json(&b, arena, o, hg_node_kid(n, j), &first);
            continue;
        }
        if (n->kind == ND_IMPL) {
            /* only impls of visible types, or all with --private */
            if (!o->priv) {
                HgNode *target = NULL;
                for (size_t q = 0; q < n->kids.len; q++) {
                    HgNode *k = hg_node_kid(n, q);
                    if (k->kind == ND_TYPE && k->aux &&
                        strcmp(k->aux, "target") == 0)
                        target = k;
                }
                bool vis = false;
                if (target) {
                    char base[128];
                    hg_type_base(hg_type_string(arena, target), base, sizeof base);
                    for (size_t j = 0; j < mod->kids.len; j++) {
                        HgNode *d = hg_node_kid(mod, j);
                        if (d->name && strcmp(d->name, base) == 0 &&
                            doc_visible(o, d))
                            vis = true;
                    }
                }
                if (!vis) continue;
            }
            doc_item_json(&b, arena, o, n, &first);
            continue;
        }
        if (n->kind == ND_TEST && !o->priv) continue;
        if (!doc_visible(o, n) && n->kind != ND_TEST) continue;
        doc_item_json(&b, arena, o, n, &first);
    }
    sb_puts(&b, "]}\n");
    return b.buf;
}

static char *doc_render_html(HgArena *arena, DocOpts *o, HgNode *mod,
                             const char *title) {
    /* render via markdown structure but with html escaping: reuse the
       same item walk with html emitters */
    SBuf b = {0};
    sb_puts(&b, "<!DOCTYPE html>\n<html lang=\"zh\"><head><meta charset=\"utf-8\">"
                "<title>");
    html_escape_sb(&b, title);
    sb_puts(&b, "</title><style>body{font-family:system-ui,sans-serif;"
                "max-width:52em;margin:2em auto;padding:0 1em;line-height:1.6}"
                "code{background:#f0f0f0;padding:.1em .3em;border-radius:3px}"
                "pre{background:#f6f6f6;padding:1em;overflow-x:auto}"
                "pre code{background:none;padding:0}</style></head><body>\n<h1>");
    html_escape_sb(&b, title);
    sb_puts(&b, "</h1>\n");
    doc_html(&b, mod->doc);
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *n = hg_node_kid(mod, i);
        HgNode *items[64];
        int nitems = 0;
        if (n->kind == ND_EXTERN_BLOCK) {
            for (size_t j = 0; j < n->kids.len && nitems < 64; j++)
                items[nitems++] = hg_node_kid(n, j);
        } else if (n->kind == ND_IMPORT || n->kind == ND_IMPL) {
            continue;
        } else if (n->kind == ND_TEST && !o->priv) {
            continue;
        } else if (!doc_visible(o, n) && n->kind != ND_TEST) {
            continue;
        } else {
            items[nitems++] = n;
        }
        for (int q = 0; q < nitems; q++) {
            HgNode *it = items[q];
            sb_printf(&b, "<h2 id=\"%s-%s\">%s ", kind_label(it->kind),
                      it->name ? it->name : "", kind_label(it->kind));
            html_escape_sb(&b, it->name ? it->name : "");
            sb_puts(&b, "</h2>\n<pre><code>");
            html_escape_sb(&b, doc_sig(arena, o, it));
            sb_puts(&b, "</code></pre>\n");
            doc_html(&b, it->doc);
            if (it->kind == ND_TRAIT) {
                for (size_t j = 0; j < it->kids.len; j++) {
                    HgNode *m = hg_node_kid(it, j);
                    if (m->kind != ND_FN && m->kind != ND_TYPE_ALIAS) continue;
                    sb_puts(&b, "<h3>");
                    html_escape_sb(&b, m->name ? m->name : "");
                    sb_puts(&b, "</h3>\n<pre><code>");
                    html_escape_sb(&b, doc_sig(arena, o, m));
                    sb_puts(&b, "</code></pre>\n");
                    doc_html(&b, m->doc);
                }
            }
            if (it->kind == ND_STRUCT || it->kind == ND_ENUM) {
                for (size_t j = 0; j < mod->kids.len; j++) {
                    HgNode *im = hg_node_kid(mod, j);
                    if (im->kind != ND_IMPL) continue;
                    HgNode *target = NULL;
                    for (size_t x = 0; x < im->kids.len; x++) {
                        HgNode *k = hg_node_kid(im, x);
                        if (k->kind == ND_TYPE && k->aux &&
                            strcmp(k->aux, "target") == 0)
                            target = k;
                    }
                    if (!target) continue;
                    char base[128];
                    hg_type_base(hg_type_string(arena, target), base, sizeof base);
                    if (strcmp(base, it->name) != 0) continue;
                    sb_puts(&b, "<h3>");
                    html_escape_sb(&b, hg_sig_render(arena, im, NULL));
                    sb_puts(&b, "</h3>\n");
                    for (size_t x = 0; x < im->kids.len; x++) {
                        HgNode *m = hg_node_kid(im, x);
                        if (m->kind != ND_FN || !doc_visible(o, m)) continue;
                        sb_puts(&b, "<h4>");
                        html_escape_sb(&b, m->name ? m->name : "");
                        sb_puts(&b, "</h4>\n<pre><code>");
                        html_escape_sb(&b, doc_sig(arena, o, m));
                        sb_puts(&b, "</code></pre>\n");
                        doc_html(&b, m->doc);
                    }
                }
            }
        }
    }
    sb_puts(&b, "</body></html>\n");
    return b.buf;
}

static int doc_one(DocOpts *o, const char *file, char **out_text) {
    size_t len;
    char *src = hg_read_file(file, &len);
    if (!src) {
        fprintf(stderr, "heng: cannot read %s\n", file);
        return 2;
    }
    HgArena *arena = hg_arena_new();
    HgDiags diags;
    hg_diags_init(&diags, arena, src);
    diags.main_file = file;
    HgNode *mod = hg_parse(arena, file, src, len, &diags);
    int rc = 0;
    if (hg_diags_has_errors(&diags)) {
        hg_diags_print_range(&diags, 0, false, false, stderr);
        rc = 1;
    } else {
        const char *base = strrchr(file, '/');
        base = base ? base + 1 : file;
        char title[256];
        snprintf(title, sizeof title, "%s", base);
        char *dot = strrchr(title, '.');
        if (dot) *dot = 0;
        if (strcmp(o->format, "json") == 0)
            *out_text = doc_render_json(arena, o, mod, title);
        else if (strcmp(o->format, "html") == 0)
            *out_text = doc_render_html(arena, o, mod, title);
        else
            *out_text = doc_render_md(arena, o, mod, title);
    }
    hg_vec_free(&diags.diags);
    hg_arena_free(arena);
    free(src);
    return rc;
}

static int doc_main(int argc, char **argv) {
    DocOpts o = {0};
    o.format = "md";
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (starts_with(a, "--format=")) o.format = a + 9;
        else if (strcmp(a, "--private") == 0) o.priv = true;
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) o.out = argv[++i];
        else if (starts_with(a, "--out-dir=")) o.out_dir = a + 10;
        else if (a[0] == '-') {
            fprintf(stderr, "heng doc: unknown flag %s\n", a);
            return 2;
        } else if (o.nfiles < 256) o.files[o.nfiles++] = a;
    }
    if (!o.nfiles || (strcmp(o.format, "md") != 0 &&
                      strcmp(o.format, "html") != 0 &&
                      strcmp(o.format, "json") != 0)) {
        fprintf(stderr, "usage: heng doc [--format=md|html|json] [--private] "
                        "[-o out | --out-dir=dir] <file.heng>...\n");
        return 2;
    }
    if (o.out && o.nfiles > 1) {
        fprintf(stderr, "heng doc: -o takes one input (use --out-dir)\n");
        return 2;
    }
    int rc = 0;
    SBuf index = {0};
    if (o.out_dir) {
        mkdir_p(o.out_dir);
        sb_puts(&index, strcmp(o.format, "html") == 0
                        ? "<!DOCTYPE html>\n<html lang=\"zh\"><head>"
                          "<meta charset=\"utf-8\"><title>index</title></head>"
                          "<body><h1>index</h1><ul>\n"
                        : "# index\n\n");
    }
    for (int i = 0; i < o.nfiles; i++) {
        char *text = NULL;
        int r = doc_one(&o, o.files[i], &text);
        if (r > rc) rc = r;
        if (!text) continue;
        if (o.out_dir) {
            const char *base = strrchr(o.files[i], '/');
            base = base ? base + 1 : o.files[i];
            char name[512];
            snprintf(name, sizeof name, "%s", base);
            char *dot = strrchr(name, '.');
            if (dot) *dot = 0;
            char fname[600];
            snprintf(fname, sizeof fname, "%s.%s", name,
                     strcmp(o.format, "json") == 0 ? "json" : o.format);
            char *path = path_join(o.out_dir, fname);
            if (!write_file(path, text)) {
                fprintf(stderr, "heng doc: cannot write %s\n", path);
                rc = 2;
            }
            free(path);
            if (strcmp(o.format, "html") == 0)
                sb_printf(&index, "<li><a href=\"%s\">%s</a></li>\n", fname, name);
            else
                sb_printf(&index, "- [%s](%s)\n", name, fname);
        } else if (o.out) {
            if (!write_file(o.out, text)) {
                fprintf(stderr, "heng doc: cannot write %s\n", o.out);
                rc = 2;
            }
        } else {
            fputs(text, stdout);
        }
        free(text);
    }
    if (o.out_dir && strcmp(o.format, "json") != 0) {
        if (strcmp(o.format, "html") == 0)
            sb_puts(&index, "</ul></body></html>\n");
        char *path = path_join(o.out_dir,
                               strcmp(o.format, "html") == 0 ? "index.html"
                                                             : "index.md");
        write_file(path, index.buf ? index.buf : "");
        free(path);
    }
    free(index.buf);
    return rc;
}


/* ---------- pkg (SPEC §10.2, DESIGN §9.2) ---------- */
/* heng.toml + heng.lock; v1 sources: path / git / vendoring, no
   registry. Whole-program merge: every module's declarations are
   renamed into a per-module namespace and imports rewritten, then
   the merged AST goes through the normal driver pipeline. */

static const uint32_t SHA256_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
    0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
    0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
    0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
typedef struct { uint32_t h[8]; uint64_t len; unsigned char buf[64];
                 size_t buflen; } Sha256;
#define ROR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_block(Sha256 *s, const unsigned char *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i-15],7) ^ ROR(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2],17) ^ ROR(w[i-2],19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],
             e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e,6) ^ ROR(e,11) ^ ROR(e,25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = ROR(a,2) ^ ROR(a,13) ^ ROR(a,22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}
static void sha256_init(Sha256 *s) {
    static const uint32_t H0[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,
        0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(s->h, H0, sizeof H0);
    s->len = 0; s->buflen = 0;
}
static void sha256_update(Sha256 *s, const void *data, size_t n) {
    const unsigned char *p = data;
    s->len += n;
    while (n) {
        size_t take = 64 - s->buflen;
        if (take > n) take = n;
        memcpy(s->buf + s->buflen, p, take);
        s->buflen += take; p += take; n -= take;
        if (s->buflen == 64) { sha256_block(s, s->buf); s->buflen = 0; }
    }
}
static void sha256_final(Sha256 *s, char out_hex[65]) {
    uint64_t bits = s->len * 8;
    unsigned char pad = 0x80;
    sha256_update(s, &pad, 1);
    pad = 0;
    while (s->buflen != 56) sha256_update(s, &pad, 1);
    unsigned char lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (unsigned char)(bits >> (56 - 8*i));
    /* bypass len accounting for the length block */
    memcpy(s->buf + 56, lb, 8);
    sha256_block(s, s->buf);
    static const char *hex = "0123456789abcdef";
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            out_hex[i*8+j] = hex[(s->h[i] >> (28 - 4*j)) & 15];
    out_hex[64] = 0;
}

/* collect files under dir with suffix, relative paths sorted */
typedef struct { char **items; int n, cap; } StrList;
static void sl_push(StrList *l, char *s) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->items = realloc(l->items, l->cap * sizeof *l->items);
    }
    l->items[l->n++] = s;
}
static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}
static void collect_files(const char *root, const char *rel,
                          const char *suffix, StrList *out) {
    char *dir = rel[0] ? path_join(root, rel) : xstrdup(root);
    DIR *d = opendir(dir);
    if (!d) { free(dir); return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (strcmp(e->d_name, "target") == 0 ||
            strcmp(e->d_name, "vendor") == 0)
            continue;
        char *r = rel[0] ? path_join(rel, e->d_name) : xstrdup(e->d_name);
        char *full = path_join(root, r);
        struct stat st;
        if (stat(full, &st) == 0) {
            if (S_ISDIR(st.st_mode)) collect_files(root, r, suffix, out);
            else if (ends_with(r, suffix)) sl_push(out, xstrdup(r));
        }
        free(r);
        free(full);
    }
    closedir(d);
    free(dir);
}
/* content checksum: heng.toml + src 下全部 .heng, path+content hashed */
static bool pkg_checksum(const char *root, char out_hex[65]) {
    StrList files = {0};
    collect_files(root, "src", ".heng", &files);
    qsort(files.items, files.n, sizeof *files.items, cmp_str);
    Sha256 s;
    sha256_init(&s);
    const char *fixed[] = { "heng.toml", NULL };
    for (int pass = 0; pass < 2; pass++) {
        int count = pass == 0 ? 1 : files.n;
        for (int i = 0; i < count; i++) {
            const char *rel = pass == 0 ? fixed[0] : files.items[i];
            char *full = path_join(root, rel);
            size_t len;
            char *data = hg_read_file(full, &len);
            free(full);
            if (!data) {
                for (int j = 0; j < files.n; j++) free(files.items[j]);
                free(files.items);
                return false;
            }
            sha256_update(&s, rel, strlen(rel));
            sha256_update(&s, "\0", 1);
            sha256_update(&s, data, len);
            sha256_update(&s, "\0", 1);
            free(data);
        }
    }
    for (int j = 0; j < files.n; j++) free(files.items[j]);
    free(files.items);
    sha256_final(&s, out_hex);
    return true;
}

/* --- heng.toml subset parser --- */
typedef struct {
    char *name, *version, *edition, *entry, *kind;
    bool strict;
    struct { char *name, *version_req, *path, *git, *rev; } deps[64];
    int ndeps;
} Manifest;

static char *toml_trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r'))
        s[--n] = 0;
    return s;
}
static char *toml_string(const char *v) {
    /* "basic" or 'literal' */
    if (v[0] != '"' && v[0] != '\'') return NULL;
    char q = v[0];
    SBuf b = {0};
    for (const char *p = v + 1; *p && *p != q; p++) {
        if (q == '"' && *p == '\\' && p[1]) {
            p++;
            if (*p == 'n') sb_putc(&b, '\n');
            else if (*p == 't') sb_putc(&b, '\t');
            else sb_putc(&b, *p);
        } else sb_putc(&b, *p);
    }
    return b.buf ? b.buf : xstrdup("");
}
static bool toml_parse(const char *path, Manifest *m, char *err, size_t ecap) {
    memset(m, 0, sizeof *m);
    size_t len;
    char *src = hg_read_file(path, &len);
    if (!src) {
        snprintf(err, ecap, "cannot read %s", path);
        return false;
    }
    char section[64] = "";
    char *save = NULL;
    for (char *line = strtok_r(src, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        /* strip comment outside strings (subset: # after value) */
        bool in_str = false;
        for (char *p = line; *p; p++) {
            if (*p == '"') in_str = !in_str;
            if (*p == '#' && !in_str) { *p = 0; break; }
        }
        char *t = toml_trim(line);
        if (!*t) continue;
        if (t[0] == '[' && t[1] != '[') {
            char *close = strchr(t, ']');
            if (!close) {
                snprintf(err, ecap, "%s: bad section %s", path, t);
                free(src);
                return false;
            }
            *close = 0;
            snprintf(section, sizeof section, "%s", toml_trim(t + 1));
            continue;
        }
        char *eq = strchr(t, '=');
        if (!eq) {
            snprintf(err, ecap, "%s: expected key = value: %s", path, t);
            free(src);
            return false;
        }
        *eq = 0;
        char *key = toml_trim(t);
        char *val = toml_trim(eq + 1);
        if (strcmp(section, "dependencies") == 0) {
            if (m->ndeps >= 64) {
                snprintf(err, ecap, "%s: too many dependencies", path);
                free(src);
                return false;
            }
            int i = m->ndeps++;
            m->deps[i].name = xstrdup(key);
            if (val[0] == '{') {
                /* inline table: k = "v", ... */
                char *inner = val + 1;
                char *close = strrchr(inner, '}');
                if (close) *close = 0;
                char *isave = NULL;
                for (char *part = strtok_r(inner, ",", &isave); part;
                     part = strtok_r(NULL, ",", &isave)) {
                    char *ieq = strchr(part, '=');
                    if (!ieq) continue;
                    *ieq = 0;
                    char *ik = toml_trim(part);
                    char *iv = toml_string(toml_trim(ieq + 1));
                    if (!iv) continue;
                    if (strcmp(ik, "path") == 0) m->deps[i].path = iv;
                    else if (strcmp(ik, "git") == 0) m->deps[i].git = iv;
                    else if (strcmp(ik, "rev") == 0 ||
                             strcmp(ik, "branch") == 0 ||
                             strcmp(ik, "tag") == 0) m->deps[i].rev = iv;
                    else if (strcmp(ik, "version") == 0)
                        m->deps[i].version_req = iv;
                    else free(iv);
                }
            } else {
                m->deps[i].version_req = toml_string(val);
            }
        } else if (strcmp(section, "package") == 0 || section[0] == 0) {
            if (strcmp(key, "name") == 0) m->name = toml_string(val);
            else if (strcmp(key, "version") == 0) m->version = toml_string(val);
            else if (strcmp(key, "edition") == 0) m->edition = toml_string(val);
            else if (strcmp(key, "strict-ownership") == 0)
                m->strict = strcmp(val, "true") == 0;
        } else if (strcmp(section, "target") == 0) {
            if (strcmp(key, "entry") == 0) m->entry = toml_string(val);
            else if (strcmp(key, "kind") == 0) m->kind = toml_string(val);
        }
        /* unknown sections/keys ignored (forward compatible) */
    }
    free(src);
    if (!m->name) {
        snprintf(err, ecap, "%s: [package] name missing", path);
        return false;
    }
    if (!m->version) m->version = xstrdup("0.1.0");
    if (!m->edition) m->edition = xstrdup("0.1");
    return true;
}
static void manifest_free(Manifest *m) {
    free(m->name); free(m->version); free(m->edition);
    free(m->entry); free(m->kind);
    for (int i = 0; i < m->ndeps; i++) {
        free(m->deps[i].name); free(m->deps[i].version_req);
        free(m->deps[i].path); free(m->deps[i].git); free(m->deps[i].rev);
    }
}
/* version req: plain/^ = compatible (>= req, same major; 0.x same minor),
   = exact, >= floor. Returns true if satisfied/unknown. */
static void parse_ver(const char *v, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    if (!v) return;
    sscanf(v, "%d.%d.%d", &out[0], &out[1], &out[2]);
}
static bool version_satisfies(const char *req, const char *ver) {
    if (!req || !ver) return true;
    int r[3], v[3];
    const char *p = req;
    enum { COMPAT, EXACT, FLOOR } mode = COMPAT;
    if (starts_with(p, ">=")) { mode = FLOOR; p += 2; }
    else if (p[0] == '=') { mode = EXACT; p++; }
    else if (p[0] == '^') p++;
    while (*p == ' ') p++;
    parse_ver(p, r);
    parse_ver(ver, v);
    int cmp = 0;
    for (int i = 0; i < 3; i++)
        if (v[i] != r[i]) { cmp = v[i] > r[i] ? 1 : -1; break; }
    if (mode == EXACT) return cmp == 0;
    if (cmp < 0) return false;
    if (mode == FLOOR) return true;
    if (r[0] > 0) return v[0] == r[0];
    return v[0] == 0 && v[1] == r[1];
}


/* --- dependency resolution + lockfile --- */
typedef struct {
    char *name, *version, *root; /* root dir on disk */
    char *source;                /* lock source string */
    char checksum[65];
    Manifest man;
    bool is_root_pkg;
} Pkg;

typedef struct {
    Pkg pkgs[128];
    int npkgs;
    char *root_dir;
    bool offline;
    char err[1024];
} Resolve;

static char *shell_quote(const char *s) {
    SBuf b = {0};
    sb_putc(&b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_puts(&b, "'\\''");
        else sb_putc(&b, *p);
    }
    sb_putc(&b, '\'');
    return b.buf;
}
static int run_cmd_quiet(const char *cmd) {
    int st = system(cmd);
    if (st == -1) return 2;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 2;
}
static bool safe_token(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; p++)
        if (!isalnum((unsigned char)*p) && strchr("._/-:@~+#", *p) == NULL)
            return false;
    return true;
}

/* materialize a git dep: vendor/ > target/pkg-cache/ > clone (online) */
static char *git_dep_root(Resolve *r, const char *name, const char *url,
                          const char *rev, char **resolved_rev) {
    char *vendor = path_join(r->root_dir, "vendor");
    char *vroot = path_join(vendor, name);
    free(vendor);
    char *vtoml = path_join(vroot, "heng.toml");
    if (file_exists(vtoml)) {
        free(vtoml);
        *resolved_rev = xstrdup(rev ? rev : "");
        return vroot;
    }
    free(vtoml);
    free(vroot);
    /* cache key: name + hash(url@rev) */
    Sha256 s; sha256_init(&s);
    sha256_update(&s, url, strlen(url));
    sha256_update(&s, "@", 1);
    if (rev) sha256_update(&s, rev, strlen(rev));
    char hex[65];
    sha256_final(&s, hex);
    char sub[256];
    snprintf(sub, sizeof sub, "target/pkg-cache/%s-%.12s", name, hex);
    char *cache = path_join(r->root_dir, sub);
    char *ctoml = path_join(cache, "heng.toml");
    if (!file_exists(ctoml)) {
        if (r->offline) {
            snprintf(r->err, sizeof r->err,
                     "git dependency '%s' not in vendor/cache and --offline",
                     name);
            free(cache); free(ctoml);
            return NULL;
        }
        if (!safe_token(url) || (rev && !safe_token(rev))) {
            snprintf(r->err, sizeof r->err,
                     "git dependency '%s': unsafe url/rev", name);
            free(cache); free(ctoml);
            return NULL;
        }
        char *parent = path_join(r->root_dir, "target/pkg-cache");
        mkdir_p(parent);
        free(parent);
        char *qu = shell_quote(url);
        char *qc = shell_quote(cache);
        SBuf cmd = {0};
        sb_printf(&cmd, "git clone --quiet %s %s", qu, qc);
        int rc = run_cmd_quiet(cmd.buf);
        free(cmd.buf); free(qu); free(qc);
        if (rc != 0) {
            snprintf(r->err, sizeof r->err,
                     "git clone failed for dependency '%s' (%s)", name, url);
            free(cache); free(ctoml);
            return NULL;
        }
        if (rev) {
            char *qr = shell_quote(rev);
            char *qc2 = shell_quote(cache);
            SBuf c2 = {0};
            sb_printf(&c2, "git -C %s checkout --quiet %s", qc2, qr);
            rc = run_cmd_quiet(c2.buf);
            free(c2.buf); free(qr); free(qc2);
            if (rc != 0) {
                snprintf(r->err, sizeof r->err,
                         "git checkout %s failed for dependency '%s'",
                         rev, name);
                free(cache); free(ctoml);
                return NULL;
            }
        }
    }
    free(ctoml);
    /* resolved rev = HEAD sha when available */
    *resolved_rev = xstrdup(rev ? rev : "");
    char *qc = shell_quote(cache);
    SBuf cmd = {0};
    sb_printf(&cmd, "git -C %s rev-parse HEAD 2>/dev/null", qc);
    free(qc);
    FILE *p = popen(cmd.buf, "r");
    free(cmd.buf);
    if (p) {
        char buf[128] = "";
        if (fgets(buf, sizeof buf, p)) {
            buf[strcspn(buf, "\n")] = 0;
            if (strlen(buf) >= 7) {
                free(*resolved_rev);
                *resolved_rev = xstrdup(buf);
            }
        }
        pclose(p);
    }
    return cache;
}

static Pkg *resolve_find(Resolve *r, const char *name) {
    for (int i = 0; i < r->npkgs; i++)
        if (strcmp(r->pkgs[i].name, name) == 0) return &r->pkgs[i];
    return NULL;
}
static bool resolve_dep(Resolve *r, const char *from_dir, Manifest *from,
                        int di);
static bool resolve_all(Resolve *r, Pkg *pkg) {
    for (int i = 0; i < pkg->man.ndeps; i++)
        if (!resolve_dep(r, pkg->root, &pkg->man, i)) return false;
    return true;
}
static bool resolve_dep(Resolve *r, const char *from_dir, Manifest *from,
                        int di) {
    char *name = from->deps[di].name;
    if (resolve_find(r, name)) return true; /* already resolved (dedup) */
    if (r->npkgs >= 128) {
        snprintf(r->err, sizeof r->err, "too many packages");
        return false;
    }
    char *root = NULL;
    SBuf source = {0};
    if (from->deps[di].path) {
        /* vendor copy wins over the path source (vendoring) */
        char *vendor = path_join(r->root_dir, "vendor");
        char *vroot = path_join(vendor, name);
        free(vendor);
        char *vtoml = path_join(vroot, "heng.toml");
        if (file_exists(vtoml)) {
            root = vroot;
            sb_printf(&source, "vendor+vendor/%s", name);
        } else {
            free(vroot);
            root = from->deps[di].path[0] == '/'
                       ? xstrdup(from->deps[di].path)
                       : path_join(from_dir, from->deps[di].path);
            sb_printf(&source, "path+%s", from->deps[di].path);
        }
        free(vtoml);
    } else if (from->deps[di].git) {
        char *resolved = NULL;
        root = git_dep_root(r, name, from->deps[di].git,
                            from->deps[di].rev, &resolved);
        if (!root) { free(source.buf); return false; }
        sb_printf(&source, "git+%s#%s", from->deps[di].git,
                  resolved ? resolved : "");
        free(resolved);
    } else {
        snprintf(r->err, sizeof r->err,
                 "dependency '%s' has only a version requirement; "
                 "no registry in v1 (SPEC §10.2) — use path/git/vendor",
                 name);
        free(source.buf);
        return false;
    }
    char *toml = path_join(root, "heng.toml");
    Pkg *pkg = &r->pkgs[r->npkgs];
    memset(pkg, 0, sizeof *pkg);
    char err[512];
    if (!toml_parse(toml, &pkg->man, err, sizeof err)) {
        snprintf(r->err, sizeof r->err, "%s", err);
        free(toml); free(root); free(source.buf);
        return false;
    }
    free(toml);
    if (strcmp(pkg->man.name, name) != 0) {
        snprintf(r->err, sizeof r->err,
                 "dependency '%s' manifest name is '%s'", name, pkg->man.name);
        free(root); free(source.buf);
        return false;
    }
    if (!version_satisfies(from->deps[di].version_req, pkg->man.version)) {
        snprintf(r->err, sizeof r->err,
                 "dependency '%s' version %s does not satisfy %s",
                 name, pkg->man.version, from->deps[di].version_req);
        free(root); free(source.buf);
        return false;
    }
    pkg->name = xstrdup(name);
    pkg->version = xstrdup(pkg->man.version);
    pkg->root = root;
    pkg->source = source.buf;
    if (!pkg_checksum(root, pkg->checksum)) {
        snprintf(r->err, sizeof r->err,
                 "dependency '%s': cannot checksum %s", name, root);
        return false;
    }
    r->npkgs++;
    return resolve_all(r, pkg);
}
static bool resolve_root(Resolve *r, const char *root_dir) {
    bool offline = r->offline;
    memset(r, 0, sizeof *r);
    r->offline = offline;
    r->root_dir = xstrdup(root_dir);
    char *toml = path_join(root_dir, "heng.toml");
    Pkg *pkg = &r->pkgs[0];
    char err[512];
    if (!toml_parse(toml, &pkg->man, err, sizeof err)) {
        snprintf(r->err, sizeof r->err, "%s", err);
        free(toml);
        return false;
    }
    free(toml);
    if (strcmp(pkg->man.edition, "0.1") != 0) {
        snprintf(r->err, sizeof r->err,
                 "edition \"%s\" not supported (this heng: \"0.1\")",
                 pkg->man.edition);
        return false;
    }
    pkg->name = xstrdup(pkg->man.name);
    pkg->version = xstrdup(pkg->man.version);
    pkg->root = xstrdup(root_dir);
    pkg->source = xstrdup("root");
    pkg->is_root_pkg = true;
    if (!pkg_checksum(root_dir, pkg->checksum)) {
        snprintf(r->err, sizeof r->err, "cannot checksum %s", root_dir);
        return false;
    }
    r->npkgs = 1;
    return resolve_all(r, pkg);
}
static void resolve_free(Resolve *r) {
    for (int i = 0; i < r->npkgs; i++) {
        free(r->pkgs[i].name); free(r->pkgs[i].version);
        free(r->pkgs[i].root); free(r->pkgs[i].source);
        manifest_free(&r->pkgs[i].man);
    }
    free(r->root_dir);
}
static char *lock_render(Resolve *r) {
    /* deterministic: sorted by name */
    int idx[128];
    for (int i = 0; i < r->npkgs; i++) idx[i] = i;
    for (int i = 0; i < r->npkgs; i++)
        for (int j = i + 1; j < r->npkgs; j++)
            if (strcmp(r->pkgs[idx[j]].name, r->pkgs[idx[i]].name) < 0) {
                int t = idx[i]; idx[i] = idx[j]; idx[j] = t;
            }
    SBuf b = {0};
    sb_puts(&b, "# generated by heng pkg; do not edit\nversion = 1\n");
    for (int i = 0; i < r->npkgs; i++) {
        Pkg *p = &r->pkgs[idx[i]];
        sb_printf(&b, "\n[[package]]\nname = \"%s\"\nversion = \"%s\"\n"
                      "source = \"%s\"\nchecksum = \"sha256:%s\"\n",
                  p->name, p->version, p->source, p->checksum);
    }
    return b.buf;
}
/* returns: 0 lock matches, 1 missing, 2 mismatch */
static int lock_check(Resolve *r, char *detail, size_t dcap) {
    char *path = path_join(r->root_dir, "heng.lock");
    size_t len;
    char *cur = hg_read_file(path, &len);
    free(path);
    if (!cur) return 1;
    char *want = lock_render(r);
    int rc = strcmp(cur, want) == 0 ? 0 : 2;
    if (rc == 2 && detail)
        snprintf(detail, dcap,
                 "heng.lock does not match resolved dependencies "
                 "(run heng pkg update)");
    free(cur);
    free(want);
    return rc;
}
static bool lock_write(Resolve *r) {
    char *path = path_join(r->root_dir, "heng.lock");
    char *text = lock_render(r);
    bool ok = write_file(path, text);
    free(path);
    free(text);
    return ok;
}
static char *find_pkg_root(const char *start) {
    char dir[4096];
    if (start) snprintf(dir, sizeof dir, "%s", start);
    else if (!getcwd(dir, sizeof dir)) return NULL;
    for (;;) {
        char *toml = path_join(dir, "heng.toml");
        bool ok = file_exists(toml);
        free(toml);
        if (ok) return xstrdup(dir);
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) {
            if (slash == dir && dir[1]) { dir[1] = 0; continue; }
            return NULL;
        }
        *slash = 0;
    }
}


/* --- whole-program module merge --- */
typedef struct {
    char *mod_path;   /* net.http / depname / depname.sub */
    char *file;
    char *prefix;     /* rename prefix, "" never (entry uses __root__) */
    Pkg *pkg;
    HgNode *mod;      /* parsed */
    bool is_entry;
    /* decl name -> HgNode* (top-level, before rename) */
    HgHash *decls;
} PkgModule;

typedef struct {
    PkgModule mods[512];
    int nmods;
    HgArena *arena;
    HgDiags *diags;
    Resolve *res;
} Merge;

static PkgModule *merge_find(Merge *mg, const char *mod_path) {
    for (int i = 0; i < mg->nmods; i++)
        if (strcmp(mg->mods[i].mod_path, mod_path) == 0)
            return &mg->mods[i];
    return NULL;
}
static bool is_decl_kind(HgNodeKind k) {
    return k == ND_FN || k == ND_STRUCT || k == ND_ENUM || k == ND_TRAIT ||
           k == ND_CONST || k == ND_STATIC || k == ND_TYPE_ALIAS;
}
static void merge_collect_decls(Merge *mg, PkgModule *m) {
    m->decls = hg_hash_new();
    for (size_t i = 0; i < m->mod->kids.len; i++) {
        HgNode *n = hg_node_kid(m->mod, i);
        if (is_decl_kind(n->kind) && n->name &&
            !(n->flags & HG_FLAG_EXTERN))
            hg_hash_put(m->decls, n->name, n);
        if (n->kind == ND_EXTERN_BLOCK)
            for (size_t j = 0; j < n->kids.len; j++) {
                HgNode *k = hg_node_kid(n, j);
                if (k->name) hg_hash_put(m->decls, k->name, k);
            }
    }
    (void)mg;
}
static char *rename_join(HgArena *a, const char *prefix, const char *name) {
    SBuf b = {0};
    sb_puts(&b, prefix);
    sb_puts(&b, name);
    char *out = hg_arena_strdup(a, b.buf);
    free(b.buf);
    return out;
}
/* rewrite one dotted name in module m; returns new name or NULL=keep */
static char *merge_rewrite_name(Merge *mg, PkgModule *m, HgNode *node,
                                const char *name, HgHash *imports) {
    if (!name || !name[0]) return NULL;
    /* own declaration */
    const char *dot = strchr(name, '.');
    char head[256];
    size_t hl = dot ? (size_t)(dot - name) : strlen(name);
    if (hl >= sizeof head) return NULL;
    memcpy(head, name, hl);
    head[hl] = 0;
    if (!dot && hg_hash_get(m->decls, head)) {
        HgNode *d = hg_hash_get(m->decls, head);
        if (d->flags & HG_FLAG_EXTERN) return NULL; /* C symbol */
        if (strcmp(head, "main") == 0 && m->is_entry) return NULL;
        return rename_join(mg->arena, m->prefix, head);
    }
    if (dot && hg_hash_get(m->decls, head)) {
        /* own Type.Variant */
        HgNode *d = hg_hash_get(m->decls, head);
        if (d->flags & HG_FLAG_EXTERN) return NULL;
        SBuf b = {0};
        sb_printf(&b, "%s%s", m->prefix, name);
        char *out = hg_arena_strdup(mg->arena, b.buf);
        free(b.buf);
        return out;
    }
    /* imported module: alias.Decl[.Variant] */
    PkgModule *target = imports ? hg_hash_get(imports, head) : NULL;
    if (target && dot) {
        const char *rest = dot + 1;
        const char *dot2 = strchr(rest, '.');
        char seg[256];
        size_t sl = dot2 ? (size_t)(dot2 - rest) : strlen(rest);
        if (sl >= sizeof seg) return NULL;
        memcpy(seg, rest, sl);
        seg[sl] = 0;
        HgNode *d = hg_hash_get(target->decls, seg);
        if (!d) {
            hg_diag_add(mg->diags, "E0202", node->span,
                        "模块 '%s' 没有声明 '%s'", target->mod_path, seg);
            return NULL;
        }
        bool same_pkg = target->pkg == m->pkg;
        bool vis = (d->flags & HG_FLAG_PUB) &&
                   (same_pkg || !(d->flags & HG_FLAG_PUB_CRATE));
        if (!vis && !(d->flags & HG_FLAG_EXTERN))
            hg_diag_add(mg->diags, "E0202", node->span,
                        "'%s.%s' 不是 pub 声明，不能跨模块引用（SPEC §10.1）",
                        target->mod_path, seg);
        if (d->flags & HG_FLAG_EXTERN) return NULL; /* C symbol name */
        SBuf b = {0};
        sb_printf(&b, "%s%s", target->prefix, rest);
        char *out = hg_arena_strdup(mg->arena, b.buf);
        free(b.buf);
        return out;
    }
    return NULL;
}
static void merge_rewrite_node(Merge *mg, PkgModule *m, HgNode *n,
                               HgHash *imports);
static void merge_rewrite_kids(Merge *mg, PkgModule *m, HgNode *n,
                               HgHash *imports) {
    for (size_t i = 0; i < n->kids.len; i++)
        merge_rewrite_node(mg, m, hg_node_kid(n, i), imports);
}
static void merge_rewrite_node(Merge *mg, PkgModule *m, HgNode *n,
                               HgHash *imports) {
    if (!n) return;
    /* alias.decl field access -> renamed path */
    if (n->kind == ND_FIELD_ACCESS && n->kids.len) {
        HgNode *obj = hg_node_kid(n, 0);
        if (obj->kind == ND_PATH && obj->name && !strchr(obj->name, '.')) {
            PkgModule *target = imports ? hg_hash_get(imports, obj->name)
                                        : NULL;
            if (target && n->name && hg_hash_get(target->decls, n->name)) {
                HgNode *d = hg_hash_get(target->decls, n->name);
                bool same_pkg = target->pkg == m->pkg;
                bool vis = (d->flags & HG_FLAG_PUB) &&
                           (same_pkg || !(d->flags & HG_FLAG_PUB_CRATE));
                if (!vis && !(d->flags & HG_FLAG_EXTERN))
                    hg_diag_add(mg->diags, "E0202", n->span,
                                "'%s.%s' 不是 pub 声明，不能跨模块引用（SPEC §10.1）",
                                target->mod_path, n->name);
                if (!(d->flags & HG_FLAG_EXTERN)) {
                    n->kind = ND_PATH;
                    n->name = rename_join(mg->arena, target->prefix, n->name);
                    /* keep type-arg kids (generic call), drop obj */
                    HgVec kept = {0};
                    for (size_t i = 1; i < n->kids.len; i++)
                        hg_vec_push(&kept, hg_node_kid(n, i));
                    hg_vec_free(&n->kids);
                    n->kids = kept;
                    merge_rewrite_kids(mg, m, n, imports);
                    return;
                }
            }
        }
    }
    if ((n->kind == ND_PATH || n->kind == ND_STRUCT_LIT ||
         n->kind == ND_TYPE) && n->name) {
        /* type nodes named tuple/array/ptr/dyn/fn are structural */
        bool structural = n->kind == ND_TYPE &&
            (strcmp(n->name, "tuple") == 0 || strcmp(n->name, "array") == 0 ||
             strcmp(n->name, "ptr") == 0 || strcmp(n->name, "dyn") == 0 ||
             strcmp(n->name, "fn") == 0);
        if (!structural) {
            char *nn = merge_rewrite_name(mg, m, n, n->name, imports);
            if (nn) n->name = nn;
        }
    } else if (n->kind == ND_PATTERN && n->name && n->aux &&
               strcmp(n->aux, "variant") == 0) {
        char *nn = merge_rewrite_name(mg, m, n, n->name, imports);
        if (nn) n->name = nn;
    } else if (n->kind == ND_IMPL && n->name) {
        char *nn = merge_rewrite_name(mg, m, n, n->name, imports);
        if (nn) n->name = nn;
    }
    merge_rewrite_kids(mg, m, n, imports);
}
/* process one module: resolve imports, rewrite refs, rename decls.
   Returns merged kids (imports of known modules dropped, std kept). */
static void merge_process_module(Merge *mg, PkgModule *m, HgVec *out_kids) {
    HgHash *imports = hg_hash_new(); /* alias -> PkgModule* */
    for (size_t i = 0; i < m->mod->kids.len; i++) {
        HgNode *n = hg_node_kid(m->mod, i);
        if (n->kind != ND_IMPORT || !n->name) continue;
        if (strncmp(n->name, "std", 3) == 0) continue;
        PkgModule *target = merge_find(mg, n->name);
        if (!target) {
            hg_diag_add(mg->diags, "E0901", n->span,
                        "找不到模块 '%s'（包内模块路径或依赖名，SPEC §10.1）",
                        n->name);
            continue;
        }
        const char *alias = n->aux;
        if (!alias) {
            const char *dot = strrchr(n->name, '.');
            alias = dot ? dot + 1 : n->name;
        }
        hg_hash_put(imports, hg_arena_strdup(mg->arena, alias), target);
    }
    for (size_t i = 0; i < m->mod->kids.len; i++) {
        HgNode *n = hg_node_kid(m->mod, i);
        if (n->kind == ND_IMPORT && n->name &&
            strncmp(n->name, "std", 3) != 0)
            continue; /* resolved import: drop */
        merge_rewrite_node(mg, m, n, imports);
        if (is_decl_kind(n->kind) && n->name &&
            !(n->flags & HG_FLAG_EXTERN) &&
            !(m->is_entry && strcmp(n->name, "main") == 0))
            n->name = rename_join(mg->arena, m->prefix, n->name);
        hg_vec_push(out_kids, n);
    }
    hg_hash_free(imports);
}
static char *mod_prefix(const char *kind, const char *mod_path) {
    SBuf b = {0};
    sb_printf(&b, "__%s_", kind);
    for (const char *p = mod_path; *p; p++)
        sb_putc(&b, (*p == '.' || *p == '-') ? '_' : *p);
    sb_puts(&b, "__");
    return b.buf;
}
/* add all modules of one package; entry only for root package */
static bool merge_add_package(Merge *mg, Pkg *pkg, bool with_entry,
                              const char *entry_rel, char **entry_file) {
    StrList files = {0};
    collect_files(pkg->root, "src", ".heng", &files);
    qsort(files.items, files.n, sizeof *files.items, cmp_str);
    /* determine entry: explicit, else src/main.heng, else src/lib.heng */
    char entry_buf[1024] = "";
    if (entry_rel) snprintf(entry_buf, sizeof entry_buf, "%s", entry_rel);
    else {
        char *p1 = path_join(pkg->root, "src/main.heng");
        char *p2 = path_join(pkg->root, "src/lib.heng");
        if (file_exists(p1)) snprintf(entry_buf, sizeof entry_buf, "src/main.heng");
        else if (file_exists(p2)) snprintf(entry_buf, sizeof entry_buf, "src/lib.heng");
        free(p1); free(p2);
    }
    if (!entry_buf[0]) {
        fprintf(stderr, "heng pkg: package '%s' has no src/main.heng or "
                        "src/lib.heng\n", pkg->name);
        return false;
    }
    for (int i = 0; i < files.n; i++) {
        const char *rel = files.items[i]; /* src/... */
        bool is_entry_file = strcmp(rel, entry_buf) == 0;
        if (is_entry_file && !with_entry && pkg->is_root_pkg) continue;
        if (mg->nmods >= 512) {
            fprintf(stderr, "heng pkg: too many modules\n");
            return false;
        }
        PkgModule *m = &mg->mods[mg->nmods];
        memset(m, 0, sizeof *m);
        m->pkg = pkg;
        m->file = path_join(pkg->root, rel);
        m->is_entry = pkg->is_root_pkg && is_entry_file;
        /* module path */
        SBuf mp = {0};
        if (is_entry_file) {
            sb_puts(&mp, pkg->name);
            for (char *p = mp.buf; *p; p++) if (*p == '-') *p = '_';
        } else {
            if (!pkg->is_root_pkg) {
                sb_puts(&mp, pkg->name);
                for (char *p = mp.buf; *p; p++) if (*p == '-') *p = '_';
                sb_putc(&mp, '.');
            }
            const char *sub = rel + 4; /* skip src/ */
            size_t sl = strlen(sub) - 5; /* strip .heng */
            for (size_t q = 0; q < sl; q++)
                sb_putc(&mp, sub[q] == '/' ? '.' : sub[q]);
        }
        m->mod_path = mp.buf;
        m->prefix = m->is_entry ? xstrdup("__root__")
                                : mod_prefix(pkg->is_root_pkg ? "mod" : "pkg",
                                             m->mod_path);
        if (m->is_entry && entry_file) *entry_file = xstrdup(m->file);
        mg->nmods++;
    }
    for (int i = 0; i < files.n; i++) free(files.items[i]);
    free(files.items);
    return true;
}
/* parse all modules, merge into one ND_MODULE. Parse/merge diags go to
   diags (already initialized with entry source). */
static HgNode *merge_build(Merge *mg, const char *entry_file) {
    for (int i = 0; i < mg->nmods; i++) {
        PkgModule *m = &mg->mods[i];
        size_t len;
        char *src = hg_read_file(m->file, &len);
        if (!src) {
            fprintf(stderr, "heng pkg: cannot read %s\n", m->file);
            return NULL;
        }
        m->mod = hg_parse(mg->arena, hg_arena_strdup(mg->arena, m->file),
                          src, len, mg->diags);
        free(src);
        merge_collect_decls(mg, m);
    }
    HgNode *merged = hg_node_new(mg->arena, ND_MODULE,
                                 (HgSpan){ entry_file, 1, 1, 1, 1 });
    merged->name = (char *)entry_file;
    /* deps first, then local modules, entry last */
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < mg->nmods; i++) {
            PkgModule *m = &mg->mods[i];
            int cls = m->is_entry ? 2 : (m->pkg->is_root_pkg ? 1 : 0);
            if (cls != pass) continue;
            merge_process_module(mg, m, &merged->kids);
        }
    }
    return merged;
}


/* --- pkg commands --- */
typedef struct {
    bool offline, locked;
    const char *manifest_path;
    const char *out;
    bool backend_fast, lib;
    const char *filter;
    bool json, report_autofix;
    int budget;
    const char *rest[64];
    int nrest;
} PkgOpts;

static int pkg_resolve_or_report(PkgOpts *o, Resolve *r, char **root_out) {
    char *root = o->manifest_path ? xstrdup(o->manifest_path)
                                  : find_pkg_root(NULL);
    if (!root) {
        fprintf(stderr, "heng pkg: no heng.toml found (run heng new or "
                        "heng pkg init)\n");
        return 2;
    }
    if (ends_with(root, "heng.toml")) {
        char *slash = strrchr(root, '/');
        if (slash && slash != root) *slash = 0;
        else if (slash == root) root[1] = 0;
        else { free(root); root = xstrdup("."); }
    }
    memset(r, 0, sizeof *r);
    r->offline = o->offline;
    if (!resolve_root(r, root)) {
        fprintf(stderr, "heng pkg: %s\n", r->err);
        free(root);
        return 1;
    }
    *root_out = root;
    return 0;
}
/* lock discipline: --locked errors on mismatch; otherwise rewrite */
static int pkg_lock_gate(PkgOpts *o, Resolve *r) {
    char detail[512] = "";
    int st = lock_check(r, detail, sizeof detail);
    if (st == 0) return 0;
    if (o->locked) {
        fprintf(stderr, "heng pkg: %s (--locked)\n",
                st == 1 ? "heng.lock missing" : detail);
        return 1;
    }
    if (!lock_write(r)) {
        fprintf(stderr, "heng pkg: cannot write heng.lock\n");
        return 2;
    }
    return 0;
}

static int pkg_build_like(PkgOpts *o, const char *cmd) {
    Resolve r;
    char *root = NULL;
    int rc = pkg_resolve_or_report(o, &r, &root);
    if (rc) return rc;
    rc = pkg_lock_gate(o, &r);
    if (rc) { resolve_free(&r); free(root); return rc; }
    Pkg *rootpkg = &r.pkgs[0];
    HgArena *arena = hg_arena_new();
    HgDiags diags;
    Merge mg = {0};
    mg.arena = arena;
    mg.diags = &diags;
    mg.res = &r;
    char *entry_file = NULL;
    bool ok = true;
    for (int i = 0; i < r.npkgs && ok; i++)
        ok = merge_add_package(&mg, &r.pkgs[i], r.pkgs[i].is_root_pkg,
                               r.pkgs[i].is_root_pkg ? rootpkg->man.entry
                                                     : NULL,
                               &entry_file);
    if (!ok || !entry_file) {
        resolve_free(&r); free(root); hg_arena_free(arena);
        return 1;
    }
    size_t elen;
    char *esrc = hg_read_file(entry_file, &elen);
    hg_diags_init(&diags, arena, esrc ? esrc : "");
    diags.main_file = entry_file;
    HgNode *merged = merge_build(&mg, entry_file);
    if (!merged) {
        resolve_free(&r); free(root); free(esrc); hg_arena_free(arena);
        return 1;
    }
    if (hg_diags_has_errors(&diags)) {
        hg_diags_print_range(&diags, 0, o->json, o->report_autofix, stderr);
        hg_vec_free(&diags.diags);
        resolve_free(&r); free(root); free(esrc); hg_arena_free(arena);
        return 1;
    }
    /* lint/doc/fmt over package files */
    if (strcmp(cmd, "lint") == 0 || strcmp(cmd, "doc") == 0 ||
        strcmp(cmd, "fmt") == 0) {
        int frc = 0;
        for (int i = 0; i < mg.nmods; i++) {
            PkgModule *m = &mg.mods[i];
            if (!m->pkg->is_root_pkg) continue;
            if (strcmp(cmd, "lint") == 0) {
                LintOpts lo = {0};
                lo.budget = o->budget;
                lo.max_unsafe = -1;
                lo.json = o->json;
                lo.report_autofix = o->report_autofix;
                lo.strict = rootpkg->man.strict;
                int x = lint_one(&lo, m->file);
                if (x > frc) frc = x;
            } else if (strcmp(cmd, "doc") == 0) {
                DocOpts dop = {0};
                dop.format = "md";
                dop.priv = !m->is_entry;
                char *text = NULL;
                int x = doc_one(&dop, m->file, &text);
                if (x > frc) frc = x;
                if (text) { fputs(text, stdout); free(text); }
            } else { /* fmt --check over root package */
                size_t len;
                char *src = hg_read_file(m->file, &len);
                if (src) {
                    char *fmt = hg_fmt_source(src, len);
                    if (strcmp(fmt, src) != 0) {
                        fprintf(stderr, "%s: not formatted\n", m->file);
                        frc = 1;
                    }
                    free(fmt);
                    free(src);
                }
            }
        }
        hg_vec_free(&diags.diags);
        resolve_free(&r); free(root); free(esrc); hg_arena_free(arena);
        return frc;
    }
    HgOpts ho = {0};
    ho.cmd = cmd;
    ho.file = entry_file;
    ho.json = o->json;
    ho.report_autofix = o->report_autofix;
    ho.strict_ownership = rootpkg->man.strict;
    ho.autofix_budget = o->budget;
    ho.backend_fast = o->backend_fast;
    ho.filter = o->filter;
    ho.mod_override = merged;
    bool is_lib = o->lib ||
        (rootpkg->man.kind && strcmp(rootpkg->man.kind, "lib") == 0) ||
        ends_with(entry_file, "src/lib.heng");
    char out_buf[4096] = "";
    if (strcmp(cmd, "build") == 0) {
        if (o->out) snprintf(out_buf, sizeof out_buf, "%s", o->out);
        else {
            char *tdir = path_join(root, "target");
            mkdir_p(tdir);
            snprintf(out_buf, sizeof out_buf, "%s/%s%s", tdir,
                     rootpkg->name, is_lib ? ".a" : "");
            free(tdir);
        }
        ho.out = out_buf;
        ho.lib = is_lib;
    }
    /* driver re-inits diags; merge diags were clean (checked above).
       Free merge diag vec to avoid double ownership confusion. */
    hg_vec_free(&diags.diags);
    rc = hg_driver_execute(&ho);
    if (rc == 0 && strcmp(cmd, "build") == 0)
        printf("built %s\n", out_buf);
    resolve_free(&r);
    free(root);
    free(esrc);
    /* arena holds merged AST + module strings; entry_file is inside */
    hg_arena_free(arena);
    return rc;
}

static void pkg_tree_print(Resolve *r, Pkg *pkg, int depth, HgHash *seen) {
    for (int i = 0; i < pkg->man.ndeps; i++) {
        Pkg *d = resolve_find(r, pkg->man.deps[i].name);
        for (int q = 0; q < depth; q++) printf("  ");
        if (!d) {
            printf("%s (unresolved)\n", pkg->man.deps[i].name);
            continue;
        }
        bool dup = hg_hash_get(seen, d->name) != NULL;
        printf("%s %s (%s)%s\n", d->name, d->version, d->source,
               dup ? " (*)" : "");
        if (!dup) {
            hg_hash_put(seen, d->name, (void *)1);
            pkg_tree_print(r, d, depth + 1, seen);
        }
    }
}
static bool copy_tree(const char *src, const char *dst) {
    if (!mkdir_p(dst)) return false;
    DIR *d = opendir(src);
    if (!d) return false;
    struct dirent *e;
    bool ok = true;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (strcmp(e->d_name, "target") == 0 ||
            strcmp(e->d_name, "vendor") == 0)
            continue;
        char *s = path_join(src, e->d_name);
        char *t = path_join(dst, e->d_name);
        struct stat st;
        if (stat(s, &st) == 0) {
            if (S_ISDIR(st.st_mode)) ok = copy_tree(s, t) && ok;
            else {
                size_t len;
                char *data = hg_read_file(s, &len);
                if (data) {
                    FILE *f = fopen(t, "wb");
                    if (f) { fwrite(data, 1, len, f); fclose(f); }
                    else ok = false;
                    free(data);
                } else ok = false;
            }
        }
        free(s); free(t);
    }
    closedir(d);
    return ok;
}
/* edit [dependencies] in heng.toml: set or remove one entry line */
static int pkg_edit_dep(const char *root, const char *name,
                        const char *value /* NULL=remove */) {
    char *path = path_join(root, "heng.toml");
    size_t len;
    char *src = hg_read_file(path, &len);
    if (!src) { free(path); return 2; }
    SBuf out = {0};
    bool in_deps = false, done = false, saw_deps = false;
    char *copy = xstrdup(src);
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char tmp[2048];
        snprintf(tmp, sizeof tmp, "%s", line);
        char *t = toml_trim(tmp);
        if (t[0] == '[') {
            if (in_deps && value && !done) {
                sb_printf(&out, "%s = %s\n", name, value);
                done = true;
            }
            in_deps = strcmp(t, "[dependencies]") == 0;
            if (in_deps) saw_deps = true;
            sb_printf(&out, "%s\n", line);
            continue;
        }
        if (in_deps) {
            char key[256] = "";
            sscanf(t, "%255[^= ]", key);
            if (strcmp(key, name) == 0) {
                if (value && !done) {
                    sb_printf(&out, "%s = %s\n", name, value);
                    done = true;
                }
                continue; /* replaced or removed */
            }
        }
        sb_printf(&out, "%s\n", line);
    }
    if (value && !done) {
        if (!saw_deps) sb_puts(&out, "\n[dependencies]\n");
        sb_printf(&out, "%s = %s\n", name, value);
    }
    bool ok = write_file(path, out.buf ? out.buf : "");
    free(out.buf);
    free(copy);
    free(src);
    free(path);
    return ok ? 0 : 2;
}

static int pkg_main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
            "usage: heng pkg <init|add|remove|list|tree|verify|fetch|"
            "vendor|update|build|run|test|check|lint|doc|fmt> [flags]\n"
            "flags: [--offline] [--locked] [--manifest-path=dir] "
            "[--backend=fast] [-o out] [--filter=substr]\n");
        return 2;
    }
    const char *cmd = argv[2];
    PkgOpts o = {0};
    o.budget = -1;
    const char *add_path = NULL, *add_git = NULL, *add_rev = NULL,
               *add_version = NULL;
    bool init_lib = false;
    for (int i = 3; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--offline") == 0) o.offline = true;
        else if (strcmp(a, "--locked") == 0) o.locked = true;
        else if (starts_with(a, "--manifest-path="))
            o.manifest_path = a + 16;
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) o.out = argv[++i];
        else if (strcmp(a, "--backend=fast") == 0) o.backend_fast = true;
        else if (strcmp(a, "--backend=c") == 0) o.backend_fast = false;
        else if (strcmp(a, "--lib") == 0) { o.lib = true; init_lib = true; }
        else if (starts_with(a, "--filter=")) o.filter = a + 9;
        else if (strcmp(a, "--diagnostics=json") == 0) o.json = true;
        else if (strcmp(a, "--report-autofix") == 0) o.report_autofix = true;
        else if (starts_with(a, "--autofix-budget="))
            o.budget = atoi(a + 17);
        else if (starts_with(a, "--path=")) add_path = a + 7;
        else if (starts_with(a, "--git=")) add_git = a + 6;
        else if (starts_with(a, "--rev=")) add_rev = a + 6;
        else if (starts_with(a, "--branch=")) add_rev = a + 9;
        else if (starts_with(a, "--tag=")) add_rev = a + 6;
        else if (starts_with(a, "--version=")) add_version = a + 10;
        else if (a[0] == '-') {
            fprintf(stderr, "heng pkg: unknown flag %s\n", a);
            return 2;
        } else if (o.nrest < 64) o.rest[o.nrest++] = a;
    }
    if (strcmp(cmd, "init") == 0) {
        char cwd[4096];
        if (!getcwd(cwd, sizeof cwd)) return 2;
        const char *base = strrchr(cwd, '/');
        base = base ? base + 1 : cwd;
        const char *name = o.nrest ? o.rest[0] : base;
        if (!valid_pkg_name(name)) {
            fprintf(stderr, "heng pkg init: bad package name '%s'\n", name);
            return 2;
        }
        if (file_exists("heng.toml")) {
            fprintf(stderr, "heng pkg init: heng.toml already exists\n");
            return 2;
        }
        SBuf t = {0};
        sb_printf(&t, "[package]\nname = \"%s\"\nversion = \"0.1.0\"\n"
                      "edition = \"0.1\"\nstrict-ownership = false\n\n"
                      "[dependencies]\n", name);
        bool ok = write_file("heng.toml", t.buf);
        free(t.buf);
        const char *entry = init_lib ? "src/lib.heng" : "src/main.heng";
        if (!file_exists(entry)) {
            SBuf s = {0};
            if (init_lib)
                sb_printf(&s, "//! %s 库。\n\npub fn greet(name: String) -> String !alloc {\n"
                              "    \"你好，{name}！\"\n}\n", name);
            else
                sb_puts(&s, "import std.io;\n\nfn main() !io {\n"
                            "    io.println(\"你好，衡！\");\n}\n");
            ok = write_file(entry, s.buf) && ok;
            free(s.buf);
        }
        printf("initialized package '%s'\n", name);
        return ok ? 0 : 2;
    }
    if (strcmp(cmd, "build") == 0 || strcmp(cmd, "run") == 0 ||
        strcmp(cmd, "test") == 0 || strcmp(cmd, "check") == 0 ||
        strcmp(cmd, "lint") == 0 || strcmp(cmd, "doc") == 0 ||
        strcmp(cmd, "fmt") == 0)
        return pkg_build_like(&o, cmd);
    if (strcmp(cmd, "add") == 0) {
        if (!o.nrest || (!add_path && !add_git)) {
            fprintf(stderr, "usage: heng pkg add <name> --path=dir | "
                            "--git=url [--rev=r] [--version=req]\n");
            return 2;
        }
        char *root = o.manifest_path ? xstrdup(o.manifest_path)
                                     : find_pkg_root(NULL);
        if (!root) {
            fprintf(stderr, "heng pkg: no heng.toml found\n");
            return 2;
        }
        SBuf v = {0};
        sb_puts(&v, "{ ");
        if (add_path) sb_printf(&v, "path = \"%s\"", add_path);
        if (add_git) sb_printf(&v, "git = \"%s\"", add_git);
        if (add_rev) sb_printf(&v, ", rev = \"%s\"", add_rev);
        if (add_version) sb_printf(&v, ", version = \"%s\"", add_version);
        sb_puts(&v, " }");
        int rc = pkg_edit_dep(root, o.rest[0], v.buf);
        free(v.buf);
        free(root);
        if (rc) return rc;
        /* resolve + lock (fetches git unless offline) */
        Resolve r;
        char *root2 = NULL;
        rc = pkg_resolve_or_report(&o, &r, &root2);
        if (rc) return rc;
        rc = pkg_lock_gate(&o, &r);
        if (rc == 0)
            printf("added %s; heng.lock updated\n", o.rest[0]);
        resolve_free(&r);
        free(root2);
        return rc;
    }
    if (strcmp(cmd, "remove") == 0) {
        if (!o.nrest) {
            fprintf(stderr, "usage: heng pkg remove <name>\n");
            return 2;
        }
        char *root = o.manifest_path ? xstrdup(o.manifest_path)
                                     : find_pkg_root(NULL);
        if (!root) return 2;
        int rc = pkg_edit_dep(root, o.rest[0], NULL);
        free(root);
        if (rc) return rc;
        Resolve r;
        char *root2 = NULL;
        rc = pkg_resolve_or_report(&o, &r, &root2);
        if (rc) return rc;
        rc = pkg_lock_gate(&o, &r);
        if (rc == 0) printf("removed %s; heng.lock updated\n", o.rest[0]);
        resolve_free(&r);
        free(root2);
        return rc;
    }
    /* remaining commands need resolution */
    Resolve r;
    char *root = NULL;
    int rc = pkg_resolve_or_report(&o, &r, &root);
    if (rc) return rc;
    if (strcmp(cmd, "list") == 0) {
        for (int i = 0; i < r.npkgs; i++)
            printf("%s %s (%s) sha256:%.12s\n", r.pkgs[i].name,
                   r.pkgs[i].version, r.pkgs[i].source, r.pkgs[i].checksum);
    } else if (strcmp(cmd, "tree") == 0) {
        printf("%s %s\n", r.pkgs[0].name, r.pkgs[0].version);
        HgHash *seen = hg_hash_new();
        pkg_tree_print(&r, &r.pkgs[0], 1, seen);
        hg_hash_free(seen);
    } else if (strcmp(cmd, "verify") == 0) {
        char detail[512] = "";
        int st = lock_check(&r, detail, sizeof detail);
        if (st == 1) {
            fprintf(stderr, "heng pkg verify: heng.lock missing\n");
            rc = 1;
        } else if (st == 2) {
            fprintf(stderr, "heng pkg verify: %s\n", detail);
            rc = 1;
        } else {
            printf("verify ok: %d packages, lock + checksums match\n",
                   r.npkgs);
        }
    } else if (strcmp(cmd, "fetch") == 0) {
        rc = pkg_lock_gate(&o, &r);
        if (rc == 0) printf("fetched %d packages\n", r.npkgs - 1);
    } else if (strcmp(cmd, "update") == 0) {
        if (!lock_write(&r)) rc = 2;
        else printf("heng.lock updated (%d packages)\n", r.npkgs);
    } else if (strcmp(cmd, "vendor") == 0) {
        rc = pkg_lock_gate(&o, &r);
        for (int i = 1; i < r.npkgs && rc == 0; i++) {
            char *vd = path_join(root, "vendor");
            char *dst = path_join(vd, r.pkgs[i].name);
            free(vd);
            if (strcmp(r.pkgs[i].root, dst) != 0 &&
                !copy_tree(r.pkgs[i].root, dst)) {
                fprintf(stderr, "heng pkg vendor: copy %s failed\n",
                        r.pkgs[i].name);
                rc = 2;
            } else {
                printf("vendored %s %s -> vendor/%s\n", r.pkgs[i].name,
                       r.pkgs[i].version, r.pkgs[i].name);
            }
            free(dst);
        }
        /* lock sources now resolve via vendor/ on next resolve */
        if (rc == 0) {
            Resolve r2;
            memset(&r2, 0, sizeof r2);
            r2.offline = true;
            if (resolve_root(&r2, root)) lock_write(&r2);
            resolve_free(&r2);
        }
    } else {
        fprintf(stderr, "heng pkg: unknown command '%s'\n", cmd);
        rc = 2;
    }
    resolve_free(&r);
    free(root);
    return rc;
}

/* ---------- dispatch ---------- */

bool hg_tools_is_cmd(const char *cmd) {
    return strcmp(cmd, "lint") == 0 || strcmp(cmd, "explain") == 0 ||
           strcmp(cmd, "new") == 0 || strcmp(cmd, "doc") == 0 ||
           strcmp(cmd, "pkg") == 0;
}
int hg_tools_main(int argc, char **argv) {
    if (strcmp(argv[1], "lint") == 0) return lint_main(argc, argv);
    if (strcmp(argv[1], "explain") == 0) return explain_main(argc, argv);
    if (strcmp(argv[1], "new") == 0) return new_main(argc, argv);
    if (strcmp(argv[1], "doc") == 0) return doc_main(argc, argv);
    if (strcmp(argv[1], "pkg") == 0) return pkg_main(argc, argv);
    return 2;
}
