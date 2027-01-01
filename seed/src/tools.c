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


/* ---------- bindgen complete (SPEC §11.3, DESIGN §9.1) ---------- */
/* Built-in C header parser (no libclang dependency; route fixed in
   M2). Covers what the stage1 subset skipped: function pointers,
   variadic, union (byte storage), bitfields (backing storage +
   accessors), nested anonymous struct/union/enum, extern variables,
   array fields/params, typedef chains, object-like macros with
   constant-expression evaluation, #ifdef/#if with -D, local
   #include following. Unsupported constructs are skipped with a
   comment, never silently mis-bound. Default #[borrowed] + lint
   reminder (SPEC §11.3). */

typedef struct BgType BgType;
struct BgType {
    int kind; /* 0 named/scalar(heng name), 1 ptr, 2 array, 3 fnptr */
    char *name;          /* kind0: Heng type name */
    BgType *inner;       /* ptr/array elem */
    long array_len;      /* -1 unknown/flexible */
    BgType *ret;         /* fnptr */
    BgType *params[24];
    char *param_names[24];
    int nparams;
    bool variadic;
};
typedef struct {
    char *name;
    BgType *type; /* alias target (for size/expansion) */
} BgAlias;
typedef struct {
    /* token stream */
    char **toks;
    int ntoks, pos;
    BgAlias aliases[512];
    int naliases;
    struct { char *name; long long value; bool is_str; char *str; }
        consts[1024];
    int nconsts;
    SBuf decls, fns, notes, consts_out;
    const char *allow[64]; int nallow;
    const char *block[64]; int nblock;
    const char *link_lib;
    int synth_counter;
    /* struct sizes for union/bitfield layout: name -> size/align */
    struct { char *name; long size, align; } sizes[256];
    int nsizes;
    char *opaque[128];
    int nopaque;
} Bg;

static BgType *bg_type_new(int kind) {
    BgType *t = calloc(1, sizeof *t);
    t->kind = kind;
    t->array_len = -1;
    return t;
}
static void bg_render_type(SBuf *b, BgType *t);
static void bg_render_type(SBuf *b, BgType *t) {
    if (!t) { sb_puts(b, "()"); return; }
    switch (t->kind) {
    case 0: sb_puts(b, t->name); break;
    case 1:
        sb_putc(b, '*');
        if (t->inner && t->inner->kind == 3) {
            /* pointer to fnptr type is just the fn type in Heng */
            bg_render_type(b, t->inner);
            /* remove the star we just wrote: rebuild */
            b->len -= 0; /* handled below by caller convention */
        } else {
            bg_render_type(b, t->inner);
        }
        break;
    case 2:
        sb_printf(b, "[");
        bg_render_type(b, t->inner);
        sb_printf(b, "; %ld]", t->array_len > 0 ? t->array_len : 1);
        break;
    case 3:
        sb_puts(b, "fn(");
        for (int i = 0; i < t->nparams; i++) {
            if (i) sb_puts(b, ", ");
            bg_render_type(b, t->params[i]);
        }
        if (t->variadic) sb_puts(b, t->nparams ? ", ..." : "...");
        sb_putc(b, ')');
        if (t->ret && !(t->ret->kind == 0 && strcmp(t->ret->name, "()") == 0)) {
            sb_puts(b, " -> ");
            bg_render_type(b, t->ret);
        }
        break;
    }
}
/* render with fnptr-pointer correction: *fn(...) in Heng is fn(...) */
static char *bg_type_str(BgType *t) {
    SBuf b = {0};
    if (t && t->kind == 1 && t->inner && t->inner->kind == 3)
        bg_render_type(&b, t->inner);
    else
        bg_render_type(&b, t);
    return b.buf ? b.buf : xstrdup("()");
}
static bool bg_allowed(Bg *g, const char *name) {
    for (int i = 0; i < g->nblock; i++)
        if (strcmp(g->block[i], name) == 0) return false;
    if (!g->nallow) return true;
    for (int i = 0; i < g->nallow; i++)
        if (strcmp(g->allow[i], name) == 0) return true;
    return false;
}
static void bg_note(Bg *g, const char *fmt, ...) {
    char tmp[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    sb_printf(&g->notes, "// bindgen: %s\n", tmp);
}
static long long *bg_const_lookup(Bg *g, const char *name) {
    for (int i = 0; i < g->nconsts; i++)
        if (!g->consts[i].is_str && strcmp(g->consts[i].name, name) == 0)
            return &g->consts[i].value;
    return NULL;
}
static void bg_const_set(Bg *g, const char *name, long long v) {
    long long *p = bg_const_lookup(g, name);
    if (p) { *p = v; return; }
    if (g->nconsts < 1024) {
        g->consts[g->nconsts].name = xstrdup(name);
        g->consts[g->nconsts].value = v;
        g->consts[g->nconsts].is_str = false;
        g->nconsts++;
    }
}
static BgType *bg_alias_lookup(Bg *g, const char *name) {
    for (int i = 0; i < g->naliases; i++)
        if (strcmp(g->aliases[i].name, name) == 0) return g->aliases[i].type;
    return NULL;
}
static void bg_alias_set(Bg *g, const char *name, BgType *t) {
    for (int i = 0; i < g->naliases; i++)
        if (strcmp(g->aliases[i].name, name) == 0) {
            g->aliases[i].type = t;
            return;
        }
    if (g->naliases < 512) {
        g->aliases[g->naliases].name = xstrdup(name);
        g->aliases[g->naliases].type = t;
        g->naliases++;
    }
}
static void bg_size_set(Bg *g, const char *name, long size, long align) {
    for (int i = 0; i < g->nsizes; i++)
        if (strcmp(g->sizes[i].name, name) == 0) {
            g->sizes[i].size = size;
            g->sizes[i].align = align;
            return;
        }
    if (g->nsizes < 256) {
        g->sizes[g->nsizes].name = xstrdup(name);
        g->sizes[g->nsizes].size = size;
        g->sizes[g->nsizes].align = align;
        g->nsizes++;
    }
}
/* approximate LP64 size/align; -1 unknown */
static long bg_type_size(Bg *g, BgType *t, long *align_out) {
    if (align_out) *align_out = 1;
    if (!t) return -1;
    if (t->kind == 1 || t->kind == 3) {
        if (align_out) *align_out = 8;
        return 8;
    }
    if (t->kind == 2) {
        long ea = 1;
        long es = bg_type_size(g, t->inner, &ea);
        if (es < 0 || t->array_len < 0) return -1;
        if (align_out) *align_out = ea;
        return es * t->array_len;
    }
    static const struct { const char *n; long s; } SCALARS[] = {
        {"bool",1},{"char",1},{"i8",1},{"u8",1},{"i16",2},{"u16",2},
        {"i32",4},{"u32",4},{"f32",4},{"i64",8},{"u64",8},{"f64",8},
        {"isize",8},{"usize",8},{"()",0},{NULL,0}
    };
    for (int i = 0; SCALARS[i].n; i++)
        if (strcmp(t->name, SCALARS[i].n) == 0) {
            if (align_out) *align_out = SCALARS[i].s ? SCALARS[i].s : 1;
            return SCALARS[i].s;
        }
    for (int i = 0; i < g->nsizes; i++)
        if (strcmp(g->sizes[i].name, t->name) == 0) {
            if (align_out) *align_out = g->sizes[i].align;
            return g->sizes[i].size;
        }
    BgType *al = bg_alias_lookup(g, t->name);
    if (al && al != t) return bg_type_size(g, al, align_out);
    return -1;
}

/* --- C tokenizer --- */
static void bg_tokenize(Bg *g, const char *src) {
    int cap = 0;
    const char *p = src;
    while (*p) {
        if (isspace((unsigned char)*p)) { p++; continue; }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) p++;
            if (*p) p += 2;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
            continue;
        }
        const char *start = p;
        if (isalpha((unsigned char)*p) || *p == '_') {
            while (isalnum((unsigned char)*p) || *p == '_') p++;
        } else if (isdigit((unsigned char)*p) ||
                   (*p == '.' && isdigit((unsigned char)p[1]))) {
            while (isalnum((unsigned char)*p) || *p == '.' || *p == '_') p++;
        } else if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (*p && *p != q) {
                if (*p == '\\') p++;
                if (*p) p++;
            }
            if (*p) p++;
        } else if (p[0] == '.' && p[1] == '.' && p[2] == '.') {
            p += 3;
        } else if (strchr("()[]{};,:*=<>!&|+-/%~^?", *p)) {
            p++;
            if ((p[-1] == '<' && *p == '<') || (p[-1] == '>' && *p == '>') ||
                (p[-1] == '=' && *p == '=') || (p[-1] == '!' && *p == '=') ||
                (p[-1] == '&' && *p == '&') || (p[-1] == '|' && *p == '|') ||
                (p[-1] == '-' && *p == '>'))
                p++;
        } else {
            p++;
        }
        if (g->ntoks == cap) {
            cap = cap ? cap * 2 : 1024;
            g->toks = realloc(g->toks, cap * sizeof *g->toks);
        }
        size_t n = (size_t)(p - start);
        char *tok = malloc(n + 1);
        memcpy(tok, start, n);
        tok[n] = 0;
        g->toks[g->ntoks++] = tok;
    }
}
static const char *bg_peek(Bg *g) {
    return g->pos < g->ntoks ? g->toks[g->pos] : "";
}
static const char *bg_peek2(Bg *g) {
    return g->pos + 1 < g->ntoks ? g->toks[g->pos + 1] : "";
}
static bool bg_eat(Bg *g, const char *tok) {
    if (strcmp(bg_peek(g), tok) == 0) { g->pos++; return true; }
    return false;
}
static bool bg_is_ident_tok(const char *t) {
    return t && (isalpha((unsigned char)t[0]) || t[0] == '_');
}
static bool bg_is_type_word(Bg *g, const char *t) {
    static const char *words[] = {
        "void","char","short","int","long","float","double","signed",
        "unsigned","_Bool","bool","size_t","ssize_t","ptrdiff_t",
        "int8_t","int16_t","int32_t","int64_t","uint8_t","uint16_t",
        "uint32_t","uint64_t","intptr_t","uintptr_t","wchar_t",
        "char16_t","char32_t","va_list","FILE", NULL
    };
    for (int i = 0; words[i]; i++)
        if (strcmp(t, words[i]) == 0) return true;
    if (bg_alias_lookup(g, t)) return true;
    for (int i = 0; i < g->nsizes; i++)
        if (strcmp(g->sizes[i].name, t) == 0) return true;
    return false;
}

