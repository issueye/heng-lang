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

/* ---------- dispatch ---------- */

bool hg_tools_is_cmd(const char *cmd) {
    return strcmp(cmd, "lint") == 0 || strcmp(cmd, "explain") == 0 ||
           strcmp(cmd, "new") == 0 || strcmp(cmd, "doc") == 0;
}
int hg_tools_main(int argc, char **argv) {
    if (strcmp(argv[1], "lint") == 0) return lint_main(argc, argv);
    if (strcmp(argv[1], "explain") == 0) return explain_main(argc, argv);
    if (strcmp(argv[1], "new") == 0) return new_main(argc, argv);
    if (strcmp(argv[1], "doc") == 0) return doc_main(argc, argv);
    return 2;
}
