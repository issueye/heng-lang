#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1 /* macOS: expose mkdtemp despite -D_POSIX_C_SOURCE */
#include "codegen.h"
#include "check.h"
#include "mir.h"
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

/* Transpile-to-C codegen (S3 subset).
   - COW containers: clone = retain shared buffer, mutation unique-ifies.
   - Scope cleanup stack: every owned local / defer / owned temporary gets a
     guard flag + cleanup entry. Normal block exit, return, break/continue
     and `?` early-return emit guarded cleanups inline; panic longjmps to the
     function cleanup label which runs the same entries (guards make each
     cleanup run at most once), then rethrows.
   - Locals are renamed uniquely and hoisted to function top so the panic
     cleanup label can reference them.
   Unsupported constructs report E0901, never silently miscompile. */

typedef struct Binding {
    char *name;        /* source name */
    char *cname;       /* generated C name */
    char *ty;
    bool mut_param;    /* C value is a pointer to caller's place */
    char *guard;       /* cleanup guard for owned binding, or NULL */
    bool cell;         /* shared capture cell: cname is data pointer expr */
    char *cell_cname;  /* hoisted cell handle variable */
} Binding;

typedef struct {
    char *guard;
    char *code;
} Cleanup;

typedef struct {
    HgVec bindings;    /* Binding* */
    size_t cleanup_start;
} Scope;

typedef struct {
    size_t break_start;    /* cleanups to run on break (incl. iter temp) */
    size_t continue_start; /* cleanups to run on continue */
} LoopInfo;

typedef struct {
    char name[64];
    char bounds[8][64];
    int nbounds;
} GenVar;
typedef struct {
    HgArena *arena;
    HgDiags *diags;
    HgNode *mod;
    GenVar vars[16];
    int nvars;
    HgNode *cur_impl;
    HgNode *cur_fn;
    char *buf; size_t len, cap;
    int tmp_counter;
    int guard_counter;
    const char *ret_ty;
    bool closure_ret;  /* return __ret boxed (closure unified ABI) */
    const char *self_ty;
    HgVec scopes;      /* Scope* */
    HgVec cleanups;    /* Cleanup* */
    HgVec decls;       /* char* hoisted declarations for current fn */
    HgVec loops;       /* LoopInfo* */
    bool failed;
    HgCodegenOpts opts;
} Gen;

static void emit_reserve(Gen *g, size_t extra) {
    if (g->len + extra + 1 <= g->cap) return;
    g->cap = (g->len + extra + 1) * 2 + 4096;
    g->buf = realloc(g->buf, g->cap);
    if (!g->buf) { fprintf(stderr, "heng: out of memory\n"); exit(1); }
}
static void emit(Gen *g, const char *fmt, ...) {
    emit_reserve(g, 256);
    va_list ap; va_start(ap, fmt);
    va_list aq; va_copy(aq, ap);
    int need = vsnprintf(g->buf + g->len, g->cap - g->len, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(aq); return; }
    if ((size_t)need >= g->cap - g->len) {
        emit_reserve(g, (size_t)need);
        vsnprintf(g->buf + g->len, g->cap - g->len, fmt, aq);
    }
    va_end(aq);
    g->len += (size_t)need;
}
static char *arena_printf(Gen *g, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    va_list aq; va_copy(aq, ap);
    int need = vsnprintf(NULL, 0, fmt, aq);
    va_end(aq);
    if (need < 0) { va_end(ap); return hg_arena_strdup(g->arena, ""); }
    char *out = hg_arena_alloc_raw(g->arena, (size_t)need + 1);
    vsnprintf(out, (size_t)need + 1, fmt, ap);
    va_end(ap);
    return out;
}
static void unsupported(Gen *g, HgNode *n, const char *what) {
    if (!g->failed)
        hg_diag_add(g->diags, "E0901", n->span, "代码生成尚未支持: %s（M1 后续批次）", what);
    g->failed = true;
}
static char *mangle(Gen *g, const char *ty) {
    char buf[512]; size_t j = 0;
    for (size_t i = 0; ty[i] && j + 1 < sizeof buf; i++)
        buf[j++] = isalnum((unsigned char)ty[i]) ? ty[i] : '_';
    buf[j] = 0;
    return hg_arena_strdup(g->arena, buf);
}
static void emit_line(Gen *g, HgNode *n) {
    if (!n || !n->span.file) return;
    if (!strchr(n->span.file, '"') && !strchr(n->span.file, '\\')) {
        emit(g, "\n#line %d \"%s\"\n", n->span.line, n->span.file);
        return;
    }
    emit(g, "\n#line %d \"", n->span.line);
    for (const char *p = n->span.file; *p; p++) {
        if (*p == '"' || *p == '\\') emit(g, "\\");
        emit(g, "%c", *p);
    }
    emit(g, "\"\n");
}
static void emit_panic_at(Gen *g, HgNode *n, const char *msg) {
    emit(g, "hg_panic_at(\"%s\", %d, %d, \"%s\")",
         n->span.file ? n->span.file : "<unknown>", n->span.line, n->span.col, msg);
}

/* ---- type string utilities ---- */
static bool ty_arg(const char *ty, int idx, char *buf, size_t cap) {
    const char *lb = ty ? strchr(ty, '<') : NULL;
    if (!lb) return false;
    const char *p = lb + 1;
    int depth = 0, cur = 0;
    const char *start = p;
    for (; *p; p++) {
        if (*p == '[' || *p == '(' || *p == '<') depth++;
        else if (*p == ']' || *p == ')' || (*p == '>' && p[-1] != '-')) { if (depth == 0) break; depth--; }
        else if (*p == ',' && depth == 0) {
            if (cur == idx) { snprintf(buf, cap, "%.*s", (int)(p - start), start); return true; }
            cur++; start = p + 1;
        }
    }
    if (cur == idx) { snprintf(buf, cap, "%.*s", (int)(p - start), start); return true; }
    return false;
}

static bool is_var_ty(Gen *g, const char *ty) {
    if (!ty) return false;
    for (int i = 0; i < g->nvars; i++)
        if (strcmp(g->vars[i].name, ty) == 0) return true;
    return ty[0] && !ty[1] && isupper((unsigned char)ty[0]) &&
           !hg_decl_lookup(ty) && !hg_is_prelude_type(ty);
}
static const char *declared_field_ty(Gen *g, const char *obj_ty, const char *field);
static bool ty_has_var_token(Gen *g, const char *ty) {
    if (!ty) return false;
    for (const char *p = ty; *p;) {
        if (isalpha((unsigned char)*p) || *p == '_') {
            char ident[128]; size_t k = 0;
            while ((isalnum((unsigned char)*p) || *p == '_') && k + 1 < sizeof ident)
                ident[k++] = *p++;
            ident[k] = 0;
            if (is_var_ty(g, ident)) return true;
        } else p++;
    }
    return false;
}

/* erased representation key: vars -> Box, dyn -> dyn, generic struct/enum
   -> base (fields already boxed), containers keep element repr */
static char *repr_ty(Gen *g, const char *ty) {
    if (!ty) return hg_arena_strdup(g->arena, "?");
    if (strstr(ty, "io.") || strstr(ty, "fs.") || strstr(ty, "std.")) {
        char buf[1024]; size_t j = 0;
        for (size_t i = 0; ty[i] && j + 1 < sizeof buf;) {
            if (strncmp(ty + i, "io.", 3) == 0) i += 3;
            else if (strncmp(ty + i, "fs.", 3) == 0) i += 3;
            else if (strncmp(ty + i, "std.", 4) == 0) i += 4;
            else buf[j++] = ty[i++];
        }
        buf[j] = 0;
        return repr_ty(g, hg_arena_strdup(g->arena, buf));
    }
    if (strncmp(ty, "dyn ", 4) == 0) return hg_arena_strdup(g->arena, "dyn");
    if (strncmp(ty, "fn(", 3) == 0) return hg_arena_strdup(g->arena, "fn");
    {
        char base[128]; hg_type_base(ty, base, sizeof base);
        HgNode *decl = hg_decl_lookup(base);
        if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM))
            return hg_arena_strdup(g->arena, base);
    }
    if (is_var_ty(g, ty)) return hg_arena_strdup(g->arena, "Box");
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "List") == 0 || strcmp(base, "Option") == 0 ||
        strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Weak") == 0 || strcmp(base, "Mutex") == 0 ||
        strcmp(base, "RwLock") == 0 || strcmp(base, "MutexGuard") == 0 ||
        strcmp(base, "RwReadGuard") == 0 || strcmp(base, "RwWriteGuard") == 0 ||
        strcmp(base, "Boxed") == 0 ||
        strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0 ||
        strcmp(base, "Sender") == 0 || strcmp(base, "Receiver") == 0 ||
        strcmp(base, "JoinHandle") == 0 || strcmp(base, "Span") == 0) {
        char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
        return arena_printf(g, "%s<%s>", base, repr_ty(g, a));
    }
    if (strcmp(base, "Result") == 0 || strcmp(base, "Map") == 0) {
        char a[256] = "?", b[256] = "?";
        ty_arg(ty, 0, a, sizeof a); ty_arg(ty, 1, b, sizeof b);
        return arena_printf(g, "%s<%s,%s>", base, repr_ty(g, a), repr_ty(g, b));
    }
    if (ty[0] == '(') {
        char buf[1024]; snprintf(buf, sizeof buf, "(");
        for (int i = 0; i < 8; i++) {
            const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
            if (!e) break;
            if (i) strncat(buf, ",", sizeof buf - strlen(buf) - 1);
            strncat(buf, repr_ty(g, e), sizeof buf - strlen(buf) - 1);
        }
        strncat(buf, ")", sizeof buf - strlen(buf) - 1);
        return hg_arena_strdup(g->arena, buf);
    }
    return hg_arena_strdup(g->arena, ty);
}
static bool repr_equal(Gen *g, const char *a, const char *b) {
    if (!a || !b) return true;
    return strcmp(repr_ty(g, a), repr_ty(g, b)) == 0;
}
static char *dict_type_name(Gen *g, const char *ty) {
    return arena_printf(g, "hg_dict_%s", mangle(g, ty));
}
static char *dict_trait_name(Gen *g, const char *ty, const char *trait) {
    return arena_printf(g, "hg_dict_%s_%s", mangle(g, ty), trait);
}
/* look up Var=Type in call-node aux subst encoding */
static const char *subst_lookup(Gen *g, const char *aux, const char *var) {
    if (!aux) return NULL;
    size_t vl = strlen(var);
    for (const char *p = aux; *p;) {
        const char *semi = strchr(p, ';');
        size_t len = semi ? (size_t)(semi - p) : strlen(p);
        if (len > vl && strncmp(p, var, vl) == 0 && p[vl] == '=')
            return hg_arena_strndup(g->arena, p + vl + 1, len - vl - 1);
        if (!semi) break;
        p = semi + 1;
    }
    return NULL;
}
typedef struct {
    const char *name;
    const char *ret;
    const char *params[8];
    int param_convs[8];
    int nparams;
    int self_conv; /* 0 borrow 1 mut 2 take */
    HgNode *fn;    /* trait decl fn or NULL for core */
} TraitMethod;
static int trait_methods(Gen *g, const char *trait, TraitMethod *out, int cap) {
    int n = 0;
    HgNode *decl = hg_decl_lookup(trait);
    if (decl && decl->kind == ND_TRAIT) {
        for (size_t i = 0; i < decl->kids.len && n < cap; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind != ND_FN) continue;
            TraitMethod *tm = &out[n++];
            memset(tm, 0, sizeof *tm);
            tm->name = k->name;
            tm->fn = k;
            tm->ret = "()";
            for (size_t j = 0; j < k->kids.len; j++) {
                HgNode *prm = hg_node_kid(k, j);
                if (prm->kind == ND_TYPE && prm->aux && strcmp(prm->aux, "return") == 0)
                    tm->ret = hg_type_string(g->arena, prm);
                if (prm->kind != ND_PARAM) continue;
                if (prm->name && strcmp(prm->name, "self") == 0) {
                    tm->self_conv = (prm->flags & HG_FLAG_MUT) ? 1 :
                                    (prm->flags & HG_FLAG_TAKE) ? 2 : 0;
                } else if (tm->nparams < 8) {
                    tm->param_convs[tm->nparams] = (prm->flags & HG_FLAG_MUT) ? 1 :
                        (prm->flags & HG_FLAG_TAKE) ? 2 : 0;
                    tm->params[tm->nparams++] = prm->kids.len
                        ? hg_type_string(g->arena, hg_node_kid(prm, 0)) : "?";
                }
            }
        }
        return n;
    }
    int cnt = hg_core_trait_method_count(trait);
    for (int i = 0; i < cnt && n < cap; i++) {
        const char *rt, *pts[3]; int np, conv;
        const char *name = hg_core_trait_method(trait, i, &rt, pts, &np, &conv);
        TraitMethod *tm = &out[n++];
        memset(tm, 0, sizeof *tm);
        tm->name = name; tm->ret = rt; tm->self_conv = conv;
        for (int j = 0; j < np && tm->nparams < 8; j++) {
            /* Display/Debug fmt(self, mut f: Formatter): mut param */
            tm->param_convs[tm->nparams] =
                pts[j] && strcmp(pts[j], "Formatter") == 0 ? 1 : 0;
            tm->params[tm->nparams++] = pts[j];
        }
    }
    return n;
}
static void collect_generics(Gen *g, HgNode *holder) {
    if (!holder) return;
    for (size_t i = 0; i < holder->kids.len && g->nvars < 16; i++) {
        HgNode *k = hg_node_kid(holder, i);
        if (k->kind != ND_GENERIC) continue;
        GenVar *v = &g->vars[g->nvars++];
        memset(v, 0, sizeof *v);
        snprintf(v->name, sizeof v->name, "%s", k->name);
        for (size_t j = 0; j < k->kids.len && v->nbounds < 8; j++) {
            HgNode *b = hg_node_kid(k, j);
            if (b->kind == ND_TYPE)
                snprintf(v->bounds[v->nbounds++], 64, "%s", b->name);
        }
    }
}
static const char *c_type(Gen *g, const char *ty) {
    if (!ty || strcmp(ty, "?") == 0) return "int64_t";
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return "void *";
    if (strncmp(ty, "dyn ", 4) == 0 || strcmp(ty, "dyn") == 0) return "HgDyn";
    if (strcmp(ty, "Self") == 0) return c_type(g, g->self_ty ? g->self_ty : "?");
    if (strcmp(ty, "()") == 0) return "void";
    if (strcmp(ty, "i64") == 0 || strcmp(ty, "isize") == 0) return "int64_t";
    if (strcmp(ty, "i32") == 0) return "int32_t";
    if (strcmp(ty, "i16") == 0) return "int16_t";
    if (strcmp(ty, "i8") == 0) return "int8_t";
    if (strcmp(ty, "u64") == 0 || strcmp(ty, "usize") == 0) return "uint64_t";
    if (strcmp(ty, "u32") == 0) return "uint32_t";
    if (strcmp(ty, "u16") == 0) return "uint16_t";
    if (strcmp(ty, "u8") == 0) return "uint8_t";
    if (strcmp(ty, "f64") == 0) return "double";
    if (strcmp(ty, "f32") == 0) return "float";
    if (strcmp(ty, "bool") == 0) return "bool";
    if (strcmp(ty, "char") == 0) return "int32_t";
    if (strcmp(ty, "Chars") == 0) return "HgChars";
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0 ||
        strcmp(ty, "CString") == 0 ||
        strcmp(ty, "CStr") == 0) return "HgString";
    if (ty[0] == '*') {
        if (strcmp(ty + 1, "()") == 0) return "void *";
        return arena_printf(g, "%s *", c_type(g, ty + 1));
    }
    if (ty[0] == '[') { /* fixed array [T; N]: decayed pointer outside fields */
        char elem[256]; const char *semi = strchr(ty, ';');
        if (semi) {
            snprintf(elem, sizeof elem, "%.*s", (int)(semi - ty - 1), ty + 1);
            return arena_printf(g, "%s *", c_type(g, elem));
        }
    }
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
        strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0)
        return "HgList";
    if (strcmp(base, "Span") == 0) return "HgSpan";
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Weak") == 0 || strcmp(base, "Mutex") == 0 ||
        strcmp(base, "RwLock") == 0 || strcmp(base, "MutexGuard") == 0 ||
        strcmp(base, "RwReadGuard") == 0 || strcmp(base, "RwWriteGuard") == 0 ||
        strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
        strcmp(base, "AtomicBool") == 0 ||
        strcmp(base, "Boxed") == 0 || strcmp(base, "Sender") == 0 ||
        strcmp(base, "Receiver") == 0 || strcmp(base, "JoinHandle") == 0 ||
        strcmp(base, "Scope") == 0 || strcmp(base, "Channel") == 0 ||
        strcmp(base, "RwLock") == 0 || strcmp(base, "MutexGuard") == 0 ||
        strcmp(base, "RwReadGuard") == 0 || strcmp(base, "RwWriteGuard") == 0 ||
        strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
        strcmp(base, "AtomicBool") == 0 ||
        strcmp(base, "CBox") == 0)
        return "void *";
    if (strcmp(base, "PanicError") == 0) return "HgString";
    if (strcmp(base, "Formatter") == 0) return "Formatter";
    if (strcmp(base, "FmtError") == 0) return "FmtError";
    if (strcmp(base, "SendError") == 0) {
        char a[256] = "i64"; ty_arg(ty, 0, a, sizeof a);
        return c_type(g, a);
    }
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0)
        return arena_printf(g, "Hg_%s", mangle(g, repr_ty(g, ty)));
    if (ty[0] == '(') return arena_printf(g, "Hg_Tuple_%s", mangle(g, repr_ty(g, ty)));
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0) return "HgClosure";
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM))
        return hg_arena_strdup(g->arena, base);
    if (strcmp(base, "Error") == 0 && hg_decl_lookup("Error"))
        return "Error";
    return "int64_t";
}
/* FFI declarator: "int32_t (*cb)(int32_t)", "uint8_t *s", "int32_t v[4]" */
static bool parse_fn_ty_gen(const char *ty, char params[][256], int *convs,
                            int *nparams, char *ret, size_t ret_cap);
static char *ffi_decl(Gen *g, const char *ty, const char *name) {
    if (strncmp(ty, "fn(", 3) == 0) {
        char params[8][256], ret[256]; int convs[8], np = 0;
        parse_fn_ty_gen(ty, params, convs, &np, ret, sizeof ret);
        char buf[2048];
        snprintf(buf, sizeof buf, "%s (*%s)(", c_type(g, ret), name);
        if (np == 0) strcat(buf, "void");
        for (int i = 0; i < np; i++) {
            if (i) strcat(buf, ", ");
            if (strcmp(params[i], "...") == 0) strcat(buf, "...");
            else strcat(buf, ffi_decl(g, params[i], ""));
        }
        strcat(buf, ")");
        return hg_arena_strdup(g->arena, buf);
    }
    if (ty[0] == '[') {
        char elem[256], size[64] = "";
        const char *semi = strchr(ty, ';');
        if (semi) {
            snprintf(elem, sizeof elem, "%.*s", (int)(semi - ty - 1), ty + 1);
            snprintf(size, sizeof size, "%.*s",
                     (int)(strchr(semi, ']') - semi - 1), semi + 1);
            return arena_printf(g, "%s %s[%s]", c_type(g, elem), name, size);
        }
    }
    if (name && *name) return arena_printf(g, "%s %s", c_type(g, ty), name);
    return hg_arena_strdup(g->arena, c_type(g, ty));
}
static bool fn_has_body_node(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_BLOCK) return true;
    return false;
}
static bool is_int_ty(const char *ty) {
    static const char *ints[] = {"i8","i16","i32","i64","isize","u8","u16","u32","u64","usize",NULL};
    for (int i = 0; ints[i]; i++) if (ty && strcmp(ty, ints[i]) == 0) return true;
    return false;
}
static const char *checked_suffix(const char *ty) {
    if (!ty) return "i64";
    if (strcmp(ty, "isize") == 0) return "i64";
    if (strcmp(ty, "usize") == 0) return "u64";
    return ty;
}
static bool decl_has_deinit(const char *base) {
    return hg_method_lookup(base, "deinit") != NULL;
}
static const char *stored_field_ty(Gen *g, HgNode *decl, HgNode *field);
static bool is_droppable_rec(Gen *g, const char *ty, int depth) {
    if (!ty || depth > 16) return false;
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return true;
    if (strncmp(ty, "dyn ", 4) == 0) return true;
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0) return true;
    if (ty[0] == '(') {
        /* tuple: droppable if any element is */
        const char *q = ty + 1; int d = 0; const char *start = q;
        if (*q == ')') return false;
        for (;; q++) {
            if (*q == '[' || *q == '(' || *q == '<') d++;
            else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                if (d == 0) {
                    char elem[256];
                    snprintf(elem, sizeof elem, "%.*s", (int)(q - start), start);
                    return is_droppable_rec(g, elem, depth + 1);
                }
                d--;
            } else if (*q == ',' && d == 0) {
                char elem[256];
                snprintf(elem, sizeof elem, "%.*s", (int)(q - start), start);
                if (is_droppable_rec(g, elem, depth + 1)) return true;
                start = q + 1;
            }
        }
    }
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0 ||
        strcmp(ty, "Chars") == 0 || strcmp(ty, "PanicError") == 0 ||
        strcmp(ty, "CString") == 0 || strcmp(ty, "CStr") == 0) return true;
    if (ty[0] == '*') return false; /* raw pointer: no ownership */
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "SendError") == 0) {
        char a[256]; return ty_arg(ty, 0, a, sizeof a) && is_droppable_rec(g, a, depth + 1);
    }
    if (strcmp(base, "Scope") == 0) return true;
    if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
        strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0 ||
        strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Weak") == 0 || strcmp(base, "Mutex") == 0 ||
        strcmp(base, "RwLock") == 0 || strcmp(base, "MutexGuard") == 0 ||
        strcmp(base, "RwReadGuard") == 0 || strcmp(base, "RwWriteGuard") == 0 ||
        strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
        strcmp(base, "AtomicBool") == 0 ||
        strcmp(base, "Boxed") == 0 || strcmp(base, "Sender") == 0 ||
        strcmp(base, "Receiver") == 0 || strcmp(base, "JoinHandle") == 0 ||
        strcmp(base, "Span") == 0)
        return true; /* Span retains COW buffer via owner (S5 snapshot) */
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
        char a[256];
        for (int i = 0; i < 2; i++)
            if (ty_arg(ty, i, a, sizeof a) && is_droppable_rec(g, a, depth + 1)) return true;
        return false;
    }
    HgNode *decl = hg_decl_lookup(base);
    if (decl && decl->kind == ND_STRUCT) {
        if (decl_has_deinit(base)) return true;
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *f = hg_node_kid(decl, i);
            if (f->kind == ND_FIELD &&
                is_droppable_rec(g, stored_field_ty(g, decl, f), depth + 1))
                return true;
        }
    }
    if (decl && decl->kind == ND_ENUM) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *v = hg_node_kid(decl, i);
            if (v->kind != ND_VARIANT) continue;
            for (size_t j = 0; j < v->kids.len; j++) {
                HgNode *f = hg_node_kid(v, j);
                if (f->kind == ND_FIELD &&
                    is_droppable_rec(g, stored_field_ty(g, decl, f), depth + 1))
                    return true;
            }
        }
    }
    return false;
}
static bool is_droppable(Gen *g, const char *ty) { return is_droppable_rec(g, ty, 0); }
static char *clone_fn(Gen *g, const char *ty) {
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return hg_arena_strdup(g->arena, "hg_box_retain");
    if (strncmp(ty, "dyn ", 4) == 0) return hg_arena_strdup(g->arena, "hg_dyn_clone");
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0)
        return hg_arena_strdup(g->arena, "hg_closure_clone");
    {
        char base[128]; hg_type_base(ty, base, sizeof base);
        if (strcmp(base, "Weak") == 0) return hg_arena_strdup(g->arena, "hg_weak_clone");
        if (strcmp(base, "Mutex") == 0) return hg_arena_strdup(g->arena, "hg_mutex_clone");
        if (strcmp(base, "RwLock") == 0) return hg_arena_strdup(g->arena, "hg_rwlock_clone");
        if (strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
            strcmp(base, "RwWriteGuard") == 0) return hg_arena_strdup(g->arena, "hg_guard_clone");
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) return hg_arena_strdup(g->arena, "hg_atomic_clone");
        if (strcmp(base, "Sender") == 0) return hg_arena_strdup(g->arena, "hg_sender_clone");
        if (strcmp(base, "Receiver") == 0) return hg_arena_strdup(g->arena, "hg_receiver_clone");
        if (strcmp(base, "JoinHandle") == 0) return hg_arena_strdup(g->arena, "hg_join_clone");
        if (strcmp(base, "Scope") == 0) return hg_arena_strdup(g->arena, "hg_scope_clone");
        if (strcmp(base, "Chars") == 0) return hg_arena_strdup(g->arena, "hg_chars_clone");
        if (strcmp(base, "PanicError") == 0 || strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0) return hg_arena_strdup(g->arena, "hg_string_clone");
        if (strcmp(base, "CBox") == 0) return hg_arena_strdup(g->arena, "hg_cbox_clone");
        if (strcmp(base, "SendError") == 0) { char a[256]="i64"; ty_arg(ty,0,a,sizeof a); return clone_fn(g, a); }
    }
    return arena_printf(g, "hg_clone_%s", mangle(g, repr_ty(g, ty)));
}
static char *drop_fn(Gen *g, const char *ty) {
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return hg_arena_strdup(g->arena, "hg_box_release");
    if (strncmp(ty, "dyn ", 4) == 0) return hg_arena_strdup(g->arena, "hg_dyn_drop");
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0)
        return hg_arena_strdup(g->arena, "hg_closure_drop");
    {
        char base[128]; hg_type_base(ty, base, sizeof base);
        if (strcmp(base, "Weak") == 0) return hg_arena_strdup(g->arena, "hg_weak_drop");
        if (strcmp(base, "Mutex") == 0) return hg_arena_strdup(g->arena, "hg_mutex_drop");
        if (strcmp(base, "RwLock") == 0) return hg_arena_strdup(g->arena, "hg_rwlock_drop");
        if (strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
            strcmp(base, "RwWriteGuard") == 0) return hg_arena_strdup(g->arena, "hg_guard_drop");
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) return hg_arena_strdup(g->arena, "hg_atomic_drop");
        if (strcmp(base, "Sender") == 0) return hg_arena_strdup(g->arena, "hg_sender_drop");
        if (strcmp(base, "Receiver") == 0) return hg_arena_strdup(g->arena, "hg_receiver_drop");
        if (strcmp(base, "JoinHandle") == 0) return hg_arena_strdup(g->arena, "hg_join_drop");
        if (strcmp(base, "Scope") == 0) return hg_arena_strdup(g->arena, "hg_scope_drop");
        if (strcmp(base, "Chars") == 0) return hg_arena_strdup(g->arena, "hg_chars_drop");
        if (strcmp(base, "PanicError") == 0 || strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0) return hg_arena_strdup(g->arena, "hg_string_drop");
        if (strcmp(base, "CBox") == 0) return hg_arena_strdup(g->arena, "hg_cbox_drop");
        if (strcmp(base, "SendError") == 0) { char a[256]="i64"; ty_arg(ty,0,a,sizeof a); return drop_fn(g, a); }
    }
    return arena_printf(g, "hg_drop_%s", mangle(g, repr_ty(g, ty)));
}
static char *clone_elem_fn(Gen *g, const char *ty) {
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_box");
    if (strncmp(ty, "dyn ", 4) == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_dyn");
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0)
        return hg_arena_strdup(g->arena, "hg_elem_clone_closure");
    {
        char base[128]; hg_type_base(ty, base, sizeof base);
        if (strcmp(base, "Weak") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_weak");
        if (strcmp(base, "Mutex") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_mutex");
        if (strcmp(base, "RwLock") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_rwlock");
        if (strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
            strcmp(base, "RwWriteGuard") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_guard");
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_atomic");
        if (strcmp(base, "Sender") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_sender");
        if (strcmp(base, "Receiver") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_receiver");
        if (strcmp(base, "JoinHandle") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_join");
        if (strcmp(base, "Scope") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_scope");
        if (strcmp(base, "Chars") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_chars");
        if (strcmp(base, "PanicError") == 0 || strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_string");
        if (strcmp(base, "CBox") == 0) return hg_arena_strdup(g->arena, "hg_elem_clone_cbox");
        if (strcmp(base, "SendError") == 0) { char a[256]="i64"; ty_arg(ty,0,a,sizeof a); return clone_elem_fn(g, a); }
    }
    return is_droppable(g, ty) ? arena_printf(g, "hg_clone_elem_%s", mangle(g, repr_ty(g, ty))) : NULL;
}
static char *drop_elem_fn(Gen *g, const char *ty) {
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_box");
    if (strncmp(ty, "dyn ", 4) == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_dyn");
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0)
        return hg_arena_strdup(g->arena, "hg_elem_drop_closure");
    {
        char base[128]; hg_type_base(ty, base, sizeof base);
        if (strcmp(base, "Weak") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_weak");
        if (strcmp(base, "Mutex") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_mutex");
        if (strcmp(base, "RwLock") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_rwlock");
        if (strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
            strcmp(base, "RwWriteGuard") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_guard");
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_atomic");
        if (strcmp(base, "Sender") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_sender");
        if (strcmp(base, "Receiver") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_receiver");
        if (strcmp(base, "JoinHandle") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_join");
        if (strcmp(base, "Scope") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_scope");
        if (strcmp(base, "Chars") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_chars");
        if (strcmp(base, "PanicError") == 0 || strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_string");
        if (strcmp(base, "CBox") == 0) return hg_arena_strdup(g->arena, "hg_elem_drop_cbox");
        if (strcmp(base, "SendError") == 0) { char a[256]="i64"; ty_arg(ty,0,a,sizeof a); return drop_elem_fn(g, a); }
    }
    return is_droppable(g, ty) ? arena_printf(g, "hg_drop_elem_%s", mangle(g, repr_ty(g, ty))) : NULL;
}


/* ---- fn type parsing / recursive boxing / tracing (S6) ---- */
static bool parse_fn_ty_gen(const char *ty, char params[][256], int *convs,
                            int *nparams, char *ret, size_t ret_cap) {
    *nparams = 0;
    snprintf(ret, ret_cap, "()");
    if (!ty || strncmp(ty, "fn(", 3) != 0) return false;
    const char *p = ty + 3;
    int depth = 0;
    const char *start = p;
    const char *close = NULL;
    for (const char *q = p; *q; q++) {
        if (*q == '(' || *q == '[' || *q == '<') depth++;
        else if (*q == ')' || *q == ']' || (*q == '>' && q[-1] != '-')) {
            if (depth == 0 && *q == ')') { close = q; break; }
            depth--;
        } else if (*q == ',' && depth == 0) {
            if (*nparams < 8) {
                char raw[256];
                snprintf(raw, sizeof raw, "%.*s", (int)(q - start), start);
                const char *v = raw;
                convs[*nparams] = 0;
                if (strncmp(v, "mut ", 4) == 0) { convs[*nparams] = 1; v += 4; }
                else if (strncmp(v, "take ", 5) == 0) { convs[*nparams] = 2; v += 5; }
                snprintf(params[*nparams], 256, "%s", v);
                (*nparams)++;
            }
            start = q + 1;
        }
    }
    if (!close) return false;
    if (close > start && *nparams < 8) {
        char raw[256];
        snprintf(raw, sizeof raw, "%.*s", (int)(close - start), start);
        const char *v = raw;
        convs[*nparams] = 0;
        if (strncmp(v, "mut ", 4) == 0) { convs[*nparams] = 1; v += 4; }
        else if (strncmp(v, "take ", 5) == 0) { convs[*nparams] = 2; v += 5; }
        snprintf(params[*nparams], 256, "%s", v);
        (*nparams)++;
    }
    if (strncmp(close + 1, "->", 2) == 0) {
        snprintf(ret, ret_cap, "%s", close + 3);
        if (ret[0] == '!') snprintf(ret, ret_cap, "()");
        for (;;) {
            char *bang = strrchr(ret, '!');
            if (!bang || bang == ret) break;
            bool eff = bang[1] != 0;
            for (const char *q = bang + 1; *q; q++)
                if (!isalpha((unsigned char)*q) && *q != '_') eff = false;
            if (!eff) break;
            *bang = 0;
        }
    }
    return true;
}
static bool contains_unboxed_self_gen(const char *ty, const char *base) {
    if (strcmp(ty, base) == 0) return true;
    char fb[128]; hg_type_base(ty, fb, sizeof fb);
    static const char *heap[] = {"List","Map","Set","Deque","Shared",
        "SyncShared","Weak","Span","Channel","Sender","Receiver",NULL};
    for (int i = 0; heap[i]; i++) if (strcmp(fb, heap[i]) == 0) return false;
    if (strncmp(ty, "fn(", 3) == 0 || strncmp(ty, "dyn ", 4) == 0) return false;
    if (strcmp(fb, "Option") == 0 || strcmp(fb, "Result") == 0) {
        char a[256];
        for (int i = 0; i < 2; i++)
            if (ty_arg(ty, i, a, sizeof a) && contains_unboxed_self_gen(a, base))
                return true;
        return false;
    }
    if (ty[0] == '(') {
        const char *q = ty + 1; int d = 0; const char *start = q;
        if (*q == ')') return false;
        for (;; q++) {
            if (*q == '[' || *q == '(' || *q == '<') d++;
            else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                if (d == 0) {
                    char e[256];
                    snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                    return contains_unboxed_self_gen(e, base);
                }
                d--;
            } else if (*q == ',' && d == 0) {
                char e[256];
                snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                if (contains_unboxed_self_gen(e, base)) return true;
                start = q + 1;
            }
        }
    }
    return false;
}
/* stored representation of a decl field: recursive fields heap-boxed (A6) */
static const char *stored_field_ty(Gen *g, HgNode *decl, HgNode *field) {
    const char *ft = field->kids.len
        ? hg_type_string(g->arena, hg_node_kid(field, 0)) : "?";
    if (decl && decl->kind == ND_STRUCT && strcmp(ft, decl->name) == 0)
        return ft; /* direct self-contain: E0405 in checker */
    if (decl && contains_unboxed_self_gen(ft, decl->name))
        return arena_printf(g, "Boxed<%s>", ft);
    return ft;
}
static char *trace_fn_name(Gen *g, const char *ty) {
    return arena_printf(g, "hg_trace_%s", mangle(g, repr_ty(g, ty)));
}
static bool contains_shared_rec(Gen *g, const char *ty, int depth) {
    if (!ty || depth > 16) return false;
    if (is_var_ty(g, ty) || strcmp(ty, "Box") == 0) return true;
    if (strncmp(ty, "dyn ", 4) == 0) return true;
    if (strncmp(ty, "fn(", 3) == 0 || strcmp(ty, "fn") == 0) return true;
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0)
        return true;
    if (strcmp(base, "Weak") == 0) return false;
    if (strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0 ||
        strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
        strcmp(base, "RwWriteGuard") == 0 || strcmp(base, "Boxed") == 0 ||
        strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
        strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0 ||
        strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
        char a[256];
        for (int i = 0; i < 2; i++)
            if (ty_arg(ty, i, a, sizeof a) && contains_shared_rec(g, a, depth + 1))
                return true;
        return false;
    }
    if (ty[0] == '(') {
        for (int i = 0; i < 8; i++) {
            const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
            if (!e) break;
            if (contains_shared_rec(g, e, depth + 1)) return true;
        }
        return false;
    }
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM)) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind == ND_FIELD && k->kids.len &&
                contains_shared_rec(g, hg_type_string(g->arena, hg_node_kid(k, 0)), depth + 1))
                return true;
            if (k->kind == ND_VARIANT)
                for (size_t j = 0; j < k->kids.len; j++) {
                    HgNode *f = hg_node_kid(k, j);
                    if (f->kind == ND_FIELD && f->kids.len &&
                        contains_shared_rec(g, hg_type_string(g->arena, hg_node_kid(f, 0)), depth + 1))
                        return true;
                }
        }
    }
    return false;
}
static bool contains_shared(Gen *g, const char *ty) {
    return contains_shared_rec(g, ty, 0);
}
static char *trace_elem_fn(Gen *g, const char *ty) {
    return contains_shared(g, ty) ? trace_fn_name(g, ty) : NULL;
}

/* ---- scopes, bindings, cleanups ---- */
static Scope *scope_push(Gen *g) {
    Scope *s = hg_arena_alloc(g->arena, sizeof *s);
    memset(s, 0, sizeof *s);
    s->cleanup_start = g->cleanups.len;
    hg_vec_push(&g->scopes, s);
    return s;
}
static Binding *lookup(Gen *g, const char *name) {
    for (size_t i = g->scopes.len; i-- > 0;) {
        Scope *s = g->scopes.items[i];
        for (size_t j = s->bindings.len; j-- > 0;) {
            Binding *b = s->bindings.items[j];
            if (strcmp(b->name, name) == 0) return b;
        }
    }
    return NULL;
}
static char *register_cleanup(Gen *g, const char *code) {
    Cleanup *c = hg_arena_alloc(g->arena, sizeof *c);
    c->guard = arena_printf(g, "__guard%d", g->guard_counter++);
    c->code = hg_arena_strdup(g->arena, code);
    hg_vec_push(&g->cleanups, c);
    hg_vec_push(&g->decls, arena_printf(g, "volatile int %s = 0;\n", c->guard));
    return c->guard;
}
static void emit_cleanups_from(Gen *g, size_t start) {
    for (size_t i = g->cleanups.len; i-- > start;) {
        Cleanup *c = g->cleanups.items[i];
        emit(g, "if (%s) { %s = 0; %s }\n", c->guard, c->guard, c->code);
    }
}
static void scope_pop(Gen *g) {
    Scope *s = g->scopes.items[g->scopes.len - 1];
    emit_cleanups_from(g, s->cleanup_start);
    g->scopes.len--;
    hg_vec_free(&s->bindings);
}
static Binding *register_binding(Gen *g, const char *name, const char *ty,
                                 bool mut_param, bool owned, bool hoist) {
    Binding *b = hg_arena_alloc(g->arena, sizeof *b);
    memset(b, 0, sizeof *b);
    b->name = hg_arena_strdup(g->arena, name);
    b->ty = hg_arena_strdup(g->arena, ty ? ty : "?");
    b->mut_param = mut_param;
    if (hoist) {
        b->cname = arena_printf(g, "v_%s_%d", name, g->tmp_counter++);
        hg_vec_push(&g->decls, arena_printf(g, "%s volatile %s = {0};\n", c_type(g, ty), b->cname));
    } else {
        b->cname = arena_printf(g, "v_%s", name);
    }
    if (owned && is_droppable(g, ty)) {
        char *code = arena_printf(g, "%s(%s);", drop_fn(g, ty), b->cname);
        b->guard = register_cleanup(g, code);
    }
    Scope *s = g->scopes.items[g->scopes.len - 1];
    hg_vec_push(&s->bindings, b);
    return b;
}
/* shared capture cell binding: value lives in a heap cell so escaping
   closures and the outer scope observe the same variable (A5) */
static Binding *register_cell_binding(Gen *g, const char *name, const char *ty) {
    Binding *b = register_binding(g, name, ty, false, false, true);
    b->cell = true;
    b->cell_cname = arena_printf(g, "__cell_%s_%d", name, g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "void *%s = NULL;\n", b->cell_cname));
    b->guard = register_cleanup(g, arena_printf(g, "hg_cell_release(%s);", b->cell_cname));
    return b;
}
typedef struct { char *name; char *guard; } Temp;
static Temp new_temp(Gen *g, const char *ty, bool cleanup) {
    Temp t;
    t.name = arena_printf(g, "__t%d", g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "%s volatile %s = {0};\n", c_type(g, ty), t.name));
    t.guard = NULL;
    if (cleanup && is_droppable(g, ty))
        t.guard = register_cleanup(g, arena_printf(g, "%s(%s);", drop_fn(g, ty), t.name));
    return t;
}
static void temp_activate(Gen *g, Temp t) {
    if (t.guard) emit(g, "%s = 1;\n", t.guard);
}
static void temp_drop_now(Gen *g, Temp t, const char *ty) {
    if (t.guard) emit(g, "if (%s) { %s = 0; %s(%s); }\n", t.guard, t.guard, drop_fn(g, ty), t.name);
}

static void gen_expr(Gen *g, HgNode *n, const char *expected);
static void gen_block(Gen *g, HgNode *block, const char *tail_target, const char *tail_ty);
static void gen_stmt(Gen *g, HgNode *n);
static void gen_stmt_expr_discard(Gen *g, HgNode *e);
static void gen_loop(Gen *g, HgNode *e);
static void gen_assign_expr(Gen *g, const char *target, const char *target_ty,
                            HgNode *n, const char *expected);
static bool is_place(Gen *g, HgNode *n) {
    if (n->kind == ND_PATH || n->kind == ND_INDEX) return true;
    if (n->kind == ND_UNARY && n->name && strcmp(n->name, "*") == 0) return true;
    if (n->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(n, 0);
        if (obj->ty && obj->ty[0] == '*') return true;
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        /* SyncShared field reads are locked snapshots (owned), not places;
           stored/surface representation conversion also yields owned */
        if (strcmp(base, "SyncShared") == 0) return false;
        const char *dty = declared_field_ty(g, obj->ty, n->name);
        if (dty && n->ty && !repr_equal(g, dty, n->ty)) return false;
        return true;
    }
    return false;
}
static bool is_sync_field(HgNode *n) {
    if (n->kind != ND_FIELD_ACCESS) return false;
    HgNode *obj = hg_node_kid(n, 0);
    char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
    return strcmp(base, "SyncShared") == 0;
}
/* Emit an owned value: places are cloned (COW retain), temporaries transfer. */
static void gen_owned(Gen *g, HgNode *n, const char *ty) {
    const char *t = ty ? ty : (n->ty ? n->ty : "?");
    if (is_place(g, n) && is_droppable(g, t)) {
        emit(g, "%s(", clone_fn(g, t));
        gen_expr(g, n, t);
        emit(g, ")");
    } else {
        gen_expr(g, n, t);
    }
}
static void mark_moved(Gen *g, HgNode *n) {
    if (n->kind == ND_PATH) {
        Binding *b = lookup(g, n->name);
        if (b && b->guard) emit(g, "; %s = 0;\n", b->guard);
    }
}
/* S5 take transfer into a temp: a plain variable moves its header (no
   retain, caller guard off); an autofix-clone site clones and the caller
   binding stays owned; field/index places clone (partial move). */
static void gen_take_into(Gen *g, HgNode *n, const char *ty) {
    Binding *cb = n->kind == ND_PATH ? lookup(g, n->name) : NULL;
    if (cb && cb->cell) { gen_owned(g, n, ty); return; }
    if (n->kind == ND_PATH && !(n->flags & HG_FLAG_AUTOFIX_CLONE)) {
        gen_expr(g, n, ty);
        mark_moved(g, n);
    } else {
        gen_owned(g, n, ty);
    }
}

/* ---- concrete <-> erased conversion (S4, docs/DICT-LAYOUT.md §4) ---- */
static void gen_convert_temp(Gen *g, const char *temp, const char *src_ty,
                             const char *dst_ty, HgNode *n);
static void gen_convert_owned(Gen *g, HgNode *n, const char *dst_ty) {
    const char *src_ty = n->ty ? n->ty : "?";
    if (!dst_ty || strstr(src_ty, "?") || strstr(dst_ty, "?") ||
        strcmp(src_ty, "!") == 0 || /* never: panic/unreachable/return */
        repr_equal(g, src_ty, dst_ty)) {
        gen_owned(g, n, dst_ty ? dst_ty : src_ty);
        return;
    }
    Temp t = new_temp(g, src_ty, true);
    Temp r = new_temp(g, dst_ty, false);
    emit(g, "({ %s = ", t.name);
    gen_owned(g, n, src_ty);
    emit(g, "; ");
    temp_activate(g, t);
    emit(g, "%s = ", r.name);
    gen_convert_temp(g, t.name, src_ty, dst_ty, n);
    emit(g, "; ");
    if (t.guard) emit(g, "%s = 0; ", t.guard);
    emit(g, "%s; })", r.name);
}
/* Emit expression converting owned temp (consumed) src_ty -> dst_ty. */
static void gen_convert_temp(Gen *g, const char *temp, const char *src_ty,
                             const char *dst_ty, HgNode *n) {
    if (repr_equal(g, src_ty, dst_ty)) { emit(g, "%s", temp); return; }
    if (is_var_ty(g, dst_ty) || strcmp(dst_ty, "Box") == 0) {
        /* concrete -> Box (clone in, drop source shell) */
        Temp r = new_temp(g, "Box", false);
        emit(g, "({ %s = hg_box_new_move(&%s, &%s); ", r.name, dict_type_name(g, src_ty), temp);
        emit(g, "%s; })", r.name);
        return;
    }
    if (is_var_ty(g, src_ty) || strcmp(src_ty, "Box") == 0) {
        /* Box -> concrete (clone out, release box) */
        Temp r = new_temp(g, dst_ty, false);
        emit(g, "({ %s = ", r.name);
        if (is_droppable(g, dst_ty))
            emit(g, "%s(*(%s *)hg_box_data(%s))", clone_fn(g, dst_ty), c_type(g, dst_ty), temp);
        else
            emit(g, "*(%s *)hg_box_data(%s)", c_type(g, dst_ty), temp);
        emit(g, "; hg_box_release(%s); %s; })", temp, r.name);
        return;
    }
    if (strncmp(dst_ty, "dyn ", 4) == 0) {
        if (is_var_ty(g, src_ty)) {
            /* generic -> dyn via bound dict param */
            Temp r = new_temp(g, dst_ty, false);
            emit(g, "({ %s.data = %s; %s.dict = dict_%s_%s; %s; })",
                 r.name, temp, r.name, src_ty, dst_ty + 4, r.name);
            return;
        }
        Temp r = new_temp(g, dst_ty, false);
        emit(g, "({ %s = hg_dyn_new_move(&%s, &%s); ", r.name,
             dict_trait_name(g, src_ty, dst_ty + 4), temp);
        emit(g, "%s; })", r.name);
        return;
    }
    char sbase[128], dbase[128];
    hg_type_base(src_ty, sbase, sizeof sbase);
    hg_type_base(dst_ty, dbase, sizeof dbase);
    if ((is_int_ty(src_ty) || strcmp(src_ty, "char") == 0 ||
         strcmp(src_ty, "f64") == 0 || strcmp(src_ty, "f32") == 0) &&
        (is_int_ty(dst_ty) || strcmp(dst_ty, "char") == 0 ||
         strcmp(dst_ty, "f64") == 0 || strcmp(dst_ty, "f32") == 0)) {
        /* numeric widening/narrowing at literal/param boundaries */
        emit(g, "(%s)%s", c_type(g, dst_ty), temp);
        return;
    }
    if (strcmp(sbase, "List") == 0 && strcmp(dbase, "List") == 0) {
        char se[256] = "?", de[256] = "?";
        ty_arg(src_ty, 0, se, sizeof se);
        ty_arg(dst_ty, 0, de, sizeof de);
        Temp out = new_temp(g, dst_ty, true);
        Temp idx = new_temp(g, "usize", false);
        char *cf = clone_elem_fn(g, de), *df = drop_elem_fn(g, de);
        emit(g, "({ %s = hg_list_new_typed(sizeof(%s), %s, %s); ",
             out.name, c_type(g, de), cf ? cf : "NULL", df ? df : "NULL");
        temp_activate(g, out);
        emit(g, "for (%s = 0; %s < hg_list_len(%s); %s++) { ",
             idx.name, idx.name, temp, idx.name);
        Temp et = new_temp(g, se, true);
        Temp dt = new_temp(g, de, true);
        emit(g, "%s = ", et.name);
        if (is_droppable(g, se))
            emit(g, "%s(*(%s *)hg_list_get(%s, %s))", clone_fn(g, se), c_type(g, se), temp, idx.name);
        else
            emit(g, "*(%s *)hg_list_get(%s, %s)", c_type(g, se), temp, idx.name);
        emit(g, "; ");
        temp_activate(g, et);
        emit(g, "%s = ", dt.name);
        gen_convert_temp(g, et.name, se, de, n);
        emit(g, "; ");
        if (et.guard) emit(g, "%s = 0; ", et.guard);
        temp_activate(g, dt);
        emit(g, "hg_list_push_copy(&%s, &%s, sizeof %s); ", out.name, dt.name, dt.name);
        if (dt.guard) emit(g, "%s = 0; ", dt.guard);
        emit(g, "} ");
        emit(g, "hg_list_drop(%s); ", temp);
        if (out.guard) emit(g, "%s = 0; ", out.guard);
        emit(g, "%s; })", out.name);
        return;
    }
    if ((strcmp(sbase, "Option") == 0 && strcmp(dbase, "Option") == 0) ||
        (strcmp(sbase, "Result") == 0 && strcmp(dbase, "Result") == 0)) {
        bool is_opt = strcmp(sbase, "Option") == 0;
        Temp r = new_temp(g, dst_ty, false);
        emit(g, "({ %s.tag = %s.tag; ", r.name, temp);
        for (int i = 0; i < (is_opt ? 1 : 2); i++) {
            char se[256] = "?", de[256] = "?";
            ty_arg(src_ty, i, se, sizeof se);
            ty_arg(dst_ty, i, de, sizeof de);
            const char *field = is_opt ? "val" : (i == 0 ? "ok" : "err");
            int tag = is_opt ? 1 : (i == 0 ? 1 : 0);
            emit(g, "if (%s.tag == %d) { ", temp, tag);
            Temp et = new_temp(g, se, true);
            emit(g, "%s = ", et.name);
            if (is_droppable(g, se))
                emit(g, "%s(%s.%s)", clone_fn(g, se), temp, field);
            else
                emit(g, "%s.%s", temp, field);
            emit(g, "; ");
            temp_activate(g, et);
            emit(g, "%s.%s = ", r.name, field);
            gen_convert_temp(g, et.name, se, de, n);
            emit(g, "; ");
            if (et.guard) emit(g, "%s = 0; ", et.guard);
            emit(g, "} ");
        }
        if (is_droppable(g, src_ty)) emit(g, "%s(%s); ", drop_fn(g, src_ty), temp);
        emit(g, "%s; })", r.name);
        return;
    }
    if (src_ty[0] == '(' && dst_ty[0] == '(') {
        /* tuple rebuild field-wise */
        Temp r = new_temp(g, dst_ty, false);
        emit(g, "({ ");
        /* split element types */
        char ses[8][256], des[8][256]; int ne = 0;
        const char *srcs[2] = {src_ty, dst_ty};
        for (int s2 = 0; s2 < 2; s2++) {
            const char *q = srcs[s2] + 1; int depth = 0; const char *start = q; int cnt = 0;
            if (*q != ')') for (;; q++) {
                if (*q == '[' || *q == '(' || *q == '<') depth++;
                else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                    if (depth == 0) {
                        if (cnt < 8) snprintf(s2 ? des[cnt] : ses[cnt], 256, "%.*s", (int)(q - start), start);
                        cnt++; break;
                    }
                    depth--;
                } else if (*q == ',' && depth == 0) {
                    if (cnt < 8) snprintf(s2 ? des[cnt] : ses[cnt], 256, "%.*s", (int)(q - start), start);
                    cnt++; start = q + 1;
                }
            }
            if (s2 == 0) ne = cnt;
        }
        for (int i = 0; i < ne; i++) {
            Temp et = new_temp(g, ses[i], true);
            emit(g, "%s = ", et.name);
            if (is_droppable(g, ses[i]))
                emit(g, "%s(%s.v%d)", clone_fn(g, ses[i]), temp, i);
            else
                emit(g, "%s.v%d", temp, i);
            emit(g, "; ");
            temp_activate(g, et);
            emit(g, "%s.v%d = ", r.name, i);
            gen_convert_temp(g, et.name, ses[i], des[i], n);
            emit(g, "; ");
            if (et.guard) emit(g, "%s = 0; ", et.guard);
        }
        if (is_droppable(g, src_ty)) emit(g, "%s(%s); ", drop_fn(g, src_ty), temp);
        emit(g, "%s; })", r.name);
        return;
    }
    if (strcmp(dbase, "Boxed") == 0) {
        char de[256] = "?"; ty_arg(dst_ty, 0, de, sizeof de);
        Temp et = new_temp(g, de, true);
        Temp r = new_temp(g, "Box", false);
        emit(g, "({ %s = ", et.name);
        gen_convert_temp(g, temp, src_ty, de, n);
        emit(g, "; ");
        temp_activate(g, et);
        emit(g, "%s = hg_recbox_new(&%s, sizeof %s); ", r.name, et.name, et.name);
        if (et.guard) emit(g, "%s = 0; ", et.guard);
        emit(g, "%s; })", r.name);
        return;
    }
    if (strcmp(sbase, "Boxed") == 0) {
        char se[256] = "?"; ty_arg(src_ty, 0, se, sizeof se);
        Temp et = new_temp(g, se, true);
        Temp r = new_temp(g, dst_ty, false);
        emit(g, "({ %s = ", et.name);
        if (is_droppable(g, se))
            emit(g, "%s(*(%s *)%s)", clone_fn(g, se), c_type(g, se), temp);
        else
            emit(g, "*(%s *)%s", c_type(g, se), temp);
        emit(g, "; ");
        temp_activate(g, et);
        emit(g, "hg_recbox_drop(%s, %s); ",
             temp, is_droppable(g, se) ? drop_elem_fn(g, se) : "NULL");
        emit(g, "%s = ", r.name);
        gen_convert_temp(g, et.name, se, dst_ty, n);
        emit(g, "; ");
        if (et.guard) emit(g, "%s = 0; ", et.guard);
        emit(g, "%s; })", r.name);
        return;
    }
    if ((strcmp(sbase, "Shared") == 0 || strcmp(sbase, "SyncShared") == 0) &&
        (strcmp(dbase, "Shared") == 0 || strcmp(dbase, "SyncShared") == 0)) {
        char se0[256] = "?", de0[256] = "?";
        ty_arg(src_ty, 0, se0, sizeof se0);
        ty_arg(dst_ty, 0, de0, sizeof de0);
        if (repr_equal(g, se0, de0)) {
            /* same payload: upgrade in place, identity preserved (A8) */
            if (strcmp(dbase, "SyncShared") == 0)
                emit(g, "hg_shared_upgrade_sync(%s)", temp);
            else
                emit(g, "%s", temp);
            return;
        }
        char se[256] = "?", de[256] = "?";
        ty_arg(src_ty, 0, se, sizeof se);
        ty_arg(dst_ty, 0, de, sizeof de);
        Temp et = new_temp(g, se, true);
        Temp dt = new_temp(g, de, true);
        Temp r = new_temp(g, "Box", false);
        emit(g, "({ hg_shared_lock(%s); %s = ", temp, et.name);
        if (is_droppable(g, se))
            emit(g, "%s(*(%s *)hg_shared_data(%s))", clone_fn(g, se), c_type(g, se), temp);
        else
            emit(g, "*(%s *)hg_shared_data(%s)", c_type(g, se), temp);
        emit(g, "; hg_shared_unlock(%s); ", temp);
        temp_activate(g, et);
        emit(g, "%s = ", dt.name);
        gen_convert_temp(g, et.name, se, de, n);
        emit(g, "; ");
        if (et.guard) emit(g, "%s = 0; ", et.guard);
        temp_activate(g, dt);
        char *df = drop_elem_fn(g, de);
        char *tf = trace_elem_fn(g, de);
        emit(g, "%s = hg_shared_new_traced(&%s, sizeof %s, %s, %s, %s); ",
             r.name, dt.name, dt.name, df ? df : "NULL", tf ? tf : "NULL",
             strcmp(dbase, "SyncShared") == 0 ? "true" : "false");
        if (dt.guard) emit(g, "%s = 0; ", dt.guard);
        emit(g, "hg_shared_drop(%s); %s; })", temp, r.name);
        return;
    }
    unsupported(g, n, "具体/擦除表示转换（Map/Set/Span 等）");
    emit(g, "%s", temp);
}
static void emit_return(Gen *g, HgNode *n) {
    /* n is ND_RETURN or NULL for fallthrough-style return of __ret */
    if (n && n->kids.len) {
        HgNode *v = hg_node_kid(n, 0);
        if (strcmp(g->ret_ty, "()") != 0) {
            if (v->kind == ND_MATCH || v->kind == ND_IF || v->kind == ND_BLOCK)
                gen_assign_expr(g, "__ret", g->ret_ty, v, g->ret_ty);
            else {
                emit(g, "__ret = ");
                gen_convert_owned(g, v, g->ret_ty);
                emit(g, ";\n");
            }
        } else {
            gen_expr(g, v, NULL);
            emit(g, ";\n");
        }
    }
    emit_cleanups_from(g, 0);
    emit(g, "hg_panic_pop(&__pf);\n");
    if (g->closure_ret) {
        if (strcmp(g->ret_ty, "()") == 0) emit(g, "return NULL;\n");
        else if (is_var_ty(g, g->ret_ty)) emit(g, "return __ret;\n");
        else emit(g, "return hg_box_new_move(&%s, &__ret);\n",
                  dict_type_name(g, g->ret_ty));
    } else if (strcmp(g->ret_ty, "()") == 0) emit(g, "return;\n");
    else emit(g, "return __ret;\n");
}
static void emit_break_continue(Gen *g, bool is_break) {
    if (g->loops.len == 0) { emit(g, "%s;\n", is_break ? "break" : "continue"); return; }
    LoopInfo *li = g->loops.items[g->loops.len - 1];
    emit_cleanups_from(g, is_break ? li->break_start : li->continue_start);
    emit(g, "%s;\n", is_break ? "break" : "continue");
}

/* ---- place handling ---- */
static void gen_place_ptr(Gen *g, HgNode *n);
static void gen_expr(Gen *g, HgNode *n, const char *expected);
static void gen_place_ptr(Gen *g, HgNode *n) {
    if (n->kind == ND_UNARY && n->name && strcmp(n->name, "*") == 0) {
        gen_expr(g, hg_node_kid(n, 0), NULL);
        return;
    }
    if (n->kind == ND_PATH) {
        Binding *b = lookup(g, n->name);
        if (b && b->cell) emit(g, "(%s *)hg_cell_data(%s)", c_type(g, b->ty), b->cell_cname);
        else if (b && b->mut_param) emit(g, "%s", b->cname);
        else if (b) emit(g, "&%s", b->cname);
        else emit(g, "&%s", n->name);
        return;
    }
    if (n->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(n, 0);
        if (obj->ty && obj->ty[0] == '*') {
            emit(g, "&((");
            gen_expr(g, obj, NULL);
            emit(g, ")->%s)", n->name);
            return;
        }
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg(obj->ty, 0, inner, sizeof inner);
            emit(g, "&((%s *)hg_shared_data(", c_type(g, inner));
            gen_expr(g, obj, NULL);
            emit(g, "))->%s", n->name);
        } else {
            emit(g, "&(");
            gen_expr(g, obj, NULL);
            emit(g, ").%s", n->name);
        }
        return;
    }
    if (n->kind == ND_INDEX) {
        HgNode *obj = hg_node_kid(n, 0);
        if (obj->ty && obj->ty[0] == '*') {
            emit(g, "((");
            gen_expr(g, obj, NULL);
            emit(g, ") + (");
            gen_expr(g, hg_node_kid(n, 1), NULL);
            emit(g, "))");
            return;
        }
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        bool uniq = strcmp(base, "List") == 0 && is_place(g, obj);
        if (uniq) {
            emit(g, "({ hg_list_ensure_unique(");
            gen_place_ptr(g, obj);
            emit(g, "); ");
        }
        emit(g, "(%s *)hg_list_get_at(", c_type(g, n->ty));
        gen_expr(g, obj, NULL);
        emit(g, ", (size_t)(");
        gen_expr(g, hg_node_kid(n, 1), NULL);
        emit(g, "), \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
        if (uniq) emit(g, "; })");
        return;
    }
    unsupported(g, n, "取地址目标");
    emit(g, "NULL");
}

/* ---- calls with ownership-aware argument plans ---- */
typedef struct {
    HgNode *node;
    const char *ty;        /* parameter (target) type */
    int conv;              /* 0 borrow, 1 mut, 2 take, 3 out-pointer (intrinsic) */
    Temp temp;
    bool use_temp;
    bool drop_after;
    bool writeback;        /* mut param with representation conversion */
    bool sync_field;       /* mut SyncShared field: locked writeback */
} ArgPlan;

static void emit_call_plans(Gen *g, HgNode *call, const char *fn_name,
                            const char **dict_args, int ndict,
                            ArgPlan *plans, int nplans,
                            const char *ret_ty, const char *erased_ret_ty) {
    bool any_temp = ndict > 0;
    for (int i = 0; i < nplans; i++) if (plans[i].use_temp) any_temp = true;
    bool is_void = !ret_ty || strcmp(ret_ty, "()") == 0;
    bool ret_convert = !is_void && erased_ret_ty && !repr_equal(g, erased_ret_ty, ret_ty);
    if (ret_convert) any_temp = true;
    Temp result = {0}, eresult = {0};
    if (any_temp) emit(g, "({ ");
    for (int i = 0; i < nplans; i++) {
        ArgPlan *p = &plans[i];
        if (!p->use_temp) continue;
        emit(g, "%s = ", p->temp.name);
        bool autofix_clone = (p->node->flags & HG_FLAG_AUTOFIX_CLONE) != 0;
        if (p->conv == 2 && !autofix_clone && p->node->kind == ND_PATH &&
            repr_equal(g, p->node->ty, p->ty))
            gen_expr(g, p->node, p->ty); /* move header, no retain (S5) */
        else if (p->conv == 2 || p->writeback || autofix_clone ||
                 !repr_equal(g, p->node->ty, p->ty))
            gen_convert_owned(g, p->node, p->ty);
        else
            gen_expr(g, p->node, p->ty);
        emit(g, "; ");
        temp_activate(g, p->temp);
        if (p->conv == 2 && !autofix_clone && repr_equal(g, p->node->ty, p->ty))
            mark_moved(g, p->node);
    }
    if (!is_void && any_temp) {
        eresult = new_temp(g, erased_ret_ty ? erased_ret_ty : ret_ty, ret_convert);
        emit(g, "%s = ", eresult.name);
    }
    emit(g, "%s(", fn_name);
    bool first = true;
    for (int i = 0; i < ndict; i++) {
        if (!first) emit(g, ", ");
        first = false;
        emit(g, "%s", dict_args[i]);
    }
    for (int i = 0; i < nplans; i++) {
        ArgPlan *p = &plans[i];
        if (!first) emit(g, ", ");
        first = false;
        if (p->conv == 1 || p->conv == 3) {
            if (p->use_temp) emit(g, "&%s", p->temp.name);
            else gen_place_ptr(g, p->node);
        } else if (p->use_temp) {
            emit(g, "%s", p->temp.name);
        } else {
            gen_expr(g, p->node, p->ty);
        }
    }
    emit(g, ")");
    if (any_temp) {
        emit(g, "; ");
        if (ret_convert) temp_activate(g, eresult);
        for (int i = nplans; i-- > 0;) {
            ArgPlan *p = &plans[i];
            if (!p->use_temp) continue;
            if (p->writeback) {
                /* convert mutated temp back into caller place */
                Temp wb = new_temp(g, p->node->ty, true);
                emit(g, "%s = ", wb.name);
                gen_convert_temp(g, p->temp.name, p->ty, p->node->ty, call);
                emit(g, "; ");
                if (p->temp.guard) emit(g, "%s = 0; ", p->temp.guard);
                temp_activate(g, wb);
                if (p->sync_field) {
                    HgNode *obj = hg_node_kid(p->node, 0);
                    char inner[256] = "?"; ty_arg(obj->ty, 0, inner, sizeof inner);
                    Temp sh = new_temp(g, obj->ty, true);
                    emit(g, "%s = ", sh.name);
                    gen_owned(g, obj, obj->ty);
                    emit(g, "; ");
                    temp_activate(g, sh);
                    emit(g, "hg_shared_lock(%s); ", sh.name);
                    const char *dty = declared_field_ty(g, obj->ty, p->node->name);
                    Temp sv = new_temp(g, dty ? dty : p->node->ty, true);
                    emit(g, "%s = ", sv.name);
                    gen_convert_temp(g, wb.name, p->node->ty, dty ? dty : p->node->ty, call);
                    emit(g, "; ");
                    if (wb.guard) emit(g, "%s = 0; ", wb.guard);
                    temp_activate(g, sv);
                    if (is_droppable(g, dty ? dty : p->node->ty))
                        emit(g, "%s(((%s *)hg_shared_data(%s))->%s); ",
                             drop_fn(g, dty ? dty : p->node->ty), c_type(g, inner),
                             sh.name, p->node->name);
                    emit(g, "((%s *)hg_shared_data(%s))->%s = %s; ",
                         c_type(g, inner), sh.name, p->node->name, sv.name);
                    if (sv.guard) emit(g, "%s = 0; ", sv.guard);
                    emit(g, "hg_shared_unlock(%s); ", sh.name);
                    temp_drop_now(g, sh, obj->ty);
                } else {
                    if (is_droppable(g, p->node->ty)) {
                        emit(g, "%s(*(", drop_fn(g, p->node->ty));
                        gen_place_ptr(g, p->node);
                        emit(g, ")); ");
                    }
                    emit(g, "*(");
                    gen_place_ptr(g, p->node);
                    emit(g, ") = %s; ", wb.name);
                    if (wb.guard) emit(g, "%s = 0; ", wb.guard);
                }
            } else if (p->drop_after) {
                temp_drop_now(g, p->temp, p->ty);
            } else if (p->conv == 2 && p->temp.guard) {
                emit(g, "%s = 0; ", p->temp.guard); /* callee owns it now */
            }
        }
        if (!is_void) {
            if (ret_convert) {
                result = new_temp(g, ret_ty, false);
                emit(g, "%s = ", result.name);
                gen_convert_temp(g, eresult.name, erased_ret_ty, ret_ty, call);
                emit(g, "; ");
                if (eresult.guard) emit(g, "%s = 0; ", eresult.guard);
                emit(g, "%s; ", result.name);
            } else {
                emit(g, "%s; ", eresult.name);
            }
        } else emit(g, "0; ");
        emit(g, "})");
    }
    (void)call;
}
static ArgPlan make_plan(Gen *g, HgNode *node, const char *ty, int conv) {
    ArgPlan p = {0};
    p.node = node;
    p.ty = ty ? ty : (node->ty ? node->ty : "?");
    p.conv = conv;
    bool converted = !repr_equal(g, node->ty, p.ty);
    if (conv == 1 || conv == 3) {
        p.sync_field = conv == 1 && is_sync_field(node);
        p.use_temp = !is_place(g, node) || converted || p.sync_field;
        p.writeback = conv == 1 && (p.sync_field ||
                                    (converted && is_place(g, node)));
        p.drop_after = p.use_temp && !p.writeback;
    } else if (conv == 2) {
        p.use_temp = true;
        p.drop_after = false; /* ownership transfers to callee */
    } else {
        /* S5 snapshot clone inserted by ownership pass: borrow arg that
           conflicts with a mut borrow of the same root gets cloned.
           Any rvalue borrow arg is materialized into a temp so call
           arguments evaluate strictly left-to-right (SPEC §4.1);
           inline C argument evaluation order is unspecified. */
        p.use_temp = converted || !is_place(g, node) ||
                     (node->flags & HG_FLAG_AUTOFIX_CLONE) != 0;
        p.drop_after = p.use_temp;
    }
    if (p.use_temp) p.temp = new_temp(g, p.ty, true);
    return p;
}
/* unify pattern (generic) type with actual into subst aux-style map arrays */
static void unify_codegen(Gen *g, const char *pat, const char *actual,
                          char (*names)[64], const char **vals, int *n, int cap) {
    if (!pat || !actual) return;
    if (is_var_ty(g, pat)) {
        for (int i = 0; i < *n; i++) if (strcmp(names[i], pat) == 0) return;
        if (*n < cap) {
            snprintf(names[*n], 64, "%s", pat);
            vals[*n] = actual;
            (*n)++;
        }
        return;
    }
    int na = 0;
    char pa[256], aa[256];
    while (ty_arg(pat, na, pa, sizeof pa) && ty_arg(actual, na, aa, sizeof aa)) {
        unify_codegen(g, hg_arena_strdup(g->arena, pa), hg_arena_strdup(g->arena, aa),
                      names, vals, n, cap);
        na++;
    }
}
static const char *fn_ret_ty(Gen *g, HgNode *fn);
/* Call a declared fn/method: self_node NULL for plain functions.
   impl is the containing impl (generic context) or NULL. */
static void emit_decl_call(Gen *g, HgNode *call, const char *fn_name, HgNode *decl,
                           HgNode *self_node, const char *self_ty, HgNode *impl) {
    ArgPlan plans[24];
    int np = 0;
    int ai = 1;
    /* substitution map: checker aux + impl target unify from receiver */
    char names[16][64]; const char *vals[16]; int nsubst = 0;
    if (impl && self_ty) {
        for (size_t i = 0; i < impl->kids.len; i++) {
            HgNode *k = hg_node_kid(impl, i);
            if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                unify_codegen(g, hg_type_string(g->arena, k), self_ty,
                              names, vals, &nsubst, 16);
        }
    }
    /* dict args for impl + fn generics, in declaration order */
    const char *dict_args[32]; int ndict = 0;
    for (int src = 0; src < 2; src++) {
        HgNode *holder = src == 0 ? impl : decl;
        if (!holder) continue;
        for (size_t i = 0; i < holder->kids.len; i++) {
            HgNode *gv = hg_node_kid(holder, i);
            if (gv->kind != ND_GENERIC) continue;
            const char *concrete = subst_lookup(g, call->aux, gv->name);
            if (!concrete)
                for (int q = 0; q < nsubst; q++)
                    if (strcmp(names[q], gv->name) == 0) concrete = vals[q];
            for (size_t j = 0; j < gv->kids.len && ndict < 32; j++) {
                HgNode *b = hg_node_kid(gv, j);
                if (b->kind != ND_TYPE) continue;
                if (!concrete || is_var_ty(g, concrete))
                    dict_args[ndict++] = arena_printf(g, "dict_%s_%s",
                        concrete ? concrete : gv->name, b->name);
                else
                    dict_args[ndict++] = arena_printf(g, "&%s",
                        dict_trait_name(g, concrete, b->name));
            }
        }
    }
    const char *self_param_ty = self_ty;
    if (impl) {
        for (size_t i = 0; i < impl->kids.len; i++) {
            HgNode *k = hg_node_kid(impl, i);
            if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                self_param_ty = hg_type_string(g->arena, k);
        }
    }
    if (decl) {
        for (size_t i = 0; i < decl->kids.len && np < 24; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind != ND_PARAM) continue;
            int conv = (k->flags & HG_FLAG_MUT) ? 1 : (k->flags & HG_FLAG_TAKE) ? 2 : 0;
            if (k->name && strcmp(k->name, "self") == 0) {
                if (self_node) plans[np++] = make_plan(g, self_node, self_param_ty, conv);
            } else {
                const char *pty = k->kids.len ? hg_type_string(g->arena, hg_node_kid(k, 0)) : "?";
                if (ai < (int)call->kids.len)
                    plans[np++] = make_plan(g, hg_node_kid(call, ai), pty, conv);
                ai++;
            }
        }
    }
    while (ai < (int)call->kids.len && np < 24) {
        HgNode *a = hg_node_kid(call, ai++);
        plans[np++] = make_plan(g, a, a->ty, 0);
    }
    const char *erased_ret = decl ? fn_ret_ty(g, decl) : call->ty;
    if (erased_ret && strcmp(erased_ret, "Self") == 0) erased_ret = self_param_ty;
    emit_call_plans(g, call, fn_name, dict_args, ndict, plans, np, call->ty, erased_ret);
}
static const char *fn_ret_ty(Gen *g, HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "return") == 0)
            return hg_type_string(g->arena, k);
    }
    return "()";
}

/* ---- string interpolation ---- */
static void gen_string_part(Gen *g, HgNode *part) {
    if (part->kids.len) {
        HgNode *e = hg_node_kid(part, 0);
        const char *ety = e->ty ? e->ty : "?";
        const char *fmt = part->aux;
        if (fmt && strcmp(fmt, "?") == 0) {
            if (strcmp(ety, "String") == 0) {
                emit(g, "hg_string_debug("); gen_expr(g, e, NULL); emit(g, ")");
            } else if (strcmp(ety, "char") == 0) {
                emit(g, "hg_string_concat2(hg_string_from_cstr(\"'\"), "
                        "hg_string_concat2(hg_string_from_char(");
                gen_expr(g, e, NULL);
                emit(g, "), hg_string_from_cstr(\"'\"), true, true), true, true)");
            } else if (is_var_ty(g, ety)) {
                emit(g, "hg_box_display("); gen_expr(g, e, NULL); emit(g, ")");
            } else if (hg_decl_lookup(ety) || strncmp(ety, "List<", 5) == 0 ||
                       strncmp(ety, "Map<", 4) == 0 || strncmp(ety, "Set<", 4) == 0 ||
                       strncmp(ety, "Option<", 7) == 0 || strncmp(ety, "Result<", 7) == 0 ||
                       ety[0] == '(') {
                ArgPlan plans[1];
                plans[0] = make_plan(g, e, ety, 0);
                char *fn = arena_printf(g, "hg_debug_%s", mangle(g, repr_ty(g, ety)));
                emit_call_plans(g, part, fn, NULL, 0, plans, 1, "String", "String");
            } else {
                HgNode tmp = *part;
                tmp.aux = NULL;
                gen_string_part(g, &tmp);
            }
            return;
        }
        if (strcmp(ety, "String") == 0 || strcmp(ety, "Bytes") == 0 ||
            strcmp(ety, "PanicError") == 0) {
            if (fmt) {
                emit(g, "hg_string_pad(");
                if (is_place(g, e)) { emit(g, "%s(", clone_fn(g, "String")); gen_expr(g, e, NULL); emit(g, ")"); }
                else gen_expr(g, e, NULL);
                emit(g, ", \"%s\")", fmt);
            } else if (is_place(g, e)) {
                emit(g, "%s(", clone_fn(g, "String")); gen_expr(g, e, NULL); emit(g, ")");
            } else gen_expr(g, e, NULL);
        } else if (strcmp(ety, "f64") == 0 || strcmp(ety, "f32") == 0) {
            emit(g, "hg_string_from_f64("); gen_expr(g, e, NULL);
            emit(g, ", "); if (fmt) emit(g, "\"%s\"", fmt); else emit(g, "NULL");
            emit(g, ")");
        } else if (strcmp(ety, "bool") == 0) {
            if (fmt) emit(g, "hg_string_pad(hg_string_from_bool(");
            else emit(g, "hg_string_from_bool(");
            gen_expr(g, e, NULL);
            if (fmt) emit(g, "), \"%s\")", fmt); else emit(g, ")");
        } else if (strcmp(ety, "char") == 0) {
            if (fmt) emit(g, "hg_string_pad(hg_string_from_char(");
            else emit(g, "hg_string_from_char(");
            gen_expr(g, e, NULL);
            if (fmt) emit(g, "), \"%s\")", fmt); else emit(g, ")");
        } else if (is_int_ty(ety)) {
            bool uns = ety[0] == 'u';
            emit(g, "hg_string_from_%s_fmt(", uns ? "u64" : "i64");
            gen_expr(g, e, NULL);
            emit(g, ", "); if (fmt) emit(g, "\"%s\"", fmt); else emit(g, "NULL");
            emit(g, ")");
        } else if (is_var_ty(g, ety)) {
            emit(g, "hg_box_display(");
            gen_expr(g, e, NULL);
            emit(g, ")");
        } else if (strncmp(ety, "dyn ", 4) == 0) {
            Temp t = new_temp(g, ety, false);
            emit(g, "({ %s = ", t.name);
            gen_expr(g, e, NULL);
            emit(g, "; hg_box_display(%s.data); })", t.name);
        } else if (strncmp(ety, "SendError<", 10) == 0 ||
                   hg_impl_lookup("Display", ety)) {
            Temp t = new_temp(g, ety, true);
            emit(g, "({ %s = ", t.name);
            gen_owned(g, e, ety);
            emit(g, "; ");
            temp_activate(g, t);
            emit(g, "HgString __ds = hg_display_%s(%s); ",
                 mangle(g, repr_ty(g, ety)), t.name);
            temp_drop_now(g, t, ety);
            emit(g, "__ds; })");
        } else {
            unsupported(g, e, "插值 Display（Formatter fmt 未接线）");
            emit(g, "hg_string_new()");
        }
    } else {
        emit(g, "hg_string_from_cstr(\"");
        for (const unsigned char *p = (const unsigned char *)part->name; *p; p++) {
            if (*p == '"' || *p == '\\') emit(g, "\\%c", *p);
            else if (*p == '\n') emit(g, "\\n");
            else if (*p == '\r') emit(g, "\\r");
            else if (*p == '\t') emit(g, "\\t");
            else if (*p < 0x20) emit(g, "\\x%02x", *p);
            else emit(g, "%c", *p);
        }
        emit(g, "\")");
    }
}
static void gen_string_from(Gen *g, HgNode *n, size_t idx) {
    if (idx + 1 >= n->kids.len) { gen_string_part(g, hg_node_kid(n, idx)); return; }
    /* Sequence parts left-to-right: nested concat2(a, rest) would leave
       evaluation order to C (gcc evaluates right first), reversing side
       effects in interpolation holes. */
    Temp acc = new_temp(g, "String", true);
    emit(g, "({ %s = hg_string_new(); ", acc.name);
    temp_activate(g, acc);
    for (size_t i = idx; i < n->kids.len; i++) {
        Temp part = new_temp(g, "String", true);
        emit(g, "%s = ", part.name);
        gen_string_part(g, hg_node_kid(n, i));
        emit(g, "; ");
        temp_activate(g, part);
        emit(g, "%s = hg_string_concat2(%s, %s, true, true); ",
             acc.name, acc.name, part.name);
        if (part.guard) emit(g, "%s = 0; ", part.guard);
    }
    if (acc.guard) emit(g, "%s = 0; ", acc.guard);
    emit(g, "%s; })", acc.name);
}

/* ---- method / module calls ---- */
static bool is_module_name(const char *name) {
    static const char *mods[] = {"io","fs","task","chan","sync","time","process",
        "Shared","SyncShared","String","Bytes","List","Map","Set","BufWriter",
        "Duration","Instant","Output",
        "Channel","File","Mutex","RwLock","AtomicI64","AtomicU64","AtomicBool",
        "mem","CString","CStr","CBox",NULL};
    for (int i = 0; mods[i]; i++) if (strcmp(name, mods[i]) == 0) return true;
    /* associated-function receiver: user struct/enum type name */
    HgNode *d = hg_decl_lookup(name);
    return d && (d->kind == ND_STRUCT || d->kind == ND_ENUM);
}

/* subst Self -> self_ty in a type string */
static const char *subst_self(Gen *g, const char *ty, const char *self_ty) {
    if (!ty) return ty;
    /* Self.Item -> associated type binding of the concrete impl */
    if (strstr(ty, "Self.Item") && self_ty && strcmp(self_ty, "Box") != 0) {
        char base[128]; hg_type_base(self_ty, base, sizeof base);
        const char *item = NULL;
        if (strcmp(base, "Chars") == 0) item = "char";
        HgNode *impl = hg_impl_lookup("Iterator", base);
        if (impl) for (size_t i = 0; i < impl->kids.len; i++) {
            HgNode *k = hg_node_kid(impl, i);
            if (k->kind == ND_TYPE_ALIAS && strcmp(k->name, "Item") == 0 &&
                k->kids.len)
                item = hg_type_string(g->arena, hg_node_kid(k, 0));
        }
        if (item) {
            char buf[1024]; size_t j = 0;
            for (size_t i = 0; ty[i] && j + 1 < sizeof buf;) {
                if (strncmp(ty + i, "Self.Item", 9) == 0) {
                    size_t nn = strlen(item);
                    if (j + nn >= sizeof buf) break;
                    memcpy(buf + j, item, nn); j += nn; i += 9;
                } else buf[j++] = ty[i++];
            }
            buf[j] = 0;
            ty = hg_arena_strdup(g->arena, buf);
        }
    }
    char buf[1024]; size_t j = 0;
    for (size_t i = 0; ty[i] && j + 1 < sizeof buf;) {
        if (isalpha((unsigned char)ty[i]) || ty[i] == '_') {
            char ident[128]; size_t k = 0;
            while ((isalnum((unsigned char)ty[i]) || ty[i] == '_') && k + 1 < sizeof ident)
                ident[k++] = ty[i++];
            ident[k] = 0;
            const char *use = strcmp(ident, "Self") == 0 ? self_ty : ident;
            size_t nn = strlen(use);
            if (j + nn >= sizeof buf) break;
            memcpy(buf + j, use, nn); j += nn;
        } else buf[j++] = ty[i++];
    }
    buf[j] = 0;
    return hg_arena_strdup(g->arena, buf);
}
/* Dispatch trait method on generic var (dict param) or dyn (fat pointer).
   obj is receiver node; recv_ty is var name or "dyn Trait". */
static bool gen_trait_dispatch(Gen *g, HgNode *n, HgNode *obj, const char *recv_ty,
                               const char *trait, const char *method) {
    TraitMethod tms[32];
    int nt = trait_methods(g, trait, tms, 32);
    int idx = -1;
    for (int i = 0; i < nt; i++) if (strcmp(tms[i].name, method) == 0) idx = i;
    if (idx < 0) return false;
    TraitMethod *tm = &tms[idx];
    bool is_dyn = strncmp(recv_ty, "dyn ", 4) == 0;
    const char *self_ty = is_dyn ? "Box" : recv_ty;
    const char *erased_ret = subst_self(g, tm->ret, self_ty);
    /* thunk return: Self on dyn returns Box, wrapped back into dyn */
    bool wrap_dyn = is_dyn && strcmp(tm->ret, "Self") == 0;
    const char *thunk_ret = wrap_dyn ? "void *" : c_type(g, erased_ret);
    bool is_void = strcmp(erased_ret, "()") == 0;

    ArgPlan plans[16]; int np = 0;
    for (int i = 0; i < tm->nparams && i + 1 < (int)n->kids.len; i++) {
        const char *pty = subst_self(g, tm->params[i], self_ty);
        plans[np++] = make_plan(g, hg_node_kid(n, i + 1), pty, tm->param_convs[i]);
    }
    Temp recv = new_temp(g, recv_ty, tm->self_conv == 2 || (is_dyn && tm->self_conv == 1));
    Temp result = new_temp(g, is_void ? "i64" : (wrap_dyn ? "void *" : erased_ret), false);
    emit(g, "({ %s = ", recv.name);
    if (tm->self_conv == 2 || (is_dyn && tm->self_conv == 1))
        gen_convert_owned(g, obj, recv_ty);
    else
        gen_expr(g, obj, recv_ty);
    emit(g, "; ");
    temp_activate(g, recv);
    for (int i = 0; i < np; i++) {
        ArgPlan *pl = &plans[i];
        if (!pl->use_temp) continue;
        emit(g, "%s = ", pl->temp.name);
        if (pl->conv == 2 && !(pl->node->flags & HG_FLAG_AUTOFIX_CLONE) &&
            pl->node->kind == ND_PATH && repr_equal(g, pl->node->ty, pl->ty))
            gen_expr(g, pl->node, pl->ty);
        else
            gen_convert_owned(g, pl->node, pl->ty);
        emit(g, "; ");
        temp_activate(g, pl->temp);
        if (pl->conv == 2 && !(pl->node->flags & HG_FLAG_AUTOFIX_CLONE))
            mark_moved(g, pl->node);
    }
    if (!is_void) emit(g, "%s = ", result.name);
    /* cast thunk */
    emit(g, "((%s (*)(", thunk_ret);
    emit(g, "%s", tm->self_conv == 1 ? "void **" : "void *");
    for (int i = 0; i < tm->nparams; i++) {
        const char *pty = subst_self(g, tm->params[i], self_ty);
        emit(g, ", %s%s", c_type(g, pty), tm->param_convs[i] == 1 ? " *" : "");
    }
    emit(g, "))");
    if (is_dyn) emit(g, "%s.dict->methods[%d]", recv.name, idx);
    else emit(g, "dict_%s_%s->methods[%d]", recv_ty, trait, idx);
    emit(g, ")(");
    if (tm->self_conv == 1) {
        if (is_dyn) emit(g, "&%s.data", recv.name);
        else if (is_place(g, obj)) gen_place_ptr(g, obj);
        else emit(g, "&%s", recv.name);
    } else if (is_dyn) {
        emit(g, "%s.data", recv.name);
    } else {
        emit(g, "%s", recv.name);
    }
    for (int i = 0; i < np; i++) {
        ArgPlan *pl = &plans[i];
        emit(g, ", ");
        if (pl->conv == 1) {
            if (pl->use_temp) emit(g, "&%s", pl->temp.name);
            else gen_place_ptr(g, pl->node);
        } else if (pl->use_temp) emit(g, "%s", pl->temp.name);
        else gen_expr(g, pl->node, pl->ty);
    }
    emit(g, "); ");
    for (int i = np; i-- > 0;) {
        if (plans[i].use_temp && plans[i].drop_after)
            temp_drop_now(g, plans[i].temp, plans[i].ty);
        else if (plans[i].use_temp && plans[i].conv == 2 && plans[i].temp.guard)
            emit(g, "%s = 0; ", plans[i].temp.guard);
    }
    if (tm->self_conv == 1 && is_dyn && is_place(g, obj)) {
        /* write back possibly-replaced box */
        emit(g, "hg_dyn_drop(*(");
        gen_place_ptr(g, obj);
        emit(g, ")); *(");
        gen_place_ptr(g, obj);
        emit(g, ") = %s; ", recv.name);
        if (recv.guard) emit(g, "%s = 0; ", recv.guard);
    } else if (tm->self_conv == 2) {
        if (recv.guard) emit(g, "%s = 0; ", recv.guard);
    } else {
        temp_drop_now(g, recv, recv_ty);
    }
    if (is_void) emit(g, "0; })");
    else if (wrap_dyn) {
        Temp out = new_temp(g, recv_ty, false);
        emit(g, "%s.data = %s; %s.dict = %s.dict; %s; })",
             out.name, result.name, out.name, recv.name, out.name);
    } else if (!repr_equal(g, erased_ret, n->ty)) {
        Temp out = new_temp(g, n->ty, false);
        emit(g, "%s = ", out.name);
        gen_convert_temp(g, result.name, erased_ret, n->ty, n);
        emit(g, "; %s; })", out.name);
    } else {
        emit(g, "%s; })", result.name);
    }
    return true;
}

static void gen_closure_create(Gen *g, HgNode *n);
static void emit_closure_call(Gen *g, HgNode *n, HgNode *callee, const char *fn_ty);
/* kind: 0 Mutex.with_lock 1 RwLock.with_read 2 RwLock.with_write
   3 guard.with (mut) 4 RwReadGuard.with */
static void emit_with_lock(Gen *g, HgNode *n, HgNode *obj, const char *recv_ty,
                           int kind, const char *elem);

/* ---- concurrency calls (S7, SPEC §9) ---- */
static void emit_spawn_call(Gen *g, HgNode *n, HgNode *scope_obj) {
    HgNode *closure = hg_node_kid(n, 1);
    Temp ct = new_temp(g, closure->ty, true);
    Temp r = new_temp(g, n->ty, false);
    emit(g, "({ %s = ", ct.name);
    gen_owned(g, closure, closure->ty);
    emit(g, "; ");
    temp_activate(g, ct);
    if (scope_obj) {
        Temp st = new_temp(g, "Scope", true);
        emit(g, "%s = ", st.name);
        gen_owned(g, scope_obj, "Scope");
        emit(g, "; ");
        temp_activate(g, st);
        emit(g, "%s = hg_scope_spawn(%s, %s); ", r.name, st.name, ct.name);
        temp_drop_now(g, st, "Scope");
    } else {
        emit(g, "%s = hg_task_spawn(%s); ", r.name, ct.name);
    }
    if (ct.guard) emit(g, "%s = 0; ", ct.guard);
    emit(g, "%s; })", r.name);
}
static void emit_scope_call(Gen *g, HgNode *n) {
    HgNode *closure = hg_node_kid(n, 1);
    bool is_void = !n->ty || strcmp(n->ty, "()") == 0;
    Temp scope = new_temp(g, "Scope", false);
    Temp ct = new_temp(g, closure->ty, true);
    Temp box = new_temp(g, "Box", true);
    Temp rb = new_temp(g, "Box", true);
    Temp r = new_temp(g, is_void ? "i64" : n->ty, false);
    char *info = arena_printf(g, "__info%d", g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "HgPanicInfo %s;\n", info));
    /* body panic: join children, drop scope, original panic propagates */
    char *join_guard = register_cleanup(g, arena_printf(g,
        "{ HgPanicInfo __pi; hg_scope_join_all(%s, &__pi); hg_scope_drop(%s); }",
        scope.name, scope.name));
    emit(g, "({ %s = hg_scope_new(); %s = 1; ", scope.name, join_guard);
    emit(g, "%s = ", ct.name);
    gen_owned(g, closure, closure->ty);
    emit(g, "; ");
    temp_activate(g, ct);
    emit(g, "%s = hg_box_new_move(&%s, &%s); ", box.name,
         dict_type_name(g, "Scope"), scope.name);
    temp_activate(g, box);
    /* the box holds its own scope reference; join/drop below use ours.
       Re-retain so box release and our drop balance. */
    emit(g, "hg_scope_clone(%s); ", scope.name);
    emit(g, "%s = ((void *(*)(void *, void *))%s.fn)(%s.env, %s); ",
         rb.name, ct.name, ct.name, box.name);
    temp_activate(g, rb);
    temp_drop_now(g, box, "Box");
    temp_drop_now(g, ct, closure->ty);
    if (!is_void) {
        emit(g, "%s = ", r.name);
        if (is_droppable(g, n->ty))
            emit(g, "%s(*(%s *)hg_box_data(%s))", clone_fn(g, n->ty),
                 c_type(g, n->ty), rb.name);
        else
            emit(g, "*(%s *)hg_box_data(%s)", c_type(g, n->ty), rb.name);
        emit(g, "; ");
    }
    temp_drop_now(g, rb, "Box");
    emit(g, "if (!hg_scope_join_all(%s, &%s)) { %s = 0; hg_scope_drop(%s); "
            "hg_panic_raise_info(&%s); } ",
         scope.name, info, join_guard, scope.name, info);
    emit(g, "%s = 0; hg_scope_drop(%s); %s; })",
         join_guard, scope.name, is_void ? "0" : r.name);
}
static void emit_channel_new(Gen *g, HgNode *n, const char *elem, bool bounded) {
    Temp r = new_temp(g, n->ty, false);
    Temp tx = new_temp(g, "Box", false);
    Temp rx = new_temp(g, "Box", false);
    char *df = drop_elem_fn(g, elem);
    emit(g, "({ hg_channel_new(sizeof(%s), %s, ", c_type(g, elem), df ? df : "NULL");
    if (bounded && n->kids.len > 1) {
        emit(g, "(size_t)(");
        gen_expr(g, hg_node_kid(n, 1), "usize");
        emit(g, ")");
    } else emit(g, "0");
    emit(g, ", &%s, &%s); %s.v0 = %s; %s.v1 = %s; %s; })",
         tx.name, rx.name, r.name, tx.name, r.name, rx.name, r.name);
}
static void emit_send_call(Gen *g, HgNode *n, HgNode *obj, const char *recv_ty, bool try_) {
    char elem[256] = "i64"; ty_arg(recv_ty, 0, elem, sizeof elem);
    HgNode *val = hg_node_kid(n, 1);
    Temp st = new_temp(g, recv_ty, true);
    Temp vt = new_temp(g, elem, true);
    Temp r = new_temp(g, n->ty, false);
    char *state = arena_printf(g, "__st%d", g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "int %s = 0;\n", state));
    emit(g, "({ %s = ", st.name);
    gen_owned(g, obj, recv_ty);
    emit(g, "; ");
    temp_activate(g, st);
    emit(g, "%s = ", vt.name);
    gen_take_into(g, val, elem);
    emit(g, "; ");
    temp_activate(g, vt);
    if (val->flags & HG_FLAG_SYNC_UPGRADE)
        emit(g, "hg_shared_upgrade_sync(%s); ", vt.name);
    if (try_)
        emit(g, "if (hg_channel_try_send(%s, &%s, &%s)) ", st.name, vt.name, state);
    else
        emit(g, "if (hg_channel_send(%s, &%s)) ", st.name, vt.name);
    emit(g, "{ %s.tag = 1; %s.ok = 0; ", r.name, r.name);
    if (vt.guard) emit(g, "%s = 0; ", vt.guard);
    emit(g, "} else { %s.tag = 0; %s.err = %s; ", r.name, r.name, vt.name);
    if (vt.guard) emit(g, "%s = 0; ", vt.guard);
    emit(g, "} ");
    temp_drop_now(g, st, recv_ty);
    emit(g, "%s; })", r.name);
}
static void emit_recv_call(Gen *g, HgNode *n, HgNode *obj, const char *recv_ty, bool try_) {
    char elem[256] = "i64"; ty_arg(recv_ty, 0, elem, sizeof elem);
    Temp rt = new_temp(g, recv_ty, true);
    Temp vt = new_temp(g, elem, true);
    Temp r = new_temp(g, n->ty, false);
    char *state = arena_printf(g, "__st%d", g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "int %s = 0;\n", state));
    emit(g, "({ %s = ", rt.name);
    gen_owned(g, obj, recv_ty);
    emit(g, "; ");
    temp_activate(g, rt);
    if (try_) {
        /* Result<Option<T>,()>: Ok(Some v) / Ok(None)=closed / Err=empty */
        emit(g, "if (hg_channel_try_recv(%s, &%s, &%s)) { "
                "%s.tag = 1; %s.ok.tag = 1; %s.ok.val = %s; ",
             rt.name, vt.name, state, r.name, r.name, r.name, vt.name);
        emit(g, "} else if (%s == 2) { %s.tag = 1; %s.ok.tag = 0; } "
                "else { %s.tag = 0; %s.err = 0; } ",
             state, r.name, r.name, r.name, r.name);
    } else {
        emit(g, "if (hg_channel_recv(%s, &%s)) { %s.tag = 1; %s.val = %s; } "
                "else { %s.tag = 0; } ",
             rt.name, vt.name, r.name, r.name, vt.name, r.name);
    }
    temp_drop_now(g, rt, recv_ty);
    emit(g, "%s; })", r.name);
}
static void emit_join_call(Gen *g, HgNode *n, HgNode *obj, const char *recv_ty) {
    char inner[256] = "()"; ty_arg(recv_ty, 0, inner, sizeof inner);
    Temp ht = new_temp(g, recv_ty, true);
    Temp r = new_temp(g, n->ty, false);
    char *box = arena_printf(g, "__jb%d", g->tmp_counter++);
    char *info = arena_printf(g, "__info%d", g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "void *%s = NULL;\n", box));
    hg_vec_push(&g->decls, arena_printf(g, "HgPanicInfo %s;\n", info));
    emit(g, "({ %s = ", ht.name);
    gen_take_into(g, obj, recv_ty);
    emit(g, "; ");
    temp_activate(g, ht);
    emit(g, "if (hg_join_wait(%s, &%s, &%s)) { %s.tag = 1; ",
         ht.name, box, info, r.name);
    if (ht.guard) emit(g, "%s = 0; ", ht.guard);
    if (strcmp(inner, "()") == 0) {
        emit(g, "%s.ok = 0; ", r.name);
    } else {
        emit(g, "%s.ok = ", r.name);
        if (is_droppable(g, inner))
            emit(g, "%s(*(%s *)hg_box_data(%s))", clone_fn(g, inner),
                 c_type(g, inner), box);
        else
            emit(g, "*(%s *)hg_box_data(%s)", c_type(g, inner), box);
        emit(g, "; ");
    }
    emit(g, "if (%s) hg_box_release(%s); } else { %s.tag = 0; "
            "%s.err = hg_string_from_cstr(%s.msg); ",
         box, box, r.name, r.name, info);
    if (ht.guard) emit(g, "%s = 0; ", ht.guard);
    emit(g, "} %s; })", r.name);
}
/* SPEC §9.3 method surface: Mutex.lock / RwLock.read/write guards,
   guard get/set, Atomic load/store/swap/compare_exchange/fetch_*.
   Receiver may wrap the handle in Shared/SyncShared. Returns false
   when the method is not part of this surface. */
static bool emit_sync_method(Gen *g, HgNode *n, HgNode *obj,
                             const char *recv_ty, const char *method) {
    char base[128]; hg_type_base(recv_ty, base, sizeof base);
    char eff_base[128]; snprintf(eff_base, sizeof eff_base, "%s", base);
    char eff_ty[300]; snprintf(eff_ty, sizeof eff_ty, "%s", recv_ty);
    bool wrapped = strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0;
    if (wrapped) {
        char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
        hg_type_base(inner, eff_base, sizeof eff_base);
        snprintf(eff_ty, sizeof eff_ty, "%s", inner);
    }
    bool is_guard = strcmp(base, "MutexGuard") == 0 ||
                    strcmp(base, "RwReadGuard") == 0 ||
                    strcmp(base, "RwWriteGuard") == 0;
    bool is_atomic = strcmp(eff_base, "AtomicI64") == 0 ||
                     strcmp(eff_base, "AtomicU64") == 0 ||
                     strcmp(eff_base, "AtomicBool") == 0;
    bool handle = (strcmp(eff_base, "Mutex") == 0 && strcmp(method, "lock") == 0) ||
                  (strcmp(eff_base, "RwLock") == 0 &&
                   (strcmp(method, "read") == 0 || strcmp(method, "write") == 0)) ||
                  (is_guard && (strcmp(method, "get") == 0 ||
                                strcmp(method, "set") == 0 ||
                                strcmp(method, "drop") == 0)) ||
                  (is_atomic && (strcmp(method, "load") == 0 ||
                                 strcmp(method, "store") == 0 ||
                                 strcmp(method, "swap") == 0 ||
                                 strcmp(method, "compare_exchange") == 0 ||
                                 strncmp(method, "fetch_", 6) == 0));
    if (!handle) return false;
    const char *clone_h = is_guard ? "hg_guard_clone"
        : strcmp(eff_base, "Mutex") == 0 ? "hg_mutex_clone"
        : strcmp(eff_base, "RwLock") == 0 ? "hg_rwlock_clone" : "hg_atomic_clone";
    const char *drop_h = is_guard ? "hg_guard_drop"
        : strcmp(eff_base, "Mutex") == 0 ? "hg_mutex_drop"
        : strcmp(eff_base, "RwLock") == 0 ? "hg_rwlock_drop" : "hg_atomic_drop";
    Temp ht = new_temp(g, "Box", true);
    emit(g, "({ ");
    if (wrapped && !is_guard) {
        Temp sh = new_temp(g, recv_ty, true);
        emit(g, "%s = ", sh.name);
        gen_owned(g, obj, recv_ty);
        emit(g, "; ");
        temp_activate(g, sh);
        emit(g, "hg_shared_lock(%s); %s = %s(*(void **)hg_shared_data(%s)); "
                "hg_shared_unlock(%s); ", sh.name, ht.name, clone_h, sh.name, sh.name);
        temp_drop_now(g, sh, recv_ty);
    } else {
        emit(g, "%s = ", ht.name);
        if (is_guard && strcmp(method, "drop") == 0) gen_take_into(g, obj, recv_ty);
        else gen_owned(g, obj, recv_ty);
        emit(g, "; ");
    }
    char *ht_guard = register_cleanup(g, arena_printf(g, "%s(%s);", drop_h, ht.name));
    emit(g, "%s = 1; ", ht_guard);
    /* evaluate arguments left-to-right into temps */
    const char *vt = is_atomic
        ? (strcmp(eff_base, "AtomicI64") == 0 ? "i64"
           : strcmp(eff_base, "AtomicU64") == 0 ? "u64" : "bool")
        : NULL;
    char elem[256] = "?";
    if (is_guard) ty_arg(recv_ty, 0, elem, sizeof elem);
    Temp at[2]; int nat = 0;
    for (size_t i = 1; i < n->kids.len && nat < 2; i++) {
        HgNode *a = hg_node_kid(n, i);
        const char *aty = is_guard ? elem : vt;
        at[nat] = new_temp(g, aty, true);
        emit(g, "%s = ", at[nat].name);
        if (is_guard && strcmp(method, "set") == 0) gen_take_into(g, a, aty);
        else gen_expr(g, a, aty);
        emit(g, "; ");
        temp_activate(g, at[nat]);
        nat++;
    }
    bool is_void = !n->ty || strcmp(n->ty, "()") == 0;
    Temp r = new_temp(g, is_void ? "i64" : n->ty, false);
    if (strcmp(eff_base, "Mutex") == 0 && strcmp(method, "lock") == 0) {
        emit(g, "%s = hg_mutex_lock_guard(%s); ", r.name, ht.name);
    } else if (strcmp(eff_base, "RwLock") == 0 &&
               (strcmp(method, "read") == 0 || strcmp(method, "write") == 0)) {
        emit(g, "%s = hg_rwlock_%s_guard(%s); ", r.name,
             strcmp(method, "read") == 0 ? "read" : "write", ht.name);
    } else if (is_guard && strcmp(method, "get") == 0) {
        emit(g, "%s = ", r.name);
        if (is_droppable(g, elem))
            emit(g, "%s(*(%s *)hg_guard_data(%s)); ", clone_fn(g, elem),
                 c_type(g, elem), ht.name);
        else
            emit(g, "*(%s *)hg_guard_data(%s); ", c_type(g, elem), ht.name);
    } else if (is_guard && strcmp(method, "set") == 0) {
        if (is_droppable(g, elem))
            emit(g, "%s(*(%s *)hg_guard_data(%s)); ", drop_fn(g, elem),
                 c_type(g, elem), ht.name);
        emit(g, "*(%s *)hg_guard_data(%s) = %s; ", c_type(g, elem), ht.name,
             at[0].name);
        if (at[0].guard) emit(g, "%s = 0; ", at[0].guard);
    } else if (is_atomic) {
        const char *sfx = strcmp(vt, "i64") == 0 ? "i64"
            : strcmp(vt, "u64") == 0 ? "u64" : "bool";
        if (strcmp(method, "load") == 0) {
            emit(g, "%s = hg_atomic_load_%s(%s); ", r.name, sfx, ht.name);
        } else if (strcmp(method, "store") == 0) {
            emit(g, "hg_atomic_store_%s(%s, %s); ", sfx, ht.name, at[0].name);
        } else if (strcmp(method, "swap") == 0) {
            emit(g, "%s = hg_atomic_swap_%s(%s, %s); ", r.name, sfx, ht.name,
                 at[0].name);
        } else if (strcmp(method, "compare_exchange") == 0) {
            Temp prev = new_temp(g, vt, false);
            emit(g, "if (hg_atomic_cas_%s(%s, %s, %s, &%s)) "
                    "{ %s.tag = 1; %s.ok = %s; } "
                    "else { %s.tag = 0; %s.err = %s; } ",
                 sfx, ht.name, at[0].name, at[1].name, prev.name,
                 r.name, r.name, prev.name, r.name, r.name, prev.name);
        } else if (strcmp(method, "fetch_add") == 0 ||
                   strcmp(method, "fetch_sub") == 0) {
            emit(g, "%s = hg_atomic_%s_%s(%s, %s, \"%s\", %d, %d); ",
                 r.name, method, sfx, ht.name, at[0].name,
                 n->span.file, n->span.line, n->span.col);
        } else { /* fetch_and/or/xor (bool) */
            emit(g, "%s = hg_atomic_%s_bool(%s, %s); ", r.name, method,
                 ht.name, at[0].name);
        }
    }
    emit(g, "%s = 0; %s(%s); %s; })", ht_guard, drop_h, ht.name,
         is_void ? "0" : r.name);
    return true;
}
/* ---- Map/Set + Option/Result.map (SPEC §12.3) ----
   Map<K,V> is an HgList of boxed (K,V) tuples, Set<T> an HgList of
   boxed T; lookup is a linear Eq scan (insertion order preserved,
   Eq/Debug are order-sensitive). Hash is not used in v0.1. */
static void emit_eq_expr(Gen *g, const char *ty, const char *a, const char *b) {
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0)
        emit(g, "hg_string_eq(%s, %s)", a, b);
    else if (is_int_ty(ty) || strcmp(ty, "f64") == 0 || strcmp(ty, "f32") == 0 || strcmp(ty, "bool") == 0 ||
             strcmp(ty, "char") == 0)
        emit(g, "(%s == %s)", a, b);
    else
        emit(g, "hg_eq_%s(%s, %s)", mangle(g, repr_ty(g, ty)), a, b);
}
static bool emit_map_set_method(Gen *g, HgNode *n, HgNode *obj,
                                const char *recv_ty, const char *method) {
    char base[128]; hg_type_base(recv_ty, base, sizeof base);
    bool is_map = strcmp(base, "Map") == 0;
    if (!is_map && strcmp(base, "Set") != 0) return false;
    if (strcmp(method, "get") != 0 && strcmp(method, "insert") != 0 &&
        strcmp(method, "remove") != 0 && strcmp(method, "contains") != 0)
        return false;
    if (strcmp(method, "get") == 0 && !is_map) return false;
    char kty[256] = "?", vty[256] = "?";
    ty_arg(recv_ty, 0, kty, sizeof kty);
    if (is_map) ty_arg(recv_ty, 1, vty, sizeof vty);
    char pair_ty[600];
    snprintf(pair_ty, sizeof pair_ty, "(%s,%s)", kty, vty);
    const char *elem_ty = is_map ? pair_ty : kty;
    bool mut = strcmp(method, "insert") == 0 || strcmp(method, "remove") == 0;
    HgNode *key_arg = hg_node_kid(n, 1);
    Temp kt = new_temp(g, kty, true);
    Temp idx = new_temp(g, "usize", false);
    Temp found = new_temp(g, "bool", false);
    emit(g, "({ %s = ", kt.name);
    if (mut) gen_take_into(g, key_arg, kty);
    else gen_owned(g, key_arg, kty);
    emit(g, "; ");
    temp_activate(g, kt);
    Temp mt = new_temp(g, recv_ty, true);
    if (mut) {
        /* place pointer in a Box temp; ensure unique before mutating */
        emit(g, "HgList *__mp = ");
        gen_place_ptr(g, obj);
        emit(g, "; hg_list_ensure_unique(__mp); %s = *__mp; ", mt.name);
    } else {
        emit(g, "%s = ", mt.name);
        gen_owned(g, obj, recv_ty);
        emit(g, "; ");
    }
    temp_activate(g, mt);
    emit(g, "%s = false; for (%s = 0; %s < hg_list_len(%s); %s++) { ",
         found.name, idx.name, idx.name, mt.name, idx.name);
    emit(g, "if (");
    {
        char access[512];
        snprintf(access, sizeof access, "(*(%s *)hg_list_get(%s, %s))%s",
                 c_type(g, elem_ty), mt.name, idx.name, is_map ? ".v0" : "");
        emit_eq_expr(g, kty, access, kt.name);
    }
    emit(g, ") { %s = true; break; } } ", found.name);
    if (strcmp(method, "contains") == 0) {
        temp_drop_now(g, kt, kty);
        temp_drop_now(g, mt, recv_ty);
        emit(g, "%s; })", found.name);
        return true;
    }
    if (strcmp(method, "get") == 0) {
        Temp r = new_temp(g, n->ty, false);
        emit(g, "%s = (%s){ .tag = 0 }; ", r.name, c_type(g, n->ty));
        emit(g, "if (%s) { %s.tag = 1; %s.val = ", found.name, r.name, r.name);
        if (is_droppable(g, vty))
            emit(g, "%s((*(%s *)hg_list_get(%s, %s)).v1)",
                 clone_fn(g, vty), c_type(g, pair_ty), mt.name, idx.name);
        else
            emit(g, "((*(%s *)hg_list_get(%s, %s)).v1)",
                 c_type(g, pair_ty), mt.name, idx.name);
        emit(g, "; } ");
        temp_drop_now(g, kt, kty);
        temp_drop_now(g, mt, recv_ty);
        emit(g, "%s; })", r.name);
        return true;
    }
    if (strcmp(method, "remove") == 0) {
        if (is_map) {
            Temp r = new_temp(g, n->ty, false);
            emit(g, "%s = (%s){ .tag = 0 }; ", r.name, c_type(g, n->ty));
            emit(g, "if (%s) { %s *__pair = (%s *)hg_list_get(%s, %s); ",
                 found.name, c_type(g, pair_ty), c_type(g, pair_ty), mt.name, idx.name);
            if (is_droppable(g, kty))
                emit(g, "%s(__pair->v0); ", drop_fn(g, kty));
            emit(g, "%s.tag = 1; %s.val = __pair->v1; ", r.name, r.name);
            emit(g, "hg_list_remove_at(__mp, %s); } ", idx.name);
            temp_drop_now(g, kt, kty);
            if (mt.guard) emit(g, "%s = 0; ", mt.guard);
            emit(g, "%s; })", r.name);
        } else {
            emit(g, "if (%s) { ", found.name);
            if (is_droppable(g, kty))
                emit(g, "%s(*(%s *)hg_list_get(%s, %s)); ",
                     drop_fn(g, kty), c_type(g, kty), mt.name, idx.name);
            emit(g, "hg_list_remove_at(__mp, %s); } ", idx.name);
            temp_drop_now(g, kt, kty);
            if (mt.guard) emit(g, "%s = 0; ", mt.guard);
            emit(g, "%s; })", found.name);
        }
        return true;
    }
    /* insert */
    if (!is_map) {
        emit(g, "if (%s) { ", found.name);
        temp_drop_now(g, kt, kty);
        emit(g, "} else { hg_list_push_copy(__mp, &%s, sizeof %s); ", kt.name, kt.name);
        if (kt.guard) emit(g, "%s = 0; ", kt.guard);
        emit(g, "} ");
        if (mt.guard) emit(g, "%s = 0; ", mt.guard);
        emit(g, "(!%s); })", found.name);
        return true;
    }
    {
        HgNode *val_arg = hg_node_kid(n, 2);
        Temp vt = new_temp(g, vty, true);
        Temp r = new_temp(g, n->ty, false);
        emit(g, "%s = ", vt.name);
        gen_take_into(g, val_arg, vty);
        emit(g, "; ");
        temp_activate(g, vt);
        emit(g, "%s = (%s){ .tag = 0 }; ", r.name, c_type(g, n->ty));
        emit(g, "if (%s) { %s *__pair = (%s *)hg_list_get(%s, %s); ",
             found.name, c_type(g, pair_ty), c_type(g, pair_ty), mt.name, idx.name);
        emit(g, "%s.tag = 1; %s.val = __pair->v1; __pair->v1 = %s; ",
             r.name, r.name, vt.name);
        if (vt.guard) emit(g, "%s = 0; ", vt.guard);
        temp_drop_now(g, kt, kty);
        emit(g, "} else { %s __pair = { %s, %s }; ", c_type(g, pair_ty), kt.name, vt.name);
        emit(g, "hg_list_push_copy(__mp, &__pair, sizeof __pair); ");
        if (kt.guard) emit(g, "%s = 0; ", kt.guard);
        if (vt.guard) emit(g, "%s = 0; ", vt.guard);
        emit(g, "} ");
        if (mt.guard) emit(g, "%s = 0; ", mt.guard);
        emit(g, "%s; })", r.name);
        return true;
    }
}
/* Option<T>.map(f) / Result<T,E>.map(f): closure called only on
   Some/Ok; Err/None payload transfers unchanged (SPEC §12.3). */
static bool emit_map_method(Gen *g, HgNode *n, HgNode *obj,
                            const char *recv_ty, const char *method) {
    char base[128]; hg_type_base(recv_ty, base, sizeof base);
    bool is_result = strcmp(base, "Result") == 0;
    if (strcmp(method, "map") != 0 ||
        (!is_result && strcmp(base, "Option") != 0)) return false;
    char inner[256] = "?";
    ty_arg(recv_ty, 0, inner, sizeof inner);
    HgNode *closure = hg_node_kid(n, 1);
    Temp t = new_temp(g, recv_ty, true);
    Temp r = new_temp(g, n->ty, false);
    emit(g, "({ %s = ", t.name);
    gen_take_into(g, obj, recv_ty);
    emit(g, "; ");
    temp_activate(g, t);
    emit(g, "if (%s.tag == 1) { ", t.name);
    Temp vt = new_temp(g, inner, true);
    emit(g, "%s = %s.%s; ", vt.name, t.name, is_result ? "ok" : "val");
    temp_activate(g, vt);
    if (t.guard) emit(g, "%s = 0; ", t.guard);
    char out_inner[256] = "?";
    ty_arg(n->ty, 0, out_inner, sizeof out_inner);
    HgNode fake = {0};
    fake.kind = ND_CALL; fake.ty = hg_arena_strdup(g->arena, out_inner);
    fake.span = n->span;
    HgNode argpath = {0};
    argpath.kind = ND_PATH; argpath.name = vt.name;
    argpath.ty = hg_arena_strdup(g->arena, inner);
    argpath.span = n->span;
    Binding *vb = register_binding(g, vt.name, inner, false, false, false);
    vb->cname = vt.name;
    hg_vec_push(&fake.kids, closure);
    hg_vec_push(&fake.kids, &argpath);
    emit(g, "%s.tag = 1; %s.%s = ", r.name, r.name, is_result ? "ok" : "val");
    emit_closure_call(g, &fake, closure, closure->ty);
    emit(g, "; ");
    temp_drop_now(g, vt, inner); /* no-op if closure took it */
    hg_vec_free(&fake.kids);
    emit(g, "} else { %s.tag = 0; ", r.name);
    if (is_result) emit(g, "%s.err = %s.err; ", r.name, t.name);
    if (t.guard) emit(g, "%s = 0; ", t.guard);
    emit(g, "} %s; })", r.name);
    return true;
}
static void gen_call(Gen *g, HgNode *n, const char *expected) {
    HgNode *callee = hg_node_kid(n, 0);
    (void)expected;
    /* mem.alloc<T>(n) */
    if (callee->kind == ND_FIELD_ACCESS && callee->kids.len > 1) {
        HgNode *o = hg_node_kid(callee, 0);
        if (o->kind == ND_PATH && strcmp(o->name, "mem") == 0 &&
            strcmp(callee->name, "alloc") == 0 && !lookup(g, "mem")) {
            HgNode *ta = hg_node_kid(callee, 1);
            const char *elem = ta->kind == ND_TYPE
                ? hg_type_string(g->arena, ta) : "?";
            emit(g, "(%s *)hg_mem_alloc((size_t)(", c_type(g, elem));
            if (n->kids.len > 1) gen_expr(g, hg_node_kid(n, 1), NULL);
            else emit(g, "0");
            emit(g, "), sizeof(%s), \"%s\", %d, %d)",
                 c_type(g, elem), n->span.file, n->span.line, n->span.col);
            return;
        }
    }
    /* Channel.bounded<T>(cap) / Channel.unbounded<T>() */
    if (callee->kind == ND_FIELD_ACCESS && callee->kids.len > 1) {
        HgNode *o = hg_node_kid(callee, 0);
        if (o->kind == ND_PATH && strcmp(o->name, "Channel") == 0 &&
            (strcmp(callee->name, "bounded") == 0 ||
             strcmp(callee->name, "unbounded") == 0)) {
            HgNode *ta = hg_node_kid(callee, 1);
            const char *elem = ta->kind == ND_TYPE
                ? hg_type_string(g->arena, ta) : "i64";
            emit_channel_new(g, n, elem,
                             strcmp(callee->name, "bounded") == 0);
            return;
        }
    }
    if (callee->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(callee, 0);
        const char *method = callee->name;
        /* nested module type: fs.File.create(...) */
        if (obj->kind == ND_FIELD_ACCESS && hg_node_kid(obj, 0)->kind == ND_PATH &&
            is_module_name(hg_node_kid(obj, 0)->name)) {
            HgNode *m = hg_method_lookup(obj->name, method);
            if (m) {
                emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", obj->name, method),
                               m, NULL, obj->name, hg_method_impl_lookup(obj->name, method));
                return;
            }
            unsupported(g, n, "std 类型关联函数");
            emit(g, "0");
            return;
        }
        /* module.Type.method form: obj is path "fs.File" */
        if (obj->kind == ND_PATH && strchr(obj->name, '.')) {
            char mod[64], type[128];
            const char *dot = strchr(obj->name, '.');
            snprintf(mod, sizeof mod, "%.*s", (int)(dot - obj->name), obj->name);
            snprintf(type, sizeof type, "%s", dot + 1);
            if (is_module_name(mod)) {
                HgNode *m = hg_method_lookup(type, method);
                if (m) {
                    emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", type, method),
                                   m, NULL, type, hg_method_impl_lookup(type, method));
                    return;
                }
                unsupported(g, n, "std 类型关联函数");
                emit(g, "0");
                return;
            }
        }
        bool is_module = obj->kind == ND_PATH && !lookup(g, obj->name) &&
                         is_module_name(obj->name);
        if (is_module) {
            const char *mod = obj->name;
            if (strcmp(mod, "io") == 0) {
                if (strcmp(method, "print") == 0 || strcmp(method, "println") == 0 ||
                    strcmp(method, "eprintln") == 0 || strcmp(method, "read_line") == 0) {
                    emit_decl_call(g, n, arena_printf(g, "hg_io_%s", method),
                                   hg_decl_lookup(arena_printf(g, "io_%s", method)), NULL, NULL, NULL);
                    return;
                }
            }
            if (strcmp(mod, "time") == 0 &&
                (strcmp(method, "now") == 0 || strcmp(method, "sleep") == 0)) {
                emit_decl_call(g, n, arena_printf(g, "hg_time_%s", method),
                               hg_decl_lookup(arena_printf(g, "time_%s", method)), NULL, NULL, NULL);
                return;
            }
            if (strcmp(mod, "process") == 0 &&
                (strcmp(method, "args") == 0 || strcmp(method, "exit") == 0 ||
                 strcmp(method, "run") == 0)) {
                emit_decl_call(g, n, arena_printf(g, "hg_process_%s", method),
                               hg_decl_lookup(arena_printf(g, "process_%s", method)), NULL, NULL, NULL);
                return;
            }
            if (strcmp(mod, "fs") == 0) {
                if (strcmp(method, "read_to_string") == 0 || strcmp(method, "write_string") == 0 ||
                    strcmp(method, "exists") == 0) {
                    emit_decl_call(g, n, arena_printf(g, "hg_fs_%s", method),
                                   hg_decl_lookup(arena_printf(g, "fs_%s", method)), NULL, NULL, NULL);
                    return;
                }
            }
            if ((strcmp(mod, "AtomicI64") == 0 || strcmp(mod, "AtomicU64") == 0 ||
                 strcmp(mod, "AtomicBool") == 0) && strcmp(method, "new") == 0) {
                const char *sfx = strcmp(mod, "AtomicI64") == 0 ? "i64"
                    : strcmp(mod, "AtomicU64") == 0 ? "u64" : "bool";
                const char *vt = strcmp(mod, "AtomicI64") == 0 ? "i64"
                    : strcmp(mod, "AtomicU64") == 0 ? "u64" : "bool";
                emit(g, "hg_atomic_new_%s((", sfx);
                gen_expr(g, hg_node_kid(n, 1), vt);
                emit(g, "))");
                return;
            }
            if ((strcmp(mod, "Shared") == 0 || strcmp(mod, "SyncShared") == 0 ||
                 strcmp(mod, "Mutex") == 0 || strcmp(mod, "RwLock") == 0) &&
                strcmp(method, "new") == 0) {
                HgNode *arg = hg_node_kid(n, 1);
                ArgPlan p = make_plan(g, arg, arg->ty, 2);
                char *df = drop_elem_fn(g, arg->ty);
                char *tf = trace_elem_fn(g, arg->ty);
                emit(g, "({ %s = ", p.temp.name);
                gen_take_into(g, arg, arg->ty);
                emit(g, "; ");
                temp_activate(g, p.temp);
                if (strcmp(mod, "Mutex") == 0)
                    emit(g, "void *__sh = hg_mutex_new_typed(&%s, sizeof %s, %s, %s); ",
                         p.temp.name, p.temp.name, df ? df : "NULL", tf ? tf : "NULL");
                else if (strcmp(mod, "RwLock") == 0)
                    emit(g, "void *__sh = hg_rwlock_new_typed(&%s, sizeof %s, %s, %s); ",
                         p.temp.name, p.temp.name, df ? df : "NULL", tf ? tf : "NULL");
                else
                    emit(g, "void *__sh = hg_shared_new_traced(&%s, sizeof %s, %s, %s, %s); ",
                         p.temp.name, p.temp.name, df ? df : "NULL", tf ? tf : "NULL",
                         strcmp(mod, "SyncShared") == 0 ? "true" : "false");
                if (p.temp.guard) emit(g, "%s = 0; ", p.temp.guard);
                emit(g, "__sh; })");
                return;
            }
            if (strcmp(mod, "chan") == 0 && strcmp(method, "select") == 0) {
                /* Option<(i64,T)> via hg_chan_select_any (M3-b parity) */
                char elem[256] = "i64";
                char opt_inner[512] = "?";
                ty_arg(n->ty, 0, opt_inner, sizeof opt_inner);
                /* opt_inner = (i64,T) */
                {
                    char tup[512];
                    snprintf(tup, sizeof tup, "%s", opt_inner);
                    /* strip parens, take after first comma at depth 0 */
                    int depth = 0; const char *comma = NULL;
                    for (const char *q = tup; *q; q++) {
                        if (*q == '<' || *q == '(') depth++;
                        else if (*q == '>' || *q == ')') depth--;
                        else if (*q == ',' && depth == 1) { comma = q; break; }
                    }
                    if (comma) {
                        snprintf(elem, sizeof elem, "%s", comma + 1);
                        size_t el = strlen(elem);
                        if (el && elem[el - 1] == ')') elem[el - 1] = 0;
                    }
                }
                const char *opt_c = c_type(g, n->ty);
                const char *tup_c = c_type(g, opt_inner);
                const char *elem_c = c_type(g, elem);
                emit(g, "({ HgList __rxs = ");
                gen_expr(g, hg_node_kid(n, 1), NULL);
                /* hg_mem_alloc/hg_mem_free, not malloc/free: generated C
                   deliberately omits <stdlib.h> (user extern conflicts),
                   and implicit declarations are errors on gcc>=14/clang */
                emit(g, "; size_t __n = hg_list_len(__rxs); "
                        "void **__hs = hg_mem_alloc(__n ? __n : 1, sizeof(void*), __FILE__, __LINE__, 0); "
                        "for (size_t __i = 0; __i < __n; __i++) "
                        "__hs[__i] = *(void**)hg_list_get_unchecked(__rxs, __i); "
                        "void *__box = hg_mem_alloc(1, sizeof(%s), __FILE__, __LINE__, 0); "
                        "int64_t __idx = hg_chan_select_any(__hs, __n, __box); "
                        "hg_mem_free(__hs); hg_list_drop(__rxs); "
                        "%s __r; __r.tag = __idx < 0 ? 0 : 1; "
                        "if (__idx >= 0) { %s __t; __t.v0 = __idx; "
                        "__t.v1 = *(%s*)__box; __r.val = __t; } "
                        "hg_mem_free(__box); "
                        "__r; })", elem_c, opt_c, tup_c, elem_c);
                return;
            }
            if (strcmp(mod, "task") == 0 && strcmp(method, "spawn") == 0) {
                emit_spawn_call(g, n, NULL);
                return;
            }
            if (strcmp(mod, "task") == 0 && strcmp(method, "scope") == 0) {
                emit_scope_call(g, n);
                return;
            }
            if (strcmp(mod, "Channel") == 0 &&
                (strcmp(method, "bounded") == 0 || strcmp(method, "unbounded") == 0)) {
                char elem[256] = "i64";
                /* n->ty is (Sender<T>,Receiver<T>) */
                char tx_ty[300] = "?";
                const char *e0 = declared_field_ty(g, n->ty, "0");
                if (e0) snprintf(tx_ty, sizeof tx_ty, "%s", e0);
                ty_arg(tx_ty, 0, elem, sizeof elem);
                emit_channel_new(g, n, elem, strcmp(method, "bounded") == 0);
                return;
            }
            if (strcmp(mod, "String") == 0 && strcmp(method, "new") == 0) {
                emit(g, "hg_string_new()");
                return;
            }
            if (strcmp(mod, "String") == 0 && strcmp(method, "from_char") == 0) {
                emit(g, "hg_string_from_char(");
                gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ")");
                return;
            }
            if (strcmp(mod, "Bytes") == 0 && strcmp(method, "new") == 0) {
                emit(g, "hg_string_new()");
                return;
            }
            if ((strcmp(mod, "List") == 0 || strcmp(mod, "Map") == 0 ||
                 strcmp(mod, "Set") == 0) && strcmp(method, "new") == 0) {
                char elem[600] = "i64";
                if (strcmp(mod, "Map") == 0) {
                    char k[256] = "i64", v[256] = "i64";
                    ty_arg(n->ty, 0, k, sizeof k);
                    ty_arg(n->ty, 1, v, sizeof v);
                    snprintf(elem, sizeof elem, "(%s,%s)", k, v);
                } else {
                    ty_arg(n->ty, 0, elem, sizeof elem);
                }
                char *cf = clone_elem_fn(g, elem), *df = drop_elem_fn(g, elem);
                emit(g, "hg_list_new_typed(sizeof(%s), %s, %s)",
                     c_type(g, elem), cf ? cf : "NULL", df ? df : "NULL");
                return;
            }
            if (strcmp(mod, "mem") == 0 && strcmp(method, "free") == 0) {
                emit(g, "({ hg_mem_free((void *)(");
                gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ")); 0; })");
                return;
            }
            if (strcmp(mod, "CString") == 0 && strcmp(method, "from_string") == 0) {
                Temp t = new_temp(g, "CString", true);
                Temp r = new_temp(g, n->ty, false);
                emit(g, "({ bool __ok = hg_cstring_from_string(");
                gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ", &%s); ", t.name);
                temp_activate(g, t);
                emit(g, "%s = __ok ? (%s){ .tag = 1, .val = %s } : (%s){ .tag = 0 }; ",
                     r.name, c_type(g, n->ty), t.name, c_type(g, n->ty));
                if (t.guard) emit(g, "%s = 0; ", t.guard);
                emit(g, "%s; })", r.name);
                return;
            }
            if (strcmp(mod, "CStr") == 0 && strcmp(method, "from_ptr") == 0) {
                emit(g, "hg_cstr_from_ptr(");
                gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ")");
                return;
            }
            if (strcmp(mod, "CBox") == 0 && strcmp(method, "from_ptr") == 0) {
                emit(g, "hg_cbox_new((void *)(");
                gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, "), (void (*)(void *))(");
                gen_expr(g, hg_node_kid(n, 2), NULL);
                emit(g, "))");
                return;
            }
            /* associated function Type.new(...) from lib/user impl */
            HgNode *m = hg_method_lookup(mod, method);
            if (m) {
                emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", mod, method), m, NULL, mod, hg_method_impl_lookup(mod, method));
                return;
            }
            unsupported(g, n, "std 模块函数（task/chan/sync 等后续批次）");
            emit(g, "0");
            return;
        }
        /* method call on value */
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        const char *recv_ty = obj->ty ? obj->ty : "?";
        {
            /* scoped lock APIs; receiver may wrap the lock in
               Shared/SyncShared (inner base decides the kind) */
            char eff_base[128]; snprintf(eff_base, sizeof eff_base, "%s", base);
            char eff_ty[300]; snprintf(eff_ty, sizeof eff_ty, "%s", recv_ty);
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
                hg_type_base(inner, eff_base, sizeof eff_base);
                snprintf(eff_ty, sizeof eff_ty, "%s", inner);
            }
            int lock_kind = -1;
            if (strcmp(eff_base, "Mutex") == 0 && strcmp(method, "with_lock") == 0)
                lock_kind = 0;
            else if (strcmp(eff_base, "RwLock") == 0 && strcmp(method, "with_read") == 0)
                lock_kind = 1;
            else if (strcmp(eff_base, "RwLock") == 0 && strcmp(method, "with_write") == 0)
                lock_kind = 2;
            else if ((strcmp(base, "MutexGuard") == 0 ||
                      strcmp(base, "RwWriteGuard") == 0) && strcmp(method, "with") == 0)
                lock_kind = 3;
            else if (strcmp(base, "RwReadGuard") == 0 && strcmp(method, "with") == 0)
                lock_kind = 4;
            if (lock_kind >= 0) {
                char elem[256] = "?";
                ty_arg(lock_kind >= 3 ? recv_ty : eff_ty, 0, elem, sizeof elem);
                emit_with_lock(g, n, obj, recv_ty, lock_kind,
                               hg_arena_strdup(g->arena, elem));
                return;
            }
        }
        {
            const char *fty = callee->ty;
            if (!fty || strncmp(fty, "fn(", 3) != 0)
                fty = declared_field_ty(g, recv_ty, method);
            if (fty && strncmp(fty, "fn(", 3) == 0) {
                emit_closure_call(g, n, callee, fty);
                return;
            }
        }
        if (is_var_ty(g, recv_ty)) {
            if (strcmp(method, "clone") == 0 || strcmp(method, "copy") == 0) {
                emit(g, "hg_box_retain("); gen_expr(g, obj, NULL); emit(g, ")");
                return;
            }
            const char *bound = n->aux && strncmp(n->aux, "bound=", 6) == 0
                ? n->aux + 6 : NULL;
            if (bound && gen_trait_dispatch(g, n, obj, recv_ty, bound, method)) return;
            unsupported(g, n, "泛型变量方法分发（无约束）");
            emit(g, "0");
            return;
        }
        if (strncmp(recv_ty, "dyn ", 4) == 0) {
            if (gen_trait_dispatch(g, n, obj, recv_ty, recv_ty + 4, method)) return;
            unsupported(g, n, "dyn 方法分发");
            emit(g, "0");
            return;
        }
        /* Shared/SyncShared inner-type method: lock, clone self out,
           call, write back on mut self, unlock (panic-safe via guard) */
        if ((strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) &&
            !hg_method_lookup(base, method) &&
            strcmp(method, "get") != 0 && strcmp(method, "downgrade") != 0 &&
            strcmp(method, "clone") != 0 && strcmp(method, "copy") != 0 &&
            strcmp(method, "with_lock") != 0 && strcmp(method, "with_read") != 0 &&
            strcmp(method, "with_write") != 0 && strcmp(method, "lock") != 0 &&
            strcmp(method, "read") != 0 && strcmp(method, "write") != 0 &&
            strcmp(method, "load") != 0 && strcmp(method, "store") != 0 &&
            strcmp(method, "swap") != 0 &&
            strcmp(method, "compare_exchange") != 0 &&
            strncmp(method, "fetch_", 6) != 0) {
            char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
            char ib[128]; hg_type_base(inner, ib, sizeof ib);
            HgNode *im = hg_method_lookup(ib, method);
            if (im) {
                int self_conv = 0;
                for (size_t i = 0; i < im->kids.len; i++) {
                    HgNode *k = hg_node_kid(im, i);
                    if (k->kind == ND_PARAM && k->name && strcmp(k->name, "self") == 0)
                        self_conv = (k->flags & HG_FLAG_MUT) ? 1 : (k->flags & HG_FLAG_TAKE) ? 2 : 0;
                }
                Temp sh = new_temp(g, recv_ty, true);
                Temp self_t = new_temp(g, inner, true);
                bool is_void = !n->ty || strcmp(n->ty, "()") == 0;
                Temp r = new_temp(g, is_void ? "i64" : n->ty, false);
                char *lock_guard = register_cleanup(g, arena_printf(g,
                    "hg_shared_unlock(%s); hg_shared_drop(%s);", sh.name, sh.name));
                emit(g, "({ %s = ", sh.name);
                gen_owned(g, obj, recv_ty);
                emit(g, "; ");
                temp_activate(g, sh);
                emit(g, "hg_shared_lock(%s); %s = 1; ", sh.name, lock_guard);
                emit(g, "%s = ", self_t.name);
                if (is_droppable(g, inner))
                    emit(g, "%s(*(%s *)hg_shared_data(%s))", clone_fn(g, inner),
                         c_type(g, inner), sh.name);
                else
                    emit(g, "*(%s *)hg_shared_data(%s)", c_type(g, inner), sh.name);
                emit(g, "; ");
                temp_activate(g, self_t);
                HgNode *self_node = hg_arena_alloc(g->arena, sizeof *self_node);
                memset(self_node, 0, sizeof *self_node);
                self_node->kind = ND_PATH;
                self_node->name = self_t.name;
                self_node->ty = hg_arena_strdup(g->arena, inner);
                self_node->span = n->span;
                if (!is_void) emit(g, "%s = ", r.name);
                emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", ib, method), im,
                               self_node, inner, hg_method_impl_lookup(ib, method));
                emit(g, "; ");
                if (self_conv == 1) {
                    if (is_droppable(g, inner))
                        emit(g, "%s(*(%s *)hg_shared_data(%s)); ",
                             drop_fn(g, inner), c_type(g, inner), sh.name);
                    emit(g, "*(%s *)hg_shared_data(%s) = %s; ",
                         c_type(g, inner), sh.name, self_t.name);
                    if (self_t.guard) emit(g, "%s = 0; ", self_t.guard);
                } else if (self_conv == 2) {
                    if (self_t.guard) emit(g, "%s = 0; ", self_t.guard);
                } else {
                    temp_drop_now(g, self_t, inner);
                }
                emit(g, "hg_shared_unlock(%s); %s = 0; ", sh.name, lock_guard);
                temp_drop_now(g, sh, recv_ty);
                emit(g, "%s; })", is_void ? "0" : r.name);
                return;
            }
        }
        /* user/lib method first (File/BufWriter/struct methods) */
        HgNode *m = hg_method_lookup(base, method);
        if (m && strcmp(method, "deinit") != 0) {
            emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", base, method), m, obj, recv_ty, hg_method_impl_lookup(base, method));
            return;
        }
        if (strcmp(method, "len") == 0) {
            if (strcmp(base, "Span") == 0) { emit(g, "("); gen_expr(g, obj, NULL); emit(g, ").len"); }
            else if (strcmp(base, "Chars") == 0) {
                emit(g, "hg_chars_len("); gen_expr(g, obj, NULL); emit(g, ")");
            } else if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0 ||
                     strcmp(base, "CString") == 0 ||
                     strcmp(base, "CStr") == 0) {
                emit(g, "hg_string_len("); gen_expr(g, obj, NULL); emit(g, ")");
            } else { emit(g, "hg_list_len("); gen_expr(g, obj, NULL); emit(g, ")"); }
            return;
        }
        if (strcmp(method, "is_empty") == 0) {
            if (strcmp(base, "Span") == 0) { emit(g, "(("); gen_expr(g, obj, NULL); emit(g, ").len == 0)"); }
            else if (strcmp(base, "Chars") == 0) {
                emit(g, "(hg_chars_len("); gen_expr(g, obj, NULL); emit(g, ") == 0)");
            } else if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
                emit(g, "hg_string_is_empty("); gen_expr(g, obj, NULL); emit(g, ")");
            } else { emit(g, "hg_list_is_empty("); gen_expr(g, obj, NULL); emit(g, ")"); }
            return;
        }
        if (strcmp(method, "copy") == 0 || strcmp(method, "clone") == 0) {
            if (is_droppable(g, recv_ty)) {
                emit(g, "%s(", clone_fn(g, recv_ty));
                gen_expr(g, obj, NULL);
                emit(g, ")");
            } else gen_expr(g, obj, NULL);
            return;
        }
        if (strcmp(method, "as_bytes") == 0 || strcmp(method, "as_string") == 0) {
            emit(g, "hg_string_clone("); gen_expr(g, obj, NULL); emit(g, ")");
            return;
        }
        if (strcmp(method, "contains") == 0 && strcmp(base, "String") == 0) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, obj, recv_ty, 0);
            plans[1] = make_plan(g, hg_node_kid(n, 1), "String", 0);
            emit_call_plans(g, n, "hg_string_contains", NULL, 0, plans, 2, "bool", "bool");
            return;
        }
        if (strcmp(method, "parse_f64") == 0) {
            Temp t = new_temp(g, "f64", false);
            emit(g, "({ bool __ok = hg_parse_f64(");
            gen_expr(g, obj, NULL);
            emit(g, ", &%s); (%s){ .tag = __ok ? 1 : 0, .val = %s }; })",
                 t.name, c_type(g, "Option<f64>"), t.name);
            return;
        }
        if (strcmp(method, "unwrap") == 0 || strcmp(method, "expect") == 0) {
            bool is_result = strcmp(base, "Result") == 0;
            Temp t = new_temp(g, recv_ty, true);
            emit(g, "({ %s = ", t.name);
            gen_take_into(g, obj, recv_ty);
            emit(g, "; ");
            temp_activate(g, t);
            emit(g, "if (%s.tag == 0) ", t.name);
            if (strcmp(method, "expect") == 0 && n->kids.len > 1) {
                emit(g, "hg_panic_msg_at(\"%s\", %d, %d, ", n->span.file, n->span.line, n->span.col);
                gen_owned(g, hg_node_kid(n, 1), "String");
                emit(g, "); ");
            } else {
                emit_panic_at(g, n, is_result ? "unwrap on Err" : "unwrap on None");
                emit(g, "; ");
            }
            /* payload transfers out; shell cleanup must not drop it */
            if (t.guard) emit(g, "%s = 0; ", t.guard);
            {
                char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
                if (strcmp(inner, "()") == 0) emit(g, "0; })");
                else emit(g, "%s.%s; })", t.name, is_result ? "ok" : "val");
            }
            return;
        }
        if (strcmp(method, "is_some") == 0 || strcmp(method, "is_none") == 0 ||
            strcmp(method, "is_ok") == 0 || strcmp(method, "is_err") == 0) {
            int want = (strcmp(method, "is_some") == 0 || strcmp(method, "is_ok") == 0) ? 1 : 0;
            emit(g, "(("); gen_expr(g, obj, NULL); emit(g, ").tag == %d)", want);
            return;
        }
        if (strcmp(method, "spawn") == 0 && strcmp(base, "Scope") == 0) {
            emit_spawn_call(g, n, obj);
            return;
        }
        if (strcmp(method, "join") == 0 && strcmp(base, "JoinHandle") == 0) {
            emit_join_call(g, n, obj, recv_ty);
            return;
        }
        if ((strcmp(method, "send") == 0 || strcmp(method, "try_send") == 0) &&
            strcmp(base, "Sender") == 0) {
            emit_send_call(g, n, obj, recv_ty, strcmp(method, "try_send") == 0);
            return;
        }
        if ((strcmp(method, "recv") == 0 || strcmp(method, "try_recv") == 0) &&
            strcmp(base, "Receiver") == 0) {
            emit_recv_call(g, n, obj, recv_ty, strcmp(method, "try_recv") == 0);
            return;
        }
        if (emit_map_set_method(g, n, obj, recv_ty, method)) return;
        if (emit_map_method(g, n, obj, recv_ty, method)) return;
        if (emit_sync_method(g, n, obj, recv_ty, method)) return;
        if (strcmp(method, "downgrade") == 0 &&
            (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0)) {
            emit(g, "hg_weak_new(");
            gen_owned(g, obj, recv_ty);
            emit(g, ")");
            return;
        }
        if (strcmp(method, "upgrade") == 0 && strcmp(base, "Weak") == 0) {
            char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
            Temp t = new_temp(g, recv_ty, true);
            Temp r = new_temp(g, n->ty, false);
            emit(g, "({ %s = ", t.name);
            gen_owned(g, obj, recv_ty);
            emit(g, "; ");
            temp_activate(g, t);
            emit(g, "void *__up = hg_weak_upgrade(%s); ", t.name);
            temp_drop_now(g, t, recv_ty);
            emit(g, "%s = __up ? (%s){ .tag = 1, .val = __up } : (%s){ .tag = 0 }; %s; })",
                 r.name, c_type(g, n->ty), c_type(g, n->ty), r.name);
            return;
        }
        if (strcmp(method, "get") == 0 &&
            (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0)) {
            char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
            Temp t = new_temp(g, recv_ty, true);
            Temp r = new_temp(g, inner, false);
            emit(g, "({ %s = ", t.name);
            gen_owned(g, obj, recv_ty);
            emit(g, "; ");
            temp_activate(g, t);
            emit(g, "hg_shared_lock(%s); %s = ", t.name, r.name);
            if (is_droppable(g, inner))
                emit(g, "%s(*(%s *)hg_shared_data(%s))", clone_fn(g, inner),
                     c_type(g, inner), t.name);
            else
                emit(g, "*(%s *)hg_shared_data(%s)", c_type(g, inner), t.name);
            emit(g, "; hg_shared_unlock(%s); ", t.name);
            temp_drop_now(g, t, recv_ty);
            emit(g, "%s; })", r.name);
            return;
        }
        if (strcmp(method, "get_unchecked") == 0) {
            char elem[256] = "?";
            ty_arg(recv_ty, 0, elem, sizeof elem);
            emit(g, "(*(%s *)%s(", c_type(g, elem),
                 strcmp(base, "Span") == 0 ? "hg_span_get_unchecked"
                                           : "hg_list_get_unchecked");
            gen_expr(g, obj, NULL);
            emit(g, ", (size_t)(");
            gen_expr(g, hg_node_kid(n, 1), NULL);
            emit(g, ")))");
            return;
        }
        if (strcmp(method, "as_ptr") == 0) {
            if (strcmp(base, "CBox") == 0) {
                char elem[256] = "?";
                ty_arg(recv_ty, 0, elem, sizeof elem);
                emit(g, "(%s *)hg_cbox_as_ptr(", c_type(g, elem));
                gen_expr(g, obj, NULL);
                emit(g, ")");
            } else {
                emit(g, "hg_cstring_as_ptr(");
                gen_expr(g, obj, NULL);
                emit(g, ")");
            }
            return;
        }
        if (strcmp(method, "to_string") == 0 &&
            (strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0)) {
            emit(g, "hg_string_clone(");
            gen_expr(g, obj, NULL);
            emit(g, ")");
            return;
        }
        if (strcmp(method, "get") == 0 && strcmp(base, "CBox") == 0) {
            char elem[256] = "?";
            ty_arg(recv_ty, 0, elem, sizeof elem);
            emit(g, "(*(%s *)hg_cbox_as_ptr(", c_type(g, elem));
            gen_expr(g, obj, NULL);
            emit(g, "))");
            return;
        }
        if (strcmp(method, "get") == 0) {
            char elem[256] = "?";
            ty_arg(recv_ty, 0, elem, sizeof elem);
            const char *opt_ty = n->ty ? n->ty : "Option<?>";
            if (strcmp(base, "Span") == 0) {
                Temp p = new_temp(g, "Box", false);
                emit(g, "({ %s = hg_span_get_opt(", p.name);
                gen_expr(g, obj, NULL);
                emit(g, ", (size_t)("); gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ")); %s ? (%s){ .tag = 1, .val = ", p.name, c_type(g, opt_ty));
                if (is_droppable(g, elem)) emit(g, "%s(*(%s *)%s)", clone_fn(g, elem), c_type(g, elem), p.name);
                else emit(g, "*(%s *)%s", c_type(g, elem), p.name);
                emit(g, " } : (%s){ .tag = 0 }; })", c_type(g, opt_ty));
            } else {
                Temp p = new_temp(g, "Box", false);
                emit(g, "({ %s = hg_list_get_opt(", p.name);
                gen_expr(g, obj, NULL);
                emit(g, ", (size_t)("); gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ")); %s ? (%s){ .tag = 1, .val = ", p.name, c_type(g, opt_ty));
                if (is_droppable(g, elem)) emit(g, "%s(*(%s *)%s)", clone_fn(g, elem), c_type(g, elem), p.name);
                else emit(g, "*(%s *)%s", c_type(g, elem), p.name);
                emit(g, " } : (%s){ .tag = 0 }; })", c_type(g, opt_ty));
            }
            return;
        }
        if (strcmp(method, "span") == 0) {
            if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
                emit(g, "hg_string_span("); gen_expr(g, obj, NULL); emit(g, ")");
            } else {
                emit(g, "hg_list_span("); gen_expr(g, obj, NULL); emit(g, ")");
            }
            return;
        }
        if (strcmp(method, "slice") == 0) {
            if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
                emit(g, "hg_string_slice(");
                gen_expr(g, obj, NULL);
                emit(g, ", (size_t)("); gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(n, 2), NULL);
                emit(g, "), \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
            } else {
                unsupported(g, n, "List.slice（用 xs[a..b]）");
                emit(g, "0");
            }
            return;
        }
        if (strcmp(method, "chars") == 0) {
            emit(g, "hg_chars_new(hg_string_clone("); gen_expr(g, obj, NULL); emit(g, "))");
            return;
        }
        if (strcmp(method, "next") == 0 && strcmp(base, "Chars") == 0) {
            Temp cp = new_temp(g, "char", false);
            emit(g, "({ bool __ok = hg_chars_next(");
            gen_place_ptr(g, obj);
            emit(g, ", &%s); __ok ? (%s){ .tag = 1, .val = %s } : (%s){ .tag = 0 }; })",
                 cp.name, c_type(g, n->ty), cp.name, c_type(g, n->ty));
            return;
        }
        if (strcmp(method, "push") == 0) {
            HgNode *arg = hg_node_kid(n, 1);
            ArgPlan p = make_plan(g, arg, arg->ty, 2);
            emit(g, "({ %s = ", p.temp.name);
            gen_take_into(g, arg, arg->ty);
            emit(g, "; ");
            temp_activate(g, p.temp);
            emit(g, "hg_list_push_copy(");
            gen_place_ptr(g, obj);
            emit(g, ", &%s, sizeof %s); ", p.temp.name, p.temp.name);
            if (p.temp.guard) emit(g, "%s = 0; ", p.temp.guard);
            emit(g, "0; })");
            return;
        }
        if (strcmp(method, "push_str") == 0) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, obj, recv_ty, 1);
            plans[1] = make_plan(g, hg_node_kid(n, 1), "String", 0);
            emit_call_plans(g, n, "hg_string_push_str", NULL, 0, plans, 2, "()", "()");
            return;
        }
        if (strcmp(method, "push_char") == 0) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, obj, recv_ty, 1);
            plans[1] = make_plan(g, hg_node_kid(n, 1), "char", 0);
            emit_call_plans(g, n, "hg_string_push_char", NULL, 0, plans, 2, "()", "()");
            return;
        }
        if (strcmp(method, "sort") == 0) {
            char elem[256] = "?";
            ty_arg(recv_ty, 0, elem, sizeof elem);
            if (is_var_ty(g, elem)) {
                emit(g, "hg_list_sort_boxed(");
                gen_place_ptr(g, obj);
                emit(g, ")");
            } else if (strncmp(elem, "dyn ", 4) == 0) {
                emit(g, "hg_list_sort_dyn(");
                gen_place_ptr(g, obj);
                emit(g, ")");
            } else {
                emit(g, "hg_list_sort_dict(");
                gen_place_ptr(g, obj);
                emit(g, ", &%s)", dict_type_name(g, elem));
            }
            return;
        }
        if (strcmp(method, "cmp") == 0 || strcmp(method, "eq") == 0) {
            bool is_cmp = strcmp(method, "cmp") == 0;
            ArgPlan plans[2];
            plans[0] = make_plan(g, obj, recv_ty, 0);
            plans[1] = make_plan(g, hg_node_kid(n, 1), recv_ty, 0);
            char *fn = arena_printf(g, "hg_%s_%s", is_cmp ? "cmp" : "eq",
                                    mangle(g, repr_ty(g, recv_ty)));
            if (is_cmp) {
                Temp r = new_temp(g, "i64", false);
                emit(g, "({ %s = ", r.name);
                emit_call_plans(g, n, fn, NULL, 0, plans, 2, "i64", "i64");
                emit(g, "; %s < 0 ? 0 : (%s > 0 ? 2 : 1); })", r.name, r.name);
            } else {
                emit_call_plans(g, n, fn, NULL, 0, plans, 2, "bool", "bool");
            }
            return;
        }
        if (strcmp(method, "hash") == 0) {
            ArgPlan plans[1];
            plans[0] = make_plan(g, obj, recv_ty, 0);
            char *fn = arena_printf(g, "hg_hash_%s", mangle(g, repr_ty(g, recv_ty)));
            emit_call_plans(g, n, fn, NULL, 0, plans, 1, "u64", "u64");
            return;
        }
        if (strcmp(method, "is_digit") == 0 || strcmp(method, "is_alphabetic") == 0) {
            emit(g, "%s(", strcmp(method, "is_digit") == 0
                     ? "hg_char_is_digit" : "hg_char_is_alphabetic");
            gen_expr(g, obj, NULL);
            emit(g, ")");
            return;
        }
        if (strcmp(method, "to_digit") == 0) {
            emit(g, "hg_char_to_digit_at(");
            gen_expr(g, obj, NULL);
            emit(g, ", \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
            return;
        }
        if (strcmp(base, "Formatter") == 0 &&
            (strcmp(method, "write_str") == 0 || strcmp(method, "write_char") == 0)) {
            emit(g, "({ %s(&(", strcmp(method, "write_str") == 0
                     ? "hg_string_push_str" : "hg_string_push_char");
            gen_place_ptr(g, obj);
            emit(g, ")->buf, ");
            gen_owned(g, hg_node_kid(n, 1),
                      strcmp(method, "write_str") == 0 ? "String" : "char");
            emit(g, "); 0; })");
            return;
        }
        if (strcmp(method, "collect") == 0 && strcmp(base, "Chars") == 0) {
            Temp t = new_temp(g, "Chars", true);
            Temp r = new_temp(g, "List<char>", false);
            emit(g, "({ %s = ", t.name);
            gen_owned(g, obj, "Chars");
            emit(g, "; ");
            temp_activate(g, t);
            emit(g, "%s = hg_chars_collect(%s); ", r.name, t.name);
            temp_drop_now(g, t, "Chars");
            emit(g, "%s; })", r.name);
            return;
        }
        if (strcmp(method, "collect") == 0 && hg_impl_lookup("Iterator", base)) {
            /* Iterator.collect() -> List<Item> (SPEC §12.3) */
            char item[256] = "?";
            ty_arg(n->ty ? n->ty : "?", 0, item, sizeof item);
            char opt_ty[300]; snprintf(opt_ty, sizeof opt_ty, "Option<%s>", item);
            Temp t = new_temp(g, recv_ty, true);
            Temp r = new_temp(g, n->ty, true);
            Temp o = new_temp(g, opt_ty, false);
            char *cf = clone_elem_fn(g, item), *df = drop_elem_fn(g, item);
            emit(g, "({ %s = ", t.name);
            gen_owned(g, obj, recv_ty);
            emit(g, "; ");
            temp_activate(g, t);
            emit(g, "%s = hg_list_new_typed(sizeof(%s), %s, %s); ",
                 r.name, c_type(g, item), cf ? cf : "NULL", df ? df : "NULL");
            temp_activate(g, r);
            emit(g, "for (;;) { %s = hg_%s_next(&%s); if (%s.tag == 0) break; ",
                 o.name, base, t.name, o.name);
            emit(g, "hg_list_push_copy(&%s, &%s.val, sizeof %s.val); } ",
                 r.name, o.name, o.name);
            temp_drop_now(g, t, recv_ty);
            if (r.guard) emit(g, "%s = 0; ", r.guard);
            emit(g, "%s; })", r.name);
            return;
        }
        unsupported(g, n, "方法调用（std 方法面后续批次）");
        emit(g, "0");
        return;
    }
    if (callee->kind == ND_PATH) {
        const char *path = callee->name;
        if (strncmp(path, "__rt_", 5) == 0) {
            /* intrinsic: out-params are pointers, rest borrow */
            static const struct { const char *name; const char *fn; int out_mask; } rt[] = {
                {"__rt_print", "hg_rt_print", 0},
                {"__rt_println", "hg_rt_println", 0},
                {"__rt_eprintln", "hg_rt_eprintln", 0},
                {"__rt_read_line", "hg_rt_read_line", 0x7},
                {"__rt_file_open", "hg_rt_file_open", 0x1c},
                {"__rt_file_read_to_string", "hg_rt_file_read_to_string", 0xe},
                {"__rt_file_write", "hg_rt_file_write", 0x1c},
                {"__rt_file_sync", "hg_rt_file_sync", 0x6},
                {"__rt_file_close", "hg_rt_file_close", 0x6},
                {"__rt_file_release", "hg_rt_file_release", 0x6},
                {"__rt_fs_read_to_string", "hg_rt_fs_read_to_string", 0xe},
                {"__rt_fs_write_string", "hg_rt_fs_write_string", 0xc},
                {"__rt_fs_exists", "hg_rt_fs_exists", 0},
                {"__rt_time_now_ns", "hg_rt_time_now_ns", 0},
                {"__rt_time_sleep_ns", "hg_rt_time_sleep_ns", 0},
                {"__rt_process_args", "hg_rt_process_args", 0},
                {"__rt_process_exit", "hg_rt_process_exit", 0},
                {"__rt_process_run", "hg_rt_process_run", 0x7c},
                {NULL, NULL, 0}
            };
            for (int i = 0; rt[i].name; i++) {
                if (strcmp(path, rt[i].name) != 0) continue;
                ArgPlan plans[8]; int np = 0;
                for (size_t j = 1; j < n->kids.len && np < 8; j++) {
                    HgNode *a = hg_node_kid(n, j);
                    int conv = (rt[i].out_mask & (1 << (j - 1))) ? 3 : 0;
                    plans[np++] = make_plan(g, a, a->ty, conv);
                }
                emit_call_plans(g, n, rt[i].fn, NULL, 0, plans, np, n->ty, n->ty);
                return;
            }
            unsupported(g, n, "未知运行时内在函数");
            emit(g, "0");
            return;
        }
        if (strcmp(path, "panic") == 0) {
            if (n->kids.len > 1) {
                emit(g, "hg_panic_msg_at(\"%s\", %d, %d, ", n->span.file, n->span.line, n->span.col);
                gen_owned(g, hg_node_kid(n, 1), "String");
                emit(g, ")");
            } else emit_panic_at(g, n, "explicit panic");
            return;
        }
        if (strcmp(path, "unreachable") == 0) {
            emit_panic_at(g, n, "unreachable");
            return;
        }
        if (strcmp(path, "assert") == 0) {
            emit(g, "({ if (!(");
            gen_expr(g, hg_node_kid(n, 1), NULL);
            emit(g, ")) ");
            emit_panic_at(g, n, "assertion failed");
            emit(g, "; 0; })");
            return;
        }
        if (strcmp(path, "Some") == 0 || strcmp(path, "Ok") == 0 || strcmp(path, "Err") == 0) {
            const char *ty = expected && !strstr(expected, "?") ? expected : n->ty;
            emit(g, "(%s){ .tag = %d", c_type(g, ty), strcmp(path, "Err") == 0 ? 0 : 1);
            if (n->kids.len > 1) {
                HgNode *a = hg_node_kid(n, 1);
                emit(g, ", .%s = ", strcmp(path, "Some") == 0 ? "val"
                                     : strcmp(path, "Ok") == 0 ? "ok" : "err");
                char pay[256] = "?";
                ty_arg(ty, strcmp(path, "Err") == 0 ? 1 : 0, pay, sizeof pay);
                gen_convert_owned(g, a, pay);
            }
            emit(g, " }");
            return;
        }
        const char *last = strrchr(path, '.');
        if (last) { /* enum variant constructor */
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - path), path);
            HgNode *decl = hg_decl_lookup(root);
            int tag = 0;
            if (decl) for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind == ND_VARIANT && strcmp(var->name, last + 1) == 0) tag = (int)v;
            }
            HgNode *variant = NULL;
            if (decl) for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind == ND_VARIANT && strcmp(var->name, last + 1) == 0) variant = var;
            }
            emit(g, "(%s){ .tag = %d, .u.%s = {", root, tag, last + 1);
            for (size_t i = 1; i < n->kids.len; i++) {
                HgNode *a = hg_node_kid(n, i);
                if (i > 1) emit(g, ", ");
                emit(g, ".v%zu = ", i - 1);
                const char *fty = a->ty;
                if (variant) {
                    size_t fi = 0;
                    for (size_t q = 0; q < variant->kids.len; q++) {
                        HgNode *f = hg_node_kid(variant, q);
                        if (f->kind != ND_FIELD) continue;
                        if (fi == i - 1)
                            fty = f->kids.len ? stored_field_ty(g, decl, f) : fty;
                        fi++;
                    }
                }
                gen_convert_owned(g, a, fty);
            }
            emit(g, "} }");
            return;
        }
        HgNode *fn = hg_decl_lookup(path);
        if (fn && fn->kind == ND_FN) {
            bool ext_decl = (fn->flags & HG_FLAG_EXTERN) != 0;
            bool has_body = false;
            for (size_t i = 0; i < fn->kids.len; i++)
                if (hg_node_kid(fn, i)->kind == ND_BLOCK) has_body = true;
            emit_decl_call(g, n, (ext_decl && !has_body)
                           ? hg_arena_strdup(g->arena, path)
                           : arena_printf(g, "hg_%s", path),
                           fn, NULL, NULL, NULL);
            return;
        }
        Binding *b = lookup(g, path);
        if (b && strncmp(b->ty, "fn(", 3) == 0) {
            if (g->cur_fn && (g->cur_fn->flags & HG_FLAG_EXTERN)) {
                /* C callback parameter: plain function pointer call */
                emit(g, "%s(", b->cname);
                for (size_t i = 1; i < n->kids.len; i++) {
                    if (i > 1) emit(g, ", ");
                    gen_expr(g, hg_node_kid(n, i), NULL);
                }
                emit(g, ")");
                return;
            }
            emit_closure_call(g, n, callee, b->ty);
            return;
        }
        if (b) {
            unsupported(g, n, "非闭包变量调用");
            emit(g, "0");
            return;
        }
        unsupported(g, n, "未知函数调用");
        emit(g, "0");
        return;
    }
    if (callee->ty && strncmp(callee->ty, "fn(", 3) == 0) {
        emit_closure_call(g, n, callee, callee->ty);
        return;
    }
    unsupported(g, n, "间接调用");
    emit(g, "0");
}

static int32_t utf8_first_cp(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) return p[0];
    if ((p[0] & 0xE0) == 0xC0) return ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    if ((p[0] & 0xF0) == 0xE0) return ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    return ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
}
static void c_escape(Gen *g, const char *s) {
    emit(g, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"') emit(g, "\\\"");
        else if (*p == '\\') emit(g, "\\\\");
        else if (*p == '\n') emit(g, "\\n");
        else if (*p == '\r') emit(g, "\\r");
        else if (*p == '\t') emit(g, "\\t");
        else if (*p < 0x20) emit(g, "\\x%02x", *p);
        else emit(g, "%c", *p);
    }
    emit(g, "\"");
}


/* declared (stored) type of a field, as written in decl (may contain vars) */
static const char *declared_field_ty(Gen *g, const char *obj_ty, const char *field) {
    if (!obj_ty) return NULL;
    if (obj_ty[0] == '(') {
        int idx = atoi(field);
        /* split tuple elems */
        const char *q = obj_ty + 1; int depth = 0; const char *start = q; int cnt = 0;
        if (*q == ')') return NULL;
        for (;; q++) {
            if (*q == '[' || *q == '(' || *q == '<') depth++;
            else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                if (depth == 0) {
                    if (cnt == idx) {
                        char buf[256];
                        snprintf(buf, sizeof buf, "%.*s", (int)(q - start), start);
                        return hg_arena_strdup(g->arena, buf);
                    }
                    return NULL;
                }
                depth--;
            } else if (*q == ',' && depth == 0) {
                if (cnt == idx) {
                    char buf[256];
                    snprintf(buf, sizeof buf, "%.*s", (int)(q - start), start);
                    return hg_arena_strdup(g->arena, buf);
                }
                cnt++; start = q + 1;
            }
        }
    }
    char base[128]; hg_type_base(obj_ty, base, sizeof base);
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
        char inner[256] = "?"; ty_arg(obj_ty, 0, inner, sizeof inner);
        return declared_field_ty(g, inner, field);
    }
    HgNode *decl = hg_decl_lookup(base);
    if (!decl || decl->kind != ND_STRUCT) return NULL;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *f = hg_node_kid(decl, i);
        if (f->kind == ND_FIELD && strcmp(f->name, field) == 0)
            return f->kids.len ? stored_field_ty(g, decl, f) : NULL;
    }
    return NULL;
}

/* const/static scalar initializer: literals, const refs, arithmetic.
   Anything else is unsupported (SPEC §5.8 const-expr subset). */
static bool gen_const_expr(Gen *g, HgNode *n, const char *ty) {
    if (!n) return false;
    switch (n->kind) {
    case ND_INT: case ND_FLOAT: case ND_BOOL: case ND_CHAR:
    case ND_STRING: case ND_BYTES:
        gen_expr(g, n, ty);
        return true;
    case ND_UNARY:
        emit(g, "(%s", n->name);
        if (!gen_const_expr(g, hg_node_kid(n, 0), ty)) return false;
        emit(g, ")");
        return true;
    case ND_BINARY:
        emit(g, "(");
        if (!gen_const_expr(g, hg_node_kid(n, 0), ty)) return false;
        emit(g, " %s ", n->name);
        if (!gen_const_expr(g, hg_node_kid(n, 1), ty)) return false;
        emit(g, ")");
        return true;
    case ND_PATH: {
        HgNode *d = hg_decl_lookup(n->name);
        if (d && d->kind == ND_CONST && d->kids.len > 1)
            return gen_const_expr(g, hg_node_kid(d, 1), ty);
        return false;
    }
    default:
        return false;
    }
}
static bool is_static_sync_ty(const char *ty) {
    char base[128]; hg_type_base(ty ? ty : "?", base, sizeof base);
    return strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0 ||
           strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
           strcmp(base, "AtomicBool") == 0 || strcmp(base, "SyncShared") == 0 ||
           strcmp(base, "Shared") == 0;
}
static void gen_expr(Gen *g, HgNode *n, const char *expected) {
    if (!n) { emit(g, "0"); return; }
    switch (n->kind) {
    case ND_INT: {
        /* strip underscores/suffix for C; keep value */
        char buf[128]; size_t j = 0;
        for (size_t i = 0; n->name[i] && j + 1 < sizeof buf; i++)
            if (n->name[i] != '_') buf[j++] = n->name[i];
        buf[j] = 0;
        const char *ty = n->ty ? n->ty : "i64";
        if (strcmp(ty, "u64") == 0 || strcmp(ty, "usize") == 0)
            emit(g, "(uint64_t)%sULL", buf);
        else if (strcmp(ty, "i64") == 0 || strcmp(ty, "isize") == 0)
            emit(g, "(int64_t)%sLL", buf);
        else emit(g, "(%s)%s", c_type(g, ty), buf);
        break;
    }
    case ND_FLOAT: emit(g, "%s", n->name); break;
    case ND_BOOL: emit(g, "%s", n->name); break;
    case ND_CHAR: emit(g, "%d", utf8_first_cp(n->name)); break;
    case ND_BYTES: emit(g, "hg_string_from_cstr("); c_escape(g, n->name); emit(g, ")"); break;
    case ND_STRING:
        if (n->kids.len == 0) emit(g, "hg_string_new()");
        else gen_string_from(g, n, 0);
        break;
    case ND_PATH: {
        if (strcmp(n->name, "None") == 0) {
            const char *ty = expected && !strstr(expected, "?") ? expected : n->ty;
            emit(g, "(%s){ .tag = 0 }", c_type(g, ty));
            break;
        }
        Binding *b = lookup(g, n->name);
        if (b) {
            if (b->cell) emit(g, "(*(%s *)hg_cell_data(%s))", c_type(g, b->ty), b->cell_cname);
            else if (b->mut_param) emit(g, "(*%s)", b->cname);
            else emit(g, "%s", b->cname);
            break;
        }
        const char *last = strrchr(n->name, '.');
        if (last) {
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - n->name), n->name);
            if (strcmp(root, "Ordering") == 0) {
                emit(g, "%d", strcmp(last + 1, "Less") == 0 ? 0 :
                              strcmp(last + 1, "Greater") == 0 ? 2 : 1);
                break;
            }
            HgNode *decl = hg_decl_lookup(root);
            if (decl && decl->kind == ND_ENUM) {
                int tag = 0;
                for (size_t v = 0; v < decl->kids.len; v++) {
                    HgNode *var = hg_node_kid(decl, v);
                    if (var->kind == ND_VARIANT && strcmp(var->name, last + 1) == 0) tag = (int)v;
                }
                if (strcmp(root, "Ordering") == 0) emit(g, "%d", tag);
                else emit(g, "(%s){ .tag = %d }", root, tag);
                break;
            }
        }
        {
            HgNode *decl = hg_decl_lookup(n->name);
            if (decl && decl->kind == ND_FN) {
                bool ext_decl = (decl->flags & HG_FLAG_EXTERN) != 0;
                bool has_body = false;
                for (size_t i = 0; i < decl->kids.len; i++)
                    if (hg_node_kid(decl, i)->kind == ND_BLOCK) has_body = true;
                if (ext_decl && !has_body) emit(g, "%s", n->name);
                else emit(g, "hg_%s", n->name);
            } else if (decl && decl->kind == ND_CONST && decl->kids.len > 1) {
                /* const: inline initializer at use site (SPEC §5.9) */
                if (!gen_const_expr(g, hg_node_kid(decl, 1), n->ty))
                    unsupported(g, n, "const 初始化非常量表达式（SPEC §5.8）");
            } else if (decl && decl->kind == ND_STATIC &&
                       (decl->flags & HG_FLAG_EXTERN)) {
                emit(g, "%s", n->name); /* C variable */
            } else if (decl && decl->kind == ND_STATIC) {
                if (is_static_sync_ty(n->ty))
                    emit(g, "hg_static_get(&hg_static_%s, hg_static_init_%s)",
                         n->name, n->name);
                else if (strcmp(n->ty, "String") == 0 || strcmp(n->ty, "Bytes") == 0) {
                    /* immutable string static: fresh clone per use */
                    if (!gen_const_expr(g, hg_node_kid(decl, 1), n->ty))
                        unsupported(g, n, "static String 初始化非常量表达式");
                } else
                    emit(g, "hg_static_%s", n->name);
            } else emit(g, "%s", n->name); /* unresolved */
        }
        break;
    }
    case ND_CALL: gen_call(g, n, expected); break;
    case ND_FIELD_ACCESS: {
        HgNode *obj = hg_node_kid(n, 0);
        if (obj->ty && obj->ty[0] == '*') {
            emit(g, "((");
            gen_expr(g, obj, NULL);
            emit(g, ")->%s)", n->name);
            break;
        }
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        if (obj->ty && obj->ty[0] == '(') {
            /* tuple field .0 */
            if (!is_place(g, obj) && is_droppable(g, obj->ty)) {
                Temp t = new_temp(g, obj->ty, true);
                Temp r = new_temp(g, n->ty, false);
                emit(g, "({ %s = ", t.name);
                gen_expr(g, obj, NULL);
                emit(g, "; ");
                temp_activate(g, t);
                emit(g, "%s = ", r.name);
                if (is_droppable(g, n->ty))
                    emit(g, "%s(%s.v%s)", clone_fn(g, n->ty), t.name, n->name);
                else emit(g, "%s.v%s", t.name, n->name);
                emit(g, "; ");
                temp_drop_now(g, t, obj->ty);
                emit(g, "%s; })", r.name);
            } else {
                emit(g, "("); gen_expr(g, obj, NULL); emit(g, ").v%s", n->name);
            }
            break;
        }
        {
            const char *dty = declared_field_ty(g, obj->ty, n->name);
            if (dty && !repr_equal(g, dty, n->ty) &&
                strcmp(base, "Shared") != 0 && strcmp(base, "SyncShared") != 0) {
                Temp t = new_temp(g, obj->ty, true);
                Temp ft = new_temp(g, dty, true);
                Temp r = new_temp(g, n->ty, false);
                emit(g, "({ %s = ", t.name);
                gen_convert_owned(g, obj, obj->ty);
                emit(g, "; ");
                temp_activate(g, t);
                emit(g, "%s = ", ft.name);
                if (is_droppable(g, dty))
                    emit(g, "%s(%s.%s)", clone_fn(g, dty), t.name, n->name);
                else
                    emit(g, "%s.%s", t.name, n->name);
                emit(g, "; ");
                temp_activate(g, ft);
                temp_drop_now(g, t, obj->ty);
                emit(g, "%s = ", r.name);
                gen_convert_temp(g, ft.name, dty, n->ty, n);
                emit(g, "; ");
                if (ft.guard) emit(g, "%s = 0; ", ft.guard);
                emit(g, "%s; })", r.name);
                break;
            }
        }
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg(obj->ty, 0, inner, sizeof inner);
            const char *dty = declared_field_ty(g, obj->ty, n->name);
            if (!dty) dty = n->ty;
            bool sync = strcmp(base, "SyncShared") == 0;
            if (!sync && is_place(g, obj) && repr_equal(g, dty, n->ty)) {
                emit(g, "((%s *)hg_shared_data(", c_type(g, inner));
                gen_expr(g, obj, NULL);
                emit(g, "))->%s", n->name);
            } else {
                /* own the handle, copy the field out under the lock
                   (SyncShared), convert stored -> surface, drop handle */
                Temp t = new_temp(g, obj->ty, true);
                Temp ft = new_temp(g, dty, true);
                Temp r = new_temp(g, n->ty, false);
                emit(g, "({ %s = ", t.name);
                gen_owned(g, obj, obj->ty);
                emit(g, "; ");
                temp_activate(g, t);
                emit(g, "hg_shared_lock(%s); %s = ", t.name, ft.name);
                if (is_droppable(g, dty))
                    emit(g, "%s(((%s *)hg_shared_data(%s))->%s); ",
                         clone_fn(g, dty), c_type(g, inner), t.name, n->name);
                else
                    emit(g, "((%s *)hg_shared_data(%s))->%s; ",
                         c_type(g, inner), t.name, n->name);
                emit(g, "hg_shared_unlock(%s); ", t.name);
                temp_activate(g, ft);
                temp_drop_now(g, t, obj->ty);
                emit(g, "%s = ", r.name);
                gen_convert_temp(g, ft.name, dty, n->ty, n);
                emit(g, "; ");
                if (ft.guard) emit(g, "%s = 0; ", ft.guard);
                emit(g, "%s; })", r.name);
            }
        } else if (!is_place(g, obj) && is_droppable(g, obj->ty)) {
            Temp t = new_temp(g, obj->ty, true);
            emit(g, "({ %s = ", t.name);
            gen_expr(g, obj, NULL);
            emit(g, "; ");
            temp_activate(g, t);
            if (is_droppable(g, n->ty)) {
                Temp r = new_temp(g, n->ty, false);
                emit(g, "%s = %s(%s.%s); ", r.name, clone_fn(g, n->ty), t.name, n->name);
                temp_drop_now(g, t, obj->ty);
                emit(g, "%s; })", r.name);
            } else {
                Temp r = new_temp(g, n->ty, false);
                emit(g, "%s = %s.%s; ", r.name, t.name, n->name);
                temp_drop_now(g, t, obj->ty);
                emit(g, "%s; })", r.name);
            }
        } else {
            emit(g, "("); gen_expr(g, obj, NULL); emit(g, ").%s", n->name);
        }
        break;
    }
    case ND_INDEX: {
        HgNode *obj = hg_node_kid(n, 0);
        HgNode *idx = hg_node_kid(n, 1);
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        if (idx->kind == ND_RANGE) {
            if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0 ||
                strcmp(base, "List") == 0) {
                /* intermediate span retains buffer; slice retains owner,
                   then the intermediate is dropped (S5 snapshot) */
                Temp sp = new_temp(g, n->ty, false);
                Temp sr = new_temp(g, n->ty, false);
                emit(g, "({ %s = %s(", sp.name,
                     strcmp(base, "List") == 0 ? "hg_list_span" : "hg_string_span");
                gen_expr(g, obj, NULL);
                emit(g, "); %s = hg_span_slice(%s, (size_t)(", sr.name, sp.name);
                gen_expr(g, hg_node_kid(idx, 0), NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(idx, 1), NULL);
                if (strcmp(idx->name, "..=") == 0) emit(g, ") + 1");
                emit(g, "), \"%s\", %d, %d); hg_span_drop(%s); %s; })",
                     n->span.file, n->span.line, n->span.col, sp.name, sr.name);
            } else if (strcmp(base, "Span") == 0) {
                emit(g, "hg_span_slice(");
                gen_expr(g, obj, NULL);
                emit(g, ", (size_t)("); gen_expr(g, hg_node_kid(idx, 0), NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(idx, 1), NULL);
                if (strcmp(idx->name, "..=") == 0) emit(g, ") + 1");
                emit(g, "), \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
            } else {
                unsupported(g, n, "切片目标类型");
                emit(g, "hg_string_span(hg_string_new())");
            }
            break;
        }
        if (obj->ty && obj->ty[0] == '*') {
            emit(g, "((");
            gen_expr(g, obj, NULL);
            emit(g, ")[");
            gen_expr(g, idx, NULL);
            emit(g, "])");
            break;
        }
        if (strcmp(base, "Bytes") == 0) {
            emit(g, "({ HgString __bs = ");
            gen_expr(g, obj, NULL);
            emit(g, "; size_t __bi = (size_t)(");
            gen_expr(g, idx, NULL);
            emit(g, "); if (__bi >= __bs.len) ");
            emit_panic_at(g, n, "index out of bounds");
            emit(g, "; (uint8_t)__bs.data[__bi]; })");
            break;
        }
        if (strcmp(base, "Span") == 0) {
            char elem[256] = "?"; ty_arg(obj->ty, 0, elem, sizeof elem);
            emit(g, "(*(%s *)hg_span_get_at(", c_type(g, elem));
            gen_expr(g, obj, NULL);
            emit(g, ", (size_t)("); gen_expr(g, idx, NULL);
            emit(g, "), \"%s\", %d, %d))", n->span.file, n->span.line, n->span.col);
            break;
        }
        /* List index: borrow element (owned contexts clone via gen_owned) */
        emit(g, "(*(%s *)hg_list_get_at(", c_type(g, n->ty));
        gen_expr(g, obj, NULL);
        emit(g, ", (size_t)("); gen_expr(g, idx, NULL);
        emit(g, "), \"%s\", %d, %d))", n->span.file, n->span.line, n->span.col);
        break;
    }
    case ND_QUESTION: {
        /* value-position ?: unwrap or early-return (cleanup via emit_return path
           is only available in statement position; here we still run cleanups) */
        HgNode *inner = hg_node_kid(n, 0);
        char base[128]; hg_type_base(inner->ty ? inner->ty : "?", base, sizeof base);
        Temp t = new_temp(g, inner->ty, true);
        emit(g, "({ %s = ", t.name);
        gen_owned(g, inner, inner->ty);
        emit(g, "; ");
        temp_activate(g, t);
        emit(g, "if (%s.tag == 0) { ", t.name);
        if (strcmp(base, "Result") == 0)
            emit(g, "__ret = (%s){ .tag = 0, .err = %s.err }; ", c_type(g, g->ret_ty), t.name);
        else
            emit(g, "__ret = (%s){ .tag = 0 }; ", c_type(g, g->ret_ty));
        if (t.guard) emit(g, "%s = 0; ", t.guard);
        emit_cleanups_from(g, 0);
        emit(g, "hg_panic_pop(&__pf); return __ret; } ");
        if (t.guard) emit(g, "%s = 0; ", t.guard);
        emit(g, "%s.%s; })", t.name, strcmp(base, "Result") == 0 ? "ok" : "val");
        break;
    }
    case ND_AS:
        emit(g, "(%s)(", c_type(g, n->ty));
        gen_expr(g, hg_node_kid(n, 0), NULL);
        emit(g, ")");
        break;
    case ND_UNARY: {
        HgNode *e = hg_node_kid(n, 0);
        if (strcmp(n->name, "-") == 0 && is_int_ty(e->ty)) {
            emit(g, "hg_checked_neg_%s(", checked_suffix(e->ty));
            gen_expr(g, e, NULL);
            emit(g, ", \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
        } else {
            emit(g, "(%s", n->name); gen_expr(g, e, NULL); emit(g, ")");
        }
        break;
    }
    case ND_BINARY: {
        HgNode *l = hg_node_kid(n, 0), *r = hg_node_kid(n, 1);
        const char *op = n->name;
        if ((strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) &&
            l->ty && (strcmp(l->ty, "String") == 0 || strcmp(l->ty, "Bytes") == 0)) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, l, l->ty, 0);
            plans[1] = make_plan(g, r, r->ty, 0);
            if (strcmp(op, "!=") == 0) emit(g, "!");
            emit_call_plans(g, n, "hg_string_eq", NULL, 0, plans, 2, "bool", "bool");
            break;
        }
        if (strcmp(op, "+") == 0 && l->ty &&
            (strcmp(l->ty, "String") == 0 || strcmp(l->ty, "Bytes") == 0)) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, l, l->ty, 0);
            plans[1] = make_plan(g, r, r->ty, 0);
            emit_call_plans(g, n, "hg_string_concat", NULL, 0, plans, 2, "String", "String");
            break;
        }
        if ((strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
             strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
             strcmp(op, ">") == 0 || strcmp(op, ">=") == 0) &&
            l->ty && (is_var_ty(g, l->ty) || strncmp(l->ty, "dyn ", 4) == 0 ||
                      /* any non-scalar Eq/Ord type routes to its helper
                         (Map/Set/Shared/tuple/struct/...); a name list
                         here silently fell through to C == on HgList */
                      (!is_int_ty(l->ty) && strcmp(l->ty, "f64") != 0 &&
                       strcmp(l->ty, "f32") != 0 && strcmp(l->ty, "bool") != 0 &&
                       strcmp(l->ty, "char") != 0 &&
                       strcmp(l->ty, "Ordering") != 0 && l->ty[0] != '*' &&
                       hg_type_has_trait(
                           (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0)
                               ? "Eq" : "Ord", l->ty)))) {
            bool is_eq_op = strcmp(op, "==") == 0 || strcmp(op, "!=");
            ArgPlan plans[2];
            plans[0] = make_plan(g, l, l->ty, 0);
            plans[1] = make_plan(g, r, l->ty, 0);
            char *fn = arena_printf(g, "hg_%s_%s", is_eq_op ? "eq" : "cmp",
                                    mangle(g, repr_ty(g, l->ty)));
            if (is_eq_op) {
                if (strcmp(op, "!=") == 0) emit(g, "!");
                emit_call_plans(g, n, fn, NULL, 0, plans, 2, "bool", "bool");
            } else {
                Temp t = new_temp(g, "i64", false);
                emit(g, "({ %s = ", t.name);
                emit_call_plans(g, n, fn, NULL, 0, plans, 2, "i64", "i64");
                emit(g, "; %s %s 0; })", t.name, op);
            }
            break;
        }
        if (is_int_ty(l->ty) && !(r->ty && r->ty[0] == '*') &&
            (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
            strcmp(op, "*") == 0 || strcmp(op, "/") == 0 || strcmp(op, "%") == 0 ||
            strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0)) {
            const char *fn = strcmp(op, "+") == 0 ? "add" : strcmp(op, "-") == 0 ? "sub" :
                             strcmp(op, "*") == 0 ? "mul" : strcmp(op, "/") == 0 ? "div" :
                             strcmp(op, "%") == 0 ? "mod" : strcmp(op, "<<") == 0 ? "shl" : "shr";
            emit(g, "hg_checked_%s_%s(", fn, checked_suffix(l->ty));
            gen_expr(g, l, NULL);
            emit(g, ", ");
            if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) emit(g, "(int64_t)(");
            gen_expr(g, r, NULL);
            if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) emit(g, ")");
            emit(g, ", \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
            break;
        }
        emit(g, "("); gen_expr(g, l, NULL);
        emit(g, " %s ", strcmp(op, "===") == 0 ? "==" :
                        strcmp(op, "!==") == 0 ? "!=" : op);
        gen_expr(g, r, NULL); emit(g, ")");
        break;
    }
    case ND_STRUCT_LIT: {
        char root[128]; snprintf(root, sizeof root, "%s", n->name);
        char *dot = strchr(root, '.');
        bool is_variant = false;
        char vname[128] = "";
        if (dot) {
            char head[128]; snprintf(head, sizeof head, "%.*s", (int)(dot - root), root);
            HgNode *decl = hg_decl_lookup(head);
            if (decl && decl->kind == ND_ENUM) {
                is_variant = true;
                snprintf(vname, sizeof vname, "%s", dot + 1);
                *dot = 0;
            } else {
                memmove(root, dot + 1, strlen(dot + 1) + 1);
            }
        }
        if (is_variant) {
            HgNode *decl = hg_decl_lookup(root);
            int tag = 0;
            if (decl) for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind == ND_VARIANT && strcmp(var->name, vname) == 0) tag = (int)v;
            }
            HgNode *variant = NULL;
            if (decl) for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind == ND_VARIANT && strcmp(var->name, vname) == 0) variant = var;
            }
            emit(g, "(%s){ .tag = %d, .u.%s = {", root, tag, vname);
            bool first_fi = true;
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (fi->kind != ND_FIELD_INIT) continue;
                if (!first_fi) emit(g, ", ");
                first_fi = false;
                emit(g, ".%s = ", fi->name);
                const char *fty = hg_node_kid(fi, 0)->ty;
                if (variant) for (size_t q = 0; q < variant->kids.len; q++) {
                    HgNode *f = hg_node_kid(variant, q);
                    if (f->kind == ND_FIELD && strcmp(f->name, fi->name) == 0)
                        fty = f->kids.len ? stored_field_ty(g, decl, f) : fty;
                }
                gen_convert_owned(g, hg_node_kid(fi, 0), fty);
            }
            emit(g, "} }");
        } else {
            emit(g, "(%s){", root);
            bool first_fi = true;
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (fi->kind != ND_FIELD_INIT) continue;
                if (!first_fi) emit(g, ", ");
                first_fi = false;
                emit(g, ".%s = ", fi->name);
                const char *fty = declared_field_ty(g, root, fi->name);
                gen_convert_owned(g, hg_node_kid(fi, 0),
                                  fty ? fty : hg_node_kid(fi, 0)->ty);
            }
            emit(g, "}");
        }
        break;
    }
    case ND_TUPLE_LIT: {
        if (n->kids.len == 0) { emit(g, "0"); break; }
        emit(g, "(%s){", c_type(g, n->ty));
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *e = hg_node_kid(n, i);
            if (i) emit(g, ", ");
            emit(g, ".v%zu = ", i);
            const char *ety = declared_field_ty(g, n->ty, arena_printf(g, "%zu", i));
            gen_convert_owned(g, e, ety ? ety : e->ty);
        }
        emit(g, "}");
        break;
    }
    case ND_LIST_LIT: {
        char elem[256] = "i64";
        ty_arg(n->ty, 0, elem, sizeof elem);
        Temp list = new_temp(g, n->ty, true);
        char *cf = clone_elem_fn(g, elem), *df = drop_elem_fn(g, elem);
        emit(g, "({ %s = hg_list_new_typed(sizeof(%s), %s, %s); ",
             list.name, c_type(g, elem), cf ? cf : "NULL", df ? df : "NULL");
        temp_activate(g, list);
        if (n->aux && strcmp(n->aux, "repeat") == 0) {
            HgNode *v = hg_node_kid(n, 0);
            emit(g, "for (size_t __ri = 0; __ri < (size_t)(");
            gen_expr(g, hg_node_kid(n, 1), NULL);
            emit(g, "); __ri++) { %s __e = ", c_type(g, elem));
            gen_convert_owned(g, v, elem);
            emit(g, "; hg_list_push_copy(&%s, &__e, sizeof __e); } ", list.name);
        } else {
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *e = hg_node_kid(n, i);
                Temp et = new_temp(g, elem, true);
                emit(g, "%s = ", et.name);
                gen_convert_owned(g, e, elem);
                emit(g, "; ");
                temp_activate(g, et);
                emit(g, "hg_list_push_copy(&%s, &%s, sizeof %s); ", list.name, et.name, et.name);
                if (et.guard) emit(g, "%s = 0; ", et.guard);
            }
        }
        if (list.guard) emit(g, "%s = 0; ", list.guard);
        emit(g, "%s; })", list.name);
        break;
    }
    case ND_IF: case ND_MATCH: case ND_BLOCK: {
        Temp t = new_temp(g, n->ty, false);
        emit(g, "({ ");
        gen_assign_expr(g, t.name, n->ty, n, expected);
        emit(g, "%s; })", t.name);
        break;
    }
    case ND_RETURN:
        emit(g, "({ ");
        emit_return(g, n);
        emit(g, "0; })");
        break;
    case ND_BREAK: emit(g, "({ "); emit_break_continue(g, true); emit(g, "0; })"); break;
    case ND_CONTINUE: emit(g, "({ "); emit_break_continue(g, false); emit(g, "0; })"); break;
    case ND_CLOSURE: gen_closure_create(g, n); break;
    case ND_RANGE: unsupported(g, n, "范围值（仅 for 迭代）"); emit(g, "0"); break;
    case ND_UNSAFE: {
        Temp t = new_temp(g, n->ty, false);
        emit(g, "({ ");
        gen_assign_expr(g, t.name, n->ty, n, expected);
        emit(g, "%s; })", t.name);
        break;
    }
    default: unsupported(g, n, hg_node_kind_name(n->kind)); emit(g, "0"); break;
    }
}

/* literal pattern equality against an access expression (S8: nested
   literal sub-patterns like Some('+') must actually compare) */
static void emit_pat_literal_eq(Gen *g, const char *access, HgNode *pat) {
    const char *ty = pat->ty ? pat->ty : "?";
    const char *name = pat->name ? pat->name : "";
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
        emit(g, "hg_string_eq_cstr(%s, \"", access);
        for (const char *q = name; *q; q++) {
            if (*q == '"' || *q == '\\') emit(g, "\\%c", *q);
            else if (*q == '\n') emit(g, "\\n");
            else emit(g, "%c", *q);
        }
        emit(g, "\")");
    } else if (strcmp(ty, "char") == 0) {
        emit(g, "%s == %d", access, utf8_first_cp(name));
    } else if (strcmp(name, "true") == 0 || strcmp(name, "false") == 0) {
        emit(g, "%s == %s", access, name);
    } else if (name[0] && (unsigned char)name[0] >= 0x80) {
        emit(g, "%s == %d", access, utf8_first_cp(name));
    } else if (strlen(name) == 1 && !isdigit((unsigned char)name[0])) {
        emit(g, "%s == %d", access, (unsigned char)name[0]);
    } else {
        emit(g, "%s == %s", access, name);
    }
}

/* ---- assignment-form expressions (match/if/block) ---- */
static void gen_assign_expr(Gen *g, const char *target, const char *target_ty,
                            HgNode *n, const char *expected) {
    if (n->kind == ND_MATCH) {
        HgNode *scrut = hg_node_kid(n, 0);
        Temp st = new_temp(g, scrut->ty, true);
        emit(g, "%s = ", st.name);
        gen_owned(g, scrut, scrut->ty);
        emit(g, ";\n");
        temp_activate(g, st);
        char base[128]; hg_type_base(scrut->ty ? scrut->ty : "?", base, sizeof base);
        bool is_option = strcmp(base, "Option") == 0;
        bool is_result = strcmp(base, "Result") == 0;
        HgNode *decl = hg_decl_lookup(base);
        bool is_enum = decl && decl->kind == ND_ENUM;
        /* done-flag chain (not else-if) so a failed guard falls through
           to the next arm, per match semantics */
        Temp done = new_temp(g, "bool", false);
        emit(g, "%s = false;\n", done.name);
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            HgNode *pat = hg_node_kid(arm, 0);
            HgNode *body = NULL, *guard = NULL;
            for (size_t j = 1; j < arm->kids.len; j++) {
                HgNode *k = hg_node_kid(arm, j);
                if (k->aux && strcmp(k->aux, "guard") == 0) guard = k; else body = k;
            }
            emit(g, "if (!%s && (", done.name);
            const char *aux = pat->aux ? pat->aux : "";
            if (strcmp(aux, "wildcard") == 0 || strcmp(aux, "binding") == 0) {
                emit(g, "1");
            } else if (strcmp(aux, "literal") == 0) {
                emit_pat_literal_eq(g, st.name, pat);
            } else if (strcmp(aux, "tuple") == 0) {
                emit(g, "1");
                for (size_t j = 0; j < pat->kids.len; j++) {
                    HgNode *sub = hg_node_kid(pat, j);
                    if (sub->aux && strcmp(sub->aux, "literal") == 0) {
                        emit(g, " && ");
                        emit_pat_literal_eq(g, arena_printf(g, "%s.v%zu", st.name, j), sub);
                    }
                }
            } else {
                const char *vname = strrchr(pat->name, '.');
                vname = vname ? vname + 1 : pat->name;
                if (is_option) emit(g, "%s.tag == %d", st.name, strcmp(vname, "Some") == 0 ? 1 : 0);
                else if (is_result) emit(g, "%s.tag == %d", st.name, strcmp(vname, "Ok") == 0 ? 1 : 0);
                else if (is_enum) {
                    int tag = -1;
                    for (size_t v = 0; v < decl->kids.len; v++) {
                        HgNode *var = hg_node_kid(decl, v);
                        if (var->kind == ND_VARIANT && strcmp(var->name, vname) == 0) tag = (int)v;
                    }
                    emit(g, "%s.tag == %d", st.name, tag);
                } else emit(g, "1");
                /* nested literal sub-patterns: Some('+'), Ok(0),
                   Variant(1, x), Struct { f: 1 } */
                {
                    const char *vname2 = pat->name ? strrchr(pat->name, '.') : NULL;
                    vname2 = vname2 ? vname2 + 1 : (pat->name ? pat->name : "");
                    for (size_t j = 0; j < pat->kids.len; j++) {
                        HgNode *sub = hg_node_kid(pat, j);
                        HgNode *lit = NULL;
                        char acc[256];
                        if (sub->aux && strcmp(sub->aux, "literal") == 0) {
                            lit = sub;
                            if (is_option) snprintf(acc, sizeof acc, "%s.val", st.name);
                            else if (is_result)
                                snprintf(acc, sizeof acc, "%s.%s", st.name,
                                         strcmp(vname2, "Ok") == 0 ? "ok" : "err");
                            else if (is_enum)
                                snprintf(acc, sizeof acc, "%s.u.%s.v%zu", st.name, vname2, j);
                            else snprintf(acc, sizeof acc, "%s", st.name);
                        } else if (sub->aux && strcmp(sub->aux, "field") == 0 &&
                                   sub->kids.len &&
                                   hg_node_kid(sub, 0)->aux &&
                                   strcmp(hg_node_kid(sub, 0)->aux, "literal") == 0) {
                            lit = hg_node_kid(sub, 0);
                            if (is_enum)
                                snprintf(acc, sizeof acc, "%s.u.%s.%s", st.name, vname2, sub->name);
                            else
                                snprintf(acc, sizeof acc, "%s.%s", st.name, sub->name);
                        }
                        if (lit) {
                            emit(g, " && ");
                            emit_pat_literal_eq(g, acc, lit);
                        }
                    }
                }
            }
            emit(g, ")) {\n");
            scope_push(g);
            if (pat->aux && strcmp(pat->aux, "binding") == 0) {
                Binding *b = register_binding(g, pat->name, scrut->ty, false, true, true);
                emit(g, "%s = ", b->cname);
                if (is_droppable(g, scrut->ty)) emit(g, "%s(%s)", clone_fn(g, scrut->ty), st.name);
                else emit(g, "%s", st.name);
                emit(g, ";\n");
                if (b->guard) emit(g, "%s = 1;\n", b->guard);
            }
            for (size_t j = 0; j < pat->kids.len; j++) {
                HgNode *sub = hg_node_kid(pat, j);
                const char *vname = strrchr(pat->name, '.');
                vname = vname ? vname + 1 : pat->name;
                if (sub->aux && strcmp(sub->aux, "field") == 0) {
                    const char *bind_name = sub->kids.len && hg_node_kid(sub, 0)->name
                        ? hg_node_kid(sub, 0)->name : sub->name;
                    if (strcmp(bind_name, "..") == 0) continue;
                    const char *fty = sub->ty ? sub->ty : "?";
                    if (!sub->ty || strcmp(sub->ty, "?") == 0) {
                        HgNode *d2 = hg_decl_lookup(base);
                        if (d2) for (size_t v = 0; v < d2->kids.len; v++) {
                            HgNode *var = hg_node_kid(d2, v);
                            if (var->kind != ND_VARIANT || strcmp(var->name, vname) != 0) continue;
                            for (size_t f = 0; f < var->kids.len; f++) {
                                HgNode *fld = hg_node_kid(var, f);
                                if (fld->kind == ND_FIELD && strcmp(fld->name, sub->name) == 0)
                                    fty = hg_type_string(g->arena, hg_node_kid(fld, 0));
                            }
                        }
                    }
                    Binding *b = register_binding(g, bind_name, fty, false, true, true);
                    emit(g, "%s = ", b->cname);
                    if (is_droppable(g, fty))
                        emit(g, "%s(%s.u.%s.%s)", clone_fn(g, fty), st.name, vname, sub->name);
                    else emit(g, "%s.u.%s.%s", st.name, vname, sub->name);
                    emit(g, ";\n");
                    if (b->guard) emit(g, "%s = 1;\n", b->guard);
                } else if (sub->aux && strcmp(sub->aux, "binding") == 0) {
                    const char *bty = sub->ty ? sub->ty : "?";
                    Binding *b = register_binding(g, sub->name, bty, false, true, true);
                    emit(g, "%s = ", b->cname);
                    const char *access = NULL;
                    char acc[256];
                    if (is_option) snprintf(acc, sizeof acc, "%s.val", st.name);
                    else if (is_result)
                        snprintf(acc, sizeof acc, "%s.%s", st.name,
                                 strcmp(vname, "Ok") == 0 ? "ok" : "err");
                    else if (is_enum)
                        snprintf(acc, sizeof acc, "%s.u.%s.v%zu", st.name, vname, j);
                    else snprintf(acc, sizeof acc, "%s", st.name);
                    access = acc;
                    const char *stored_ty = bty;
                    if (is_enum) {
                        char sbase2[128]; hg_type_base(scrut->ty, sbase2, sizeof sbase2);
                        HgNode *sdecl = hg_decl_lookup(sbase2);
                        if (sdecl) for (size_t v = 0; v < sdecl->kids.len; v++) {
                            HgNode *var = hg_node_kid(sdecl, v);
                            if (var->kind != ND_VARIANT || strcmp(var->name, vname) != 0) continue;
                            size_t fi = 0;
                            for (size_t q = 0; q < var->kids.len; q++) {
                                HgNode *f = hg_node_kid(var, q);
                                if (f->kind != ND_FIELD) continue;
                                if (fi == j)
                                    stored_ty = f->kids.len
                                        ? stored_field_ty(g, sdecl, f) : bty;
                                fi++;
                            }
                        }
                    }
                    if (!repr_equal(g, stored_ty, bty)) {
                        Temp ft = new_temp(g, stored_ty, true);
                        Temp rt = new_temp(g, bty, false);
                        emit(g, "({ %s = ", ft.name);
                        if (is_droppable(g, stored_ty))
                            emit(g, "%s(%s)", clone_fn(g, stored_ty), access);
                        else emit(g, "%s", access);
                        emit(g, "; ");
                        temp_activate(g, ft);
                        emit(g, "%s = ", rt.name);
                        gen_convert_temp(g, ft.name, stored_ty, bty, sub);
                        emit(g, "; ");
                        if (ft.guard) emit(g, "%s = 0; ", ft.guard);
                        emit(g, "%s; })", rt.name);
                    } else if (is_droppable(g, bty))
                        emit(g, "%s(%s)", clone_fn(g, bty), access);
                    else emit(g, "%s", access);
                    emit(g, ";\n");
                    if (b->guard) emit(g, "%s = 1;\n", b->guard);
                }
            }
            if (guard) { emit(g, "if ("); gen_expr(g, guard, NULL); emit(g, ") {\n"); }
            emit(g, "%s = true;\n", done.name);
            if (target) {
                if (body->kind == ND_BLOCK) gen_block(g, body, target, target_ty);
                else if (body->ty && strcmp(body->ty, "!") == 0)
                    gen_stmt_expr_discard(g, body);
                else {
                    emit(g, "%s = ", target);
                    gen_convert_owned(g, body, target_ty);
                    emit(g, ";\n");
                }
            } else {
                if (body->kind == ND_BLOCK) gen_block(g, body, NULL, NULL);
                else gen_stmt_expr_discard(g, body);
            }
            if (guard) emit(g, "}\n");
            scope_pop(g);
            emit(g, "}\n");
        }
        temp_drop_now(g, st, scrut->ty);
        return;
    }
    if (n->kind == ND_IF) {
        HgNode *cond = hg_node_kid(n, 0);
        if (cond->kind == ND_LET) {
            HgNode *pat = hg_node_kid(cond, 0);
            HgNode *init = hg_node_kid(cond, 1);
            Temp t = new_temp(g, init->ty, true);
            emit(g, "%s = ", t.name);
            gen_owned(g, init, init->ty);
            emit(g, ";\n");
            temp_activate(g, t);
            emit(g, "if (%s.tag == 1) {\n", t.name);
            scope_push(g);
            if (pat->kids.len && hg_node_kid(pat, 0)->name) {
                HgNode *bind = hg_node_kid(pat, 0);
                const char *bty = bind->ty ? bind->ty : "?";
                Binding *b = register_binding(g, bind->name, bty, false, true, true);
                emit(g, "%s = ", b->cname);
                if (is_droppable(g, bty)) emit(g, "%s(%s.val)", clone_fn(g, bty), t.name);
                else emit(g, "%s.val", t.name);
                emit(g, ";\n");
                if (b->guard) emit(g, "%s = 1;\n", b->guard);
            }
            gen_block(g, hg_node_kid(n, 1), target, target_ty);
            scope_pop(g);
            emit(g, "}");
            if (n->kids.len > 2) {
                emit(g, " else {\n");
                HgNode *els = hg_node_kid(n, 2);
                if (els->kind == ND_BLOCK) gen_block(g, els, target, target_ty);
                else gen_assign_expr(g, target, target_ty, els, expected);
                emit(g, "}");
            }
            emit(g, "\n");
            temp_drop_now(g, t, init->ty);
            return;
        }
        emit(g, "if ("); gen_expr(g, cond, NULL); emit(g, ") {\n");
        gen_block(g, hg_node_kid(n, 1), target, target_ty);
        emit(g, "}");
        if (n->kids.len > 2) {
            emit(g, " else {\n");
            HgNode *els = hg_node_kid(n, 2);
            if (els->kind == ND_BLOCK) gen_block(g, els, target, target_ty);
            else if (target) gen_assign_expr(g, target, target_ty, els, expected);
            else gen_stmt_expr_discard(g, els);
            emit(g, "}");
        }
        emit(g, "\n");
        return;
    }
    if (n->kind == ND_BLOCK) { gen_block(g, n, target, target_ty); return; }
    if (n->kind == ND_UNSAFE) { gen_block(g, hg_node_kid(n, 0), target, target_ty); return; }
    if (target) {
        emit(g, "%s = ", target);
        gen_convert_owned(g, n, target_ty);
        emit(g, ";\n");
    } else {
        gen_stmt_expr_discard(g, n);
    }
    (void)expected;
}

/* Evaluate an expression statement, dropping an owned droppable result. */
static void gen_stmt_expr_discard(Gen *g, HgNode *e) {
    if (e->kind == ND_RETURN) { emit_return(g, e); return; }
    if (e->kind == ND_BREAK) { emit_break_continue(g, true); return; }
    if (e->kind == ND_CONTINUE) { emit_break_continue(g, false); return; }
    if (e->kind == ND_IF || e->kind == ND_MATCH || e->kind == ND_BLOCK ||
        e->kind == ND_UNSAFE) {
        gen_assign_expr(g, NULL, NULL, e, NULL);
        return;
    }
    if (e->kind == ND_WHILE || e->kind == ND_FOR || e->kind == ND_LOOP) {
        gen_loop(g, e);
        return;
    }
    if (is_droppable(g, e->ty) && !is_place(g, e)) {
        Temp t = new_temp(g, e->ty, true);
        emit(g, "%s = ", t.name);
        gen_expr(g, e, NULL);
        emit(g, ";\n");
        temp_activate(g, t);
        temp_drop_now(g, t, e->ty);
        return;
    }
    gen_expr(g, e, NULL);
    emit(g, ";\n");
}

/* ---- loops ---- */
static void gen_loop(Gen *g, HgNode *e) {
    if (e->kind == ND_WHILE) {
        HgNode *cond = hg_node_kid(e, 0);
        LoopInfo *li = hg_arena_alloc(g->arena, sizeof *li);
        li->break_start = g->cleanups.len;
        li->continue_start = g->cleanups.len;
        hg_vec_push(&g->loops, li);
        if (cond->kind == ND_LET) {
            HgNode *pat = hg_node_kid(cond, 0);
            HgNode *init = hg_node_kid(cond, 1);
            Temp t = new_temp(g, init->ty, true);
            emit(g, "while (1) {\n");
            scope_push(g);
            li->continue_start = g->cleanups.len;
            emit(g, "%s = ", t.name);
            gen_owned(g, init, init->ty);
            emit(g, ";\n");
            temp_activate(g, t);
            emit(g, "if (%s.tag == 0) { ", t.name);
            emit_cleanups_from(g, li->break_start);
            emit(g, "break; }\n");
            if (pat->kids.len && hg_node_kid(pat, 0)->name) {
                HgNode *bind = hg_node_kid(pat, 0);
                const char *bty = bind->ty ? bind->ty : "?";
                Binding *b = register_binding(g, bind->name, bty, false, true, true);
                emit(g, "%s = ", b->cname);
                if (is_droppable(g, bty)) emit(g, "%s(%s.val)", clone_fn(g, bty), t.name);
                else emit(g, "%s.val", t.name);
                emit(g, ";\n");
                if (b->guard) emit(g, "%s = 1;\n", b->guard);
            }
            gen_block(g, hg_node_kid(e, 1), NULL, NULL);
            scope_pop(g);
            emit(g, "}\n");
        } else {
            emit(g, "while (");
            gen_expr(g, cond, NULL);
            emit(g, ") {\n");
            li->continue_start = g->cleanups.len;
            gen_block(g, hg_node_kid(e, 1), NULL, NULL);
            emit(g, "}\n");
        }
        g->loops.len--;
        return;
    }
    if (e->kind == ND_LOOP) {
        LoopInfo *li = hg_arena_alloc(g->arena, sizeof *li);
        li->break_start = g->cleanups.len;
        li->continue_start = g->cleanups.len;
        hg_vec_push(&g->loops, li);
        emit(g, "while (1) {\n");
        gen_block(g, hg_node_kid(e, 0), NULL, NULL);
        emit(g, "}\n");
        g->loops.len--;
        return;
    }
    /* ND_FOR */
    HgNode *pat = hg_node_kid(e, 0);
    HgNode *iter = hg_node_kid(e, 1);
    HgNode *body = hg_node_kid(e, 2);
    const char *elem_ty = pat->ty ? pat->ty : "?";
    LoopInfo *li = hg_arena_alloc(g->arena, sizeof *li);
    li->break_start = g->cleanups.len;
    li->continue_start = g->cleanups.len;
    hg_vec_push(&g->loops, li);
    if (iter->kind == ND_RANGE) {
        Binding *b = NULL;
        scope_push(g);
        b = register_binding(g, pat->name, elem_ty, false, false, true);
        emit(g, "for (%s = ", b->cname);
        gen_expr(g, hg_node_kid(iter, 0), NULL);
        emit(g, "; %s %s ", b->cname, strcmp(iter->name, "..=") == 0 ? "<=" : "<");
        gen_expr(g, hg_node_kid(iter, 1), NULL);
        emit(g, "; %s++) {\n", b->cname);
        li->continue_start = g->cleanups.len;
        gen_block(g, body, NULL, NULL);
        emit(g, "}\n");
        scope_pop(g);
    } else {
        char base[128]; hg_type_base(iter->ty ? iter->ty : "?", base, sizeof base);
        bool is_string = strcmp(base, "String") == 0;
        bool is_chars = strcmp(base, "Chars") == 0;
        bool is_span = strcmp(base, "Span") == 0;
        if (!is_string && !is_chars && !is_span &&
            strcmp(base, "List") != 0 && strcmp(base, "Map") != 0 &&
            strcmp(base, "Set") != 0 && hg_impl_lookup("Iterator", base)) {
            /* for x in it: drive Iterator::next(mut self) */
            char opt_ty[300]; snprintf(opt_ty, sizeof opt_ty, "Option<%s>", elem_ty);
            Temp it = new_temp(g, iter->ty, true);
            emit(g, "%s = ", it.name);
            gen_owned(g, iter, iter->ty);
            emit(g, ";\n");
            temp_activate(g, it);
            li->break_start = g->cleanups.len - (it.guard ? 1 : 0);
            Temp o = new_temp(g, opt_ty, false);
            emit(g, "for (;;) {\n%s = hg_%s_next(&%s);\nif (%s.tag == 0) break;\n",
                 o.name, base, it.name, o.name);
            scope_push(g);
            li->continue_start = g->cleanups.len;
            Binding *b = register_binding(g, pat->name, elem_ty, false, true, true);
            emit(g, "%s = %s.val;\n", b->cname, o.name);
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
            gen_block(g, body, NULL, NULL);
            scope_pop(g);
            emit(g, "}\n");
            temp_drop_now(g, it, iter->ty);
            g->loops.len--;
            return;
        }
        /* snapshot: clone the container so iteration sees a stable COW view */
        Temp it = new_temp(g, iter->ty, true);
        emit(g, "%s = ", it.name);
        gen_owned(g, iter, iter->ty);
        emit(g, ";\n");
        temp_activate(g, it);
        li->break_start = g->cleanups.len - (it.guard ? 1 : 0);
        Temp idx = new_temp(g, "usize", false);
        if (is_chars) emit(g, "%s = %s.pos;\n", idx.name, it.name);
        emit(g, "for (%s = %s; %s < %s; %s++) {\n", idx.name,
             is_chars ? idx.name : "0", idx.name,
             is_string ? arena_printf(g, "%s.len", it.name) :
             is_chars ? arena_printf(g, "%s.s.len", it.name) :
             is_span ? arena_printf(g, "%s.len", it.name) :
                       arena_printf(g, "hg_list_len(%s)", it.name),
             idx.name);
        scope_push(g);
        li->continue_start = g->cleanups.len;
        Binding *b = register_binding(g, pat->name, elem_ty, false, true, true);
        if (is_string || is_chars) {
            Temp adv = new_temp(g, "usize", false);
            if (is_chars)
                emit(g, "%s = hg_utf8_decode(%s.s.data + %s, %s.s.len - %s, &%s);\n",
                     b->cname, it.name, idx.name, it.name, idx.name, adv.name);
            else
                emit(g, "%s = hg_utf8_decode(%s.data + %s, %s.len - %s, &%s);\n",
                     b->cname, it.name, idx.name, it.name, idx.name, adv.name);
            emit(g, "%s += %s - 1;\n", idx.name, adv.name);
        } else if (is_span) {
            emit(g, "%s = ", b->cname);
            if (is_droppable(g, elem_ty))
                emit(g, "%s(*(%s *)hg_span_get_at(%s, %s, \"%s\", %d, %d))",
                     clone_fn(g, elem_ty), c_type(g, elem_ty), it.name, idx.name,
                     e->span.file, e->span.line, e->span.col);
            else
                emit(g, "*(%s *)hg_span_get_at(%s, %s, \"%s\", %d, %d)",
                     c_type(g, elem_ty), it.name, idx.name,
                     e->span.file, e->span.line, e->span.col);
            emit(g, ";\n");
        } else {
            emit(g, "%s = ", b->cname);
            if (is_droppable(g, elem_ty))
                emit(g, "%s(*(%s *)hg_list_get_at(%s, %s, \"%s\", %d, %d))",
                     clone_fn(g, elem_ty), c_type(g, elem_ty), it.name, idx.name,
                     e->span.file, e->span.line, e->span.col);
            else
                emit(g, "*(%s *)hg_list_get_at(%s, %s, \"%s\", %d, %d)",
                     c_type(g, elem_ty), it.name, idx.name,
                     e->span.file, e->span.line, e->span.col);
            emit(g, ";\n");
        }
        if (b->guard) emit(g, "%s = 1;\n", b->guard);
        gen_block(g, body, NULL, NULL);
        scope_pop(g);
        emit(g, "}\n");
        temp_drop_now(g, it, iter->ty);
    }
    g->loops.len--;
}

/* ---- statements and blocks ---- */
static bool contains_control(HgNode *n) {
    if (!n) return false;
    if (n->kind == ND_RETURN || n->kind == ND_BREAK || n->kind == ND_CONTINUE)
        return true;
    for (size_t i = 0; i < n->kids.len; i++)
        if (contains_control(hg_node_kid(n, i))) return true;
    return false;
}
static void gen_stmt(Gen *g, HgNode *n) {
    emit_line(g, n);
    switch (n->kind) {
    case ND_LET: {
        HgNode *pat = hg_node_kid(n, 0);
        const char *annot = NULL;
        HgNode *init = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE) annot = hg_type_string(g->arena, k);
            else init = k;
        }
        const char *ty = annot ? annot : (init ? init->ty : "?");
        if (!pat->aux || strcmp(pat->aux, "wildcard") == 0) {
            if (init) gen_stmt_expr_discard(g, init);
            return;
        }
        if (strcmp(pat->aux, "tuple") == 0 && init) {
            Temp t = new_temp(g, ty, true);
            emit(g, "%s = ", t.name);
            gen_convert_owned(g, init, ty);
            emit(g, ";\n");
            temp_activate(g, t);
            for (size_t i = 0; i < pat->kids.len; i++) {
                HgNode *sub = hg_node_kid(pat, i);
                if (!sub->aux || strcmp(sub->aux, "binding") != 0) continue;
                const char *bty = sub->ty ? sub->ty : "?";
                Binding *bb = register_binding(g, sub->name, bty, false, true, true);
                emit(g, "%s = ", bb->cname);
                if (is_droppable(g, bty))
                    emit(g, "%s(%s.v%zu)", clone_fn(g, bty), t.name, i);
                else
                    emit(g, "%s.v%zu", t.name, i);
                emit(g, ";\n");
                if (bb->guard) emit(g, "%s = 1;\n", bb->guard);
            }
            temp_drop_now(g, t, ty);
            break;
        }
        if (strcmp(pat->aux, "binding") != 0) {
            unsupported(g, n, "解构绑定（struct/variant 模式）");
            return;
        }
        if ((n->flags & HG_FLAG_CELL_CAPTURE) && init) {
            /* Evaluate init before registering the binding so a
               shadowing initializer still reads the outer binding
               (SPEC §4.3: let x = x + 1). */
            Temp t = new_temp(g, ty, true);
            emit(g, "%s = ", t.name);
            gen_convert_owned(g, init, ty);
            emit(g, ";\n");
            temp_activate(g, t);
            Binding *b = register_cell_binding(g, pat->name, ty);
            char *df = drop_elem_fn(g, ty);
            char *tf = trace_elem_fn(g, ty);
            emit(g, "%s = hg_cell_new_typed(&%s, sizeof %s, %s, %s, %s);\n",
                 b->cell_cname, t.name, t.name, df ? df : "NULL",
                 tf ? tf : "NULL",
                 (n->flags & HG_FLAG_CELL_MUTEX) ? "true" : "false");
            if (t.guard) emit(g, "%s = 0;\n", t.guard);
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
            break;
        }
        if (!init) {
            Binding *b = register_binding(g, pat->name, ty, false, true, true);
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
            break;
        }
        /* Evaluate init into a temp before registering the binding:
           a shadowing initializer (let x = x + 1, SPEC §4.3) must
           read the outer x, not the zero-initialized new binding. */
        Temp t = new_temp(g, ty, true);
        if (init->kind == ND_MATCH || init->kind == ND_IF ||
            init->kind == ND_BLOCK || init->kind == ND_UNSAFE) {
            gen_assign_expr(g, t.name, ty, init, ty);
        } else {
            emit(g, "%s = ", t.name);
            gen_convert_owned(g, init, ty);
            emit(g, ";\n");
        }
        temp_activate(g, t);
        Binding *b = register_binding(g, pat->name, ty, false, true, true);
        emit(g, "%s = %s;\n", b->cname, t.name);
        if (t.guard) emit(g, "%s = 0;\n", t.guard);
        if (b->guard) emit(g, "%s = 1;\n", b->guard);
        break;
    }
    case ND_ASSIGN: {
        HgNode *place = hg_node_kid(n, 0);
        HgNode *rhs = hg_node_kid(n, 1);
        const char *ty = place->ty ? place->ty : rhs->ty;
        if (place->kind == ND_FIELD_ACCESS) {
            HgNode *pobj = hg_node_kid(place, 0);
            const char *dty = declared_field_ty(g, pobj->ty, place->name);
            if (dty) ty = dty;
        }
        if (strcmp(n->name, "=") == 0 && is_sync_field(place)) {
            HgNode *pobj = hg_node_kid(place, 0);
            char inner[256] = "?"; ty_arg(pobj->ty, 0, inner, sizeof inner);
            Temp t = new_temp(g, ty, true);
            emit(g, "%s = ", t.name);
            gen_convert_owned(g, rhs, ty);
            emit(g, ";\n");
            temp_activate(g, t);
            Temp sh = new_temp(g, pobj->ty, true);
            emit(g, "%s = ", sh.name);
            gen_owned(g, pobj, pobj->ty);
            emit(g, ";\n");
            temp_activate(g, sh);
            emit(g, "hg_shared_lock(%s);\n", sh.name);
            if (is_droppable(g, ty))
                emit(g, "%s(((%s *)hg_shared_data(%s))->%s);\n",
                     drop_fn(g, ty), c_type(g, inner), sh.name, place->name);
            emit(g, "((%s *)hg_shared_data(%s))->%s = %s;\n",
                 c_type(g, inner), sh.name, place->name, t.name);
            if (t.guard) emit(g, "%s = 0;\n", t.guard);
            emit(g, "hg_shared_unlock(%s);\n", sh.name);
            temp_drop_now(g, sh, pobj->ty);
        } else if (strcmp(n->name, "=") == 0) {
            Temp t = new_temp(g, ty, true);
            emit(g, "%s = ", t.name);
            gen_convert_owned(g, rhs, ty);
            emit(g, ";\n");
            temp_activate(g, t);
            if (is_droppable(g, ty)) {
                emit(g, "%s(*(", drop_fn(g, ty));
                gen_place_ptr(g, place);
                emit(g, "));\n");
            }
            emit(g, "*(");
            gen_place_ptr(g, place);
            emit(g, ") = %s;\n", t.name);
            if (t.guard) emit(g, "%s = 0;\n", t.guard);
            if (place->kind == ND_PATH) {
                Binding *b = lookup(g, place->name);
                if (b && b->guard) emit(g, "%s = 1;\n", b->guard);
            }
        } else if (is_sync_field(place)) {
            /* locked snapshot, compute, locked writeback (single-task S6;
               S7 keeps the lock across the update) */
            char op[4];
            snprintf(op, sizeof op, "%.*s", (int)strlen(n->name) - 1, n->name);
            const char *sty = place->ty ? place->ty : ty;
            Temp cur = new_temp(g, sty, true);
            emit(g, "%s = ", cur.name);
            gen_expr(g, place, NULL); /* locked snapshot */
            emit(g, ";\n");
            temp_activate(g, cur);
            Temp nv = new_temp(g, sty, true);
            emit(g, "%s = ", nv.name);
            if (strcmp(op, "+") == 0 && (strcmp(sty, "String") == 0 || strcmp(sty, "Bytes") == 0)) {
                Temp rt = new_temp(g, "String", true);
                emit(g, "hg_string_clone(%s); %s = ", cur.name, rt.name);
                gen_owned(g, rhs, "String");
                emit(g, "; ");
                temp_activate(g, rt);
                emit(g, "hg_string_push_str(&%s, %s); ", nv.name, rt.name);
                temp_drop_now(g, rt, "String");
                emit(g, "%s", nv.name);
            } else if (is_int_ty(sty)) {
                const char *fn = strcmp(op, "+") == 0 ? "add" : strcmp(op, "-") == 0 ? "sub" :
                                 strcmp(op, "*") == 0 ? "mul" : strcmp(op, "/") == 0 ? "div" :
                                 strcmp(op, "%") == 0 ? "mod" : strcmp(op, "<<") == 0 ? "shl" : "shr";
                emit(g, "hg_checked_%s_%s(%s, ", fn, checked_suffix(sty), cur.name);
                if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) emit(g, "(int64_t)(");
                gen_expr(g, rhs, NULL);
                if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) emit(g, ")");
                emit(g, ", \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
            } else {
                emit(g, "%s %s (", cur.name, op);
                gen_expr(g, rhs, NULL);
                emit(g, ")");
            }
            emit(g, ";\n");
            temp_activate(g, nv);
            temp_drop_now(g, cur, sty);
            /* write back through the locked assignment path */
            HgNode *pobj = hg_node_kid(place, 0);
            char inner[256] = "?"; ty_arg(pobj->ty, 0, inner, sizeof inner);
            Temp sv = new_temp(g, ty, true);
            emit(g, "%s = ", sv.name);
            gen_convert_temp(g, nv.name, sty, ty, n);
            emit(g, ";\n");
            if (nv.guard) emit(g, "%s = 0;\n", nv.guard);
            temp_activate(g, sv);
            Temp sh = new_temp(g, pobj->ty, true);
            emit(g, "%s = ", sh.name);
            gen_owned(g, pobj, pobj->ty);
            emit(g, ";\n");
            temp_activate(g, sh);
            emit(g, "hg_shared_lock(%s);\n", sh.name);
            if (is_droppable(g, ty))
                emit(g, "%s(((%s *)hg_shared_data(%s))->%s);\n",
                     drop_fn(g, ty), c_type(g, inner), sh.name, place->name);
            emit(g, "((%s *)hg_shared_data(%s))->%s = %s;\n",
                 c_type(g, inner), sh.name, place->name, sv.name);
            if (sv.guard) emit(g, "%s = 0;\n", sv.guard);
            emit(g, "hg_shared_unlock(%s);\n", sh.name);
            temp_drop_now(g, sh, pobj->ty);
        } else {
            /* compound assignment: a op= b  ==  a = a op b (place evaluated once
               for the common path/field cases) */
            char op[4];
            snprintf(op, sizeof op, "%.*s", (int)strlen(n->name) - 1, n->name);
            if (strcmp(op, "+") == 0 && ty &&
                (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0)) {
                emit(g, "hg_string_push_str(");
                gen_place_ptr(g, place);
                emit(g, ", ");
                if (is_place(g, rhs)) gen_expr(g, rhs, NULL);
                else {
                    Temp t = new_temp(g, "String", true);
                    emit(g, "({ %s = ", t.name);
                    gen_expr(g, rhs, NULL);
                    emit(g, "; ");
                    temp_activate(g, t);
                    emit(g, "%s; })", t.name);
                    /* temp drops via cleanup guard at scope exit; also drop now
                       would need the value after push — guard handles panic,
                       scope exit handles normal (one extra retain until then) */
                }
                emit(g, ");\n");
                break;
            }
            if (is_int_ty(ty) && (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
                strcmp(op, "*") == 0 || strcmp(op, "/") == 0 || strcmp(op, "%") == 0 ||
                strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0)) {
                const char *fn = strcmp(op, "+") == 0 ? "add" : strcmp(op, "-") == 0 ? "sub" :
                                 strcmp(op, "*") == 0 ? "mul" : strcmp(op, "/") == 0 ? "div" :
                                 strcmp(op, "%") == 0 ? "mod" : strcmp(op, "<<") == 0 ? "shl" : "shr";
                emit(g, "*(");
                gen_place_ptr(g, place);
                emit(g, ") = hg_checked_%s_%s(*(", fn, checked_suffix(ty));
                gen_place_ptr(g, place);
                emit(g, "), ");
                if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) emit(g, "(int64_t)(");
                gen_expr(g, rhs, NULL);
                if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) emit(g, ")");
                emit(g, ", \"%s\", %d, %d);\n", n->span.file, n->span.line, n->span.col);
                break;
            }
            emit(g, "*(");
            gen_place_ptr(g, place);
            emit(g, ") %s ", n->name);
            gen_expr(g, rhs, NULL);
            emit(g, ";\n");
        }
        break;
    }
    case ND_DEFER: {
        HgNode *e = hg_node_kid(n, 0);
        if (contains_control(e)) {
            unsupported(g, n, "defer 中含 return/break/continue");
            return;
        }
        /* generate cleanup code into a side buffer; bindings resolve now */
        Cleanup *c = hg_arena_alloc(g->arena, sizeof *c);
        c->guard = arena_printf(g, "__guard%d", g->guard_counter++);
        hg_vec_push(&g->decls, arena_printf(g, "volatile int %s = 0;\n", c->guard));
        hg_vec_push(&g->cleanups, c);
        char *save_buf = g->buf; size_t save_len = g->len, save_cap = g->cap;
        g->buf = NULL; g->len = 0; g->cap = 0;
        if (e->kind == ND_BLOCK) gen_block(g, e, NULL, NULL);
        else gen_stmt_expr_discard(g, e);
        c->code = hg_arena_strdup(g->arena, g->buf ? g->buf : "");
        free(g->buf);
        g->buf = save_buf; g->len = save_len; g->cap = save_cap;
        emit(g, "%s = 1; /* defer registered */\n", c->guard);
        break;
    }
    case ND_EXPR_STMT: {
        HgNode *e = hg_node_kid(n, 0);
        gen_stmt_expr_discard(g, e);
        break;
    }
    default:
        gen_stmt_expr_discard(g, n);
        break;
    }
}
static void gen_block(Gen *g, HgNode *block, const char *tail_target, const char *tail_ty) {
    if (!block) return;
    scope_push(g);
    for (size_t i = 0; i < block->kids.len; i++) {
        HgNode *s = hg_node_kid(block, i);
        bool is_tail = s->kind == ND_EXPR_STMT && (s->flags & HG_FLAG_TAIL);
        if (is_tail && tail_target) {
            HgNode *e = hg_node_kid(s, 0);
            emit_line(g, s);
            if (e->ty && strcmp(e->ty, "!") == 0)
                gen_stmt_expr_discard(g, e);
            else if (e->kind == ND_MATCH || e->kind == ND_IF || e->kind == ND_BLOCK ||
                e->kind == ND_UNSAFE)
                gen_assign_expr(g, tail_target, tail_ty, e, tail_ty);
            else {
                emit(g, "%s = ", tail_target);
                gen_convert_owned(g, e, tail_ty);
                emit(g, ";\n");
            }
        } else {
            gen_stmt(g, s);
        }
    }
    scope_pop(g);
}

/* ---- clone/drop helper generation ---- */
static void collect_type(Gen *g, HgHash *seen, HgVec *out, const char *ty);
static void collect_type2(Gen *g, HgHash *seen, HgVec *out, const char *ty,
                          bool force) {
    if (!ty || strstr(ty, "?")) return;
    if (is_var_ty(g, ty) || strncmp(ty, "dyn ", 4) == 0) return;
    if (strncmp(ty, "fn(", 3) == 0) {
        char params[8][256], ret[256]; int convs[8], np = 0;
        parse_fn_ty_gen(ty, params, convs, &np, ret, sizeof ret);
        for (int i = 0; i < np; i++) collect_type2(g, seen, out, params[i], false);
        collect_type2(g, seen, out, ret, false);
        return;
    }
    {
        char b0[128]; hg_type_base(ty, b0, sizeof b0);
        if (strcmp(b0, "Weak") == 0 || strcmp(b0, "Mutex") == 0 ||
            strcmp(b0, "RwLock") == 0 || strcmp(b0, "MutexGuard") == 0 ||
            strcmp(b0, "RwReadGuard") == 0 || strcmp(b0, "RwWriteGuard") == 0 ||
            strcmp(b0, "AtomicI64") == 0 || strcmp(b0, "AtomicU64") == 0 ||
            strcmp(b0, "AtomicBool") == 0 ||
            strcmp(b0, "Sender") == 0 || strcmp(b0, "Receiver") == 0 ||
            strcmp(b0, "JoinHandle") == 0 || strcmp(b0, "Scope") == 0 ||
            strcmp(b0, "PanicError") == 0 || strcmp(b0, "SendError") == 0) {
            char a[256];
            if (ty_arg(ty, 0, a, sizeof a)) collect_type2(g, seen, out, a, false);
            return;
        }
    }
    {
        char mb[128]; hg_type_base(ty, mb, sizeof mb);
        if (strcmp(mb, "Map") == 0 || strcmp(mb, "Set") == 0) {
            /* key/value/tuple helpers needed even if not droppable */
            char a[256], b[256];
            if (ty_arg(ty, 0, a, sizeof a)) collect_type2(g, seen, out, a, true);
            if (strcmp(mb, "Map") == 0 && ty_arg(ty, 1, b, sizeof b)) {
                collect_type2(g, seen, out, b, true);
                char pair[600]; snprintf(pair, sizeof pair, "(%s,%s)", a, b);
                collect_type2(g, seen, out, pair, true);
            }
        }
    }
    if (!force && !is_droppable(g, ty)) return;
    char *repr = repr_ty(g, ty);
    if (hg_hash_get(seen, repr)) return;
    hg_hash_put(seen, repr, (void *)1);
    hg_vec_push(out, hg_arena_strdup(g->arena, ty));
    char a[256];
    for (int i = 0; i < 2; i++)
        if (ty_arg(ty, i, a, sizeof a)) collect_type2(g, seen, out, a, false);
    if (ty[0] == '(') {
        for (int i = 0; i < 8; i++) {
            const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
            if (!e) break;
            collect_type2(g, seen, out, e, false);
        }
    }
    char base[128]; hg_type_base(ty, base, sizeof base);
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM)) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind == ND_FIELD)
                collect_type2(g, seen, out, stored_field_ty(g, decl, k), false);
            if (k->kind == ND_VARIANT)
                for (size_t j = 0; j < k->kids.len; j++) {
                    HgNode *f = hg_node_kid(k, j);
                    if (f->kind == ND_FIELD)
                        collect_type2(g, seen, out, stored_field_ty(g, decl, f), false);
                }
        }
    }
}
static void collect_from_node(Gen *g, HgHash *seen, HgVec *out, HgNode *n) {
    if (!n) return;
    collect_type2(g, seen, out, n->ty, false);
    if (n->kind == ND_TYPE) collect_type2(g, seen, out, hg_type_string(g->arena, n), false);
    if (n->kind == ND_CLOSURE && n->aux) {
        char *copy = hg_arena_strdup(g->arena, n->aux);
        for (char *line = strtok(copy, "\n"); line; line = strtok(NULL, "\n")) {
            if (strncmp(line, "cap\t", 4) != 0) continue;
            char *last = strrchr(line, '\t');
            if (last) collect_type2(g, seen, out, last + 1, false);
        }
    }
    if (n->aux && strchr(n->aux, '=')) {
        /* substitution aux T=Concrete;U=... */
        char buf[1024]; snprintf(buf, sizeof buf, "%s", n->aux);
        for (char *tok = strtok(buf, ";"); tok; tok = strtok(NULL, ";")) {
            char *eq = strchr(tok, '=');
            if (eq) collect_type2(g, seen, out, hg_arena_strdup(g->arena, eq + 1), false);
        }
    }
    for (size_t i = 0; i < n->kids.len; i++)
        collect_from_node(g, seen, out, hg_node_kid(n, i));
}
/* all concrete types (incl. non-droppable) for dict/helper generation */
static void collect_type(Gen *g, HgHash *seen, HgVec *out, const char *ty) {
    collect_type2(g, seen, out, ty, false);
}
static void collect_all_type(Gen *g, HgHash *seen, HgVec *out, const char *ty) {
    if (!ty || strstr(ty, "?") || strcmp(ty, "()") == 0) return;
    if (strstr(ty, "io.") || strstr(ty, "fs.") || strstr(ty, "std."))
        ty = repr_ty(g, ty); /* normalized form for struct/enum is base;
                                containers keep args normalized recursively */
    if (strstr(ty, "io.") || strstr(ty, "fs.")) return;
    if (is_var_ty(g, ty) || strncmp(ty, "dyn ", 4) == 0) return;
    if (strncmp(ty, "Span<", 5) == 0) return;
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (!hg_is_primitive(base) && strcmp(base, "String") != 0 &&
        strcmp(base, "Bytes") != 0 && strcmp(base, "List") != 0 &&
        strcmp(base, "Map") != 0 && strcmp(base, "Set") != 0 &&
        strcmp(base, "Option") != 0 && strcmp(base, "Result") != 0 &&
        strcmp(base, "Shared") != 0 && strcmp(base, "SyncShared") != 0 &&
        strcmp(base, "Weak") != 0 && strcmp(base, "Mutex") != 0 &&
        strcmp(base, "RwLock") != 0 && strcmp(base, "MutexGuard") != 0 &&
        strcmp(base, "RwReadGuard") != 0 && strcmp(base, "RwWriteGuard") != 0 &&
        strcmp(base, "AtomicI64") != 0 && strcmp(base, "AtomicU64") != 0 &&
        strcmp(base, "AtomicBool") != 0 &&
        strcmp(base, "Boxed") != 0 && strcmp(base, "Sender") != 0 &&
        strcmp(base, "Receiver") != 0 && strcmp(base, "JoinHandle") != 0 &&
        strcmp(base, "Scope") != 0 && strcmp(base, "PanicError") != 0 &&
        strcmp(base, "SendError") != 0 &&
        strcmp(base, "Ordering") != 0 && ty[0] != '(' && ty[0] != 'f' &&
        !hg_decl_lookup(base))
        return;
    if (hg_hash_get(seen, ty)) return;
    hg_hash_put(seen, hg_arena_strdup(g->arena, ty), (void *)1);
    hg_vec_push(out, hg_arena_strdup(g->arena, ty));
    char a[256];
    for (int i = 0; i < 2; i++)
        if (ty_arg(ty, i, a, sizeof a)) collect_all_type(g, seen, out, a);
    if (strcmp(base, "Map") == 0) {
        char k[256] = "?", v[256] = "?", pair[600];
        ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, v, sizeof v);
        snprintf(pair, sizeof pair, "(%s,%s)", k, v);
        collect_all_type(g, seen, out, pair);
    }
    if (strncmp(ty, "fn(", 3) == 0) {
        char params[8][256], ret[256]; int convs[8], np = 0;
        parse_fn_ty_gen(ty, params, convs, &np, ret, sizeof ret);
        for (int i = 0; i < np; i++) collect_all_type(g, seen, out, params[i]);
        collect_all_type(g, seen, out, ret);
    }
    if (ty[0] == '(') {
        for (int i = 0; i < 8; i++) {
            const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
            if (!e) break;
            collect_all_type(g, seen, out, e);
        }
    }
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM)) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind == ND_FIELD && k->kids.len)
                collect_all_type(g, seen, out, stored_field_ty(g, decl, k));
            if (k->kind == ND_VARIANT)
                for (size_t j = 0; j < k->kids.len; j++) {
                    HgNode *f = hg_node_kid(k, j);
                    if (f->kind == ND_FIELD && f->kids.len)
                        collect_all_type(g, seen, out, stored_field_ty(g, decl, f));
                }
        }
    }
}
static void collect_all_from_node(Gen *g, HgHash *seen, HgVec *out, HgNode *n) {
    if (!n) return;
    collect_all_type(g, seen, out, n->ty);
    if (n->kind == ND_TYPE) collect_all_type(g, seen, out, hg_type_string(g->arena, n));
    if (n->aux && strchr(n->aux, '=')) {
        char buf[1024]; snprintf(buf, sizeof buf, "%s", n->aux);
        for (char *tok = strtok(buf, ";"); tok; tok = strtok(NULL, ";")) {
            char *eq = strchr(tok, '=');
            if (eq) collect_all_type(g, seen, out, hg_arena_strdup(g->arena, eq + 1));
        }
    }
    for (size_t i = 0; i < n->kids.len; i++)
        collect_all_from_node(g, seen, out, hg_node_kid(n, i));
}
static void gen_clone_drop_helpers(Gen *g, HgVec *types) {
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        emit(g, "static __attribute__((unused)) %s hg_clone_%s(%s v);\n", c_type(g, ty), mangle(g, repr_ty(g, ty)), c_type(g, ty));
        emit(g, "static __attribute__((unused)) void hg_drop_%s(%s v);\n", mangle(g, repr_ty(g, ty)), c_type(g, ty));
        emit(g, "static __attribute__((unused)) void %s(void *p);\n", arena_printf(g, "hg_clone_elem_%s", mangle(g, repr_ty(g, ty))));
        emit(g, "static __attribute__((unused)) void %s(void *p);\n", arena_printf(g, "hg_drop_elem_%s", mangle(g, repr_ty(g, ty))));
    }
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        char base[128]; hg_type_base(ty, base, sizeof base);
        emit(g, "static __attribute__((unused)) %s hg_clone_%s(%s v) {\n", c_type(g, ty), mangle(g, repr_ty(g, ty)), c_type(g, ty));
        if (strcmp(ty, "Chars") == 0) {
            emit(g, "  return hg_chars_clone(v);\n");
        } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0 ||
            strcmp(ty, "PanicError") == 0 ||
            strcmp(ty, "CString") == 0 || strcmp(ty, "CStr") == 0) {
            emit(g, "  return hg_string_clone(v);\n");
        } else if (strcmp(base, "CBox") == 0) {
            emit(g, "  return hg_cbox_clone(v);\n");
        } else if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
                   strcmp(base, "Set") == 0) {
            emit(g, "  return hg_list_clone(v);\n");
        } else if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            emit(g, "  return hg_shared_clone(v);\n");
        } else if (strcmp(base, "Boxed") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            emit(g, "  return hg_recbox_clone(v, sizeof(%s), %s);\n",
                 c_type(g, a), is_droppable(g, a) ? clone_elem_fn(g, a) : "NULL");
        } else if (strcmp(base, "Span") == 0) {
            emit(g, "  return hg_span_clone(v);\n");
        } else if (strcmp(base, "Option") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            if (is_droppable(g, a))
                emit(g, "  if (v.tag == 1) v.val = %s(v.val);\n", clone_fn(g, a));
            emit(g, "  return v;\n");
        } else if (strcmp(base, "Result") == 0) {
            char a[256] = "?", b[256] = "?";
            ty_arg(ty, 0, a, sizeof a); ty_arg(ty, 1, b, sizeof b);
            if (is_droppable(g, a)) emit(g, "  if (v.tag == 1) v.ok = %s(v.ok);\n", clone_fn(g, a));
            if (is_droppable(g, b)) emit(g, "  if (v.tag == 0) v.err = %s(v.err);\n", clone_fn(g, b));
            emit(g, "  return v;\n");
        } else if (ty[0] == '(') {
            for (int i = 0; i < 8; i++) {
                const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
                if (!e) break;
                if (is_droppable(g, e))
                    emit(g, "  v.v%d = %s(v.v%d);\n", i, clone_fn(g, e), i);
            }
            emit(g, "  return v;\n");
        } else {
            HgNode *decl = hg_decl_lookup(base);
            if (decl && decl->kind == ND_STRUCT) {
                if (strcmp(base, "File") == 0)
                    emit(g, "  v.handle = hg_rt_file_clone(v.handle);\n");
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *f = hg_node_kid(decl, j);
                    if (f->kind != ND_FIELD) continue;
                    const char *fty = stored_field_ty(g, decl, f);
                    if (!is_droppable(g, fty)) continue;
                    const char *fname = decl->aux && strcmp(decl->aux, "tuple") == 0
                        ? arena_printf(g, "v%s", f->name) : f->name;
                    emit(g, "  v.%s = %s(v.%s);\n", fname, clone_fn(g, fty), fname);
                }
                emit(g, "  return v;\n");
            } else if (decl && decl->kind == ND_ENUM) {
                emit(g, "  switch (v.tag) {\n");
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *var = hg_node_kid(decl, j);
                    if (var->kind != ND_VARIANT) continue;
                    emit(g, "  case %zu:\n", j);
                    for (size_t k = 0; k < var->kids.len; k++) {
                        HgNode *f = hg_node_kid(var, k);
                        if (f->kind != ND_FIELD) continue;
                        const char *fty = stored_field_ty(g, decl, f);
                        if (!is_droppable(g, fty)) continue;
                        const char *fname = var->aux && strcmp(var->aux, "named") == 0
                            ? f->name : arena_printf(g, "v%s", f->name);
                        emit(g, "    v.u.%s.%s = %s(v.u.%s.%s);\n",
                             var->name, fname, clone_fn(g, fty), var->name, fname);
                    }
                    emit(g, "    break;\n");
                }
                emit(g, "  }\n  return v;\n");
            } else {
                emit(g, "  return v;\n");
            }
        }
        emit(g, "}\n");
        emit(g, "static __attribute__((unused)) void hg_drop_%s(%s v) {\n", mangle(g, repr_ty(g, ty)), c_type(g, ty));
        if (strcmp(ty, "Chars") == 0) {
            emit(g, "  hg_chars_drop(v);\n");
        } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0 ||
            strcmp(ty, "PanicError") == 0 ||
            strcmp(ty, "CString") == 0 || strcmp(ty, "CStr") == 0) {
            emit(g, "  hg_string_drop(v);\n");
        } else if (strcmp(base, "CBox") == 0) {
            emit(g, "  hg_cbox_drop(v);\n");
        } else if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
                   strcmp(base, "Set") == 0) {
            emit(g, "  hg_list_drop(v);\n");
        } else if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            emit(g, "  hg_shared_drop(v);\n");
        } else if (strcmp(base, "Boxed") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            emit(g, "  hg_recbox_drop(v, %s);\n",
                 is_droppable(g, a) ? drop_elem_fn(g, a) : "NULL");
        } else if (strcmp(base, "Span") == 0) {
            emit(g, "  hg_span_drop(v);\n");
        } else if (strcmp(base, "Option") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            if (is_droppable(g, a))
                emit(g, "  if (v.tag == 1) %s(v.val);\n", drop_fn(g, a));
        } else if (strcmp(base, "Result") == 0) {
            char a[256] = "?", b[256] = "?";
            ty_arg(ty, 0, a, sizeof a); ty_arg(ty, 1, b, sizeof b);
            if (is_droppable(g, a)) emit(g, "  if (v.tag == 1) %s(v.ok);\n", drop_fn(g, a));
            if (is_droppable(g, b)) emit(g, "  if (v.tag == 0) %s(v.err);\n", drop_fn(g, b));
        } else if (ty[0] == '(') {
            for (int i = 7; i >= 0; i--) {
                const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
                if (!e) continue;
                if (is_droppable(g, e))
                    emit(g, "  %s(v.v%d);\n", drop_fn(g, e), i);
            }
        } else {
            HgNode *decl = hg_decl_lookup(base);
            if (decl && decl->kind == ND_STRUCT) {
                if (decl_has_deinit(base))
                    emit(g, "  hg_%s_deinit(v);\n", base);
                for (size_t j = decl->kids.len; j-- > 0;) {
                    HgNode *f = hg_node_kid(decl, j);
                    if (f->kind != ND_FIELD) continue;
                    const char *fty = stored_field_ty(g, decl, f);
                    if (!is_droppable(g, fty)) continue;
                    const char *fname = decl->aux && strcmp(decl->aux, "tuple") == 0
                        ? arena_printf(g, "v%s", f->name) : f->name;
                    emit(g, "  %s(v.%s);\n", drop_fn(g, fty), fname);
                }
            } else if (decl && decl->kind == ND_ENUM) {
                emit(g, "  switch (v.tag) {\n");
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *var = hg_node_kid(decl, j);
                    if (var->kind != ND_VARIANT) continue;
                    emit(g, "  case %zu:\n", j);
                    for (size_t k = var->kids.len; k-- > 0;) {
                        HgNode *f = hg_node_kid(var, k);
                        if (f->kind != ND_FIELD) continue;
                        const char *fty = stored_field_ty(g, decl, f);
                        if (!is_droppable(g, fty)) continue;
                        const char *fname = var->aux && strcmp(var->aux, "named") == 0
                            ? f->name : arena_printf(g, "v%s", f->name);
                        emit(g, "    %s(v.u.%s.%s);\n", drop_fn(g, fty), var->name, fname);
                    }
                    emit(g, "    break;\n");
                }
                emit(g, "  }\n");
            }
        }
        emit(g, "}\n");
        emit(g, "static __attribute__((unused)) void %s(void *p) { *(%s *)p = %s(*(%s *)p); }\n",
             arena_printf(g, "hg_clone_elem_%s", mangle(g, repr_ty(g, ty))),
             c_type(g, ty), clone_fn(g, ty), c_type(g, ty));
        emit(g, "static __attribute__((unused)) void %s(void *p) { %s(*(%s *)p); }\n",
             arena_printf(g, "hg_drop_elem_%s", mangle(g, repr_ty(g, ty))),
             drop_fn(g, ty), c_type(g, ty));
    }
}


/* ---- eq/cmp/hash/display/debug helpers + dictionaries (S4) ---- */
static bool ty_is_float(const char *ty) {
    return ty && (strcmp(ty, "f64") == 0 || strcmp(ty, "f32") == 0);
}
/* field list of struct/enum-variant/tuple for helper bodies.
   Returns count; fills access suffixes (".name") and declared types. */
static int helper_fields(Gen *g, const char *ty, HgNode *variant,
                         char (*access)[160], const char **ftys, int cap) {
    int n = 0;
    if (ty[0] == '(') {
        for (int i = 0; i < cap; i++) {
            const char *e = declared_field_ty(g, ty, arena_printf(g, "%d", i));
            if (!e) break;
            snprintf(access[n], 160, ".v%d", i);
            ftys[n++] = e;
        }
        return n;
    }
    char base[128]; hg_type_base(ty, base, sizeof base);
    HgNode *decl = hg_decl_lookup(base);
    if (!decl) return 0;
    if (decl->kind == ND_STRUCT) {
        for (size_t i = 0; i < decl->kids.len && n < cap; i++) {
            HgNode *f = hg_node_kid(decl, i);
            if (f->kind != ND_FIELD) continue;
            if (decl->aux && strcmp(decl->aux, "tuple") == 0)
                snprintf(access[n], 160, ".v%s", f->name);
            else
                snprintf(access[n], 160, ".%s", f->name);
            ftys[n++] = stored_field_ty(g, decl, f);
        }
    } else if (variant) {
        for (size_t i = 0; i < variant->kids.len && n < cap; i++) {
            HgNode *f = hg_node_kid(variant, i);
            if (f->kind != ND_FIELD) continue;
            if (variant->aux && strcmp(variant->aux, "named") == 0)
                snprintf(access[n], 160, ".u.%s.%s", variant->name, f->name);
            else
                snprintf(access[n], 160, ".u.%s.v%s", variant->name, f->name);
            ftys[n++] = stored_field_ty(g, decl, f);
        }
    }
    return n;
}

/* trace helpers: enumerate strong Shared edges for cycle collection */
static void gen_trace_helpers(Gen *g, HgVec *types) {
    emit(g, "static __attribute__((unused)) void hg_trace_Box(void *p, HgTraceVisit visit, void *ctx) { (void)p; (void)visit; (void)ctx; }\n");
    emit(g, "static __attribute__((unused)) void hg_trace_dyn(void *p, HgTraceVisit visit, void *ctx) { HgDyn *d = p; if (d->dict && d->dict->trace) d->dict->trace(d->data, visit, ctx); }\n");
    emit(g, "static __attribute__((unused)) void hg_trace_fn(void *p, HgTraceVisit visit, void *ctx) { hg_closure_trace(*(HgClosure *)p, visit, ctx); }\n");
    HgHash *seen = hg_hash_new();
    HgVec uniq = {0};
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        if (!ty || ty_has_var_token(g, ty)) continue;
        if (strncmp(ty, "fn(", 3) == 0) continue; /* hg_trace_fn above */
        char *repr = repr_ty(g, ty);
        if (hg_hash_get(seen, repr)) continue;
        hg_hash_put(seen, repr, (void *)1);
        hg_vec_push(&uniq, (void *)ty);
    }
    for (size_t i = 0; i < uniq.len; i++) {
        const char *ty = uniq.items[i];
        emit(g, "static __attribute__((unused)) void %s(void *p, HgTraceVisit visit, void *ctx);\n",
             trace_fn_name(g, ty));
    }
    for (size_t i = 0; i < uniq.len; i++) {
        const char *ty = uniq.items[i];
        char base[128]; hg_type_base(ty, base, sizeof base);
        HgNode *decl = hg_decl_lookup(base);
        emit(g, "static __attribute__((unused)) void %s(void *p, HgTraceVisit visit, void *ctx) {\n",
             trace_fn_name(g, ty));
        if (!contains_shared(g, ty)) {
            emit(g, "  (void)p; (void)visit; (void)ctx;\n");
        } else if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            emit(g, "  if (*(void **)p) visit(*(void **)p, ctx);\n");
        } else if (strcmp(base, "Mutex") == 0) {
            emit(g, "  hg_mutex_trace(*(void **)p, visit, ctx);\n");
        } else if (strcmp(base, "RwLock") == 0) {
            emit(g, "  hg_rwlock_trace(*(void **)p, visit, ctx);\n");
        } else if (strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
                   strcmp(base, "RwWriteGuard") == 0) {
            emit(g, "  hg_guard_trace(*(void **)p, visit, ctx);\n");
        } else if (strcmp(base, "Boxed") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            emit(g, "  if (*(void **)p) %s(*(void **)p, visit, ctx);\n",
                 trace_fn_name(g, a));
        } else if (strncmp(ty, "fn(", 3) == 0) {
            emit(g, "  hg_closure_trace(*(HgClosure *)p, visit, ctx);\n");
        } else if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
                   strcmp(base, "Set") == 0) {
            char e[600] = "?";
            if (strcmp(base, "Map") == 0) {
                char k[256] = "?", v[256] = "?";
                ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, v, sizeof v);
                snprintf(e, sizeof e, "(%s,%s)", k, v);
            } else ty_arg(ty, 0, e, sizeof e);
            if (contains_shared(g, e)) {
                emit(g, "  HgList l = *(HgList *)p;\n");
                emit(g, "  for (size_t i = 0; i < hg_list_len(l); i++) %s(hg_list_get(l, i), visit, ctx);\n",
                     trace_fn_name(g, e));
            } else emit(g, "  (void)p; (void)visit; (void)ctx;\n");
        } else if (strcmp(base, "Option") == 0) {
            char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
            emit(g, "  %s *v = p;\n", c_type(g, ty));
            if (contains_shared(g, e))
                emit(g, "  if (v->tag == 1) %s(&v->val, visit, ctx);\n", trace_fn_name(g, e));
        } else if (strcmp(base, "Result") == 0) {
            char e[256] = "?", e2[256] = "?";
            ty_arg(ty, 0, e, sizeof e); ty_arg(ty, 1, e2, sizeof e2);
            emit(g, "  %s *v = p;\n", c_type(g, ty));
            if (contains_shared(g, e))
                emit(g, "  if (v->tag == 1) %s(&v->ok, visit, ctx);\n", trace_fn_name(g, e));
            if (contains_shared(g, e2))
                emit(g, "  if (v->tag == 0) %s(&v->err, visit, ctx);\n", trace_fn_name(g, e2));
        } else if (ty[0] == '(' || (decl && decl->kind == ND_STRUCT)) {
            emit(g, "  %s *v = p;\n", c_type(g, ty));
            char access[16][160]; const char *ftys[16];
            int nf = helper_fields(g, ty, NULL, access, ftys, 16);
            for (int f = 0; f < nf; f++)
                if (contains_shared(g, ftys[f]))
                    emit(g, "  %s(&(*v)%s, visit, ctx);\n", trace_fn_name(g, ftys[f]), access[f]);
        } else if (decl && decl->kind == ND_ENUM) {
            emit(g, "  %s *v = p;\n  switch (v->tag) {\n", c_type(g, ty));
            for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind != ND_VARIANT) continue;
                char access[16][160]; const char *ftys[16];
                int nf = helper_fields(g, ty, var, access, ftys, 16);
                emit(g, "  case %zu:\n", v);
                for (int f = 0; f < nf; f++)
                    if (contains_shared(g, ftys[f]))
                        emit(g, "    %s(&(*v)%s, visit, ctx);\n", trace_fn_name(g, ftys[f]), access[f]);
                emit(g, "    break;\n");
            }
            emit(g, "  }\n");
        } else {
            emit(g, "  (void)p; (void)visit; (void)ctx;\n");
        }
        emit(g, "}\n");
    }
    hg_hash_free(seen); hg_vec_free(&uniq);
}

static void gen_trait_helpers(Gen *g, HgVec *types) {
    /* Box/dyn wrappers always */
    emit(g, "static __attribute__((unused)) bool hg_eq_Box(void *a, void *b) { return hg_box_eq(a, b); }\n");
    emit(g, "static __attribute__((unused)) int hg_cmp_Box(void *a, void *b) { return hg_box_cmp(a, b); }\n");
    emit(g, "static __attribute__((unused)) uint64_t hg_hash_Box(void *a) { return hg_box_hash(a); }\n");
    emit(g, "static __attribute__((unused)) HgString hg_display_Box(void *a) { return hg_box_display(a); }\n");
    emit(g, "static __attribute__((unused)) bool hg_eq_dyn(HgDyn a, HgDyn b) { return a.dict->eq ? a.dict->eq(a.data, b.data) : a.data == b.data; }\n");
    emit(g, "static __attribute__((unused)) int hg_cmp_dyn(HgDyn a, HgDyn b) { return a.dict->cmp(a.data, b.data); }\n");
    emit(g, "static __attribute__((unused)) uint64_t hg_hash_dyn(HgDyn a) { return a.dict->hash(a.data); }\n");
    emit(g, "static __attribute__((unused)) HgString hg_display_dyn(HgDyn a) { return hg_box_display(a.data); }\n");
    emit(g, "static __attribute__((unused)) HgString hg_debug_Box(void *a) { return hg_box_display(a); }\n");
    emit(g, "static __attribute__((unused)) HgString hg_debug_dyn(HgDyn a) { return hg_box_display(a.data); }\n");
    /* prototypes (dedup by erased representation) */
    HgHash *seen_repr = hg_hash_new();
    HgVec uniq = {0};
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        if (ty_has_var_token(g, ty)) continue;
        char *repr = repr_ty(g, ty);
        if (hg_hash_get(seen_repr, repr)) continue;
        hg_hash_put(seen_repr, repr, (void *)1);
        hg_vec_push(&uniq, (void *)ty);
    }
    types = &uniq;
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        char *m = mangle(g, repr_ty(g, ty));
        if (hg_type_has_trait("Eq", ty))
            emit(g, "static __attribute__((unused)) bool hg_eq_%s(%s a, %s b);\n", m, c_type(g, ty), c_type(g, ty));
        if (hg_type_has_trait("Ord", ty))
            emit(g, "static __attribute__((unused)) int hg_cmp_%s(%s a, %s b);\n", m, c_type(g, ty), c_type(g, ty));
        if (hg_type_has_trait("Hash", ty) && strcmp(ty, "u64") != 0)
            emit(g, "static __attribute__((unused)) uint64_t hg_hash_%s(%s a);\n", m, c_type(g, ty));
        if (hg_type_has_trait("Display", ty)) {
            emit(g, "static __attribute__((unused)) HgString hg_display_%s(%s a);\n", m, c_type(g, ty));
            if (hg_impl_lookup("Display", ty)) {
                char base[128]; hg_type_base(ty, base, sizeof base);
                emit(g, "%s hg_%s_fmt(%s, Formatter *);\n",
                     c_type(g, "Result<(),FmtError>"), base, c_type(g, ty));
            }
        }
        if (hg_type_has_trait("Debug", ty))
            emit(g, "static __attribute__((unused)) HgString hg_debug_%s(%s a);\n", m, c_type(g, ty));
    }
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        char *m = mangle(g, repr_ty(g, ty));
        char base[128]; hg_type_base(ty, base, sizeof base);
        HgNode *decl = hg_decl_lookup(base);
        bool is_enum = decl && decl->kind == ND_ENUM;
        /* eq */
        if (hg_type_has_trait("Eq", ty)) {
            emit(g, "static __attribute__((unused)) bool hg_eq_%s(%s a, %s b) {\n", m, c_type(g, ty), c_type(g, ty));
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (a == b) return true;\n");
                emit(g, "  void *lo = a < b ? a : b, *hi = a < b ? b : a;\n");
                emit(g, "  hg_shared_lock(lo); hg_shared_lock(hi);\n");
                emit(g, "  bool r = hg_eq_%s(*(%s *)hg_shared_data(a), *(%s *)hg_shared_data(b));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
                emit(g, "  hg_shared_unlock(hi); hg_shared_unlock(lo); return r;\n");
            } else if (strcmp(base, "Weak") == 0) {
                emit(g, "  return a == b;\n");
            } else if (strcmp(base, "Mutex") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (a == b) return true;\n");
                emit(g, "  void *lo = a < b ? a : b, *hi = a < b ? b : a;\n");
                emit(g, "  hg_mutex_lock(lo); hg_mutex_lock(hi);\n");
                emit(g, "  bool r = hg_eq_%s(*(%s *)hg_mutex_data(a), *(%s *)hg_mutex_data(b));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
                emit(g, "  hg_mutex_unlock(hi); hg_mutex_unlock(lo); return r;\n");
            } else if (strcmp(base, "RwLock") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (a == b) return true;\n");
                emit(g, "  void *lo = a < b ? a : b, *hi = a < b ? b : a;\n");
                emit(g, "  hg_rwlock_rdlock(lo); hg_rwlock_rdlock(hi);\n");
                emit(g, "  bool r = hg_eq_%s(*(%s *)hg_rwlock_data(a), *(%s *)hg_rwlock_data(b));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
                emit(g, "  hg_rwlock_unlock(hi, false); hg_rwlock_unlock(lo, false); return r;\n");
            } else if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
                       strcmp(base, "AtomicBool") == 0) {
                const char *sfx = strcmp(base, "AtomicI64") == 0 ? "i64"
                    : strcmp(base, "AtomicU64") == 0 ? "u64" : "bool";
                emit(g, "  return hg_atomic_load_%s(a) == hg_atomic_load_%s(b);\n", sfx, sfx);
            } else if (strcmp(base, "Boxed") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  return hg_eq_%s(*(%s *)a, *(%s *)b);\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
            } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0)
                emit(g, "  return hg_string_eq(a, b);\n");
            else if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
                     strcmp(base, "Set") == 0) {
                char e[600] = "?";
                if (strcmp(base, "Map") == 0) {
                    char k[256] = "?", v[256] = "?";
                    ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, v, sizeof v);
                    snprintf(e, sizeof e, "(%s,%s)", k, v);
                } else ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (hg_list_len(a) != hg_list_len(b)) return false;\n");
                emit(g, "  for (size_t i = 0; i < hg_list_len(a); i++)\n");
                emit(g, "    if (!hg_eq_%s(*(%s *)hg_list_get(a, i), *(%s *)hg_list_get(b, i))) return false;\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
                emit(g, "  return true;\n");
            } else if (strcmp(base, "Option") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (a.tag != b.tag) return false;\n");
                emit(g, "  return a.tag == 0 || hg_eq_%s(a.val, b.val);\n",
                     mangle(g, repr_ty(g, e)));
            } else if (strcmp(base, "Result") == 0) {
                char e[256] = "?", e2[256] = "?";
                ty_arg(ty, 0, e, sizeof e); ty_arg(ty, 1, e2, sizeof e2);
                emit(g, "  if (a.tag != b.tag) return false;\n");
                emit(g, "  return a.tag == 1 ? hg_eq_%s(a.ok, b.ok) : hg_eq_%s(a.err, b.err);\n",
                     mangle(g, repr_ty(g, e)), mangle(g, repr_ty(g, e2)));
            } else if (is_enum) {
                emit(g, "  if (a.tag != b.tag) return false;\n  switch (a.tag) {\n");
                for (size_t v = 0; v < decl->kids.len; v++) {
                    HgNode *var = hg_node_kid(decl, v);
                    if (var->kind != ND_VARIANT) continue;
                    char access[16][160]; const char *ftys[16];
                    int nf = helper_fields(g, ty, var, access, ftys, 16);
                    emit(g, "  case %zu: return ", v);
                    if (nf == 0) emit(g, "true");
                    for (int f = 0; f < nf; f++) {
                        if (f) emit(g, " && ");
                        emit(g, "hg_eq_%s(a%s, b%s)", mangle(g, repr_ty(g, ftys[f])),
                             access[f], access[f]);
                    }
                    emit(g, ";\n");
                }
                emit(g, "  }\n  return true;\n");
            } else if (decl || ty[0] == '(') {
                char access[16][160]; const char *ftys[16];
                int nf = helper_fields(g, ty, NULL, access, ftys, 16);
                emit(g, "  return ");
                if (nf == 0) emit(g, "true");
                for (int f = 0; f < nf; f++) {
                    if (f) emit(g, " && ");
                    emit(g, "hg_eq_%s(a%s, b%s)", mangle(g, repr_ty(g, ftys[f])),
                         access[f], access[f]);
                }
                emit(g, ";\n");
            } else if (ty_is_float(ty)) {
                emit(g, "  return a == b;\n");
            } else {
                emit(g, "  return a == b;\n");
            }
            emit(g, "}\n");
        }
        /* cmp */
        if (hg_type_has_trait("Ord", ty)) {
            emit(g, "static __attribute__((unused)) int hg_cmp_%s(%s a, %s b) {\n", m, c_type(g, ty), c_type(g, ty));
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (a == b) return 0;\n");
                emit(g, "  void *lo = a < b ? a : b, *hi = a < b ? b : a;\n");
                emit(g, "  hg_shared_lock(lo); hg_shared_lock(hi);\n");
                emit(g, "  int r = hg_cmp_%s(*(%s *)hg_shared_data(a), *(%s *)hg_shared_data(b));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
                emit(g, "  hg_shared_unlock(hi); hg_shared_unlock(lo); return r;\n");
            } else if (strcmp(base, "Boxed") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  return hg_cmp_%s(*(%s *)a, *(%s *)b);\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e), c_type(g, e));
            } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
                emit(g, "  int c = strcmp(a.data, b.data);\n  return c < 0 ? -1 : (c > 0 ? 1 : 0);\n");
            } else if (is_enum || decl || ty[0] == '(') {
                if (is_enum) {
                    emit(g, "  if (a.tag != b.tag) return a.tag < b.tag ? -1 : 1;\n  switch (a.tag) {\n");
                    for (size_t v = 0; v < decl->kids.len; v++) {
                        HgNode *var = hg_node_kid(decl, v);
                        if (var->kind != ND_VARIANT) continue;
                        char access[16][160]; const char *ftys[16];
                        int nf = helper_fields(g, ty, var, access, ftys, 16);
                        emit(g, "  case %zu: {\n", v);
                        for (int f = 0; f < nf; f++)
                            emit(g, "    { int c = hg_cmp_%s(a%s, b%s); if (c) return c; }\n",
                                 mangle(g, repr_ty(g, ftys[f])), access[f], access[f]);
                        emit(g, "    return 0; }\n");
                    }
                    emit(g, "  }\n  return 0;\n");
                } else {
                    char access[16][160]; const char *ftys[16];
                    int nf = helper_fields(g, ty, NULL, access, ftys, 16);
                    for (int f = 0; f < nf; f++)
                        emit(g, "  { int c = hg_cmp_%s(a%s, b%s); if (c) return c; }\n",
                             mangle(g, repr_ty(g, ftys[f])), access[f], access[f]);
                    emit(g, "  return 0;\n");
                }
            } else {
                emit(g, "  return a < b ? -1 : (a > b ? 1 : 0);\n");
            }
            emit(g, "}\n");
        }
        /* hash (u64: runtime hg_hash_u64 already is the hash function) */
        if (hg_type_has_trait("Hash", ty) && strcmp(ty, "u64") != 0) {
            emit(g, "static __attribute__((unused)) uint64_t hg_hash_%s(%s a) {\n", m, c_type(g, ty));
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  hg_shared_lock(a);\n");
                emit(g, "  uint64_t r = hg_hash_%s(*(%s *)hg_shared_data(a));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
                emit(g, "  hg_shared_unlock(a); return r;\n");
            } else if (strcmp(base, "Boxed") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  return hg_hash_%s(*(%s *)a);\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
            } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0)
                emit(g, "  return hg_hash_string(a);\n");
            else if (decl || ty[0] == '(') {
                emit(g, "  uint64_t h = 1469598103934665603ULL;\n");
                if (is_enum) {
                    emit(g, "  h = hg_hash_mix(h, (uint64_t)a.tag);\n  switch (a.tag) {\n");
                    for (size_t v = 0; v < decl->kids.len; v++) {
                        HgNode *var = hg_node_kid(decl, v);
                        if (var->kind != ND_VARIANT) continue;
                        char access[16][160]; const char *ftys[16];
                        int nf = helper_fields(g, ty, var, access, ftys, 16);
                        emit(g, "  case %zu:\n", v);
                        for (int f = 0; f < nf; f++)
                            emit(g, "    h = hg_hash_mix(h, hg_hash_%s(a%s));\n",
                                 mangle(g, repr_ty(g, ftys[f])), access[f]);
                        emit(g, "    break;\n");
                    }
                    emit(g, "  }\n  return h;\n");
                } else {
                    char access[16][160]; const char *ftys[16];
                    int nf = helper_fields(g, ty, NULL, access, ftys, 16);
                    for (int f = 0; f < nf; f++)
                        emit(g, "  h = hg_hash_mix(h, hg_hash_%s(a%s));\n",
                             mangle(g, repr_ty(g, ftys[f])), access[f]);
                    emit(g, "  return h;\n");
                }
            } else if (strcmp(ty, "bool") == 0) {
                emit(g, "  return a ? 1231 : 1237;\n");
            } else {
                emit(g, "  return hg_hash_u64((uint64_t)a);\n");
            }
            emit(g, "}\n");
        }
        /* display (primitive/String only; impl fmt not wired) */
        if (hg_type_has_trait("Display", ty)) {
            emit(g, "static __attribute__((unused)) HgString hg_display_%s(%s a) {\n", m, c_type(g, ty));
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  hg_shared_lock(a);\n");
                emit(g, "  HgString r = hg_display_%s(*(%s *)hg_shared_data(a));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
                emit(g, "  hg_shared_unlock(a); return r;\n");
            } else if (strcmp(base, "Boxed") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  return hg_display_%s(*(%s *)a);\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
            } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0 ||
                       strcmp(base, "PanicError") == 0)
                emit(g, "  return hg_string_clone(a);\n");
            else if (strcmp(base, "SendError") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  return hg_display_%s(a);\n", mangle(g, repr_ty(g, e)));
            } else if (hg_impl_lookup("Display", ty)) {
                emit(g, "  Formatter __f = { hg_string_new() };\n");
                emit(g, "  (void)hg_%s_fmt(a, &__f);\n", base);
                emit(g, "  return __f.buf;\n");
            }
            else if (ty_is_float(ty))
                emit(g, "  return hg_string_from_f64(a, NULL);\n");
            else if (strcmp(ty, "bool") == 0)
                emit(g, "  return hg_string_from_bool(a);\n");
            else if (strcmp(ty, "char") == 0)
                emit(g, "  return hg_string_from_char(a);\n");
            else if (ty[0] == 'u')
                emit(g, "  return hg_string_from_u64_fmt(a, NULL);\n");
            else
                emit(g, "  return hg_string_from_i64_fmt(a, NULL);\n");
            emit(g, "}\n");
        }
        /* debug */
        if (hg_type_has_trait("Debug", ty)) {
            emit(g, "static __attribute__((unused)) HgString hg_debug_%s(%s a) {\n", m, c_type(g, ty));
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  hg_shared_lock(a);\n");
                emit(g, "  HgString r = hg_debug_%s(*(%s *)hg_shared_data(a));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
                emit(g, "  hg_shared_unlock(a); return r;\n");
            } else if (strcmp(base, "Weak") == 0) {
                emit(g, "  return hg_string_from_cstr(\"Weak\");\n");
            } else if (strcmp(base, "Mutex") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  hg_mutex_lock(a);\n");
                emit(g, "  HgString r = hg_debug_%s(*(%s *)hg_mutex_data(a));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
                emit(g, "  hg_mutex_unlock(a); return r;\n");
            } else if (strcmp(base, "RwLock") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  hg_rwlock_rdlock(a);\n");
                emit(g, "  HgString r = hg_debug_%s(*(%s *)hg_rwlock_data(a));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
                emit(g, "  hg_rwlock_unlock(a, false); return r;\n");
            } else if (strcmp(base, "Boxed") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  return hg_debug_%s(*(%s *)a);\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
            } else if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
                emit(g, "  return hg_string_debug(a);\n");
            } else if (strcmp(base, "Map") == 0) {
                char k[256] = "?", v[256] = "?", e[600];
                ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, v, sizeof v);
                snprintf(e, sizeof e, "(%s,%s)", k, v);
                emit(g, "  HgString s = hg_string_from_cstr(\"{\");\n");
                emit(g, "  for (size_t i = 0; i < hg_list_len(a); i++) {\n");
                emit(g, "    if (i) hg_string_push_owned(&s, hg_string_from_cstr(\", \"));\n");
                emit(g, "    %s *__p = (%s *)hg_list_get(a, i);\n", c_type(g, e), c_type(g, e));
                emit(g, "    hg_string_push_owned(&s, hg_debug_%s(__p->v0));\n",
                     mangle(g, repr_ty(g, k)));
                emit(g, "    hg_string_push_owned(&s, hg_string_from_cstr(\": \"));\n");
                emit(g, "    hg_string_push_owned(&s, hg_debug_%s(__p->v1));\n",
                     mangle(g, repr_ty(g, v)));
                emit(g, "  }\n  hg_string_push_owned(&s, hg_string_from_cstr(\"}\"));\n  return s;\n");
            } else if (strcmp(base, "List") == 0 || strcmp(base, "Set") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  HgString s = hg_string_from_cstr(\"[\");\n");
                emit(g, "  for (size_t i = 0; i < hg_list_len(a); i++) {\n");
                emit(g, "    if (i) hg_string_push_owned(&s, hg_string_from_cstr(\", \"));\n");
                emit(g, "    hg_string_push_owned(&s, hg_debug_%s(*(%s *)hg_list_get(a, i)));\n",
                     mangle(g, repr_ty(g, e)), c_type(g, e));
                emit(g, "  }\n  hg_string_push_owned(&s, hg_string_from_cstr(\"]\"));\n  return s;\n");
            } else if (strcmp(base, "Option") == 0) {
                char e[256] = "?"; ty_arg(ty, 0, e, sizeof e);
                emit(g, "  if (a.tag == 0) return hg_string_from_cstr(\"None\");\n");
                emit(g, "  HgString s = hg_string_from_cstr(\"Some(\");\n");
                emit(g, "  hg_string_push_owned(&s, hg_debug_%s(a.val));\n",
                     mangle(g, repr_ty(g, e)));
                emit(g, "  hg_string_push_owned(&s, hg_string_from_cstr(\")\"));\n  return s;\n");
            } else if (strcmp(base, "Result") == 0) {
                char e[256] = "?", e2[256] = "?";
                ty_arg(ty, 0, e, sizeof e); ty_arg(ty, 1, e2, sizeof e2);
                emit(g, "  HgString s = hg_string_from_cstr(a.tag == 1 ? \"Ok(\" : \"Err(\");\n");
                emit(g, "  hg_string_push_owned(&s, a.tag == 1 ? hg_debug_%s(a.ok) : hg_debug_%s(a.err));\n",
                     mangle(g, repr_ty(g, e)), mangle(g, repr_ty(g, e2)));
                emit(g, "  hg_string_push_owned(&s, hg_string_from_cstr(\")\"));\n  return s;\n");
            } else if (is_enum) {
                emit(g, "  switch (a.tag) {\n");
                for (size_t v = 0; v < decl->kids.len; v++) {
                    HgNode *var = hg_node_kid(decl, v);
                    if (var->kind != ND_VARIANT) continue;
                    char access[16][160]; const char *ftys[16];
                    int nf = helper_fields(g, ty, var, access, ftys, 16);
                    emit(g, "  case %zu: {\n", v);
                    if (nf == 0) {
                        emit(g, "    return hg_string_from_cstr(\"%s\"); }\n", var->name);
                    } else {
                        emit(g, "    HgString s = hg_string_from_cstr(\"%s(\");\n", var->name);
                        for (int f = 0; f < nf; f++) {
                            if (f) emit(g, "    hg_string_push_owned(&s, hg_string_from_cstr(\", \"));\n");
                            emit(g, "    hg_string_push_owned(&s, hg_debug_%s(a%s));\n",
                                 mangle(g, repr_ty(g, ftys[f])), access[f]);
                        }
                        emit(g, "    hg_string_push_owned(&s, hg_string_from_cstr(\")\"));\n    return s; }\n");
                    }
                }
                emit(g, "  }\n  return hg_string_from_cstr(\"%s\");\n", base);
            } else if (decl || ty[0] == '(') {
                char access[16][160]; const char *ftys[16];
                int nf = helper_fields(g, ty, NULL, access, ftys, 16);
                if (ty[0] == '(')
                    emit(g, "  HgString s = hg_string_from_cstr(\"(\");\n");
                else
                    emit(g, "  HgString s = hg_string_from_cstr(\"%s {\");\n", base);
                for (int f = 0; f < nf; f++) {
                    if (f) emit(g, "  hg_string_push_owned(&s, hg_string_from_cstr(\", \"));\n");
                    if (ty[0] != '(' && access[f][0] == '.')
                        emit(g, "  hg_string_push_owned(&s, hg_string_from_cstr(\"%s: \"));\n",
                             access[f] + 1);
                    emit(g, "  hg_string_push_owned(&s, hg_debug_%s(a%s));\n",
                         mangle(g, repr_ty(g, ftys[f])), access[f]);
                }
                emit(g, "  hg_string_push_owned(&s, hg_string_from_cstr(\"%s\"));\n  return s;\n",
                     ty[0] == '(' ? ")" : " }");
            } else if (ty_is_float(ty)) {
                emit(g, "  return hg_string_from_f64(a, NULL);\n");
            } else if (strcmp(ty, "bool") == 0) {
                emit(g, "  return hg_string_from_bool(a);\n");
            } else if (strcmp(ty, "char") == 0) {
                emit(g, "  return hg_string_debug_char(a);\n");
            } else if (ty[0] == 'u') {
                emit(g, "  return hg_string_from_u64_fmt(a, NULL);\n");
            } else {
                emit(g, "  return hg_string_from_i64_fmt(a, NULL);\n");
            }
            emit(g, "}\n");
        }
    }
    hg_hash_free(seen_repr);
    hg_vec_free(&uniq);
}

/* dictionary wrappers + constants + trait thunks for one concrete type */
static void gen_dict_for_type(Gen *g, const char *ty, HgVec *user_traits) {
    if (ty_has_var_token(g, ty)) return;
    char *m = mangle(g, ty);
    char base[128]; hg_type_base(ty, base, sizeof base);
    bool droppable = is_droppable(g, ty);
    /* slot wrappers */
    if (hg_type_has_trait("Ord", ty))
        emit(g, "static int hg_dictcmp_%s(const void *a, const void *b) { return hg_cmp_%s(*(%s *)a, *(%s *)b); }\n",
             m, mangle(g, repr_ty(g, ty)), c_type(g, ty), c_type(g, ty));
    if (hg_type_has_trait("Eq", ty))
        emit(g, "static bool hg_dicteq_%s(const void *a, const void *b) { return hg_eq_%s(*(%s *)a, *(%s *)b); }\n",
             m, mangle(g, repr_ty(g, ty)), c_type(g, ty), c_type(g, ty));
    if (hg_type_has_trait("Hash", ty))
        emit(g, "static uint64_t hg_dicthash_%s(const void *a) { return hg_hash_%s(*(%s *)a); }\n",
             m, mangle(g, repr_ty(g, ty)), c_type(g, ty));
    bool has_display = hg_type_has_trait("Display", ty) && !hg_impl_lookup("Display", ty);
    if (has_display)
        emit(g, "static HgString hg_dictdisplay_%s(const void *a) { return hg_display_%s(*(%s *)a); }\n",
             m, mangle(g, repr_ty(g, ty)), c_type(g, ty));
    /* trait list: core satisfied + user impls */
    const char *traits[40]; int ntraits = 0;
    static const char *core[] = {"Ord","Eq","Hash","Clone","Display","Debug",
                                 "Iterator","Error","Send","Sync","Copy",NULL};
    for (int i = 0; core[i] && ntraits < 40; i++)
        if (hg_type_has_trait(core[i], ty) || hg_impl_lookup(core[i], ty))
            traits[ntraits++] = core[i];
    for (size_t i = 0; i < user_traits->len && ntraits < 40; i++) {
        const char *t = user_traits->items[i];
        if (hg_impl_lookup(t, ty)) traits[ntraits++] = t;
    }
    /* thunks per trait */
    for (int ti = 0; ti < ntraits; ti++) {
        const char *trait = traits[ti];
        TraitMethod tms[32];
        int nt = trait_methods(g, trait, tms, 32);
        if (nt == 0) continue;
        for (int mi = 0; mi < nt; mi++) {
            TraitMethod *tm = &tms[mi];
            const char *erased_ret = subst_self(g, tm->ret, ty);
            bool ret_self = strcmp(tm->ret, "Self") == 0;
            const char *thunk_ret = ret_self ? "void *" : c_type(g, erased_ret);
            bool is_void = strcmp(erased_ret, "()") == 0;
            emit(g, "static %s hg_thunk_%s_%s_%s(", is_void ? "void" : thunk_ret,
                 m, trait, tm->name);
            emit(g, "%s self", tm->self_conv == 1 ? "void **" : "void *");
            for (int pi = 0; pi < tm->nparams; pi++) {
                const char *pty = subst_self(g, tm->params[pi], "Box");
                emit(g, ", %s%s a%d", c_type(g, pty),
                     tm->param_convs[pi] == 1 ? " *" : "", pi);
            }
            emit(g, ") {\n");
            HgNode *impl = hg_impl_lookup(trait, ty);
            HgNode *method_fn = NULL;
            if (impl) for (size_t q = 0; q < impl->kids.len; q++) {
                HgNode *k = hg_node_kid(impl, q);
                if (k->kind == ND_FN && strcmp(k->name, tm->name) == 0) method_fn = k;
            }
            if (!method_fn && hg_is_core_trait(trait)) {
                /* core fallback via helpers */
                if (strcmp(tm->name, "cmp") == 0) {
                    emit(g, "  int c = hg_cmp_%s(*(%s *)hg_box_data(self), *(%s *)hg_box_data(a0));\n",
                         mangle(g, repr_ty(g, ty)), c_type(g, ty), c_type(g, ty));
                    emit(g, "  return c < 0 ? 0 : (c > 0 ? 2 : 1);\n");
                } else if (strcmp(tm->name, "eq") == 0) {
                    emit(g, "  return hg_eq_%s(*(%s *)hg_box_data(self), *(%s *)hg_box_data(a0));\n",
                         mangle(g, repr_ty(g, ty)), c_type(g, ty), c_type(g, ty));
                } else if (strcmp(tm->name, "hash") == 0) {
                    emit(g, "  return hg_hash_%s(*(%s *)hg_box_data(self));\n",
                         mangle(g, repr_ty(g, ty)), c_type(g, ty));
                } else if (strcmp(tm->name, "clone") == 0 || strcmp(tm->name, "copy") == 0) {
                    if (droppable)
                        emit(g, "  %s v = %s(*(%s *)hg_box_data(self));\n", c_type(g, ty),
                             clone_fn(g, ty), c_type(g, ty));
                    else
                        emit(g, "  %s v = *(%s *)hg_box_data(self);\n", c_type(g, ty), c_type(g, ty));
                    emit(g, "  return hg_box_new(&%s, &v);\n", dict_type_name(g, ty));
                } else {
                    emit(g, "  hg_panic(\"%s.%s not wired\");\n", trait, tm->name);
                    if (!is_void) emit(g, "  return (%s){0};\n", thunk_ret);
                }
                emit(g, "}\n");
                continue;
            }
            if (!method_fn) {
                /* trait default method / missing: panic thunk (deviation) */
                emit(g, "  hg_panic(\"%s.%s default method not wired\");\n", trait, tm->name);
                if (!is_void) emit(g, "  return (%s){0};\n", thunk_ret);
                emit(g, "}\n");
                continue;
            }
            /* call concrete impl hg_<Base>_<method> */
            if (tm->self_conv == 1)
                emit(g, "  hg_box_ensure_unique(self);\n");
            /* dict args for impl generics */
            char names[16][64]; const char *vals[16]; int nsubst = 0;
            if (impl) for (size_t q = 0; q < impl->kids.len; q++) {
                HgNode *k = hg_node_kid(impl, q);
                if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                    unify_codegen(g, hg_type_string(g->arena, k), ty, names, vals, &nsubst, 16);
            }
            if (!is_void) emit(g, "  %s __r = ", ret_self ? c_type(g, ty) : thunk_ret);
            else emit(g, "  ");
            if (ret_self) {
                /* wrap below */
            }
            emit(g, "hg_%s_%s(", base, tm->name);
            bool first = true;
            for (int src = 0; src < 2; src++) {
                HgNode *holder = src == 0 ? impl : method_fn;
                if (!holder) continue;
                for (size_t q = 0; q < holder->kids.len; q++) {
                    HgNode *gv = hg_node_kid(holder, q);
                    if (gv->kind != ND_GENERIC) continue;
                    const char *concrete = NULL;
                    for (int w = 0; w < nsubst; w++)
                        if (strcmp(names[w], gv->name) == 0) concrete = vals[w];
                    for (size_t b = 0; b < gv->kids.len; b++) {
                        HgNode *bd = hg_node_kid(gv, b);
                        if (bd->kind != ND_TYPE) continue;
                        if (!first) emit(g, ", ");
                        first = false;
                        if (concrete && !is_var_ty(g, concrete))
                            emit(g, "&%s", dict_trait_name(g, concrete, bd->name));
                        else
                            emit(g, "NULL /* unresolved dict */");
                    }
                }
            }
            /* self arg */
            if (!first) emit(g, ", ");
            first = false;
            if (tm->self_conv == 1) emit(g, "(%s *)hg_box_data(*self)", c_type(g, ty));
            else if (tm->self_conv == 2) {
                /* take: clone out, release box */
                if (droppable)
                    emit(g, "({ %s v = %s(*(%s *)hg_box_data(self)); hg_box_release(self); v; })",
                         c_type(g, ty), clone_fn(g, ty), c_type(g, ty));
                else
                    emit(g, "({ %s v = *(%s *)hg_box_data(self); hg_box_release(self); v; })",
                         c_type(g, ty), c_type(g, ty));
            } else {
                emit(g, "*(%s *)hg_box_data(self)", c_type(g, ty));
            }
            for (int pi = 0; pi < tm->nparams; pi++) {
                if (strcmp(tm->params[pi], "Self") == 0) {
                    if (tm->param_convs[pi] == 2) {
                        if (droppable)
                            emit(g, ", ({ %s v = %s(*(%s *)hg_box_data(a%d)); hg_box_release(a%d); v; })",
                                 c_type(g, ty), clone_fn(g, ty), c_type(g, ty), pi, pi);
                        else
                            emit(g, ", ({ %s v = *(%s *)hg_box_data(a%d); hg_box_release(a%d); v; })",
                                 c_type(g, ty), c_type(g, ty), pi, pi);
                    } else if (tm->param_convs[pi] == 1) {
                        emit(g, ", (%s *)hg_box_data(*a%d)", c_type(g, ty), pi);
                    } else {
                        emit(g, ", *(%s *)hg_box_data(a%d)", c_type(g, ty), pi);
                    }
                } else {
                    emit(g, ", a%d", pi);
                }
            }
            emit(g, ");\n");
            if (!is_void) {
                if (ret_self) {
                    emit(g, "  void *__b = hg_box_new(&%s, &__r);\n", dict_type_name(g, ty));
                    if (droppable) emit(g, "  %s(__r);\n", drop_fn(g, ty));
                    emit(g, "  return __b;\n");
                } else {
                    emit(g, "  return __r;\n");
                }
            }
            emit(g, "}\n");
        }
        emit(g, "static const void *const hg_methods_%s_%s[] = {", m, trait);
        for (int mi = 0; mi < nt; mi++) {
            if (mi) emit(g, ", ");
            emit(g, "(void *)hg_thunk_%s_%s_%s", m, trait, tms[mi].name);
        }
        emit(g, "};\n");
    }
    /* type dict + trait dicts */
    for (int ti = -1; ti < ntraits; ti++) {
        const char *trait = ti < 0 ? NULL : traits[ti];
        TraitMethod tms[32];
        int nt = trait ? trait_methods(g, trait, tms, 32) : 0;
        emit(g, "const HgDict %s = {\n", trait ? dict_trait_name(g, ty, trait)
                                               : dict_type_name(g, ty));
        emit(g, "  .size = sizeof(%s),\n", c_type(g, ty));
        emit(g, "  .clone = %s,\n", droppable ? clone_elem_fn(g, ty) : "NULL");
        emit(g, "  .drop = %s,\n", droppable ? drop_elem_fn(g, ty) : "NULL");
        emit(g, "  .cmp = %s,\n", hg_type_has_trait("Ord", ty) ? arena_printf(g, "hg_dictcmp_%s", m) : "NULL");
        emit(g, "  .eq = %s,\n", hg_type_has_trait("Eq", ty) ? arena_printf(g, "hg_dicteq_%s", m) : "NULL");
        emit(g, "  .hash = %s,\n", hg_type_has_trait("Hash", ty) ? arena_printf(g, "hg_dicthash_%s", m) : "NULL");
        emit(g, "  .display = %s,\n", has_display ? arena_printf(g, "hg_dictdisplay_%s", m) : "NULL");
        emit(g, "  .trace = %s,\n", contains_shared(g, ty) ? trace_fn_name(g, ty) : "NULL");
        if (trait && nt > 0)
            emit(g, "  .methods = hg_methods_%s_%s, .method_count = %d,\n", m, trait, nt);
        else
            emit(g, "  .methods = NULL, .method_count = 0,\n");
        emit(g, "  .type_name = \"%s\", .trait_name = %s,\n", ty,
             trait ? arena_printf(g, "\"%s\"", trait) : "NULL");
        emit(g, "};\n");
    }
}

/* ---- closures (S6, SPEC §6.5): unified boxed ABI ----
   Every closure function is void *fn(void *env, void *arg0, ...); args and
   result are Boxes (NULL for ()). Capture plan comes from own.c aux:
   first line closure id, then dict\tVar\tBound and cap\tname\tmode\tty. */
typedef struct {
    char name[128];
    char mode[32];
    char ty[256];
} CapPlan;
typedef struct {
    int id;
    CapPlan caps[32];
    int ncaps;
    char dicts[16][160];
    int ndicts;
} ClosurePlan;
static bool parse_closure_plan(HgNode *n, ClosurePlan *cp) {
    memset(cp, 0, sizeof *cp);
    cp->id = -1;
    if (!n->aux) return false;
    char *copy = strdup(n->aux);
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (cp->id < 0) { cp->id = atoi(line); continue; }
        if (strncmp(line, "cap\t", 4) == 0 && cp->ncaps < 32) {
            CapPlan *c = &cp->caps[cp->ncaps];
            char *f1 = strchr(line + 4, '\t');
            if (!f1) continue;
            char *f2 = strchr(f1 + 1, '\t');
            if (!f2) continue;
            snprintf(c->name, sizeof c->name, "%.*s", (int)(f1 - (line + 4)), line + 4);
            snprintf(c->mode, sizeof c->mode, "%.*s", (int)(f2 - (f1 + 1)), f1 + 1);
            snprintf(c->ty, sizeof c->ty, "%s", f2 + 1);
            cp->ncaps++;
        } else if (strncmp(line, "dict\t", 5) == 0 && cp->ndicts < 16) {
            char *f1 = strchr(line + 5, '\t');
            if (!f1) continue;
            snprintf(cp->dicts[cp->ndicts], 160, "dict_%.*s_%s",
                     (int)(f1 - (line + 5)), line + 5, f1 + 1);
            cp->ndicts++;
        }
    }
    free(copy);
    return cp->id >= 0;
}
static void collect_closures(Gen *g, HgNode *mod, HgVec *out) {
    HgVec stack = {0};
    hg_vec_push(&stack, mod);
    while (stack.len) {
        HgNode *n = stack.items[--stack.len];
        if (n->kind == ND_CLOSURE) {
            ClosurePlan cp;
            if (parse_closure_plan(n, &cp)) hg_vec_push(out, n);
        }
        for (size_t i = 0; i < n->kids.len; i++)
            hg_vec_push(&stack, hg_node_kid(n, i));
    }
    hg_vec_free(&stack);
    (void)g;
}
static const char *cap_field_ty(Gen *g, CapPlan *c) {
    if (strcmp(c->mode, "borrow") == 0)
        return arena_printf(g, "%s *", c_type(g, c->ty));
    if (strcmp(c->mode, "clone") == 0 || strcmp(c->mode, "move") == 0)
        return c_type(g, c->ty);
    return "void *"; /* cell / shared handle */
}
static void gen_closure_env_types(Gen *g, HgVec *closures) {
    for (size_t i = 0; i < closures->len; i++) {
        HgNode *n = closures->items[i];
        ClosurePlan cp; parse_closure_plan(n, &cp);
        emit(g, "typedef struct {\n");
        if (cp.ncaps == 0 && cp.ndicts == 0) emit(g, "  char _empty;\n");
        for (int c = 0; c < cp.ncaps; c++)
            emit(g, "  %s cap_%s;\n", cap_field_ty(g, &cp.caps[c]), cp.caps[c].name);
        for (int d = 0; d < cp.ndicts; d++)
            emit(g, "  const HgDict *%s;\n", cp.dicts[d]);
        emit(g, "} HgEnv_%d;\n", cp.id);
        emit(g, "static void hg_env_drop_%d(void *p);\n", cp.id);
        emit(g, "static void hg_env_trace_%d(void *p, HgTraceVisit visit, void *ctx);\n", cp.id);
        char params[8][256], ret[256]; int convs[8], np = 0;
        parse_fn_ty_gen(n->ty, params, convs, &np, ret, sizeof ret);
        emit(g, "static void *hg_closure_%d(void *env", cp.id);
        for (int a = 0; a < np; a++) emit(g, ", void *a%d", a);
        emit(g, ");\n");
    }
}
static void gen_closure_env_defs(Gen *g, HgVec *closures) {
    for (size_t i = 0; i < closures->len; i++) {
        HgNode *n = closures->items[i];
        ClosurePlan cp; parse_closure_plan(n, &cp);
        emit(g, "static void hg_env_drop_%d(void *p) {\n  HgEnv_%d *e = p;\n", cp.id, cp.id);
        for (int c = 0; c < cp.ncaps; c++) {
            CapPlan *cap = &cp.caps[c];
            if ((strcmp(cap->mode, "clone") == 0 ||
                 strcmp(cap->mode, "move") == 0) && is_droppable(g, cap->ty))
                emit(g, "  %s(e->cap_%s);\n", drop_fn(g, cap->ty), cap->name);
            else if (strcmp(cap->mode, "shared-cell") == 0 ||
                     strcmp(cap->mode, "shared-mutex") == 0)
                emit(g, "  hg_cell_release(e->cap_%s);\n", cap->name);
            else if (strcmp(cap->mode, "sync-shared") == 0 ||
                     strcmp(cap->mode, "clone-sync") == 0)
                emit(g, "  hg_shared_drop(e->cap_%s);\n", cap->name);
        }
        emit(g, "  (void)e;\n}\n");
        emit(g, "static void hg_env_trace_%d(void *p, HgTraceVisit visit, void *ctx) {\n  HgEnv_%d *e = p;\n",
             cp.id, cp.id);
        for (int c = 0; c < cp.ncaps; c++) {
            CapPlan *cap = &cp.caps[c];
            if ((strcmp(cap->mode, "clone") == 0 ||
                 strcmp(cap->mode, "move") == 0) && contains_shared(g, cap->ty))
                emit(g, "  %s(&e->cap_%s, visit, ctx);\n", trace_fn_name(g, cap->ty), cap->name);
            else if (strcmp(cap->mode, "borrow") == 0 && contains_shared(g, cap->ty))
                emit(g, "  if (e->cap_%s) %s(e->cap_%s, visit, ctx);\n",
                     cap->name, trace_fn_name(g, cap->ty), cap->name);
            else if (strcmp(cap->mode, "shared-cell") == 0 ||
                     strcmp(cap->mode, "shared-mutex") == 0)
                emit(g, "  hg_cell_trace(e->cap_%s, visit, ctx);\n", cap->name);
            else if (strcmp(cap->mode, "sync-shared") == 0 ||
                     strcmp(cap->mode, "clone-sync") == 0)
                emit(g, "  if (e->cap_%s) visit(e->cap_%s, ctx);\n", cap->name, cap->name);
        }
        emit(g, "  (void)e; (void)visit; (void)ctx;\n}\n");
    }
}
/* closure creation expression */
static void gen_closure_create(Gen *g, HgNode *n) {
    ClosurePlan cp;
    if (!parse_closure_plan(n, &cp)) {
        unsupported(g, n, "闭包捕获计划缺失");
        emit(g, "(HgClosure){0}");
        return;
    }
    Temp t = new_temp(g, n->ty, true);
    emit(g, "({ %s = hg_closure_new((void *)hg_closure_%d, sizeof(HgEnv_%d), "
            "hg_env_drop_%d, hg_env_trace_%d); ",
         t.name, cp.id, cp.id, cp.id, cp.id);
    temp_activate(g, t);
    /* distinct name: capture initializers may reference the outer
       closure's __env (nested capture), which must not be shadowed */
    emit(g, "HgEnv_%d *__env_new_%d = %s.env; (void)__env_new_%d; ",
         cp.id, cp.id, t.name, cp.id);
    for (int c = 0; c < cp.ncaps; c++) {
        CapPlan *cap = &cp.caps[c];
        Binding *b = lookup(g, cap->name);
        HgNode path = {0};
        path.kind = ND_PATH; path.name = cap->name; path.ty = (char *)cap->ty;
        path.span = n->span;
        emit(g, "__env_new_%d->cap_%s = ", cp.id, cap->name);
        if (strcmp(cap->mode, "borrow") == 0) {
            if (b && b->cell)
                emit(g, "(%s *)hg_cell_data(%s)", c_type(g, cap->ty), b->cell_cname);
            else
                gen_place_ptr(g, &path);
        } else if (strcmp(cap->mode, "move") == 0) {
            gen_expr(g, &path, cap->ty);
            emit(g, "; ");
            if (b && b->guard) emit(g, "%s = 0", b->guard);
            else if (b && strncmp(b->cname, "(*", 2) == 0)
                emit(g, "%s = NULL", b->cname);
            else emit(g, "(void)0");
        } else if (strcmp(cap->mode, "clone") == 0 ||
                   strcmp(cap->mode, "move") == 0) {
            gen_owned(g, &path, cap->ty);
        } else if (strcmp(cap->mode, "shared-cell") == 0 ||
                   strcmp(cap->mode, "shared-mutex") == 0) {
            if (b && b->cell) {
                emit(g, "hg_cell_retain(%s)", b->cell_cname);
            } else {
                /* nested capture upgrade: fresh cell from current value */
                Temp vt = new_temp(g, cap->ty, true);
                emit(g, "({ %s = ", vt.name);
                gen_owned(g, &path, cap->ty);
                emit(g, "; ");
                temp_activate(g, vt);
                char *df = drop_elem_fn(g, cap->ty);
                char *tf = trace_elem_fn(g, cap->ty);
                emit(g, "void *__cell = hg_cell_new_typed(&%s, sizeof %s, %s, %s, %s); ",
                     vt.name, vt.name, df ? df : "NULL", tf ? tf : "NULL",
                     strcmp(cap->mode, "shared-mutex") == 0 ? "true" : "false");
                if (vt.guard) emit(g, "%s = 0; ", vt.guard);
                emit(g, "__cell; })");
            }
        } else if (strcmp(cap->mode, "sync-shared") == 0) {
            emit(g, "hg_shared_upgrade_sync(");
            gen_owned(g, &path, cap->ty);
            emit(g, ")");
        } else if (strcmp(cap->mode, "clone-sync") == 0) {
            Temp vt = new_temp(g, cap->ty, true);
            emit(g, "({ %s = ", vt.name);
            gen_owned(g, &path, cap->ty);
            emit(g, "; ");
            temp_activate(g, vt);
            char *df = drop_elem_fn(g, cap->ty);
            char *tf = trace_elem_fn(g, cap->ty);
            emit(g, "void *__sh = hg_shared_new_traced(&%s, sizeof %s, %s, %s, true); ",
                 vt.name, vt.name, df ? df : "NULL", tf ? tf : "NULL");
            if (vt.guard) emit(g, "%s = 0; ", vt.guard);
            emit(g, "__sh; })");
        }
        emit(g, "; ");
    }
    for (int d = 0; d < cp.ndicts; d++)
        emit(g, "__env_new_%d->%s = %s; ", cp.id, cp.dicts[d], cp.dicts[d]);
    if (t.guard) emit(g, "%s = 0; ", t.guard);
    emit(g, "%s; })", t.name);
}
/* closure call: callee node + fn type; args are call kids[1..] */
static void emit_closure_call(Gen *g, HgNode *n, HgNode *callee, const char *fn_ty) {
    char params[8][256], ret[256]; int convs[8], np = 0;
    parse_fn_ty_gen(fn_ty, params, convs, &np, ret, sizeof ret);
    int nargs = (int)n->kids.len - 1;
    if (nargs > np) nargs = np;
    Temp ct = new_temp(g, fn_ty, true);
    emit(g, "({ %s = ", ct.name);
    gen_owned(g, callee, fn_ty);
    emit(g, "; ");
    temp_activate(g, ct);
    Temp boxes[8];
    ArgPlan plans[8];
    for (int i = 0; i < nargs; i++) {
        HgNode *arg = hg_node_kid(n, i + 1);
        plans[i] = make_plan(g, arg, params[i], convs[i]);
        if (!plans[i].use_temp) plans[i].temp = new_temp(g, params[i], true);
        emit(g, "%s = ", plans[i].temp.name);
        if (convs[i] == 2 && !(arg->flags & HG_FLAG_AUTOFIX_CLONE) &&
            arg->kind == ND_PATH && repr_equal(g, arg->ty, params[i]))
            gen_expr(g, arg, params[i]);
        else
            gen_convert_owned(g, arg, params[i]);
        emit(g, "; ");
        temp_activate(g, plans[i].temp);
        if (convs[i] == 2 && !(arg->flags & HG_FLAG_AUTOFIX_CLONE) &&
            repr_equal(g, arg->ty, params[i]))
            mark_moved(g, arg);
        boxes[i] = new_temp(g, "Box", true);
        emit(g, "%s = ", boxes[i].name);
        if (is_var_ty(g, params[i]) || strcmp(params[i], "Box") == 0) {
            emit(g, "%s", plans[i].temp.name);
        } else {
            emit(g, "hg_box_new_move(&%s, &%s)", dict_type_name(g, params[i]),
                 plans[i].temp.name);
        }
        emit(g, "; ");
        if (plans[i].temp.guard) emit(g, "%s = 0; ", plans[i].temp.guard);
        temp_activate(g, boxes[i]);
        if (convs[i] == 2 && boxes[i].guard) emit(g, "%s = 0; ", boxes[i].guard);
    }
    Temp rb = new_temp(g, "Box", true);
    emit(g, "%s = ((void *(*)(void *", rb.name);
    for (int i = 0; i < np; i++) emit(g, ", void *");
    emit(g, "))%s.fn)(%s.env", ct.name, ct.name);
    for (int i = 0; i < nargs; i++) emit(g, ", %s", boxes[i].name);
    for (int i = nargs; i < np; i++) emit(g, ", NULL");
    emit(g, "); ");
    temp_activate(g, rb);
    /* mut writebacks from boxes */
    for (int i = 0; i < nargs; i++) {
        if (convs[i] != 1) continue;
        HgNode *arg = hg_node_kid(n, i + 1);
        if (!is_place(g, arg) && !is_sync_field(arg)) continue;
        Temp wb = new_temp(g, arg->ty, true);
        emit(g, "%s = ", wb.name);
        if (is_var_ty(g, params[i])) {
            emit(g, "%s", boxes[i].name);
            if (boxes[i].guard) emit(g, "; %s = 0; ", boxes[i].guard);
        } else {
            Temp pt = new_temp(g, params[i], true);
            emit(g, "({ %s = ", pt.name);
            if (is_droppable(g, params[i]))
                emit(g, "%s(*(%s *)hg_box_data(%s))", clone_fn(g, params[i]),
                     c_type(g, params[i]), boxes[i].name);
            else
                emit(g, "*(%s *)hg_box_data(%s)", c_type(g, params[i]), boxes[i].name);
            emit(g, "; ");
            temp_activate(g, pt);
            gen_convert_temp(g, pt.name, params[i], arg->ty, n);
            emit(g, "; ");
            if (pt.guard) emit(g, "%s = 0; ", pt.guard);
            emit(g, "})");
        }
        emit(g, "; ");
        temp_activate(g, wb);
        if (is_sync_field(arg)) {
            HgNode *pobj = hg_node_kid(arg, 0);
            char inner[256] = "?"; ty_arg(pobj->ty, 0, inner, sizeof inner);
            const char *dty = declared_field_ty(g, pobj->ty, arg->name);
            Temp sv = new_temp(g, dty ? dty : arg->ty, true);
            emit(g, "%s = ", sv.name);
            gen_convert_temp(g, wb.name, arg->ty, dty ? dty : arg->ty, n);
            emit(g, "; ");
            if (wb.guard) emit(g, "%s = 0; ", wb.guard);
            temp_activate(g, sv);
            Temp sh = new_temp(g, pobj->ty, true);
            emit(g, "%s = ", sh.name);
            gen_owned(g, pobj, pobj->ty);
            emit(g, "; ");
            temp_activate(g, sh);
            emit(g, "hg_shared_lock(%s); ", sh.name);
            if (is_droppable(g, dty ? dty : arg->ty))
                emit(g, "%s(((%s *)hg_shared_data(%s))->%s); ",
                     drop_fn(g, dty ? dty : arg->ty), c_type(g, inner), sh.name, arg->name);
            emit(g, "((%s *)hg_shared_data(%s))->%s = %s; ",
                 c_type(g, inner), sh.name, arg->name, sv.name);
            if (sv.guard) emit(g, "%s = 0; ", sv.guard);
            emit(g, "hg_shared_unlock(%s); ", sh.name);
            temp_drop_now(g, sh, pobj->ty);
        } else {
            if (is_droppable(g, arg->ty)) {
                emit(g, "%s(*(", drop_fn(g, arg->ty));
                gen_place_ptr(g, arg);
                emit(g, ")); ");
            }
            emit(g, "*(");
            gen_place_ptr(g, arg);
            emit(g, ") = %s; ", wb.name);
            if (wb.guard) emit(g, "%s = 0; ", wb.guard);
        }
    }
    for (int i = nargs; i-- > 0;)
        if (convs[i] != 2) temp_drop_now(g, boxes[i], "Box");
    temp_drop_now(g, ct, fn_ty);
    if (strcmp(ret, "()") == 0) {
        emit(g, "0; })");
    } else {
        Temp r = new_temp(g, ret, false);
        emit(g, "%s = ", r.name);
        if (is_var_ty(g, ret) || strcmp(ret, "Box") == 0) {
            emit(g, "%s", rb.name);
            if (rb.guard) emit(g, "; %s = 0; ", rb.guard);
        } else {
            if (is_droppable(g, ret))
                emit(g, "%s(*(%s *)hg_box_data(%s))", clone_fn(g, ret),
                     c_type(g, ret), rb.name);
            else
                emit(g, "*(%s *)hg_box_data(%s)", c_type(g, ret), rb.name);
            emit(g, "; ");
            temp_drop_now(g, rb, "Box");
        }
        emit(g, "%s; })", r.name);
    }
}
/* Scoped lock APIs (SPEC §9.3): Mutex.with_lock, RwLock.with_read/
   with_write, guard.with, incl. SyncShared<Mutex/RwLock> receivers.
   The value is cloned out under the lock, the closure runs on the
   clone, and exclusive kinds write it back before unlocking (panic
   cleanup unlocks and drops without writeback, so the locked value
   stays consistent; with_lock propagates the panic, no poisoning). */
static void emit_with_lock(Gen *g, HgNode *n, HgNode *obj, const char *recv_ty,
                           int kind, const char *elem) {
    char base[128]; hg_type_base(recv_ty, base, sizeof base);
    const char *clone_h = kind == 0 ? "hg_mutex_clone"
        : kind <= 2 ? "hg_rwlock_clone" : "hg_guard_clone";
    const char *drop_h = kind == 0 ? "hg_mutex_drop"
        : kind <= 2 ? "hg_rwlock_drop" : "hg_guard_drop";
    const char *data_h = kind == 0 ? "hg_mutex_data"
        : kind <= 2 ? "hg_rwlock_data" : "hg_guard_data";
    const char *lock_h = kind == 0 ? "hg_mutex_lock"
        : kind == 1 ? "hg_rwlock_rdlock" : kind == 2 ? "hg_rwlock_wrlock" : NULL;
    const char *unlock_h = kind == 0 ? "hg_mutex_unlock"
        : kind <= 2 ? "hg_rwlock_unlock" : NULL;
    const char *unlock_arg = kind == 1 ? ", false" : kind == 2 ? ", true" : "";
    bool writeback = kind == 0 || kind == 2 || kind == 3;
    HgNode *closure = hg_node_kid(n, 1);
    Temp mt = new_temp(g, "Box", true); /* lock handle */
    emit(g, "({ ");
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
        Temp sh = new_temp(g, recv_ty, true);
        emit(g, "%s = ", sh.name);
        gen_owned(g, obj, recv_ty);
        emit(g, "; ");
        temp_activate(g, sh);
        emit(g, "hg_shared_lock(%s); %s = %s(*(void **)hg_shared_data(%s)); "
                "hg_shared_unlock(%s); ", sh.name, mt.name, clone_h, sh.name, sh.name);
        temp_drop_now(g, sh, recv_ty);
    } else {
        emit(g, "%s = ", mt.name);
        gen_owned(g, obj, recv_ty);
        emit(g, "; ");
    }
    char *mt_guard = register_cleanup(g, arena_printf(g, "%s(%s);", drop_h, mt.name));
    emit(g, "%s = 1; ", mt_guard);
    char *lock_guard = NULL;
    if (lock_h) {
        lock_guard = register_cleanup(g, arena_printf(g,
            "%s(%s%s); %s(%s);", unlock_h, mt.name, unlock_arg, drop_h, mt.name));
        emit(g, "%s(%s); %s = 1; %s = 0; ", lock_h, mt.name, lock_guard, mt_guard);
    }
    Temp vt = new_temp(g, elem, true);
    emit(g, "%s = ", vt.name);
    if (is_droppable(g, elem))
        emit(g, "%s(*(%s *)%s(%s))", clone_fn(g, elem), c_type(g, elem), data_h, mt.name);
    else
        emit(g, "*(%s *)%s(%s)", c_type(g, elem), data_h, mt.name);
    emit(g, "; ");
    temp_activate(g, vt);
    HgNode fake = {0};
    fake.kind = ND_CALL; fake.ty = n->ty; fake.span = n->span;
    HgNode argpath = {0};
    argpath.kind = ND_PATH; argpath.name = vt.name; argpath.ty = (char *)elem;
    argpath.span = n->span;
    Binding *vb = register_binding(g, vt.name, elem, false, false, false);
    vb->cname = vt.name;
    hg_vec_push(&fake.kids, closure);
    hg_vec_push(&fake.kids, &argpath);
    bool is_void = !n->ty || strcmp(n->ty, "()") == 0;
    Temp r = new_temp(g, is_void ? "i64" : n->ty, false);
    if (!is_void) emit(g, "%s = ", r.name);
    emit_closure_call(g, &fake, closure, closure->ty);
    emit(g, "; ");
    if (writeback) {
        if (is_droppable(g, elem))
            emit(g, "%s(*(%s *)%s(%s)); ", drop_fn(g, elem), c_type(g, elem), data_h, mt.name);
        emit(g, "*(%s *)%s(%s) = %s; ", c_type(g, elem), data_h, mt.name, vt.name);
        if (vt.guard) emit(g, "%s = 0; ", vt.guard);
    } else {
        temp_drop_now(g, vt, elem);
    }
    if (lock_h) emit(g, "%s(%s%s); %s = 0; ", unlock_h, mt.name, unlock_arg, lock_guard);
    else emit(g, "%s = 0; ", mt_guard);
    emit(g, "%s(%s); ", drop_h, mt.name);
    emit(g, "%s; })", is_void ? "0" : r.name);
    hg_vec_free(&fake.kids);
}
/* closure function definition */
static void gen_closure_definition(Gen *g, HgNode *n) {
    ClosurePlan cp; parse_closure_plan(n, &cp);
    char params[8][256], ret[256]; int convs[8], np = 0;
    parse_fn_ty_gen(n->ty, params, convs, &np, ret, sizeof ret);
    /* save caller state */
    HgVec save_scopes = g->scopes, save_cleanups = g->cleanups;
    HgVec save_decls = g->decls, save_loops = g->loops;
    const char *save_ret = g->ret_ty;
    bool save_closure_ret = g->closure_ret;
    GenVar save_vars[16]; int save_nvars = g->nvars;
    memcpy(save_vars, g->vars, sizeof save_vars);
    g->scopes = (HgVec){0}; g->cleanups = (HgVec){0};
    g->decls = (HgVec){0}; g->loops = (HgVec){0};
    g->ret_ty = hg_arena_strdup(g->arena, ret);
    g->closure_ret = true;
    /* generics from capture dicts */
    g->nvars = 0;
    for (int d = 0; d < cp.ndicts; d++) {
        /* dict_T_Bound */
        const char *s = cp.dicts[d] + 5;
        const char *us = strchr(s, '_');
        if (!us) continue;
        char var[64]; snprintf(var, sizeof var, "%.*s", (int)(us - s), s);
        int vi = -1;
        for (int i = 0; i < g->nvars; i++)
            if (strcmp(g->vars[i].name, var) == 0) vi = i;
        if (vi < 0 && g->nvars < 16) {
            vi = g->nvars++;
            snprintf(g->vars[vi].name, 64, "%s", var);
            g->vars[vi].nbounds = 0;
        }
        if (vi >= 0 && g->vars[vi].nbounds < 8)
            snprintf(g->vars[vi].bounds[g->vars[vi].nbounds++], 64, "%s", us + 1);
    }
    char *save_buf = g->buf; size_t save_len = g->len, save_cap = g->cap;
    g->buf = NULL; g->len = 0; g->cap = 0;
    scope_push(g);
    emit(g, "HgEnv_%d *__env = env; (void)__env;\n", cp.id);
    for (int d = 0; d < cp.ndicts; d++) {
        Binding *db = register_binding(g, cp.dicts[d], "usize", false, false, false);
        db->cname = arena_printf(g, "__env->%s", cp.dicts[d]);
    }
    /* captures */
    for (int c = 0; c < cp.ncaps; c++) {
        CapPlan *cap = &cp.caps[c];
        if (strcmp(cap->mode, "borrow") == 0) {
            Binding *b = register_binding(g, cap->name, cap->ty, false, false, false);
            b->cname = arena_printf(g, "(*__env->cap_%s)", cap->name);
        } else if (strcmp(cap->mode, "clone") == 0 ||
                   strcmp(cap->mode, "move") == 0) {
            Binding *b = register_binding(g, cap->name, cap->ty, false, true, true);
            emit(g, "%s = ", b->cname);
            if (is_droppable(g, cap->ty))
                emit(g, "%s(__env->cap_%s)", clone_fn(g, cap->ty), cap->name);
            else
                emit(g, "__env->cap_%s", cap->name);
            emit(g, ";\n");
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
        } else if (strcmp(cap->mode, "shared-cell") == 0 ||
                   strcmp(cap->mode, "shared-mutex") == 0) {
            Binding *b = register_cell_binding(g, cap->name, cap->ty);
            emit(g, "%s = hg_cell_retain(__env->cap_%s);\n", b->cell_cname, cap->name);
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
            if (strcmp(cap->mode, "shared-mutex") == 0) {
                char *lg = register_cleanup(g, arena_printf(g,
                    "hg_cell_unlock(%s);", b->cell_cname));
                emit(g, "hg_cell_lock(%s); %s = 1;\n", b->cell_cname, lg);
            }
        } else if (strcmp(cap->mode, "sync-shared") == 0) {
            Binding *b = register_binding(g, cap->name, cap->ty, false, true, true);
            emit(g, "%s = hg_shared_clone(__env->cap_%s);\n", b->cname, cap->name);
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
        } else if (strcmp(cap->mode, "clone-sync") == 0) {
            Binding *b = register_binding(g, cap->name, cap->ty, false, true, true);
            emit(g, "hg_shared_lock(__env->cap_%s); %s = ", cap->name, b->cname);
            if (is_droppable(g, cap->ty))
                emit(g, "%s(*(%s *)hg_shared_data(__env->cap_%s))",
                     clone_fn(g, cap->ty), c_type(g, cap->ty), cap->name);
            else
                emit(g, "*(%s *)hg_shared_data(__env->cap_%s)",
                     c_type(g, cap->ty), cap->name);
            emit(g, "; hg_shared_unlock(__env->cap_%s);\n", cap->name);
            if (b->guard) emit(g, "%s = 1;\n", b->guard);
        }
    }
    /* parameters from boxes */
    int pi = 0;
    for (size_t i = 0; i < n->kids.len && pi < np; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind != ND_PARAM || !k->name) continue;
        const char *pty = params[pi];
        Binding *b = register_binding(g, k->name, pty, false, true, true);
        emit(g, "%s = ", b->cname);
        if (is_var_ty(g, pty) || strcmp(pty, "Box") == 0) {
            emit(g, "hg_box_retain(a%d)", pi);
        } else if (is_droppable(g, pty)) {
            emit(g, "%s(*(%s *)hg_box_data(a%d))", clone_fn(g, pty), c_type(g, pty), pi);
        } else {
            emit(g, "*(%s *)hg_box_data(a%d)", c_type(g, pty), pi);
        }
        emit(g, ";\n");
        if (b->guard) emit(g, "%s = 1;\n", b->guard);
        if (convs[pi] == 2) {
            emit(g, "hg_box_release(a%d);\n", pi);
        } else if (convs[pi] == 1) {
            char *wb;
            if (is_var_ty(g, pty) || strcmp(pty, "Box") == 0) {
                wb = arena_printf(g, "/* generic mut writeback: box shared */");
            } else if (is_droppable(g, pty)) {
                wb = arena_printf(g,
                    "%s(*(%s *)hg_box_data(a%d)); *(%s *)hg_box_data(a%d) = %s;",
                    drop_fn(g, pty), c_type(g, pty), pi, c_type(g, pty), pi, b->cname);
            } else {
                wb = arena_printf(g, "*(%s *)hg_box_data(a%d) = %s;",
                                  c_type(g, pty), pi, b->cname);
            }
            char *wguard = register_cleanup(g, wb);
            emit(g, "%s = 1;\n", wguard);
            if (b->guard) {
                /* writeback moves the value out; disarm local drop after */
                char *disarm = register_cleanup(g, arena_printf(g, "%s = 0;", b->guard));
                emit(g, "%s = 1;\n", disarm);
            }
        }
        pi++;
    }
    HgNode *body = NULL;
    for (size_t i = 0; i < n->kids.len; i++)
        if (hg_node_kid(n, i)->kind == ND_BLOCK) body = hg_node_kid(n, i);
    if (!body && n->kids.len) body = hg_node_kid(n, n->kids.len - 1);
    if (body && body->kind == ND_BLOCK) {
        if (strcmp(ret, "()") == 0) gen_block(g, body, NULL, NULL);
        else gen_block(g, body, "__ret", ret);
    } else if (body) {
        if (strcmp(ret, "()") == 0) {
            gen_stmt_expr_discard(g, body);
        } else {
            gen_assign_expr(g, "__ret", ret, body, ret);
        }
    }
    emit_cleanups_from(g, 0);
    char *body_buf = g->buf;
    g->buf = save_buf; g->len = save_len; g->cap = save_cap;
    emit(g, "static void *hg_closure_%d(void *env", cp.id);
    for (int a = 0; a < np; a++) emit(g, ", void *a%d", a);
    emit(g, ") {\n");
    for (size_t i = 0; i < g->decls.len; i++) emit(g, "%s", (char *)g->decls.items[i]);
    if (strcmp(ret, "()") != 0)
        emit(g, "%s __ret = {0};\n", c_type(g, ret));
    emit(g, "HgPanicFrame __pf;\n");
    emit(g, "if (setjmp(__pf.buf)) goto __panic_cleanup;\n");
    emit(g, "hg_panic_push(&__pf);\n");
    if (body_buf) emit(g, "%s", body_buf);
    emit(g, "hg_panic_pop(&__pf);\n");
    if (strcmp(ret, "()") == 0) emit(g, "return NULL;\n");
    else if (is_var_ty(g, ret)) emit(g, "return __ret;\n");
    else emit(g, "return hg_box_new_move(&%s, &__ret);\n", dict_type_name(g, ret));
    emit(g, "__panic_cleanup:\n");
    emit_cleanups_from(g, 0);
    emit(g, "hg_panic_pop(&__pf);\nhg_panic_rethrow();\nreturn NULL;\n}\n\n");
    free(body_buf);
    for (size_t i = 0; i < g->scopes.len; i++) {
        Scope *sc = g->scopes.items[i];
        hg_vec_free(&sc->bindings);
    }
    hg_vec_free(&g->scopes); hg_vec_free(&g->cleanups);
    hg_vec_free(&g->decls); hg_vec_free(&g->loops);
    g->scopes = save_scopes; g->cleanups = save_cleanups;
    g->decls = save_decls; g->loops = save_loops;
    g->ret_ty = save_ret; g->closure_ret = save_closure_ret;
    memcpy(g->vars, save_vars, sizeof save_vars);
    g->nvars = save_nvars;
}

/* ---- S8 FFI signatures ---- */
static void emit_ffi_signature(Gen *g, HgNode *fn, const char *c_name, bool proto) {
    const char *ret = fn_ret_ty(g, fn);
    emit(g, "%s %s(", c_type(g, ret), c_name);
    bool first = true;
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM) continue;
        if (!first) emit(g, ", ");
        first = false;
        if (k->name && strcmp(k->name, "...") == 0) {
            emit(g, "...");
            continue;
        }
        const char *pty = k->kids.len
            ? hg_type_string(g->arena, hg_node_kid(k, 0)) : "?";
        emit(g, "%s", ffi_decl(g, pty, arena_printf(g, "v_%s", k->name)));
    }
    if (first) emit(g, "void");
    emit(g, ")%s", proto ? ";\n" : " {\n");
}
/* C-callable wrapper for extern "C" definitions: panic must not unwind
   across FFI (SPEC §11), so capture and abort at the boundary. */
static void gen_extern_wrapper(Gen *g, HgNode *fn) {
    const char *ret = fn_ret_ty(g, fn);
    bool is_void = strcmp(ret, "()") == 0;
    emit_ffi_signature(g, fn, fn->name, false);
    emit(g, "  HgPanicFrame __pf;\n");
    emit(g, "  if (setjmp(__pf.buf)) { hg_panic_pop(&__pf); hg_ffi_panic_abort(); %s }\n",
         is_void ? "return;" : arena_printf(g, "return (%s){0};", c_type(g, ret)));
    emit(g, "  hg_panic_push(&__pf);\n");
    if (!is_void) emit(g, "  %s __r = ", c_type(g, ret));
    else emit(g, "  ");
    emit(g, "hg_%s(", fn->name);
    bool first = true;
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM) continue;
        if (!first) emit(g, ", ");
        first = false;
        emit(g, "v_%s", k->name);
    }
    emit(g, ");\n  hg_panic_pop(&__pf);\n");
    if (!is_void) emit(g, "  return __r;\n");
    emit(g, "}\n\n");
}

/* ---- function generation ---- */
static void gen_fn_signature(Gen *g, HgNode *fn, const char *self_ty, HgNode *impl, bool proto) {
    const char *ret = fn_ret_ty(g, fn);
    if (strcmp(ret, "Self") == 0) ret = self_ty ? self_ty : "?";
    char self_base[128] = "";
    if (self_ty) hg_type_base(self_ty, self_base, sizeof self_base);
    if (self_ty) emit(g, "%s hg_%s_%s(", c_type(g, ret), self_base, fn->name);
    else emit(g, "%s hg_%s(", c_type(g, ret), fn->name);
    bool first = true;
    for (int src = 0; src < 2; src++) {
        HgNode *holder = src == 0 ? impl : fn;
        if (!holder) continue;
        for (size_t i = 0; i < holder->kids.len; i++) {
            HgNode *gv = hg_node_kid(holder, i);
            if (gv->kind != ND_GENERIC) continue;
            for (size_t j = 0; j < gv->kids.len; j++) {
                HgNode *b = hg_node_kid(gv, j);
                if (b->kind != ND_TYPE) continue;
                if (!first) emit(g, ", ");
                first = false;
                emit(g, "const HgDict *dict_%s_%s", gv->name, b->name);
            }
        }
    }
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM) continue;
        if (!first) emit(g, ", ");
        first = false;
        if (k->name && strcmp(k->name, "self") == 0) {
            emit(g, "%s%s v_self", c_type(g, self_ty ? self_ty : "?"),
                 (k->flags & HG_FLAG_MUT) ? " *" : "");
        } else {
            const char *pty = k->kids.len ? hg_type_string(g->arena, hg_node_kid(k, 0)) : "?";
            if (strcmp(pty, "Self") == 0) pty = self_ty ? self_ty : "?";
            if ((fn->flags & HG_FLAG_EXTERN) && !self_ty)
                emit(g, "%s", ffi_decl(g, pty, arena_printf(g, "v_%s", k->name)));
            else
                emit(g, "%s%s v_%s", c_type(g, pty), (k->flags & HG_FLAG_MUT) ? " *" : "", k->name);
        }
    }
    if (first) emit(g, "void");
    emit(g, ")%s", proto ? ";\n" : " {\n");
}
static void gen_fn_definition(Gen *g, HgNode *fn, const char *self_ty, HgNode *impl) {
    g->ret_ty = fn_ret_ty(g, fn);
    if (strcmp(g->ret_ty, "Self") == 0) g->ret_ty = self_ty ? self_ty : "?";
    g->self_ty = self_ty;
    g->cur_impl = impl;
    g->cur_fn = fn;
    g->nvars = 0;
    collect_generics(g, impl);
    collect_generics(g, fn);
    g->scopes = (HgVec){0};
    g->cleanups = (HgVec){0};
    g->decls = (HgVec){0};
    g->loops = (HgVec){0};

    char *save_buf = g->buf; size_t save_len = g->len, save_cap = g->cap;
    g->buf = NULL; g->len = 0; g->cap = 0;

    scope_push(g); /* parameter scope */
    for (int src = 0; src < 2; src++) {
        HgNode *holder = src == 0 ? impl : fn;
        if (!holder) continue;
        for (size_t i = 0; i < holder->kids.len; i++) {
            HgNode *gv = hg_node_kid(holder, i);
            if (gv->kind != ND_GENERIC) continue;
            for (size_t j = 0; j < gv->kids.len; j++) {
                HgNode *b = hg_node_kid(gv, j);
                if (b->kind != ND_TYPE) continue;
                char dname[160];
                snprintf(dname, sizeof dname, "dict_%s_%s", gv->name, b->name);
                Binding *db = register_binding(g, dname, "usize", false, false, false);
                db->cname = hg_arena_strdup(g->arena, dname);
            }
        }
    }
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM) continue;
        bool is_self = k->name && strcmp(k->name, "self") == 0;
        const char *pty = is_self ? (self_ty ? self_ty : "?")
                        : k->kids.len ? hg_type_string(g->arena, hg_node_kid(k, 0)) : "?";
        Binding *b = register_binding(g, k->name, pty,
                                      (k->flags & HG_FLAG_MUT) != 0,
                                      (k->flags & HG_FLAG_TAKE) != 0, false);
        if (b->guard) emit(g, "%s = 1;\n", b->guard);
        if (k->flags & HG_FLAG_CELL_CAPTURE) {
            /* move/clone the parameter into a shared cell; mut params
               write back to the caller place on exit */
            Binding *cb = register_cell_binding(g, k->name, pty);
            Temp t = new_temp(g, pty, true);
            emit(g, "%s = ", t.name);
            if (k->flags & HG_FLAG_TAKE) emit(g, "%s", b->cname);
            else if (is_droppable(g, pty))
                emit(g, "%s(%s%s)", clone_fn(g, pty),
                     (k->flags & HG_FLAG_MUT) ? "*" : "", b->cname);
            else emit(g, "%s%s", (k->flags & HG_FLAG_MUT) ? "*" : "", b->cname);
            emit(g, ";\n");
            temp_activate(g, t);
            if ((k->flags & HG_FLAG_TAKE) && b->guard)
                emit(g, "%s = 0;\n", b->guard);
            char *df = drop_elem_fn(g, pty);
            char *tf = trace_elem_fn(g, pty);
            emit(g, "%s = hg_cell_new_typed(&%s, sizeof %s, %s, %s, %s);\n",
                 cb->cell_cname, t.name, t.name, df ? df : "NULL",
                 tf ? tf : "NULL",
                 (k->flags & HG_FLAG_CELL_MUTEX) ? "true" : "false");
            if (t.guard) emit(g, "%s = 0;\n", t.guard);
            if (cb->guard) emit(g, "%s = 1;\n", cb->guard);
            if (k->flags & HG_FLAG_MUT) {
                char *wb = is_droppable(g, pty)
                    ? arena_printf(g, "%s(*%s); *%s = %s(*(%s *)hg_cell_data(%s));",
                                   drop_fn(g, pty), b->cname, b->cname,
                                   clone_fn(g, pty), c_type(g, pty), cb->cell_cname)
                    : arena_printf(g, "*%s = *(%s *)hg_cell_data(%s);",
                                   b->cname, c_type(g, pty), cb->cell_cname);
                char *wguard = register_cleanup(g, wb);
                emit(g, "%s = 1;\n", wguard);
            }
        }
    }
    HgNode *body = NULL;
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_BLOCK) body = hg_node_kid(fn, i);
    if (body) {
        if (strcmp(g->ret_ty, "()") == 0) gen_block(g, body, NULL, NULL);
        else gen_block(g, body, "__ret", g->ret_ty);
    }
    emit_cleanups_from(g, 0); /* take-param drops on fallthrough */
    char *body_buf = g->buf;
    g->buf = save_buf; g->len = save_len; g->cap = save_cap;

    gen_fn_signature(g, fn, self_ty, impl, false);
    for (size_t i = 0; i < g->decls.len; i++) emit(g, "%s", (char *)g->decls.items[i]);
    if (strcmp(g->ret_ty, "()") != 0)
        emit(g, "%s __ret = {0};\n", c_type(g, g->ret_ty));
    emit(g, "HgPanicFrame __pf;\n");
    emit(g, "if (setjmp(__pf.buf)) goto __panic_cleanup;\n");
    emit(g, "hg_panic_push(&__pf);\n");
    if (body_buf) emit(g, "%s", body_buf);
    emit(g, "hg_panic_pop(&__pf);\n");
    if (strcmp(g->ret_ty, "()") == 0) emit(g, "return;\n");
    else emit(g, "return __ret;\n");
    emit(g, "__panic_cleanup:\n");
    emit_cleanups_from(g, 0);
    emit(g, "hg_panic_pop(&__pf);\n");
    emit(g, "hg_panic_rethrow();\n");
    if (strcmp(g->ret_ty, "()") != 0)
        emit(g, "return __ret; /* unreachable */\n");
    emit(g, "}\n\n");
    free(body_buf);
    for (size_t i = 0; i < g->scopes.len; i++) {
        Scope *s = g->scopes.items[i];
        hg_vec_free(&s->bindings);
    }
    hg_vec_free(&g->scopes);
    hg_vec_free(&g->cleanups);
    hg_vec_free(&g->decls);
    hg_vec_free(&g->loops);
}

/* S8 test harness: each `test "name" {...}` becomes a function; the
   harness runs them in declaration order, captures panics per test,
   and exits 1 if any failed. */
static void gen_test_harness(Gen *g, HgNode *mod) {
    int ntests = 0;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_TEST) continue;
        HgNode *fn = hg_arena_alloc(g->arena, sizeof *fn);
        memset(fn, 0, sizeof *fn);
        fn->kind = ND_FN;
        fn->span = item->span;
        fn->name = arena_printf(g, "__test_%d", ntests++);
        if (item->kids.len) hg_node_add(fn, hg_node_kid(item, 0));
        gen_fn_definition(g, fn, NULL, NULL);
    }
    emit(g, "int printf(const char *, ...);\n");
    emit(g, "static bool hg_test_contains(const char *hay, const char *needle) {\n");
    emit(g, "  if (!*needle) return true;\n");
    emit(g, "  for (const char *h = hay; *h; h++) {\n");
    emit(g, "    const char *a = h, *b = needle;\n");
    emit(g, "    while (*a && *b && *a == *b) { a++; b++; }\n");
    emit(g, "    if (!*b) return true;\n");
    emit(g, "  }\n  return false;\n}\n");
    emit(g, "int main(void) {\n");
    emit(g, "  static const struct { const char *name; void (*fn)(void); } tests[] = {\n");
    int idx = 0;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_TEST) continue;
        emit(g, "    { ");
        c_escape(g, item->name ? item->name : "");
        emit(g, ", hg___test_%d },\n", idx++);
    }
    emit(g, "  };\n");
    emit(g, "  const char *filter = ");
    if (g->opts.test_filter) c_escape(g, g->opts.test_filter);
    else emit(g, "NULL");
    emit(g, ";\n");
    emit(g, "  int total = 0, passed = 0, failed = 0;\n");
    emit(g, "  for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {\n");
    emit(g, "    if (filter && !hg_test_contains(tests[i].name, filter)) continue;\n");
    emit(g, "    total++;\n");
    emit(g, "    HgPanicFrame __pf;\n");
    emit(g, "    if (setjmp(__pf.buf)) {\n");
    emit(g, "      hg_panic_pop(&__pf);\n");
    emit(g, "      HgPanicInfo info;\n");
    emit(g, "      if (hg_panic_capture(&info))\n");
    emit(g, "        printf(\"test %%s... FAILED: panic: %%s (%%s:%%d:%%d)\\n\",\n");
    emit(g, "               tests[i].name, info.msg, info.file, info.line, info.col);\n");
    emit(g, "      else printf(\"test %%s... FAILED\\n\", tests[i].name);\n");
    emit(g, "      failed++;\n");
    emit(g, "      continue;\n");
    emit(g, "    }\n");
    emit(g, "    hg_panic_push(&__pf);\n");
    emit(g, "    tests[i].fn();\n");
    emit(g, "    hg_panic_pop(&__pf);\n");
    emit(g, "    printf(\"test %%s... ok\\n\", tests[i].name);\n");
    emit(g, "    passed++;\n");
    emit(g, "  }\n");
    emit(g, "  hg_shared_collect_cycles();\n");
    emit(g, "  printf(\"%%d tests: %%d passed, %%d failed\\n\", total, passed, failed);\n");
    emit(g, "  return failed ? 1 : 0;\n");
    emit(g, "}\n");
}

char *hg_codegen_c_opts(HgArena *arena, HgNode *mod, HgDiags *diags,
                        const HgCodegenOpts *opts) {
    Gen g = { .arena = arena, .diags = diags, .mod = mod };
    if (opts) g.opts = *opts;
    else g.opts.require_main = true;
    HgMirModule *mir = hg_lower(arena, mod);
    if (getenv("HENG_EMIT_MIR")) hg_mir_dump(mir, stderr);

    emit(&g, "/* generated by heng stage0 (transpile C) */\n");
    /* no <string.h>/<stdio.h>: user extern declarations (strlen/puts with
       *u8) must not conflict with libc prototypes */
    emit(&g, "#include \"heng_rt.h\"\nint strcmp(const char *, const char *);\n\n");
    if (!hg_decl_lookup("Formatter"))
        emit(&g, "typedef struct { HgString buf; } Formatter;\n");
    if (!hg_decl_lookup("FmtError"))
        emit(&g, "typedef struct { int tag; } FmtError;\n");
    emit(&g, "typedef struct { int tag; int ok; FmtError err; } %s;\n",
         c_type(&g, "Result<(),FmtError>"));

    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_STRUCT || item->kind == ND_ENUM)
            emit(&g, "typedef struct %s %s;\n", item->name, item->name);
    }
    /* Option/Result instantiations */
    HgHash *seen = hg_hash_new(); HgVec insts = {0};
    /* preamble already typedef'd Result<(),FmtError> */
    hg_hash_put(seen, hg_arena_strdup(arena, "Result<(),FmtError>"), (void *)1);
    {
        HgVec stack = {0};
        hg_vec_push(&stack, mod);
        while (stack.len) {
            HgNode *n = stack.items[--stack.len];
            const char *tys[2] = { n->ty, NULL };
            if (n->kind == ND_TYPE) tys[1] = hg_type_string(arena, n);
            for (int t = 0; t < 2; t++) {
                const char *ty = tys[t];
                if (!ty || strstr(ty, "?")) continue;
                char base[128]; hg_type_base(ty, base, sizeof base);
                if ((strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0 ||
                     (ty[0] == '(' && strcmp(ty, "()") != 0)) &&
                    !hg_hash_get(seen, ty)) {
                    hg_hash_put(seen, hg_arena_strdup(arena, ty), (void *)1);
                    hg_vec_push(&insts, hg_arena_strdup(arena, ty));
                }
                if (strcmp(base, "Map") == 0) {
                    char k[256] = "?", v[256] = "?", pair[600];
                    ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, v, sizeof v);
                    snprintf(pair, sizeof pair, "(%s,%s)", k, v);
                    if (!hg_hash_get(seen, pair)) {
                        hg_hash_put(seen, hg_arena_strdup(arena, pair), (void *)1);
                        hg_vec_push(&insts, hg_arena_strdup(arena, pair));
                    }
                }
            }
            if (n->aux && strchr(n->aux, '=')) {
                char buf[1024]; snprintf(buf, sizeof buf, "%s", n->aux);
                for (char *tok = strtok(buf, ";"); tok; tok = strtok(NULL, ";")) {
                    char *eq = strchr(tok, '=');
                    if (!eq) continue;
                    const char *ty = hg_arena_strdup(arena, eq + 1);
                    char base[128]; hg_type_base(ty, base, sizeof base);
                    if ((strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0 ||
                         (ty[0] == '(' && strcmp(ty, "()") != 0)) && !hg_hash_get(seen, ty)) {
                        hg_hash_put(seen, hg_arena_strdup(arena, ty), (void *)1);
                        hg_vec_push(&insts, hg_arena_strdup(arena, ty));
                    }
                }
            }
            for (size_t i = 0; i < n->kids.len; i++) hg_vec_push(&stack, hg_node_kid(n, i));
        }
        hg_vec_free(&stack);
    }
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            for (size_t i = 0; i < mod->kids.len; i++) {
                HgNode *item = hg_node_kid(mod, i);
                if (item->kind == ND_STRUCT) {
                    bool packed = false;
                    hg_is_repr_c(item, &packed);
                    emit(&g, "struct %s%s {\n", item->name,
                         packed ? " __attribute__((packed))" : "");
                    bool any = false;
                    for (size_t j = 0; j < item->kids.len; j++) {
                        HgNode *f = hg_node_kid(item, j);
                        if (f->kind != ND_FIELD) continue;
                        any = true;
                        const char *fty = stored_field_ty(&g, item, f);
                        if (item->aux && strcmp(item->aux, "tuple") == 0)
                            emit(&g, "  %s v%s;\n", c_type(&g, fty), f->name);
                        else if (fty[0] == '[' || hg_is_repr_c(item, NULL))
                            emit(&g, "  %s;\n", ffi_decl(&g, fty, f->name));
                        else
                            emit(&g, "  %s %s;\n", c_type(&g, fty), f->name);
                    }
                    if (!any) emit(&g, "  char _empty;\n");
                    emit(&g, "};\n");
                } else if (item->kind == ND_ENUM) {
                    emit(&g, "struct %s {\n  int tag;\n  union {\n", item->name);
                    for (size_t j = 0; j < item->kids.len; j++) {
                        HgNode *v = hg_node_kid(item, j);
                        if (v->kind != ND_VARIANT) continue;
                        emit(&g, "    struct {");
                        if (v->kids.len == 0) emit(&g, " char _empty;");
                        for (size_t f = 0; f < v->kids.len; f++) {
                            HgNode *fld = hg_node_kid(v, f);
                            const char *fty = stored_field_ty(&g, item, fld);
                            if (v->aux && strcmp(v->aux, "named") == 0)
                                emit(&g, " %s %s;", c_type(&g, fty), fld->name);
                            else
                                emit(&g, " %s v%s;", c_type(&g, fty), fld->name);
                        }
                        emit(&g, " } %s;\n", v->name);
                    }
                    emit(&g, "  } u;\n};\n");
                }
            }
        }
        for (size_t i = 0; i < insts.len; i++) {
            const char *ty = insts.items[i];
            char base[128]; hg_type_base(ty, base, sizeof base);
            char a0[256] = "int64_t", a1[256] = "int64_t";
            ty_arg(ty, 0, a0, sizeof a0);
            ty_arg(ty, 1, a1, sizeof a1);
            char b0[128], b1[128];
            hg_type_base(a0, b0, sizeof b0); hg_type_base(a1, b1, sizeof b1);
            bool simple = ty[0] == '(' ? true :
                          (hg_is_primitive(b0) || strcmp(b0, "String") == 0 ||
                           strcmp(b0, "Bytes") == 0 || strcmp(b0, "Shared") == 0 ||
                           strcmp(b0, "SyncShared") == 0 || strcmp(b0, "List") == 0 ||
                           strcmp(b0, "Weak") == 0 || strcmp(b0, "Mutex") == 0 ||
                           strcmp(b0, "RwLock") == 0 || strcmp(b0, "MutexGuard") == 0 ||
                           strcmp(b0, "RwReadGuard") == 0 || strcmp(b0, "RwWriteGuard") == 0 ||
                           strcmp(b0, "AtomicI64") == 0 || strcmp(b0, "AtomicU64") == 0 ||
                           strcmp(b0, "AtomicBool") == 0 || strcmp(b0, "Map") == 0 ||
                           strcmp(b0, "Set") == 0 || strcmp(b0, "Chars") == 0 ||
                           strcmp(b0, "Span") == 0 || strcmp(b0, "Boxed") == 0 || strncmp(a0, "fn(", 3) == 0 ||
                           strcmp(a0, "()") == 0) &&
                          (hg_is_primitive(b1) || strcmp(b1, "String") == 0 ||
                           strcmp(b1, "Bytes") == 0 || strcmp(b1, "Shared") == 0 ||
                           strcmp(b1, "SyncShared") == 0 || strcmp(b1, "List") == 0 ||
                           strcmp(b1, "Weak") == 0 || strcmp(b1, "Mutex") == 0 ||
                           strcmp(b1, "RwLock") == 0 || strcmp(b1, "MutexGuard") == 0 ||
                           strcmp(b1, "RwReadGuard") == 0 || strcmp(b1, "RwWriteGuard") == 0 ||
                           strcmp(b1, "AtomicI64") == 0 || strcmp(b1, "AtomicU64") == 0 ||
                           strcmp(b1, "AtomicBool") == 0 || strcmp(b1, "Map") == 0 ||
                           strcmp(b1, "Set") == 0 || strcmp(b1, "Chars") == 0 ||
                           strcmp(b1, "Span") == 0 || strcmp(b1, "Boxed") == 0 || strncmp(a1, "fn(", 3) == 0 ||
                           strcmp(a1, "()") == 0 || strcmp(a1, "int64_t") == 0);
            if ((pass == 0) != simple) continue;
            if (ty[0] == '(') {
                emit(&g, "typedef struct {");
                for (int i = 0; i < 8; i++) {
                    const char *e = declared_field_ty(&g, ty, arena_printf(&g, "%d", i));
                    if (!e) break;
                    emit(&g, " %s v%d;", c_type(&g, e), i);
                }
                emit(&g, " } %s;\n", c_type(&g, ty));
            } else if (strcmp(base, "Option") == 0)
                emit(&g, "typedef struct { int tag; %s val; } %s;\n",
                     strcmp(a0, "()") == 0 ? "int" : c_type(&g, a0), c_type(&g, ty));
            else
                emit(&g, "typedef struct { int tag; %s ok; %s err; } %s;\n",
                     strcmp(a0, "()") == 0 ? "int" : c_type(&g, a0),
                     strcmp(a1, "()") == 0 ? "int" : c_type(&g, a1), c_type(&g, ty));
        }
    }
    hg_hash_free(seen); hg_vec_free(&insts);

    /* const/static globals (SPEC §5.8/§5.9): const inlines at use sites;
       scalar static is a plain global; sync static is a lazily
       initialized handle slot (hg_static_get). */
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_STATIC || item->kids.len < 2) continue;
        const char *ty = hg_type_string(arena, hg_node_kid(item, 0));
        if (is_static_sync_ty(ty)) {
            emit(&g, "static void *hg_static_%s;\n", item->name);
            emit(&g, "static void *hg_static_init_%s(void);\n", item->name);
        } else if (strcmp(ty, "String") != 0 && strcmp(ty, "Bytes") != 0) {
            emit(&g, "static const %s hg_static_%s = ", c_type(&g, ty), item->name);
            if (!gen_const_expr(&g, hg_node_kid(item, 1), ty))
                unsupported(&g, item, "static 初始化非常量表达式（SPEC §5.8）");
            emit(&g, ";\n");
        }
    }

    /* deinit prototypes (clone/drop helpers call them) */
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        if (mf->self_ty && strcmp(mf->fn->name, "deinit") == 0)
            gen_fn_signature(&g, mf->fn, mf->self_ty, mf->impl, true);
    }
    /* collect concrete types */
    HgHash *seen_all = hg_hash_new(); HgVec all_types = {0};
    collect_all_from_node(&g, seen_all, &all_types, mod);
    {
        static const char *always[] = {"i64","f64","bool","char","String","Bytes",
                                       "Ordering","List<String>",NULL};
        for (int i = 0; always[i]; i++) collect_all_type(&g, seen_all, &all_types, always[i]);
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *item = hg_node_kid(mod, i);
            if ((item->kind == ND_STRUCT || item->kind == ND_ENUM) &&
                !(item->kids.len && hg_node_kid(item, 0)->kind == ND_GENERIC))
                collect_all_type(&g, seen_all, &all_types, item->name);
        }
    }
    /* clone/drop helpers */
    {
        HgHash *seen2 = hg_hash_new(); HgVec types = {0};
        collect_from_node(&g, seen2, &types, mod);
        for (size_t i = 0; i < all_types.len; i++)
            collect_type(&g, seen2, &types, all_types.items[i]);
        collect_type(&g, seen2, &types, "String");
        collect_type(&g, seen2, &types, "List<String>");
        gen_clone_drop_helpers(&g, &types);
        {
            HgVec tt = {0};
            for (size_t i = 0; i < types.len; i++) hg_vec_push(&tt, types.items[i]);
            for (size_t i = 0; i < all_types.len; i++) hg_vec_push(&tt, all_types.items[i]);
            gen_trace_helpers(&g, &tt);
            hg_vec_free(&tt);
        }
        hg_hash_free(seen2); hg_vec_free(&types);
    }
    /* eq/cmp/hash/display/debug helpers */
    gen_trait_helpers(&g, &all_types);
    HgVec closures = {0};
    collect_closures(&g, mod, &closures);
    gen_closure_env_types(&g, &closures);
    /* dict extern declarations (fn bodies reference them) */
    {
        HgVec user_traits = {0};
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *item = hg_node_kid(mod, i);
            if (item->kind == ND_TRAIT) hg_vec_push(&user_traits, item->name);
        }
        for (size_t i = 0; i < all_types.len; i++) {
            const char *ty = all_types.items[i];
            if (ty_has_var_token(&g, ty)) continue;
            emit(&g, "extern const HgDict %s;\n", dict_type_name(&g, ty));
            static const char *core[] = {"Ord","Eq","Hash","Clone","Display","Debug",
                                         "Iterator","Error","Send","Sync","Copy",NULL};
            for (int c = 0; core[c]; c++)
                if (hg_type_has_trait(core[c], ty) || hg_impl_lookup(core[c], ty))
                    emit(&g, "extern const HgDict %s;\n", dict_trait_name(&g, ty, core[c]));
            for (size_t t = 0; t < user_traits.len; t++)
                if (hg_impl_lookup(user_traits.items[t], ty))
                    emit(&g, "extern const HgDict %s;\n",
                         dict_trait_name(&g, ty, user_traits.items[t]));
        }
        /* extern "C" declarations: C prototypes under their real names */
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *item = hg_node_kid(mod, i);
            if (item->kind != ND_EXTERN_BLOCK) continue;
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) emit_ffi_signature(&g, k, k->name, true);
                else if (k->kind == ND_STATIC) {
                    const char *sty = k->kids.len
                        ? hg_type_string(arena, hg_node_kid(k, 0)) : "?";
                    emit(&g, "extern %s;\n", ffi_decl(&g, sty, k->name));
                }
            }
        }
        /* prototypes */
        for (size_t i = 0; i < mir->fns.len; i++) {
            HgMirFn *mf = mir->fns.items[i];
            gen_fn_signature(&g, mf->fn, mf->self_ty, mf->impl, true);
        }
        emit(&g, "\n");
        /* dictionaries + thunks */
        for (size_t i = 0; i < all_types.len; i++)
            gen_dict_for_type(&g, all_types.items[i], &user_traits);
        hg_vec_free(&user_traits);
    }
    hg_hash_free(seen_all); hg_vec_free(&all_types);
    /* static sync initializers (after helpers, before user fns) */
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_STATIC || item->kids.len < 2) continue;
        const char *ty = hg_type_string(arena, hg_node_kid(item, 0));
        if (!is_static_sync_ty(ty)) continue;
        {
            HgVec save_decls = g.decls, save_cleanups = g.cleanups;
            HgVec save_scopes = g.scopes;
            char *save_buf = g.buf; size_t save_len = g.len, save_cap = g.cap;
            g.decls = (HgVec){0}; g.cleanups = (HgVec){0}; g.scopes = (HgVec){0};
            g.buf = NULL; g.len = 0; g.cap = 0;
            gen_expr(&g, hg_node_kid(item, 1), ty);
            char *expr_buf = g.buf;
            HgVec decls = g.decls;
            g.decls = save_decls; g.cleanups = save_cleanups; g.scopes = save_scopes;
            g.buf = save_buf; g.len = save_len; g.cap = save_cap;
            emit(&g, "static void *hg_static_init_%s(void) {\n", item->name);
            for (size_t d = 0; d < decls.len; d++)
                emit(&g, "%s", (char *)decls.items[d]);
            emit(&g, "  return (void *)(%s);\n}\n", expr_buf ? expr_buf : "0");
            free(expr_buf);
            hg_vec_free(&decls);
        }
    }
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        gen_fn_definition(&g, mf->fn, mf->self_ty, mf->impl);
    }
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_FN && (item->flags & HG_FLAG_EXTERN) &&
            fn_has_body_node(item))
            gen_extern_wrapper(&g, item);
    }
    gen_closure_env_defs(&g, &closures);
    for (size_t i = 0; i < closures.len; i++)
        gen_closure_definition(&g, closures.items[i]);
    hg_vec_free(&closures);

    HgNode *main_fn = hg_decl_lookup("main");
    if (!main_fn && g.opts.require_main && !g.opts.test_mode) {
        hg_diag_add(diags, "E0302", mod->span, "缺少 main 函数");
        free(g.buf);
        return NULL;
    }
    if (g.opts.test_mode) {
        gen_test_harness(&g, mod);
        if (g.failed) { free(g.buf); return NULL; }
        char *out = hg_arena_strdup(arena, g.buf ? g.buf : "");
        free(g.buf);
        return out;
    }
    if (!main_fn) {
        if (g.failed) { free(g.buf); return NULL; }
        char *out = hg_arena_strdup(arena, g.buf ? g.buf : "");
        free(g.buf);
        return out;
    }
    const char *mret = fn_ret_ty(&g, main_fn);
    emit(&g, "int main(int argc, char **argv) {\n");
    emit(&g, "  hg_rt_set_args(argc, argv);\n");
    if (strcmp(mret, "()") == 0) {
        emit(&g, "  hg_main();\n  hg_shared_collect_cycles();\n  return 0;\n");
    } else {
        char ebase[128];
        char err_ty[256] = "?";
        ty_arg(mret, 1, err_ty, sizeof err_ty);
        hg_type_base(err_ty, ebase, sizeof ebase);
        emit(&g, "  %s __r = hg_main();\n  hg_shared_collect_cycles();\n", c_type(&g, mret));
        emit(&g, "  if (__r.tag == 1) { %s(__r); return 0; }\n",
             is_droppable(&g, mret) ? drop_fn(&g, mret) : "/* no drop */ (void)");
        if (strcmp(ebase, "Error") == 0)
            emit(&g, "  hg_eprintln(__r.err.message);\n");
        else if (strcmp(err_ty, "String") == 0)
            emit(&g, "  hg_eprintln(__r.err);\n");
        if (is_droppable(&g, mret))
            emit(&g, "  %s(__r);\n", drop_fn(&g, mret));
        emit(&g, "  return 1;\n");
    }
    emit(&g, "}\n");

    if (g.failed) { free(g.buf); return NULL; }
    char *out = hg_arena_strdup(arena, g.buf ? g.buf : "");
    free(g.buf);
    return out;
}

char *hg_codegen_c(HgArena *arena, HgNode *mod, HgDiags *diags) {
    HgCodegenOpts opts = { .require_main = true };
    return hg_codegen_c_opts(arena, mod, diags, &opts);
}

/* ---- S8 --emit-header ---- */
static void collect_repr_structs(Gen *g, const char *ty, HgVec *out, HgHash *seen) {
    if (!ty) return;
    if (ty[0] == '*') { collect_repr_structs(g, ty + 1, out, seen); return; }
    if (strncmp(ty, "fn(", 3) == 0) {
        char params[8][256], ret[256]; int convs[8], np = 0;
        parse_fn_ty_gen(ty, params, convs, &np, ret, sizeof ret);
        for (int i = 0; i < np; i++) collect_repr_structs(g, params[i], out, seen);
        collect_repr_structs(g, ret, out, seen);
        return;
    }
    if (ty[0] == '[') {
        char elem[256]; const char *semi = strchr(ty, ';');
        if (semi) {
            snprintf(elem, sizeof elem, "%.*s", (int)(semi - ty - 1), ty + 1);
            collect_repr_structs(g, elem, out, seen);
        }
        return;
    }
    char base[128]; hg_type_base(ty, base, sizeof base);
    HgNode *decl = hg_decl_lookup(base);
    if (!decl || decl->kind != ND_STRUCT || !hg_is_repr_c(decl, NULL)) return;
    if (hg_hash_get(seen, base)) return;
    hg_hash_put(seen, hg_arena_strdup(g->arena, base), (void *)1);
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *f = hg_node_kid(decl, i);
        if (f->kind == ND_FIELD)
            collect_repr_structs(g, hg_type_string(g->arena, hg_node_kid(f, 0)),
                                 out, seen);
    }
    hg_vec_push(out, decl);
}
char *hg_emit_header(HgArena *arena, HgNode *mod, HgDiags *diags,
                     const char *header_name) {
    Gen g = { .arena = arena, .diags = diags, .mod = mod };
    const char *base = header_name ? strrchr(header_name, '/') : NULL;
    base = base ? base + 1 : (header_name ? header_name : "heng.h");
    char guard[256] = "HENG_";
    size_t gi = strlen(guard);
    for (const char *q = base; *q && gi + 1 < sizeof guard; q++)
        guard[gi++] = isalnum((unsigned char)*q) ? toupper((unsigned char)*q) : '_';
    guard[gi] = 0;
    emit(&g, "/* generated by heng --emit-header; do not edit */\n");
    emit(&g, "#ifndef %s\n#define %s\n\n", guard, guard);
    emit(&g, "#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n");
    emit(&g, "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n");
    HgVec structs = {0};
    HgHash *seen = hg_hash_new();
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_FN || !(item->flags & HG_FLAG_EXTERN) ||
            !(item->flags & HG_FLAG_PUB) || !fn_has_body_node(item)) continue;
        collect_repr_structs(&g, fn_ret_ty(&g, item), &structs, seen);
        for (size_t j = 0; j < item->kids.len; j++) {
            HgNode *k = hg_node_kid(item, j);
            if (k->kind == ND_PARAM && k->kids.len)
                collect_repr_structs(&g, hg_type_string(arena, hg_node_kid(k, 0)),
                                     &structs, seen);
        }
    }
    for (size_t i = 0; i < structs.len; i++) {
        HgNode *decl = structs.items[i];
        bool packed = false;
        hg_is_repr_c(decl, &packed);
        emit(&g, "typedef struct %s%s {\n", decl->name,
             packed ? " __attribute__((packed))" : "");
        bool any = false;
        for (size_t j = 0; j < decl->kids.len; j++) {
            HgNode *f = hg_node_kid(decl, j);
            if (f->kind != ND_FIELD) continue;
            any = true;
            emit(&g, "    %s;\n",
                 ffi_decl(&g, hg_type_string(arena, hg_node_kid(f, 0)), f->name));
        }
        if (!any) emit(&g, "    char _empty;\n");
        emit(&g, "} %s;\n\n", decl->name);
    }
    hg_hash_free(seen); hg_vec_free(&structs);
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_FN || !(item->flags & HG_FLAG_EXTERN) ||
            !(item->flags & HG_FLAG_PUB) || !fn_has_body_node(item)) continue;
        if (item->doc) emit(&g, "/* %s */\n", item->doc);
        emit_ffi_signature(&g, item, item->name, true);
    }
    emit(&g, "\n#ifdef __cplusplus\n}\n#endif\n\n#endif /* %s */\n", guard);
    char *out = hg_arena_strdup(arena, g.buf ? g.buf : "");
    free(g.buf);
    return out;
}

static char *shell_quote(const char *path) {
    size_t cap = strlen(path) * 4 + 3;
    char *out = malloc(cap);
    char *w = out;
    *w++ = '\'';
    for (const char *q = path; *q; q++) {
        if (*q == '\'') { memcpy(w, "'\\''", 4); w += 4; }
        else *w++ = *q;
    }
    *w++ = '\'';
    *w = 0;
    return out;
}
/* System C compiler selection (DECISIONS §15): no bundled tcc.
   $CC wins verbatim (may carry arguments, e.g. "ccache gcc");
   otherwise probe PATH in cc, gcc, clang order. */
static bool cc_on_path(const char *name) {
    const char *path = getenv("PATH");
    if (!path) return false;
#if defined(_WIN32)
    const char sep = ';';
#else
    const char sep = ':';
#endif
    const char *p = path;
    for (;;) {
        const char *end = strchr(p, sep);
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char cand[1024];
        if (len == 0) {
            snprintf(cand, sizeof cand, "./%s", name);
        } else {
            if (len + strlen(name) + 2 > sizeof cand) {
                if (!end) return false;
                p = end + 1;
                continue;
            }
            snprintf(cand, sizeof cand, "%.*s/%s", (int)len, p, name);
        }
        if (access(cand, X_OK) == 0) return true;
#if defined(_WIN32)
        strncat(cand, ".exe", sizeof cand - strlen(cand) - 1);
        if (access(cand, X_OK) == 0) return true;
#endif
        if (!end) return false;
        p = end + 1;
    }
}
static const char *detect_cc(void) {
    const char *cc = getenv("CC");
    if (cc && *cc) return cc;
    static const char *names[] = { "cc", "gcc", "clang" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (cc_on_path(names[i])) return names[i];
    return NULL;
}
int hg_build_native_opts(const char *heng_file, const char *c_src, const char *out,
                         bool run, bool lib_mode,
                         const char **link_libs, int n_link_libs) {
    (void)heng_file;
    const char *rt_dir = getenv("HENG_RUNTIME_DIR");
    char rt_c[1024], rt_h_dir[1024];
    const char *candidates[] = { rt_dir, "seed/runtime", "../seed/runtime", NULL };
    bool found = false;
    for (int i = 0; i < 3; i++) {
        if (!candidates[i]) continue;
        snprintf(rt_c, sizeof rt_c, "%s/heng_rt.c", candidates[i]);
        if (access(rt_c, R_OK) == 0) {
            snprintf(rt_h_dir, sizeof rt_h_dir, "%s", candidates[i]);
            found = true; break;
        }
    }
    if (!found) {
        fprintf(stderr, "heng: runtime not found (set HENG_RUNTIME_DIR)\n");
        return 2;
    }
    const char *cc = detect_cc();
    if (!cc) {
        fprintf(stderr,
                "heng: no system C compiler found (tried cc, gcc, clang "
                "on PATH; tcc is not bundled). Install a C11 compiler "
                "(e.g. gcc or clang) or set CC=/path/to/compiler.\n");
        return 2;
    }
    /* Deterministic build (M3-a, docs/FIXPOINT.md): the temp *directory*
       is random (parallel builds stay safe) but every file name inside
       it is fixed, and -ffile-prefix-map below rewrites the paths, so
       no random name reaches __FILE__, debug info or the ELF symtab
       STT_FILE entry.  Previously mkstemps put a random name straight
       into the symtab, so two builds of one program differed. */
    char dir[] = "/tmp/heng-build-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 2; }
    char tmpl[1024], exe_tmpl[1024], obj1[1024], obj2[1024];
    snprintf(tmpl, sizeof tmpl, "%s/gen.c", dir);
    snprintf(exe_tmpl, sizeof exe_tmpl, "%s/exe", dir);
    snprintf(obj1, sizeof obj1, "%s/obj1.o", dir);
    snprintf(obj2, sizeof obj2, "%s/obj2.o", dir);
    FILE *f = fopen(tmpl, "w");
    if (!f) { perror("fopen"); rmdir(dir); return 2; }
    fputs(c_src, f);
    fclose(f);

    const char *exe = out;
    if (run || !out) exe = exe_tmpl;
    const char *extra = getenv("HENG_CFLAGS");
    if (!extra) extra = "";
    char *q_rt = shell_quote(rt_h_dir);
    char *q_tmpl = shell_quote(tmpl);
    char *q_rtc = shell_quote(rt_c);
    char *q_exe = shell_quote(exe);
    /* Path remaps: generated C and runtime get fixed logical names
       regardless of temp dir / runtime candidate that matched. */
    char map_gen[1200], map_rtc[1200], map_rt[1200];
    snprintf(map_gen, sizeof map_gen, "%s=heng-gen.c", tmpl);
    snprintf(map_rtc, sizeof map_rtc, "%s=heng_rt.c", rt_c);
    snprintf(map_rt, sizeof map_rt, "%s=heng-runtime", rt_h_dir);
    char *q_map_gen = shell_quote(map_gen);
    char *q_map_rtc = shell_quote(map_rtc);
    char *q_map_rt = shell_quote(map_rt);
    char libs[2048] = "";
    for (int i = 0; i < n_link_libs; i++) {
        if (!hg_link_lib_valid(link_libs[i])) {
            fprintf(stderr, "heng: invalid link lib '%s'\n", link_libs[i]);
            free(q_rt); free(q_tmpl); free(q_rtc); free(q_exe);
            free(q_map_gen); free(q_map_rtc); free(q_map_rt);
            unlink(tmpl); rmdir(dir);
            return 2;
        }
        strncat(libs, " -l", sizeof libs - strlen(libs) - 1);
        strncat(libs, link_libs[i], sizeof libs - strlen(libs) - 1);
    }
    /* Dead-section elimination: generated C + runtime carry dict/thunk
       boilerplate for every type seen; without this hello is ~125KiB
       stripped, with it ~19KiB (S9, docs/BENCH.md).  ELF/GNU-ld only;
       HENG_NO_GC_SECTIONS=1 opts out (e.g. cross CC without --gc-sections). */
    const char *gc_sections = "";
    const char *gc_link = "";
    const char *det_link = "";
#if defined(__ELF__)
    if (!getenv("HENG_NO_GC_SECTIONS")) {
        gc_sections = " -ffunction-sections -fdata-sections";
        gc_link = " -Wl,--gc-sections";
    }
    /* Explicit sha1: some ld configurations default --build-id to a
       random uuid, which alone would break byte identity. */
    det_link = " -Wl,--build-id=sha1";
#endif
    /* -g0/-fno-ident after HENG_CFLAGS so a stray -g in the environment
       cannot reintroduce path-bearing debug info / .comment. */
    char det[4096];
    snprintf(det, sizeof det,
             " -g0 -fno-ident -ffile-prefix-map=%s"
             " -ffile-prefix-map=%s -ffile-prefix-map=%s",
             q_map_gen, q_map_rtc, q_map_rt);
    char cmd[16384];
    int rc;
    if (lib_mode) {
        char *q_o1 = shell_quote(obj1);
        char *q_o2 = shell_quote(obj2);
        /* Fixed member basenames (obj1.o/obj2.o) keep the archive
           deterministic under GNU ar's default deterministic mode. */
        snprintf(cmd, sizeof cmd,
                 "%s -std=c11 -O2 -Wall -Werror=implicit-function-declaration -Wno-builtin-declaration-mismatch -I%s %s%s%s -c %s -o %s && "
                 "%s -std=c11 -O2 -Wall -Werror=implicit-function-declaration -Wno-builtin-declaration-mismatch -I%s %s%s%s -c %s -o %s && "
                 "ar rcs %s %s %s",
                 cc, q_rt, extra, gc_sections, det, q_tmpl, q_o1,
                 cc, q_rt, extra, gc_sections, det, q_rtc, q_o2,
                 q_exe, q_o1, q_o2);
        rc = system(cmd);
        unlink(obj1); unlink(obj2);
        free(q_o1); free(q_o2);
    } else {
        /* Windows runtime uses Win32 sync (hg_os.h): no -pthread there */
#if defined(_WIN32)
        const char *pthread_flag = "";
#else
        const char *pthread_flag = " -pthread";
#endif
        snprintf(cmd, sizeof cmd, "%s -std=c11 -O2 -Wall -Werror=implicit-function-declaration -Wno-builtin-declaration-mismatch -I%s %s%s%s %s %s -lm%s%s%s%s -o %s",
                 cc, q_rt, extra, gc_sections, det, q_tmpl, q_rtc, pthread_flag, libs, gc_link, det_link, q_exe);
        rc = system(cmd);
    }
    free(q_rt); free(q_tmpl); free(q_rtc); free(q_exe);
    free(q_map_gen); free(q_map_rtc); free(q_map_rt);
    unlink(tmpl);
    if (rc != 0) {
        fprintf(stderr,
                "heng: C compiler failed (CC='%s'); verify it is a "
                "working C11 compiler or set CC to another one "
                "(e.g. CC=gcc or CC=clang)\n", cc);
        if (run || !out) unlink(exe_tmpl);
        rmdir(dir);
        return 1;
    }
    if (!run) { rmdir(dir); return 0; }
    char *q_run = shell_quote(exe);
    rc = system(q_run);
    free(q_run);
    unlink(exe_tmpl);
    rmdir(dir);
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    if (WIFSIGNALED(rc)) return 128 + WTERMSIG(rc);
    return 1;
}
int hg_build_native(const char *heng_file, const char *c_src, const char *out, bool run) {
    return hg_build_native_opts(heng_file, c_src, out, run, false, NULL, 0);
}