/* --- constant expression evaluation over tokens --- */
static bool bg_eval_expr(Bg *g, long long *out);
static bool bg_eval_primary(Bg *g, long long *out) {
    const char *t = bg_peek(g);
    if (strcmp(t, "(") == 0) {
        /* cast or parenthesized: try cast (type) expr */
        int save = g->pos;
        g->pos++;
        if (bg_is_type_word(g, bg_peek(g)) ||
            strcmp(bg_peek(g), "struct") == 0 ||
            strcmp(bg_peek(g), "enum") == 0 ||
            strcmp(bg_peek(g), "unsigned") == 0 ||
            strcmp(bg_peek(g), "signed") == 0 ||
            strcmp(bg_peek(g), "const") == 0) {
            while (bg_is_type_word(g, bg_peek(g)) ||
                   strcmp(bg_peek(g), "*") == 0 ||
                   strcmp(bg_peek(g), "const") == 0 ||
                   strcmp(bg_peek(g), "struct") == 0 ||
                   strcmp(bg_peek(g), "enum") == 0 ||
                   bg_is_ident_tok(bg_peek(g)))
                g->pos++;
            if (bg_eat(g, ")")) return bg_eval_primary(g, out);
            g->pos = save;
        } else {
            g->pos = save;
        }
        g->pos++; /* ( */
        if (!bg_eval_expr(g, out)) return false;
        return bg_eat(g, ")");
    }
    if (strcmp(t, "-") == 0) {
        g->pos++;
        if (!bg_eval_primary(g, out)) return false;
        *out = -*out;
        return true;
    }
    if (strcmp(t, "~") == 0) {
        g->pos++;
        if (!bg_eval_primary(g, out)) return false;
        *out = ~*out;
        return true;
    }
    if (strcmp(t, "!") == 0) {
        g->pos++;
        if (!bg_eval_primary(g, out)) return false;
        *out = !*out;
        return true;
    }
    if (strcmp(t, "+") == 0) {
        g->pos++;
        return bg_eval_primary(g, out);
    }
    if (strcmp(t, "sizeof") == 0) {
        g->pos++;
        if (!bg_eat(g, "(")) return false;
        /* crude: count type words -> size table by last word */
        long sz = 8;
        while (strcmp(bg_peek(g), ")") != 0 && bg_peek(g)[0]) {
            const char *w = bg_peek(g);
            if (strcmp(w, "char") == 0 || strcmp(w, "int8_t") == 0 ||
                strcmp(w, "uint8_t") == 0 || strcmp(w, "_Bool") == 0)
                sz = 1;
            else if (strcmp(w, "short") == 0 || strcmp(w, "int16_t") == 0 ||
                     strcmp(w, "uint16_t") == 0)
                sz = 2;
            else if (strcmp(w, "int") == 0 || strcmp(w, "float") == 0 ||
                     strcmp(w, "int32_t") == 0 ||
                     strcmp(w, "uint32_t") == 0)
                sz = 4;
            else if (strcmp(w, "*") == 0)
                sz = 8;
            g->pos++;
        }
        if (!bg_eat(g, ")")) return false;
        *out = sz;
        return true;
    }
    if (t[0] == '\'') {
        /* char literal */
        long long v = 0;
        const char *p = t + 1;
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'n': v = '\n'; break;
            case 't': v = '\t'; break;
            case 'r': v = '\r'; break;
            case '0': v = 0; break;
            default: v = (unsigned char)*p; break;
            }
        } else v = (unsigned char)*p;
        g->pos++;
        *out = v;
        return true;
    }
    if (isdigit((unsigned char)t[0])) {
        char buf[128];
        snprintf(buf, sizeof buf, "%s", t);
        size_t n = strlen(buf);
        while (n && strchr("uUlL", buf[n - 1])) buf[--n] = 0;
        char *end = NULL;
        long long v = strtoll(buf, &end, 0);
        if (end == buf) return false;
        g->pos++;
        *out = v;
        return true;
    }
    if (bg_is_ident_tok(t)) {
        long long *v = bg_const_lookup(g, t);
        if (!v) return false;
        g->pos++;
        *out = *v;
        return true;
    }
    return false;
}
static bool bg_eval_expr(Bg *g, long long *out) {
    if (!bg_eval_primary(g, out)) return false;
    for (;;) {
        const char *op = bg_peek(g);
        int prec = 0;
        if (strcmp(op, "*") == 0 || strcmp(op, "/") == 0 ||
            strcmp(op, "%") == 0) prec = 5;
        else if (strcmp(op, "+") == 0 || strcmp(op, "-") == 0) prec = 4;
        else if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) prec = 3;
        else if (strcmp(op, "&") == 0 || strcmp(op, "^") == 0 ||
                 strcmp(op, "|") == 0) prec = 2;
        else if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                 strcmp(op, "<") == 0 || strcmp(op, ">") == 0) prec = 1;
        if (!prec) return true;
        /* simple left-assoc with one level of lookahead via recursion
           on higher precedence is overkill for header constants;
           evaluate strictly left-to-right except * / % first pass
           handled by caller grouping in practice */
        g->pos++;
        long long rhs;
        if (!bg_eval_primary(g, &rhs)) return false;
        /* fold following higher-precedence ops into rhs */
        for (;;) {
            const char *op2 = bg_peek(g);
            if (strcmp(op2, "*") != 0 && strcmp(op2, "/") != 0 &&
                strcmp(op2, "%") != 0)
                break;
            if (prec >= 5) break;
            g->pos++;
            long long r2;
            if (!bg_eval_primary(g, &r2)) return false;
            if (strcmp(op2, "*") == 0) rhs *= r2;
            else if (strcmp(op2, "/") == 0) rhs = r2 ? rhs / r2 : 0;
            else rhs = r2 ? rhs % r2 : 0;
        }
        if (strcmp(op, "*") == 0) *out *= rhs;
        else if (strcmp(op, "/") == 0) *out = rhs ? *out / rhs : 0;
        else if (strcmp(op, "%") == 0) *out = rhs ? *out % rhs : 0;
        else if (strcmp(op, "+") == 0) *out += rhs;
        else if (strcmp(op, "-") == 0) *out -= rhs;
        else if (strcmp(op, "<<") == 0) *out <<= rhs;
        else if (strcmp(op, ">>") == 0) *out >>= rhs;
        else if (strcmp(op, "&") == 0) *out &= rhs;
        else if (strcmp(op, "^") == 0) *out ^= rhs;
        else if (strcmp(op, "|") == 0) *out |= rhs;
        else if (strcmp(op, "==") == 0) *out = *out == rhs;
        else if (strcmp(op, "!=") == 0) *out = *out != rhs;
        else if (strcmp(op, "<") == 0) *out = *out < rhs;
        else if (strcmp(op, ">") == 0) *out = *out > rhs;
    }
}


/* --- declaration parsing --- */
static BgType *bg_parse_specifiers(Bg *g, bool *is_typedef,
                                   bool *is_extern, bool *is_static);
static BgType *bg_parse_declarator(Bg *g, BgType *base, char **name_out,
                                   bool abstract_ok);
static void bg_skip_balanced(Bg *g, const char *open, const char *close) {
    if (!bg_eat(g, open)) return;
    int depth = 1;
    while (depth > 0 && bg_peek(g)[0]) {
        if (strcmp(bg_peek(g), open) == 0) depth++;
        else if (strcmp(bg_peek(g), close) == 0) depth--;
        g->pos++;
    }
}
static void bg_skip_attrs(Bg *g) {
    for (;;) {
        if (strcmp(bg_peek(g), "__attribute__") == 0 ||
            strcmp(bg_peek(g), "__declspec") == 0) {
            g->pos++;
            bg_skip_balanced(g, "(", ")");
        } else if (strcmp(bg_peek(g), "__cdecl") == 0 ||
                   strcmp(bg_peek(g), "__stdcall") == 0 ||
                   strcmp(bg_peek(g), "__fastcall") == 0 ||
                   strcmp(bg_peek(g), "__inline") == 0 ||
                   strcmp(bg_peek(g), "__inline__") == 0 ||
                   strcmp(bg_peek(g), "__restrict") == 0 ||
                   strcmp(bg_peek(g), "__restrict__") == 0 ||
                   strcmp(bg_peek(g), "__const") == 0 ||
                   strcmp(bg_peek(g), "__volatile__") == 0 ||
                   strcmp(bg_peek(g), "__extension__") == 0 ||
                   strcmp(bg_peek(g), "_Noreturn") == 0) {
            g->pos++;
        } else break;
    }
}
static const char *bg_map_scalar(const char *words) {
    static const struct { const char *c, *h; } MAP[] = {
        {"void","()"},{"char","u8"},{"signed char","i8"},
        {"unsigned char","u8"},{"short","i16"},{"short int","i16"},
        {"signed short","i16"},{"unsigned short","u16"},
        {"unsigned short int","u16"},{"int","i32"},{"signed","i32"},
        {"signed int","i32"},{"unsigned","u32"},{"unsigned int","u32"},
        {"long","i64"},{"long int","i64"},{"signed long","i64"},
        {"unsigned long","u64"},{"unsigned long int","u64"},
        {"long long","i64"},{"long long int","i64"},
        {"unsigned long long","u64"},{"unsigned long long int","u64"},
        {"float","f32"},{"double","f64"},{"_Bool","bool"},{"bool","bool"},
        {"size_t","usize"},{"ssize_t","isize"},{"ptrdiff_t","isize"},
        {"int8_t","i8"},{"int16_t","i16"},{"int32_t","i32"},
        {"int64_t","i64"},{"uint8_t","u8"},{"uint16_t","u16"},
        {"uint32_t","u32"},{"uint64_t","u64"},{"intptr_t","isize"},
        {"uintptr_t","usize"},{"wchar_t","i32"},{"char16_t","u16"},
        {"char32_t","u32"},{"va_list","*()"},{"FILE","FILE"},
        {NULL,NULL}
    };
    for (int i = 0; MAP[i].c; i++)
        if (strcmp(words, MAP[i].c) == 0) return MAP[i].h;
    return NULL;
}
static bool bg_reserved_heng(const char *name) {
    static const char *r[] = {"type","match","fn","struct","enum","impl",
        "trait","let","var","mut","take","pub","const","static","import",
        "as","if","else","while","for","in","loop","break","continue",
        "return","unsafe","extern","test","pure","self","Self","true",
        "false","dyn","defer",NULL};
    for (int i = 0; r[i]; i++)
        if (strcmp(name, r[i]) == 0) return true;
    return false;
}
static char *bg_safe_name(const char *name) {
    if (bg_reserved_heng(name)) {
        SBuf b = {0};
        sb_printf(&b, "%s_", name);
        return b.buf;
    }
    return xstrdup(name);
}

/* struct/union/enum body; kind_tok = "struct"|"union"|"enum".
   Emits declaration into g->decls when named/typedef'd later via
   pending name: returns type; *pending_name set when body defined
   with a tag that still needs emission under typedef name. */
typedef struct {
    char *tag;
    bool defined;
    bool is_union, is_enum;
    SBuf body;      /* rendered fields/variants (without wrapper) */
    long size, align;
    bool size_known;
} BgRecord;
static BgRecord *bg_parse_record(Bg *g, const char *kind_tok);

static BgType *bg_named_type(const char *name) {
    BgType *t = bg_type_new(0);
    t->name = xstrdup(name);
    return t;
}
/* parse type specifiers; returns base type or NULL on failure.
   Record definitions are emitted immediately when they have a tag;
   anonymous records get a synthesized name. */
static BgType *bg_parse_specifiers(Bg *g, bool *is_typedef,
                                   bool *is_extern, bool *is_static) {
    if (is_typedef) *is_typedef = false;
    if (is_extern) *is_extern = false;
    if (is_static) *is_static = false;
    SBuf words = {0};
    BgType *record_ty = NULL;
    for (;;) {
        bg_skip_attrs(g);
        const char *t = bg_peek(g);
        if (strcmp(t, "typedef") == 0) {
            if (is_typedef) *is_typedef = true;
            g->pos++;
        } else if (strcmp(t, "extern") == 0) {
            if (is_extern) *is_extern = true;
            g->pos++;
        } else if (strcmp(t, "static") == 0 || strcmp(t, "inline") == 0 ||
                   strcmp(t, "register") == 0 || strcmp(t, "auto") == 0 ||
                   strcmp(t, "_Thread_local") == 0) {
            if (is_static) *is_static = true;
            g->pos++;
        } else if (strcmp(t, "const") == 0 || strcmp(t, "volatile") == 0 ||
                   strcmp(t, "restrict") == 0 ||
                   strcmp(t, "_Atomic") == 0) {
            g->pos++;
            if (strcmp(t, "_Atomic") == 0 && strcmp(bg_peek(g), "(") == 0) {
                g->pos++;
                BgType *inner = bg_parse_specifiers(g, NULL, NULL, NULL);
                bg_skip_balanced(g, "(", ")"); /* not expected */
                /* consume to matching close already handled by declarator
                   skip below if present */
                if (inner) record_ty = inner;
            }
        } else if (strcmp(t, "struct") == 0 || strcmp(t, "union") == 0 ||
                   strcmp(t, "enum") == 0) {
            g->pos++;
            BgRecord *rec = bg_parse_record(g, t);
            if (!rec) { free(words.buf); return NULL; }
            record_ty = bg_named_type(rec->tag);
            /* enum underlying type recorded via size table */
        } else if (bg_is_type_word(g, t) ||
                   (bg_is_ident_tok(t) && words.len == 0 && !record_ty &&
                    bg_alias_lookup(g, t))) {
            if (words.len) sb_putc(&words, ' ');
            sb_puts(&words, t);
            g->pos++;
            /* single named type: stop unless scalar continuation */
            if (bg_alias_lookup(g, t) && !bg_map_scalar(words.buf))
                break;
        } else break;
    }
    if (record_ty) {
        free(words.buf);
        return record_ty;
    }
    if (!words.len) { free(words.buf); return NULL; }
    const char *mapped = bg_map_scalar(words.buf);
    BgType *t;
    if (mapped) {
        if (strcmp(mapped, "*()") == 0) {
            t = bg_type_new(1);
            t->inner = bg_named_type("()");
        } else t = bg_named_type(mapped);
    } else if (strstr(words.buf, "long double") ||
               strstr(words.buf, "__int128")) {
        bg_note(g, "类型 %s 未覆盖（ABI 差异），相关声明跳过", words.buf);
        free(words.buf);
        return NULL;
    } else {
        /* unknown named type: keep as-is (opaque/forward) */
        char *sp = strchr(words.buf, ' ');
        t = bg_named_type(sp ? sp + 1 : words.buf);
    }
    free(words.buf);
    return t;
}

/* declarator: pointers, name, array/fn suffixes, parenthesized */
static BgType *bg_apply_suffixes(Bg *g, BgType *base, char **name_out);
static BgType *bg_parse_declarator(Bg *g, BgType *base, char **name_out,
                                   bool abstract_ok) {
    bg_skip_attrs(g);
    int ptrs = 0;
    while (bg_eat(g, "*")) {
        ptrs++;
        while (strcmp(bg_peek(g), "const") == 0 ||
               strcmp(bg_peek(g), "volatile") == 0 ||
               strcmp(bg_peek(g), "restrict") == 0)
            g->pos++;
        bg_skip_attrs(g);
    }
    BgType *inner_base = base;
    char *name = NULL;
    if (strcmp(bg_peek(g), "(") == 0 &&
        (strcmp(bg_peek2(g), "*") == 0 || strcmp(bg_peek2(g), "(") == 0 ||
         bg_is_ident_tok(bg_peek2(g)))) {
        /* parenthesized declarator: (*name)(params) / (*name)[n] */
        g->pos++;
        /* parse inner declarator with placeholder base, then splice:
           inner result wraps `base` where placeholder sits. Use a
           marker type and substitute. */
        BgType *marker = bg_named_type("\x01");
        BgType *inner = bg_parse_declarator(g, marker, &name, abstract_ok);
        if (!bg_eat(g, ")")) return NULL;
        BgType *sbase = base;
        for (int i = 0; i < ptrs; i++) {
            BgType *p = bg_type_new(1);
            p->inner = sbase;
            sbase = p;
        }
        BgType *suffix = bg_apply_suffixes(g, sbase, &name);
        /* substitute marker in inner with suffix */
        BgType **slot = &inner;
        while (*slot && !((*slot)->kind == 0 && (*slot)->name &&
                          (*slot)->name[0] == '\x01')) {
            if ((*slot)->kind == 1 || (*slot)->kind == 2)
                slot = &(*slot)->inner;
            else if ((*slot)->kind == 3)
                slot = &(*slot)->ret;
            else break;
        }
        if (*slot) *slot = suffix;
        inner_base = inner;
        if (name_out) *name_out = name;
        return inner_base;
    }
    if (bg_is_ident_tok(bg_peek(g)) &&
        !bg_is_type_word(g, bg_peek(g))) {
        name = xstrdup(bg_peek(g));
        g->pos++;
    } else if (!abstract_ok && ptrs == 0) {
        /* may still be abstract in params */
    }
    bg_skip_attrs(g);
    /* C precedence: suffixes bind tighter than prefix *: *f() is a
       function returning pointer, *a[4] array of pointers */
    BgType *t = inner_base;
    for (int i = 0; i < ptrs; i++) {
        BgType *p = bg_type_new(1);
        p->inner = t;
        t = p;
    }
    t = bg_apply_suffixes(g, t, &name);
    if (name_out) *name_out = name;
    return t;
}
static BgType *bg_apply_suffixes(Bg *g, BgType *base, char **name_out) {
    (void)name_out;
    for (;;) {
        bg_skip_attrs(g);
        if (bg_eat(g, "[")) {
            long len = -1;
            if (strcmp(bg_peek(g), "]") != 0) {
                long long v;
                if (bg_eval_expr(g, &v)) len = (long)v;
                else {
                    while (strcmp(bg_peek(g), "]") != 0 && bg_peek(g)[0])
                        g->pos++;
                }
            }
            bg_eat(g, "]");
            BgType *arr = bg_type_new(2);
            arr->inner = base;
            arr->array_len = len;
            base = arr;
        } else if (strcmp(bg_peek(g), "(") == 0) {
            /* function suffix */
            g->pos++;
            BgType *fn = bg_type_new(3);
            fn->ret = base;
            if (bg_eat(g, ")")) {
                /* K&R unspecified params: treat as variadic */
                fn->variadic = true;
                base = fn;
                continue;
            }
            if (strcmp(bg_peek(g), "void") == 0 &&
                strcmp(bg_peek2(g), ")") == 0) {
                g->pos += 2;
                base = fn;
                continue;
            }
            for (;;) {
                if (bg_eat(g, "...")) {
                    fn->variadic = true;
                    break;
                }
                BgType *pb = bg_parse_specifiers(g, NULL, NULL, NULL);
                if (!pb) {
                    /* unknown param: skip to , or ) */
                    while (strcmp(bg_peek(g), ",") != 0 &&
                           strcmp(bg_peek(g), ")") != 0 && bg_peek(g)[0])
                        g->pos++;
                    pb = bg_named_type("i32");
                    bg_note(g, "未知参数类型按 i32 绑定，须核对");
                }
                char *pname = NULL;
                BgType *pt = bg_parse_declarator(g, pb, &pname, true);
                if (pt && pt->kind == 2) {
                    /* array param decays to pointer */
                    BgType *p = bg_type_new(1);
                    p->inner = pt->inner;
                    pt = p;
                }
                if (fn->nparams < 24) {
                    fn->params[fn->nparams] = pt;
                    fn->param_names[fn->nparams] = pname;
                    fn->nparams++;
                }
                if (!bg_eat(g, ",")) break;
            }
            bg_eat(g, ")");
            base = fn;
        } else break;
    }
    return base;
}


static long align_up(long v, long a) {
    return a <= 1 ? v : ((v + a - 1) / a) * a;
}
/* parse struct/union/enum after keyword; emits decl if defined.
   Anonymous defined records get synthesized names. */
static BgRecord *bg_parse_record(Bg *g, const char *kind_tok) {
    BgRecord *rec = calloc(1, sizeof *rec);
    rec->is_union = strcmp(kind_tok, "union") == 0;
    rec->is_enum = strcmp(kind_tok, "enum") == 0;
    bg_skip_attrs(g);
    if (bg_is_ident_tok(bg_peek(g)) &&
        strcmp(bg_peek2(g), "{") == 0) {
        rec->tag = xstrdup(bg_peek(g));
        g->pos++;
    } else if (bg_is_ident_tok(bg_peek(g)) &&
               strcmp(bg_peek(g), "{") != 0) {
        /* tag reference or forward decl */
        rec->tag = xstrdup(bg_peek(g));
        g->pos++;
        if (strcmp(bg_peek(g), "{") != 0) {
            /* opaque: ensure a declaration exists once */
            bool known = false;
            for (int i = 0; i < g->nsizes; i++)
                if (strcmp(g->sizes[i].name, rec->tag) == 0) known = true;
            if (!known && !rec->is_enum) {
                /* deferred: a later definition supersedes the
                   placeholder (forward decl / self-reference) */
                bg_size_set(g, rec->tag, -1, 1);
                if (g->nopaque < 128)
                    g->opaque[g->nopaque++] = xstrdup(rec->tag);
            }
            if (rec->is_enum) bg_alias_set(g, rec->tag, bg_named_type("i32"));
            return rec;
        }
    }
    if (!bg_eat(g, "{")) {
        if (!rec->tag)
            rec->tag = xstrdup("i32");
        return rec;
    }
    rec->defined = true;
    if (rec->tag) {
        bg_size_set(g, rec->tag, -1, 1);
        for (int i = 0; i < g->nopaque; i++)
            if (strcmp(g->opaque[i], rec->tag) == 0) {
                free(g->opaque[i]);
                g->opaque[i] = g->opaque[--g->nopaque];
                break;
            }
    }
    if (!rec->tag) {
        char buf[64];
        snprintf(buf, sizeof buf, "Anon%d", ++g->synth_counter);
        rec->tag = xstrdup(buf);
    }
    if (rec->is_enum) {
        long long next = 0;
        bool big = false, unsig = false;
        SBuf items = {0};
        while (strcmp(bg_peek(g), "}") != 0 && bg_peek(g)[0]) {
            if (!bg_is_ident_tok(bg_peek(g))) { g->pos++; continue; }
            char *iname = xstrdup(bg_peek(g));
            g->pos++;
            if (bg_eat(g, "=")) {
                long long v;
                if (bg_eval_expr(g, &v)) next = v;
                else {
                    while (strcmp(bg_peek(g), ",") != 0 &&
                           strcmp(bg_peek(g), "}") != 0 && bg_peek(g)[0])
                        g->pos++;
                }
            }
            if (next > 2147483647LL || next < -2147483648LL) big = true;
            if (next > 2147483647LL) unsig = true;
            bg_const_set(g, iname, next);
            if (bg_allowed(g, iname))
                sb_printf(&items, "const %s: i64 = %lld;\n", iname, next);
            free(iname);
            next++;
            bg_eat(g, ",");
        }
        bg_eat(g, "}");
        const char *under = big ? (unsig ? "u64" : "i64") : "i32";
        bg_alias_set(g, rec->tag, bg_named_type(under));
        bg_size_set(g, rec->tag, big ? 8 : 4, big ? 8 : 4);
        sb_puts(&g->consts_out, items.buf ? items.buf : "");
        free(items.buf);
        bg_note(g, "enum %s 以 %s 别名 + i64 常量绑定", rec->tag, under);
        return rec;
    }
    /* struct/union fields */
    SBuf fields = {0};
    long offset = 0, max_align = 1, max_size = 0;
    bool size_known = true;
    /* bitfield grouping state */
    long bf_storage_bits = 0;
    int bf_used = 0;
    char bf_type[32] = "";
    long bf_offset = 0;
    int bf_index = 0;
    while (strcmp(bg_peek(g), "}") != 0 && bg_peek(g)[0]) {
        if (bg_eat(g, ";")) continue;
        bool td, ex, st;
        BgType *base = bg_parse_specifiers(g, &td, &ex, &st);
        if (!base) {
            while (strcmp(bg_peek(g), ";") != 0 &&
                   strcmp(bg_peek(g), "}") != 0 && bg_peek(g)[0])
                g->pos++;
            bg_eat(g, ";");
            size_known = false;
            continue;
        }
        /* anonymous struct/union member: `struct { ... };` */
        if (bg_eat(g, ";")) {
            if (base->kind == 0) {
                long al = 1;
                long sz = bg_type_size(g, base, &al);
                char *fname = NULL;
                SBuf fb = {0};
                sb_printf(&fb, "_anon%d", ++g->synth_counter);
                fname = fb.buf;
                sb_printf(&fields, "    %s: %s,\n", fname, base->name);
                free(fname);
                if (sz < 0) size_known = false;
                else if (rec->is_union) {
                    if (sz > max_size) max_size = sz;
                    if (al > max_align) max_align = al;
                } else {
                    offset = align_up(offset, al);
                    offset += sz;
                    if (al > max_align) max_align = al;
                }
            }
            continue;
        }
        for (;;) {
            char *fname = NULL;
            BgType *ft = bg_parse_declarator(g, base, &fname, true);
            long long bf_width = -1;
            if (bg_eat(g, ":")) {
                if (!bg_eval_expr(g, &bf_width)) bf_width = 0;
            }
            bg_skip_attrs(g);
            if (bf_width >= 0) {
                /* bitfield: pack into backing storage */
                long al = 1;
                long sz = bg_type_size(g, ft, &al);
                if (sz <= 0) sz = 4;
                if (bf_used == 0 ||
                    bf_used + bf_width > bf_storage_bits) {
                    if (bf_used > 0) {
                        /* close previous storage (already emitted) */
                    }
                    bf_storage_bits = sz * 8;
                    bf_used = 0;
                    snprintf(bf_type, sizeof bf_type, "%s",
                             ft->kind == 0 ? ft->name : "u32");
                    sb_printf(&fields, "    _bf%d: %s,\n", bf_index++,
                              bf_type);
                    if (rec->is_union) {
                        if (sz > max_size) max_size = sz;
                        if (al > max_align) max_align = al;
                        bf_offset = 0;
                    } else {
                        offset = align_up(offset, al);
                        bf_offset = offset;
                        offset += sz;
                        if (al > max_align) max_align = al;
                    }
                }
                if (fname && bf_width > 0) {
                    /* accessor (little-endian layout assumption) */
                    char *sname = bg_safe_name(fname);
                    sb_printf(&g->decls,
                        "/// bindgen 位域访问器（小端布局假设，须核对）\n"
                        "/// # Safety\n/// p 须指向有效 %s。\n"
                        "pub unsafe fn %s_get_%s(p: *%s) -> i64 !unsafe {\n"
                        "    unsafe { ((*p)._bf%d as i64 >> %d) & %lld }\n}\n",
                        rec->tag, rec->tag, sname, rec->tag,
                        bf_index - 1, bf_used,
                        bf_width >= 64 ? -1LL : ((1LL << bf_width) - 1));
                    free(sname);
                }
                bf_used += (int)bf_width;
                if (bf_width == 0) bf_used = (int)bf_storage_bits;
            } else {
                bf_used = 0;
                if (!fname) {
                    char buf[64];
                    snprintf(buf, sizeof buf, "_anon%d",
                             ++g->synth_counter);
                    fname = xstrdup(buf);
                }
                char *sname = bg_safe_name(fname);
                char *ts = bg_type_str(ft);
                if (ft && ft->kind == 2 && ft->array_len < 0) {
                    bg_note(g, "柔性数组成员 %s.%s 以指针绑定，布局须核对",
                            rec->tag, fname);
                    BgType *p = bg_type_new(1);
                    p->inner = ft->inner;
                    free(ts);
                    ts = bg_type_str(p);
                }
                sb_printf(&fields, "    %s: %s,\n", sname, ts);
                free(sname);
                free(ts);
                long al = 1;
                long sz = bg_type_size(g, ft, &al);
                if (sz < 0) size_known = false;
                else if (rec->is_union) {
                    if (sz > max_size) max_size = sz;
                    if (al > max_align) max_align = al;
                } else {
                    offset = align_up(offset, al);
                    offset += sz;
                    if (al > max_align) max_align = al;
                }
            }
            free(fname);
            if (!bg_eat(g, ",")) break;
        }
        bg_eat(g, ";");
    }
    bg_eat(g, "}");
    bg_skip_attrs(g);
    if (rec->is_union) {
        if (size_known && max_size > 0) {
            long total = align_up(max_size, max_align);
            sb_printf(&g->decls,
                      "#[repr(C)]\nstruct %s { bytes: [u8; %ld] }\n",
                      rec->tag, total);
            bg_size_set(g, rec->tag, total, max_align);
            bg_note(g, "union %s 以 %ld 字节存储绑定，经指针 cast 访问成员",
                    rec->tag, total);
        } else {
            sb_printf(&g->decls,
                      "#[repr(C)]\nstruct %s { _opaque: [u8; 1] }\n",
                      rec->tag);
            bg_size_set(g, rec->tag, -1, 1);
            bg_note(g, "union %s 尺寸未知，以占位 struct 绑定", rec->tag);
        }
    } else {
        sb_printf(&g->decls, "#[repr(C)]\nstruct %s {\n%s}\n",
                  rec->tag, fields.buf ? fields.buf : "");
        if (size_known)
            bg_size_set(g, rec->tag, align_up(offset, max_align),
                        max_align);
        else
            bg_size_set(g, rec->tag, -1, max_align);
    }
    free(fields.buf);
    (void)bf_offset;
    return rec;
}

/* one top-level declaration (already preprocessed token stream) */
static void bg_parse_toplevel(Bg *g) {
    bg_skip_attrs(g);
    const char *t = bg_peek(g);
    if (!t[0]) return;
    if (bg_eat(g, ";")) return;
    if (strcmp(t, "_Static_assert") == 0) {
        g->pos++;
        bg_skip_balanced(g, "(", ")");
        bg_eat(g, ";");
        return;
    }
    bool is_typedef, is_extern, is_static;
    BgType *base = bg_parse_specifiers(g, &is_typedef, &is_extern,
                                       &is_static);
    if (!base) {
        /* skip to ; or balanced } */
        int depth = 0;
        while (bg_peek(g)[0]) {
            if (strcmp(bg_peek(g), "{") == 0) depth++;
            else if (strcmp(bg_peek(g), "}") == 0) {
                depth--;
                g->pos++;
                if (depth <= 0) break;
                continue;
            } else if (strcmp(bg_peek(g), ";") == 0 && depth == 0) {
                g->pos++;
                break;
            }
            g->pos++;
        }
        return;
    }
    if (bg_eat(g, ";")) return; /* struct definition alone */
    for (;;) {
        char *name = NULL;
        BgType *ty = bg_parse_declarator(g, base, &name, true);
        bg_skip_attrs(g);
        /* initializer / function body */
        bool has_body = false;
        if (bg_eat(g, "=")) {
            int depth = 0;
            while (bg_peek(g)[0]) {
                if (strcmp(bg_peek(g), "(") == 0 ||
                    strcmp(bg_peek(g), "[") == 0 ||
                    strcmp(bg_peek(g), "{") == 0) depth++;
                else if (strcmp(bg_peek(g), ")") == 0 ||
                         strcmp(bg_peek(g), "]") == 0 ||
                         strcmp(bg_peek(g), "}") == 0) depth--;
                else if ((strcmp(bg_peek(g), ",") == 0 ||
                          strcmp(bg_peek(g), ";") == 0) && depth == 0)
                    break;
                g->pos++;
            }
        }
        if (strcmp(bg_peek(g), "{") == 0) {
            has_body = true;
            bg_skip_balanced(g, "{", "}");
        }
        if (name && bg_allowed(g, name)) {
            if (is_typedef) {
                bg_alias_set(g, name, ty);
                /* emit type alias when target is not a plain record
                   already emitted under the same name */
                bool same_record = ty->kind == 0 &&
                    strcmp(ty->name, name) == 0;
                bool anon_record = ty->kind == 0 &&
                    starts_with(ty->name, "Anon");
                if (anon_record) {
                    /* rename synthesized record in decls: simplest is
                       an alias; layout identical */
                    sb_printf(&g->decls, "type %s = %s;\n", name, ty->name);
                } else if (!same_record) {
                    char *ts = bg_type_str(ty);
                    sb_printf(&g->decls, "type %s = %s;\n", name, ts);
                    free(ts);
                }
                long al = 1;
                long sz = bg_type_size(g, ty, &al);
                if (sz >= 0) bg_size_set(g, name, sz, al);
            } else if (ty->kind == 3) {
                if (has_body || is_static) {
                    bg_note(g, "函数定义 %s 跳过（只绑声明）", name);
                } else {
                    SBuf params = {0};
                    for (int i = 0; i < ty->nparams; i++) {
                        if (i) sb_puts(&params, ", ");
                        char *pn = ty->param_names[i]
                            ? bg_safe_name(ty->param_names[i])
                            : NULL;
                        char argbuf[32];
                        if (!pn) {
                            snprintf(argbuf, sizeof argbuf, "arg%d", i);
                            pn = xstrdup(argbuf);
                        }
                        char *ts = bg_type_str(ty->params[i]);
                        sb_printf(&params, "%s: %s", pn, ts);
                        free(pn);
                        free(ts);
                    }
                    if (ty->variadic)
                        sb_puts(&params, ty->nparams ? ", ..." : "...");
                    char *rs = bg_type_str(ty->ret);
                    sb_puts(&g->fns, "    #[borrowed]\n");
                    if (strcmp(rs, "()") == 0)
                        sb_printf(&g->fns, "    fn %s(%s);\n", name,
                                  params.buf ? params.buf : "");
                    else
                        sb_printf(&g->fns, "    fn %s(%s) -> %s;\n", name,
                                  params.buf ? params.buf : "", rs);
                    free(params.buf);
                    free(rs);
                }
            } else {
                /* extern variable (or tentative definition) */
                char *ts = bg_type_str(ty);
                sb_printf(&g->fns, "    #[borrowed]\n    static %s: %s;\n",
                          name, ts);
                free(ts);
                if (!is_extern)
                    bg_note(g, "变量 %s 无 extern，按 extern 绑定须核对",
                            name);
            }
        }
        free(name);
        if (!bg_eat(g, ",")) break;
    }
    bg_eat(g, ";");
}


/* --- preprocessor (object-like macros, conditionals, includes) --- */
typedef struct {
    Bg *g;
    const char *include_dirs[32];
    int n_include_dirs;
    bool follow_system;
    char *seen_files[256];
    int n_seen;
    int depth;
} BgPre;

static bool bg_eval_text(Bg *g, const char *text, long long *out) {
    Bg tmp = {0};
    tmp.consts[0] = g->consts[0];
    /* share consts/aliases by copying tables (shallow) */
    memcpy(tmp.consts, g->consts, sizeof tmp.consts);
    tmp.nconsts = g->nconsts;
    memcpy(tmp.aliases, g->aliases, sizeof tmp.aliases);
    tmp.naliases = g->naliases;
    bg_tokenize(&tmp, text);
    bool ok = bg_eval_expr(&tmp, out) && tmp.pos >= tmp.ntoks;
    for (int i = 0; i < tmp.ntoks; i++) free(tmp.toks[i]);
    free(tmp.toks);
    return ok;
}
static void bg_preprocess(BgPre *pre, const char *path, SBuf *out);
static void bg_preprocess_text(BgPre *pre, const char *path,
                               const char *src, SBuf *out) {
    Bg *g = pre->g;
    /* conditional stack: each frame parent_active, active, taken */
    struct { bool parent, active, taken; } stack[64];
    int sp = 0;
    bool active = true;
    char *copy = xstrdup(src);
    /* join line continuations */
    SBuf joined = {0};
    for (char *p = copy; *p; p++) {
        if (p[0] == '\\' && p[1] == '\n') { p++; continue; }
        sb_putc(&joined, *p);
    }
    free(copy);
    char *save = NULL;
    for (char *line = strtok_r(joined.buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        if (*t != '#') {
            if (active) {
                sb_puts(out, line);
                sb_putc(out, '\n');
            }
            continue;
        }
        t++;
        while (*t == ' ' || *t == '\t') t++;
        char directive[32] = "";
        sscanf(t, "%31[a-zA-Z_]", directive);
        char *rest = t + strlen(directive);
        while (*rest == ' ' || *rest == '\t') rest++;
        if (strcmp(directive, "ifdef") == 0 ||
            strcmp(directive, "ifndef") == 0) {
            char name[128] = "";
            sscanf(rest, "%127[a-zA-Z0-9_]", name);
            bool def = bg_const_lookup(g, name) != NULL;
            /* also treat include guards / -D presence via consts */
            bool cond = strcmp(directive, "ifdef") == 0 ? def : !def;
            if (sp < 64) {
                stack[sp].parent = active;
                stack[sp].active = active && cond;
                stack[sp].taken = cond;
                sp++;
            }
            active = sp ? stack[sp - 1].active : true;
        } else if (strcmp(directive, "if") == 0) {
            /* expand defined(X) and idents */
            SBuf expr = {0};
            const char *p = rest;
            while (*p) {
                if (isalpha((unsigned char)*p) || *p == '_') {
                    char id[128];
                    int n = 0;
                    while ((isalnum((unsigned char)*p) || *p == '_') &&
                           n < 127)
                        id[n++] = *p++;
                    id[n] = 0;
                    if (strcmp(id, "defined") == 0) {
                        while (*p == ' ' || *p == '\t') p++;
                        bool paren = *p == '(';
                        if (paren) p++;
                        while (*p == ' ' || *p == '\t') p++;
                        char id2[128];
                        int n2 = 0;
                        while ((isalnum((unsigned char)*p) || *p == '_') &&
                               n2 < 127)
                            id2[n2++] = *p++;
                        id2[n2] = 0;
                        while (*p == ' ' || *p == '\t') p++;
                        if (paren && *p == ')') p++;
                        sb_printf(&expr, "%d",
                                  bg_const_lookup(g, id2) ? 1 : 0);
                    } else {
                        long long *v = bg_const_lookup(g, id);
                        sb_printf(&expr, "%lld", v ? *v : 0LL);
                    }
                } else {
                    sb_putc(&expr, *p++);
                }
            }
            long long v = 0;
            bool cond = bg_eval_text(g, expr.buf ? expr.buf : "0", &v) &&
                        v != 0;
            free(expr.buf);
            if (sp < 64) {
                stack[sp].parent = active;
                stack[sp].active = active && cond;
                stack[sp].taken = cond;
                sp++;
            }
            active = sp ? stack[sp - 1].active : true;
        } else if (strcmp(directive, "elif") == 0) {
            if (sp > 0) {
                if (stack[sp - 1].taken) {
                    stack[sp - 1].active = false;
                } else {
                    long long v = 0;
                    /* reuse #if expansion by recursion on a fake line:
                       simple ident substitution */
                    SBuf expr = {0};
                    const char *p = rest;
                    while (*p) {
                        if (isalpha((unsigned char)*p) || *p == '_') {
                            char id[128];
                            int n = 0;
                            while ((isalnum((unsigned char)*p) ||
                                    *p == '_') && n < 127)
                                id[n++] = *p++;
                            id[n] = 0;
                            long long *cv = bg_const_lookup(g, id);
                            sb_printf(&expr, "%lld", cv ? *cv : 0LL);
                        } else sb_putc(&expr, *p++);
                    }
                    bool cond = bg_eval_text(g, expr.buf ? expr.buf : "0",
                                             &v) && v != 0;
                    free(expr.buf);
                    stack[sp - 1].active = stack[sp - 1].parent && cond;
                    stack[sp - 1].taken = cond;
                }
                active = stack[sp - 1].active;
            }
        } else if (strcmp(directive, "else") == 0) {
            if (sp > 0) {
                stack[sp - 1].active =
                    stack[sp - 1].parent && !stack[sp - 1].taken;
                stack[sp - 1].taken = true;
                active = stack[sp - 1].active;
            }
        } else if (strcmp(directive, "endif") == 0) {
            if (sp > 0) sp--;
            active = sp ? stack[sp - 1].active : true;
        } else if (!active) {
            continue;
        } else if (strcmp(directive, "define") == 0) {
            char name[128] = "";
            int consumed = 0;
            sscanf(rest, "%127[a-zA-Z0-9_]%n", name, &consumed);
            if (!name[0]) continue;
            char *val = rest + consumed;
            if (*val == '(') {
                bg_note(g, "函数式宏 %s 未展开", name);
                /* still mark defined for #ifdef */
                if (!bg_const_lookup(g, name)) bg_const_set(g, name, 1);
                continue;
            }
            while (*val == ' ' || *val == '\t') val++;
            /* strip trailing comment */
            char *comment = strstr(val, "/*");
            if (comment) *comment = 0;
            comment = strstr(val, "//");
            if (comment) *comment = 0;
            size_t vl = strlen(val);
            while (vl && (val[vl-1] == ' ' || val[vl-1] == '\t' ||
                          val[vl-1] == '\r'))
                val[--vl] = 0;
            if (!*val) {
                bg_const_set(g, name, 1);
                continue;
            }
            if (val[0] == '"') {
                if (bg_allowed(g, name))
                    sb_printf(&g->consts_out, "const %s: String = %s;\n",
                              name, val);
                bg_const_set(g, name, 1);
                continue;
            }
            long long v;
            if (bg_eval_text(g, val, &v)) {
                bg_const_set(g, name, v);
                if (bg_allowed(g, name) && name[0] != '_')
                    sb_printf(&g->consts_out, "const %s: i64 = %lld;\n",
                              name, v);
            } else {
                bg_const_set(g, name, 1);
                bg_note(g, "宏 %s 的值 %s 无法求值，未生成常量", name, val);
            }
        } else if (strcmp(directive, "undef") == 0) {
            char name[128] = "";
            sscanf(rest, "%127[a-zA-Z0-9_]", name);
            for (int i = 0; i < g->nconsts; i++)
                if (strcmp(g->consts[i].name, name) == 0) {
                    free(g->consts[i].name);
                    g->consts[i] = g->consts[--g->nconsts];
                    break;
                }
        } else if (strcmp(directive, "include") == 0) {
            char inc[512] = "";
            bool system_inc = false;
            if (rest[0] == '"') {
                sscanf(rest + 1, "%511[^\"]", inc);
            } else if (rest[0] == '<') {
                sscanf(rest + 1, "%511[^>]", inc);
                system_inc = true;
            }
            if (!inc[0]) continue;
            /* resolve: dir of current file, -I dirs, /usr/include */
            char *found = NULL;
            char dirbuf[4096];
            snprintf(dirbuf, sizeof dirbuf, "%s", path);
            char *slash = strrchr(dirbuf, '/');
            if (slash) *slash = 0;
            else snprintf(dirbuf, sizeof dirbuf, ".");
            const char *dirs[40];
            int ndirs = 0;
            if (!system_inc) dirs[ndirs++] = dirbuf;
            for (int i = 0; i < pre->n_include_dirs; i++)
                dirs[ndirs++] = pre->include_dirs[i];
            if (system_inc && pre->follow_system)
                dirs[ndirs++] = "/usr/include";
            for (int i = 0; i < ndirs && !found; i++) {
                char *cand = path_join(dirs[i], inc);
                if (file_exists(cand)) found = cand;
                else free(cand);
            }
            if (found) {
                bool seen = false;
                for (int i = 0; i < pre->n_seen; i++)
                    if (strcmp(pre->seen_files[i], found) == 0) seen = true;
                if (!seen && pre->depth < 16) {
                    if (pre->n_seen < 256)
                        pre->seen_files[pre->n_seen++] = xstrdup(found);
                    pre->depth++;
                    bg_preprocess(pre, found, out);
                    pre->depth--;
                }
                free(found);
            } else {
                bg_note(g, "#include %s%s%s 未跟随（系统头文件或未找到）",
                        system_inc ? "<" : "\"", inc,
                        system_inc ? ">" : "\"");
            }
        } else if (strcmp(directive, "pragma") == 0 ||
                   strcmp(directive, "error") == 0 ||
                   strcmp(directive, "warning") == 0) {
            if (strcmp(directive, "error") == 0)
                bg_note(g, "#error %s", rest);
        }
        /* other directives ignored */
    }
    free(joined.buf);
}
static void bg_preprocess(BgPre *pre, const char *path, SBuf *out) {
    size_t len;
    char *src = hg_read_file(path, &len);
    if (!src) return;
    bg_preprocess_text(pre, path, src, out);
    free(src);
}

static int bindgen_main(int argc, char **argv) {
    const char *input = NULL, *output = NULL;
    Bg g = {0};
    BgPre pre = {0};
    pre.g = &g;
    /* predefine common platform macros (LP64 Linux) */
    bg_const_set(&g, "__linux__", 1);
    bg_const_set(&g, "__x86_64__", 1);
    bg_const_set(&g, "__STDC__", 1);
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-o") == 0 && i + 1 < argc) output = argv[++i];
        else if (starts_with(a, "-o=")) output = a + 3;
        else if (starts_with(a, "-I")) {
            const char *d = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : "");
            if (pre.n_include_dirs < 32)
                pre.include_dirs[pre.n_include_dirs++] = d;
        } else if (starts_with(a, "-D")) {
            const char *d = a + 2;
            char name[128] = "";
            sscanf(d, "%127[a-zA-Z0-9_]", name);
            const char *eq = strchr(d, '=');
            long long v = 1;
            if (eq) v = strtoll(eq + 1, NULL, 0);
            if (name[0]) bg_const_set(&g, name, v);
        } else if (starts_with(a, "--allowlist=")) {
            if (g.nallow < 64) g.allow[g.nallow++] = a + 12;
        } else if (starts_with(a, "--blocklist=")) {
            if (g.nblock < 64) g.block[g.nblock++] = a + 12;
        } else if (starts_with(a, "--link=")) g.link_lib = a + 7;
        else if (strcmp(a, "--follow-system") == 0)
            pre.follow_system = true;
        else if (a[0] == '-') {
            fprintf(stderr, "heng bindgen: unknown flag %s\n", a);
            return 2;
        } else if (!input) input = a;
        else {
            fprintf(stderr, "heng bindgen: one header at a time\n");
            return 2;
        }
    }
    if (!input) {
        fprintf(stderr, "usage: heng bindgen <header.h> [-o out.heng] "
                        "[-I dir] [-DNAME[=v]] [--allowlist=name] "
                        "[--blocklist=name] [--link=lib] "
                        "[--follow-system]\n");
        return 2;
    }
    if (!file_exists(input)) {
        fprintf(stderr, "heng: cannot read %s\n", input);
        return 2;
    }
    if (pre.n_seen < 256) pre.seen_files[pre.n_seen++] = xstrdup(input);
    SBuf text = {0};
    bg_preprocess(&pre, input, &text);
    bg_tokenize(&g, text.buf ? text.buf : "");
    free(text.buf);
    while (g.pos < g.ntoks) {
        int before = g.pos;
        bg_parse_toplevel(&g);
        if (g.pos == before) g.pos++;
    }
    SBuf out = {0};
    sb_printf(&out, "// 由 heng bindgen 从 %s 生成；勿手改后冒充生成物。\n",
              input);
    sb_puts(&out, "// lint: 所有 extern 声明默认 #[borrowed]（调用期间有效）；\n"
                  "// 若 C 侧长期持有指针/内存，须逐项核对改为 #[owned]。\n");
    if (g.consts_out.buf) sb_puts(&out, g.consts_out.buf);
    if (g.decls.buf) sb_puts(&out, g.decls.buf);
    for (int i = 0; i < g.nopaque; i++) {
        sb_printf(&out, "#[repr(C)]\nstruct %s { _opaque: [u8; 1] }\n",
                  g.opaque[i]);
        sb_printf(&out, "// bindgen: 不透明类型 %s 以占位 struct 绑定，"
                        "只应经指针使用\n", g.opaque[i]);
    }
    if (g.fns.buf && g.fns.len) {
        if (g.link_lib)
            sb_printf(&out, "#[link(\"%s\")]\n", g.link_lib);
        sb_puts(&out, "extern \"C\" {\n");
        sb_puts(&out, g.fns.buf);
        sb_puts(&out, "}\n");
    }
    if (g.notes.buf) sb_puts(&out, g.notes.buf);
    int rc = 0;
    if (output) {
        if (!write_file(output, out.buf ? out.buf : "")) {
            fprintf(stderr, "heng: cannot write %s\n", output);
            rc = 2;
        }
    } else {
        fputs(out.buf ? out.buf : "", stdout);
    }
    free(out.buf);
    return rc;
}


/* ---------- lsp (stdio JSON-RPC) ---------- */
/* Minimal JSON value parser (objects/arrays/strings/numbers/bool/null)
   sufficient for LSP requests; responses built with SBuf. */
typedef struct JVal JVal;
struct JVal {
    int kind; /* 0 null 1 bool 2 num 3 str 4 arr 5 obj */
    bool b;
    double num;
    char *str;
    JVal **items;
    char **keys;
    int n, cap;
};
static JVal *jnew(int kind) {
    JVal *v = calloc(1, sizeof *v);
    v->kind = kind;
    return v;
}
static void jfree(JVal *v) {
    if (!v) return;
    free(v->str);
    for (int i = 0; i < v->n; i++) {
        jfree(v->items[i]);
        if (v->keys) free(v->keys[i]);
    }
    free(v->items);
    free(v->keys);
    free(v);
}
typedef struct { const char *p; } JParse;
static void jskip(JParse *j) {
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')
        j->p++;
}
static JVal *jparse_val(JParse *j);
static char *jparse_str_raw(JParse *j) {
    if (*j->p != '"') return xstrdup("");
    j->p++;
    SBuf b = {0};
    while (*j->p && *j->p != '"') {
        if (*j->p == '\\' && j->p[1]) {
            j->p++;
            char c = *j->p++;
            switch (c) {
            case 'n': sb_putc(&b, '\n'); break;
            case 't': sb_putc(&b, '\t'); break;
            case 'r': sb_putc(&b, '\r'); break;
            case 'b': sb_putc(&b, '\b'); break;
            case 'f': sb_putc(&b, '\f'); break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 0; i < 4 && isxdigit((unsigned char)*j->p); i++) {
                    cp = cp * 16 + (isdigit((unsigned char)*j->p)
                                        ? *j->p - '0'
                                        : (tolower((unsigned char)*j->p) - 'a' + 10));
                    j->p++;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && j->p[0] == '\\' &&
                    j->p[1] == 'u') {
                    j->p += 2;
                    unsigned lo = 0;
                    for (int i = 0; i < 4 && isxdigit((unsigned char)*j->p); i++) {
                        lo = lo * 16 + (isdigit((unsigned char)*j->p)
                                            ? *j->p - '0'
                                            : (tolower((unsigned char)*j->p) - 'a' + 10));
                        j->p++;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                char utf[8];
                int n = 0;
                if (cp < 0x80) utf[n++] = (char)cp;
                else if (cp < 0x800) {
                    utf[n++] = (char)(0xC0 | (cp >> 6));
                    utf[n++] = (char)(0x80 | (cp & 63));
                } else if (cp < 0x10000) {
                    utf[n++] = (char)(0xE0 | (cp >> 12));
                    utf[n++] = (char)(0x80 | ((cp >> 6) & 63));
                    utf[n++] = (char)(0x80 | (cp & 63));
                } else {
                    utf[n++] = (char)(0xF0 | (cp >> 18));
                    utf[n++] = (char)(0x80 | ((cp >> 12) & 63));
                    utf[n++] = (char)(0x80 | ((cp >> 6) & 63));
                    utf[n++] = (char)(0x80 | (cp & 63));
                }
                sb_putn(&b, utf, n);
                break;
            }
            default: sb_putc(&b, c); break;
            }
        } else {
            sb_putc(&b, *j->p++);
        }
    }
    if (*j->p == '"') j->p++;
    if (!b.buf) return xstrdup("");
    return b.buf;
}
static void jpush(JVal *v, char *key, JVal *item) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = realloc(v->items, v->cap * sizeof *v->items);
        v->keys = realloc(v->keys, v->cap * sizeof *v->keys);
    }
    v->keys[v->n] = key;
    v->items[v->n] = item;
    v->n++;
}
static JVal *jparse_val(JParse *j) {
    jskip(j);
    char c = *j->p;
    if (c == '{') {
        j->p++;
        JVal *v = jnew(5);
        jskip(j);
        if (*j->p == '}') { j->p++; return v; }
        for (;;) {
            jskip(j);
            char *key = jparse_str_raw(j);
            jskip(j);
            if (*j->p == ':') j->p++;
            jpush(v, key, jparse_val(j));
            jskip(j);
            if (*j->p == ',') { j->p++; continue; }
            if (*j->p == '}') j->p++;
            break;
        }
        return v;
    }
    if (c == '[') {
        j->p++;
        JVal *v = jnew(4);
        jskip(j);
        if (*j->p == ']') { j->p++; return v; }
        for (;;) {
            jpush(v, NULL, jparse_val(j));
            jskip(j);
            if (*j->p == ',') { j->p++; continue; }
            if (*j->p == ']') j->p++;
            break;
        }
        return v;
    }
    if (c == '"') {
        JVal *v = jnew(3);
        v->str = jparse_str_raw(j);
        return v;
    }
    if (strncmp(j->p, "true", 4) == 0) {
        j->p += 4;
        JVal *v = jnew(1);
        v->b = true;
        return v;
    }
    if (strncmp(j->p, "false", 5) == 0) {
        j->p += 5;
        return jnew(1);
    }
    if (strncmp(j->p, "null", 4) == 0) {
        j->p += 4;
        return jnew(0);
    }
    char *end;
    double d = strtod(j->p, &end);
    if (end != j->p) {
        j->p = end;
        JVal *v = jnew(2);
        v->num = d;
        return v;
    }
    if (*j->p) j->p++;
    return jnew(0);
}
static JVal *jget(JVal *v, const char *key) {
    if (!v || v->kind != 5) return NULL;
    for (int i = 0; i < v->n; i++)
        if (v->keys[i] && strcmp(v->keys[i], key) == 0) return v->items[i];
    return NULL;
}
static const char *jstr(JVal *v, const char *key) {
    JVal *x = jget(v, key);
    return x && x->kind == 3 ? x->str : NULL;
}
static int jint(JVal *v, const char *key, int dflt) {
    JVal *x = jget(v, key);
    return x && x->kind == 2 ? (int)x->num : dflt;
}

/* documents */
typedef struct {
    char *uri;
    char *path;
    char *text;
} LspDoc;
static LspDoc lsp_docs[64];
static int lsp_ndocs;
static bool lsp_utf32; /* negotiated position encoding */

static char *uri_to_path(const char *uri) {
    const char *p = uri;
    if (starts_with(p, "file://")) {
        p += 7;
        if (*p != '/') { /* host part */
            const char *slash = strchr(p, '/');
            p = slash ? slash : p;
        }
    }
    SBuf b = {0};
    for (; *p; p++) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) &&
            isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], 0};
            sb_putc(&b, (char)strtol(hex, NULL, 16));
            p += 2;
        } else sb_putc(&b, *p);
    }
    return b.buf ? b.buf : xstrdup("");
}
static LspDoc *lsp_doc_get(const char *uri) {
    for (int i = 0; i < lsp_ndocs; i++)
        if (strcmp(lsp_docs[i].uri, uri) == 0) return &lsp_docs[i];
    return NULL;
}
static LspDoc *lsp_doc_open(const char *uri, const char *text) {
    LspDoc *d = lsp_doc_get(uri);
    if (!d) {
        if (lsp_ndocs >= 64) return NULL;
        d = &lsp_docs[lsp_ndocs++];
        d->uri = xstrdup(uri);
        d->path = uri_to_path(uri);
        d->text = NULL;
    }
    free(d->text);
    d->text = xstrdup(text ? text : "");
    return d;
}

/* position conversion: lexer col is 1-based codepoint; LSP default
   UTF-16 code units, or UTF-32 (= codepoints) when negotiated. */
static const char *lsp_line_start(const char *text, int line0) {
    const char *p = text;
    for (int i = 0; i < line0 && *p; i++) {
        const char *nl = strchr(p, '\n');
        if (!nl) return p + strlen(p);
        p = nl + 1;
    }
    return p;
}
static int utf8_cp_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}
/* codepoint col (1-based) -> LSP character (0-based) */
static int lsp_char_from_cp(const char *text, int line1, int col1) {
    if (lsp_utf32) return col1 - 1;
    const char *p = lsp_line_start(text, line1 - 1);
    int units = 0;
    for (int cp = 1; cp < col1 && *p && *p != '\n'; cp++) {
        int len = utf8_cp_len((unsigned char)*p);
        units += len == 4 ? 2 : 1;
        p += len;
    }
    return units;
}
/* LSP character (0-based) -> codepoint col (1-based) */
static int lsp_cp_from_char(const char *text, int line0, int ch) {
    if (lsp_utf32) return ch + 1;
    const char *p = lsp_line_start(text, line0);
    int units = 0, cp = 1;
    while (*p && *p != '\n' && units < ch) {
        int len = utf8_cp_len((unsigned char)*p);
        units += len == 4 ? 2 : 1;
        p += len;
        cp++;
    }
    return cp;
}

static void lsp_send(const char *json) {
    fprintf(stdout, "Content-Length: %zu\r\n\r\n%s", strlen(json), json);
    fflush(stdout);
}
static void lsp_respond_id(SBuf *b, JVal *id) {
    sb_puts(b, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (!id || id->kind == 0) sb_puts(b, "null");
    else if (id->kind == 2) sb_printf(b, "%lld", (long long)id->num);
    else if (id->kind == 3) {
        sb_putc(b, '"');
        json_escape_sb(b, id->str);
        sb_putc(b, '"');
    } else sb_puts(b, "null");
}
static void lsp_result(JVal *id, const char *result_json) {
    SBuf b = {0};
    lsp_respond_id(&b, id);
    sb_printf(&b, ",\"result\":%s}", result_json);
    lsp_send(b.buf);
    free(b.buf);
}
static void lsp_error(JVal *id, int code, const char *msg) {
    SBuf b = {0};
    lsp_respond_id(&b, id);
    sb_printf(&b, ",\"error\":{\"code\":%d,\"message\":\"", code);
    json_escape_sb(&b, msg);
    sb_puts(&b, "\"}}");
    lsp_send(b.buf);
    free(b.buf);
}
static void lsp_range_json(SBuf *b, const char *text, HgSpan sp) {
    int el = sp.end_line > 0 ? sp.end_line : sp.line;
    int ec = sp.end_col > 0 ? sp.end_col : sp.col + 1;
    sb_printf(b,
              "{\"start\":{\"line\":%d,\"character\":%d},"
              "\"end\":{\"line\":%d,\"character\":%d}}",
              sp.line - 1, lsp_char_from_cp(text, sp.line, sp.col),
              el - 1, lsp_char_from_cp(text, el, ec));
}

static void lsp_publish_diags(LspDoc *doc) {
    HgArena *arena = hg_arena_new();
    HgDiags diags;
    HgOpts o = {0};
    o.cmd = "check";
    o.file = doc->path;
    o.src_override = doc->text;
    char *src = NULL;
    HgNode *mod = hg_compile_front(arena, &o, &diags, &src);
    (void)mod;
    SBuf b = {0};
    sb_puts(&b, "{\"jsonrpc\":\"2.0\",\"method\":"
                "\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"");
    json_escape_sb(&b, doc->uri);
    sb_puts(&b, "\",\"diagnostics\":[");
    bool first = true;
    for (size_t i = 0; i < diags.diags.len; i++) {
        HgDiag *d = diags.diags.items[i];
        if (d->span.file && strcmp(d->span.file, doc->path) != 0) continue;
        if (!first) sb_putc(&b, ',');
        first = false;
        sb_puts(&b, "{\"range\":");
        lsp_range_json(&b, doc->text, d->span);
        sb_printf(&b, ",\"severity\":%d,\"code\":\"%s\",\"source\":\"heng\","
                      "\"message\":\"",
                  d->severity == 0 ? 1 : d->severity == 1 ? 2 : 3, d->code);
        json_escape_sb(&b, d->message);
        sb_puts(&b, "\"}");
    }
    sb_puts(&b, "]}}");
    lsp_send(b.buf);
    free(b.buf);
    hg_arena_free(arena);
}

/* word at position (codepoint line1/col1) from doc text */
static bool lsp_word_at(LspDoc *doc, int line1, int col1, char *out,
                        size_t cap, HgSpan *span_out) {
    const char *p = lsp_line_start(doc->text, line1 - 1);
    /* advance to col1 codepoints */
    const char *q = p;
    for (int cp = 1; cp < col1 && *q && *q != '\n'; cp++)
        q += utf8_cp_len((unsigned char)*q);
    /* if cursor just past word end, step back */
    if (!(*q && (isalnum((unsigned char)*q) || *q == '_')) && q > p) {
        const char *r = q - 1;
        while (r > p && ((unsigned char)*r & 0xC0) == 0x80) r--;
        if (isalnum((unsigned char)*r) || *r == '_') q = r;
    }
    if (!(*q && (isalpha((unsigned char)*q) || *q == '_'))) return false;
    const char *start = q;
    int start_col = col1;
    while (start > p) {
        const char *r = start - 1;
        if (!(isalnum((unsigned char)*r) || *r == '_')) break;
        start = r;
        start_col--;
    }
    const char *end = q;
    while (*end && (isalnum((unsigned char)*end) || *end == '_')) end++;
    size_t n = (size_t)(end - start);
    if (n == 0 || n >= cap) return false;
    memcpy(out, start, n);
    out[n] = 0;
    if (span_out) {
        span_out->file = doc->path;
        span_out->line = line1;
        span_out->col = start_col;
        span_out->end_line = line1;
        span_out->end_col = start_col + (int)n;
    }
    return true;
}

/* find declaration nodes (top-level + params + lets) by name */
typedef struct {
    HgNode *nodes[256];
    HgNode *parents[256];
    int n;
} LspDecls;
static void lsp_collect_decls(HgNode *n, HgNode *parent, const char *name,
                              LspDecls *out, int depth) {
    if (!n || depth > 64 || out->n >= 256) return;
    bool is_decl =
        n->kind == ND_FN || n->kind == ND_STRUCT || n->kind == ND_ENUM ||
        n->kind == ND_TRAIT || n->kind == ND_CONST || n->kind == ND_STATIC ||
        n->kind == ND_TYPE_ALIAS || n->kind == ND_PARAM ||
        n->kind == ND_LET || n->kind == ND_FIELD || n->kind == ND_TEST ||
        n->kind == ND_IMPORT;
    if (is_decl && n->name && (!name || strcmp(n->name, name) == 0)) {
        out->nodes[out->n] = n;
        out->parents[out->n] = parent;
        out->n++;
    }
    for (size_t i = 0; i < n->kids.len; i++)
        lsp_collect_decls(hg_node_kid(n, i), n, name, out, depth + 1);
}
/* parse-only module for navigation (no std merge: positions stay local) */
static HgNode *lsp_parse(HgArena *arena, LspDoc *doc) {
    HgDiags diags;
    hg_diags_init(&diags, arena, doc->text);
    diags.main_file = doc->path;
    return hg_parse(arena, doc->path, doc->text, strlen(doc->text), &diags);
}
static void lsp_location_json(SBuf *b, LspDoc *doc, HgSpan sp) {
    sb_puts(b, "{\"uri\":\"");
    json_escape_sb(b, doc->uri);
    sb_puts(b, "\",\"range\":");
    lsp_range_json(b, doc->text, sp);
    sb_putc(b, '}');
}

static void lsp_handle(JVal *req, bool *shutdown, bool *exit_loop,
                       int *exit_code) {
    const char *method = jstr(req, "method");
    JVal *id = jget(req, "id");
    JVal *params = jget(req, "params");
    if (!method) return;
    if (strcmp(method, "initialize") == 0) {
        /* negotiate utf-32 when offered */
        JVal *caps = jget(params, "capabilities");
        JVal *general = jget(caps, "general");
        JVal *encs = jget(general, "positionEncodings");
        if (encs && encs->kind == 4)
            for (int i = 0; i < encs->n; i++)
                if (encs->items[i]->kind == 3 &&
                    strcmp(encs->items[i]->str, "utf-32") == 0)
                    lsp_utf32 = true;
        SBuf b = {0};
        sb_printf(&b,
                  "{\"capabilities\":{\"positionEncoding\":\"%s\","
                  "\"textDocumentSync\":1,\"definitionProvider\":true,"
                  "\"referencesProvider\":true,\"hoverProvider\":true,"
                  "\"documentSymbolProvider\":true,"
                  "\"completionProvider\":{},"
                  "\"documentFormattingProvider\":true,"
                  "\"renameProvider\":true},"
                  "\"serverInfo\":{\"name\":\"heng-lsp\",\"version\":\"0.4.0\"}}",
                  lsp_utf32 ? "utf-32" : "utf-16");
        lsp_result(id, b.buf);
        free(b.buf);
        return;
    }
    if (strcmp(method, "initialized") == 0) return;
    if (strcmp(method, "shutdown") == 0) {
        *shutdown = true;
        lsp_result(id, "null");
        return;
    }
    if (strcmp(method, "exit") == 0) {
        *exit_loop = true;
        *exit_code = *shutdown ? 0 : 1;
        return;
    }
    if (strcmp(method, "$/cancelRequest") == 0) return;

    JVal *td = jget(params, "textDocument");
    const char *uri = jstr(td, "uri");
    if (strcmp(method, "textDocument/didOpen") == 0) {
        LspDoc *d = lsp_doc_open(uri ? uri : "", jstr(td, "text"));
        if (d) lsp_publish_diags(d);
        return;
    }
    if (strcmp(method, "textDocument/didChange") == 0) {
        JVal *changes = jget(params, "contentChanges");
        const char *text = NULL;
        if (changes && changes->kind == 4 && changes->n > 0)
            text = jstr(changes->items[changes->n - 1], "text");
        LspDoc *d = lsp_doc_open(uri ? uri : "", text ? text : "");
        if (d) lsp_publish_diags(d);
        return;
    }
    if (strcmp(method, "textDocument/didClose") == 0) {
        SBuf b = {0};
        sb_puts(&b, "{\"jsonrpc\":\"2.0\",\"method\":"
                    "\"textDocument/publishDiagnostics\",\"params\":"
                    "{\"uri\":\"");
        json_escape_sb(&b, uri ? uri : "");
        sb_puts(&b, "\",\"diagnostics\":[]}}");
        lsp_send(b.buf);
        free(b.buf);
        return;
    }
    if (strcmp(method, "textDocument/didSave") == 0) {
        LspDoc *d = uri ? lsp_doc_get(uri) : NULL;
        if (d) lsp_publish_diags(d);
        return;
    }

    /* requests needing a document */
    LspDoc *doc = uri ? lsp_doc_get(uri) : NULL;
    if (!doc && uri) {
        char *path = uri_to_path(uri);
        size_t len;
        char *text = hg_read_file(path, &len);
        free(path);
        if (text) {
            doc = lsp_doc_open(uri, text);
            free(text);
        }
    }
    if (!doc) {
        if (id) lsp_error(id, -32602, "document not open");
        return;
    }
    JVal *pos = jget(params, "position");
    int line0 = jint(pos, "line", 0);
    int ch = jint(pos, "character", 0);
    int line1 = line0 + 1;
    int col1 = lsp_cp_from_char(doc->text, line0, ch);

    if (strcmp(method, "textDocument/definition") == 0 ||
        strcmp(method, "textDocument/hover") == 0) {
        char word[256];
        HgSpan wsp;
        if (!lsp_word_at(doc, line1, col1, word, sizeof word, &wsp)) {
            lsp_result(id, "null");
            return;
        }
        HgArena *arena = hg_arena_new();
        HgNode *mod = lsp_parse(arena, doc);
        LspDecls decls = {0};
        lsp_collect_decls(mod, NULL, word, &decls, 0);
        /* prefer a declaration that is not the word itself */
        HgNode *best = NULL, *best_parent = NULL;
        for (int i = 0; i < decls.n; i++) {
            HgNode *n = decls.nodes[i];
            if (n->span.line == wsp.line && n->span.col <= wsp.col &&
                wsp.col < n->span.col + (int)strlen(word) + 8 &&
                decls.n > 1)
                continue;
            best = n;
            best_parent = decls.parents[i];
            break;
        }
        if (!best && decls.n) {
            best = decls.nodes[0];
            best_parent = decls.parents[0];
        }
        if (!best) {
            lsp_result(id, "null");
            hg_arena_free(arena);
            return;
        }
        if (strcmp(method, "textDocument/definition") == 0) {
            SBuf b = {0};
            HgSpan sp = best->span;
            /* narrow to the name when it appears on the decl line */
            const char *ls = lsp_line_start(doc->text, sp.line - 1);
            const char *hit = strstr(ls, word);
            if (hit && hit - ls < 200) {
                int c = 1;
                for (const char *p = ls; p < hit; p += utf8_cp_len((unsigned char)*p))
                    c++;
                sp.col = c;
                sp.end_line = sp.line;
                sp.end_col = c + (int)strlen(word);
            }
            lsp_location_json(&b, doc, sp);
            lsp_result(id, b.buf);
            free(b.buf);
        } else {
            SBuf b = {0};
            sb_puts(&b, "{\"contents\":{\"kind\":\"markdown\",\"value\":\"");
            SBuf md = {0};
            sb_puts(&md, "```heng\n");
            sb_puts(&md, hg_sig_render(arena, best,
                                       best_parent ? best_parent->name : NULL));
            sb_puts(&md, "\n```");
            if (best->doc) {
                sb_puts(&md, "\n\n");
                sb_puts(&md, best->doc);
            }
            json_escape_sb(&b, md.buf);
            free(md.buf);
            sb_puts(&b, "\"},\"range\":");
            lsp_range_json(&b, doc->text, wsp);
            sb_putc(&b, '}');
            lsp_result(id, b.buf);
            free(b.buf);
        }
        hg_arena_free(arena);
        return;
    }
    if (strcmp(method, "textDocument/references") == 0 ||
        strcmp(method, "textDocument/rename") == 0) {
        char word[256];
        if (!lsp_word_at(doc, line1, col1, word, sizeof word, NULL)) {
            lsp_result(id, strcmp(method, "textDocument/rename") == 0
                               ? "null" : "[]");
            return;
        }
        const char *new_name = jstr(params, "newName");
        /* token scan: identifiers equal to word, skipping strings and
           line comments (approximation documented in TOOLCHAIN.md) */
        HgArena *arena = hg_arena_new();
        HgDiags diags;
        hg_diags_init(&diags, arena, doc->text);
        HgTokens toks = hg_lex(arena, doc->path, doc->text,
                               strlen(doc->text), &diags);
        SBuf b = {0};
        bool rename = strcmp(method, "textDocument/rename") == 0;
        if (rename) {
            sb_puts(&b, "{\"changes\":{\"");
            json_escape_sb(&b, doc->uri);
            sb_puts(&b, "\":[");
        } else sb_putc(&b, '[');
        bool first = true;
        for (size_t i = 0; i < toks.toks.len; i++) {
            HgToken *t = toks.toks.items[i];
            if (t->kind != TK_IDENT || !t->text ||
                strcmp(t->text, word) != 0)
                continue;
            if (!first) sb_putc(&b, ',');
            first = false;
            if (rename) {
                sb_puts(&b, "{\"range\":");
                lsp_range_json(&b, doc->text, t->span);
                sb_puts(&b, ",\"newText\":\"");
                json_escape_sb(&b, new_name ? new_name : word);
                sb_puts(&b, "\"}");
            } else {
                lsp_location_json(&b, doc, t->span);
            }
        }
        if (rename) sb_puts(&b, "]}}");
        else sb_putc(&b, ']');
        lsp_result(id, b.buf);
        free(b.buf);
        hg_arena_free(arena);
        return;
    }
    if (strcmp(method, "textDocument/documentSymbol") == 0) {
        HgArena *arena = hg_arena_new();
        HgNode *mod = lsp_parse(arena, doc);
        SBuf b = {0};
        sb_putc(&b, '[');
        bool first = true;
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *n = hg_node_kid(mod, i);
            if (!n->name) continue;
            int kind = 0;
            switch (n->kind) {
            case ND_FN: kind = 12; break;
            case ND_STRUCT: kind = 23; break;
            case ND_ENUM: kind = 10; break;
            case ND_TRAIT: kind = 11; break;
            case ND_CONST: kind = 14; break;
            case ND_STATIC: kind = 13; break;
            case ND_TYPE_ALIAS: kind = 5; break;
            case ND_TEST: kind = 12; break;
            case ND_IMPL: kind = 5; break;
            default: continue;
            }
            if (!first) sb_putc(&b, ',');
            first = false;
            sb_puts(&b, "{\"name\":\"");
            json_escape_sb(&b, n->name);
            sb_printf(&b, "\",\"kind\":%d,\"range\":", kind);
            lsp_range_json(&b, doc->text, n->span);
            sb_puts(&b, ",\"selectionRange\":");
            lsp_range_json(&b, doc->text, n->span);
            sb_putc(&b, '}');
        }
        sb_putc(&b, ']');
        lsp_result(id, b.buf);
        free(b.buf);
        hg_arena_free(arena);
        return;
    }
    if (strcmp(method, "textDocument/completion") == 0) {
        HgArena *arena = hg_arena_new();
        HgNode *mod = lsp_parse(arena, doc);
        LspDecls decls = {0};
        lsp_collect_decls(mod, NULL, NULL, &decls, 0);
        SBuf b = {0};
        sb_putc(&b, '[');
        bool first = true;
        static const char *kws[] = {
            "fn", "let", "mut", "if", "else", "match", "for", "while",
            "return", "struct", "enum", "trait", "impl", "pub", "import",
            "unsafe", "test", "const", "static", "type", "true", "false",
            "self", "in", "as", "break", "continue", NULL};
        for (int i = 0; kws[i]; i++) {
            if (!first) sb_putc(&b, ',');
            first = false;
            sb_printf(&b, "{\"label\":\"%s\",\"kind\":14}", kws[i]);
        }
        for (int i = 0; i < decls.n; i++) {
            HgNode *n = decls.nodes[i];
            if (!n->name) continue;
            bool dup = false;
            for (int j = 0; j < i; j++)
                if (decls.nodes[j]->name &&
                    strcmp(decls.nodes[j]->name, n->name) == 0)
                    dup = true;
            if (dup) continue;
            if (!first) sb_putc(&b, ',');
            first = false;
            int kind = n->kind == ND_FN || n->kind == ND_TEST ? 3
                       : n->kind == ND_STRUCT || n->kind == ND_ENUM ||
                                 n->kind == ND_TRAIT || n->kind == ND_TYPE_ALIAS
                           ? 7
                           : 6;
            sb_puts(&b, "{\"label\":\"");
            json_escape_sb(&b, n->name);
            sb_printf(&b, "\",\"kind\":%d,\"detail\":\"", kind);
            json_escape_sb(&b, hg_sig_render(arena, n, NULL));
            sb_puts(&b, "\"}");
        }
        sb_putc(&b, ']');
        lsp_result(id, b.buf);
        free(b.buf);
        hg_arena_free(arena);
        return;
    }
    if (strcmp(method, "textDocument/formatting") == 0) {
        char *formatted = hg_fmt_source(doc->text, strlen(doc->text));
        if (!formatted || strcmp(formatted, doc->text) == 0) {
            lsp_result(id, "[]");
            free(formatted);
            return;
        }
        int lines = 1;
        for (const char *p = doc->text; *p; p++)
            if (*p == '\n') lines++;
        SBuf b = {0};
        sb_printf(&b,
                  "[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
                  "\"end\":{\"line\":%d,\"character\":0}},\"newText\":\"",
                  lines);
        json_escape_sb(&b, formatted);
        sb_puts(&b, "\"}]");
        lsp_result(id, b.buf);
        free(b.buf);
        free(formatted);
        return;
    }
    if (id) lsp_error(id, -32601, "method not supported by heng lsp");
}

static int lsp_main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    bool shutdown = false, exit_loop = false;
    int exit_code = 0;
    while (!exit_loop) {
        /* read headers */
        long content_length = -1;
        char line[1024];
        bool got_any = false;
        while (fgets(line, sizeof line, stdin)) {
            got_any = true;
            if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0) break;
            if (starts_with(line, "Content-Length:"))
                content_length = strtol(line + 15, NULL, 10);
        }
        if (!got_any || content_length < 0) break;
        char *body = malloc(content_length + 1);
        size_t read_n = fread(body, 1, content_length, stdin);
        body[read_n] = 0;
        JParse jp = {body};
        JVal *req = jparse_val(&jp);
        lsp_handle(req, &shutdown, &exit_loop, &exit_code);
        jfree(req);
        free(body);
    }
    return exit_code;
}

/* ---------- dispatch ---------- */

bool hg_tools_is_cmd(const char *cmd) {
    return strcmp(cmd, "lint") == 0 || strcmp(cmd, "explain") == 0 ||
           strcmp(cmd, "new") == 0 || strcmp(cmd, "doc") == 0 ||
           strcmp(cmd, "pkg") == 0 || strcmp(cmd, "bindgen") == 0 ||
           strcmp(cmd, "lsp") == 0;
}
int hg_tools_main(int argc, char **argv) {
    if (strcmp(argv[1], "lint") == 0) return lint_main(argc, argv);
    if (strcmp(argv[1], "explain") == 0) return explain_main(argc, argv);
    if (strcmp(argv[1], "new") == 0) return new_main(argc, argv);
    if (strcmp(argv[1], "doc") == 0) return doc_main(argc, argv);
    if (strcmp(argv[1], "pkg") == 0) return pkg_main(argc, argv);
    if (strcmp(argv[1], "bindgen") == 0) return bindgen_main(argc, argv);
    if (strcmp(argv[1], "lsp") == 0) return lsp_main(argc, argv);
    return 2;
}
