#include "check.h"
#include <string.h>
#include <ctype.h>

/* ---------------- registry ---------------- */
static HgHash *g_decls;       /* name -> HgNode* */
static HgHash *g_methods;     /* "Type.method" -> HgNode* (fn) */
static HgHash *g_imports;     /* alias -> module path string */
static HgArena *g_arena;

static const char *PRIMITIVES[] = {
    "bool","i8","i16","i32","i64","i128","isize","u8","u16","u32","u64","u128","usize",
    "f32","f64","char", NULL
};
static const char *PRELUDE[] = {
    "String","Bytes","List","Map","Set","Deque","Shared","SyncShared","Weak","Span",
    "Option","Result","Ordering","Channel","BufWriter","Formatter","FmtError",
    "Some","None","Ok","Err","Ord","Eq","Hash","Display","Debug","Iterator","Error",
    "Sender","Receiver","Mutex","RwLock","JoinHandle","Duration","Instant","File","Chars", NULL
};
bool hg_is_primitive(const char *name) {
    for (int i = 0; PRIMITIVES[i]; i++) if (strcmp(name, PRIMITIVES[i]) == 0) return true;
    return false;
}
bool hg_is_prelude_type(const char *name) {
    if (hg_is_primitive(name)) return true;
    for (int i = 0; PRELUDE[i]; i++) if (strcmp(name, PRELUDE[i]) == 0) return true;
    return false;
}
HgNode *hg_decl_lookup(const char *name) {
    return g_decls ? hg_hash_get(g_decls, name) : NULL;
}
HgNode *hg_method_lookup(const char *type, const char *method) {
    if (!g_methods) return NULL;
    char key[256]; snprintf(key, sizeof key, "%s.%s", type, method);
    return hg_hash_get(g_methods, key);
}
void hg_type_base(const char *ty, char *buf, size_t cap) {
    size_t i = 0;
    while (ty && ty[i] && ty[i] != '[' && ty[i] != '(' && i + 1 < cap) { buf[i] = ty[i]; i++; }
    buf[i] = 0;
    /* strip module qualifier: fs.File -> File */
    char *dot = strrchr(buf, '.');
    if (dot) memmove(buf, dot + 1, strlen(dot + 1) + 1);
}

char *hg_type_string(HgArena *arena, HgNode *t) {
    if (!t) return hg_arena_strdup(arena, "()");
    char buf[512];
    if (strcmp(t->name, "tuple") == 0) {
        strcpy(buf, "(");
        for (size_t i = 0; i < t->kids.len; i++) {
            if (i) strcat(buf, ",");
            strcat(buf, hg_type_string(arena, hg_node_kid(t, i)));
        }
        strcat(buf, ")");
    } else if (strcmp(t->name, "array") == 0) {
        snprintf(buf, sizeof buf, "[%s;%s]", hg_type_string(arena, hg_node_kid(t, 0)),
                 hg_node_kid(t, 1) && hg_node_kid(t, 1)->name ? hg_node_kid(t, 1)->name : "?");
    } else if (strcmp(t->name, "ptr") == 0) {
        snprintf(buf, sizeof buf, "*%s", hg_type_string(arena, hg_node_kid(t, 0)));
    } else if (strcmp(t->name, "dyn") == 0) {
        snprintf(buf, sizeof buf, "dyn %s", hg_type_string(arena, hg_node_kid(t, 0)));
    } else if (strcmp(t->name, "fn") == 0) {
        strcpy(buf, "fn(");
        bool first = true;
        for (size_t i = 0; i < t->kids.len; i++) {
            HgNode *k = hg_node_kid(t, i);
            if (k->kind == ND_PARAM) {
                if (!first) strcat(buf, ",");
                strcat(buf, hg_type_string(arena, hg_node_kid(k, 0)));
                first = false;
            }
        }
        strcat(buf, ")");
        for (size_t i = 0; i < t->kids.len; i++) {
            HgNode *k = hg_node_kid(t, i);
            if (k->kind == ND_TYPE) { strcat(buf, "->"); strcat(buf, hg_type_string(arena, k)); }
        }
    } else {
        snprintf(buf, sizeof buf, "%s", t->name);
        if (t->kids.len) {
            strcat(buf, "[");
            for (size_t i = 0; i < t->kids.len; i++) {
                if (i) strcat(buf, ",");
                strcat(buf, hg_type_string(arena, hg_node_kid(t, i)));
            }
            strcat(buf, "]");
        }
    }
    return hg_arena_strdup(arena, buf);
}

/* ---------------- resolve ---------------- */
typedef struct {
    HgDiags *diags;
    HgHash *scopes[64];
    int depth;
} Resolve;

static void scope_push(Resolve *r) { r->scopes[r->depth++] = hg_hash_new(); }
static void scope_pop(Resolve *r) { hg_hash_free(r->scopes[--r->depth]); }
static void scope_add(Resolve *r, const char *name) {
    if (r->depth) hg_hash_put(r->scopes[r->depth - 1], hg_arena_strdup(g_arena, name), (void *)1);
}
static bool scope_has(Resolve *r, const char *name) {
    for (int i = r->depth - 1; i >= 0; i--)
        if (hg_hash_get(r->scopes[i], name)) return true;
    return false;
}
static void bind_pattern(Resolve *r, HgNode *pat) {
    if (!pat) return;
    if (pat->kind == ND_PATTERN && pat->aux && strcmp(pat->aux, "binding") == 0)
        scope_add(r, pat->name);
    if (pat->kind == ND_PATTERN && pat->aux && strcmp(pat->aux, "field") == 0 && pat->kids.len == 0)
        scope_add(r, pat->name); /* shorthand field binding */
    for (size_t i = 0; i < pat->kids.len; i++) bind_pattern(r, hg_node_kid(pat, i));
}
static bool root_known(Resolve *r, const char *root) {
    return scope_has(r, root) || hg_decl_lookup(root) || hg_is_prelude_type(root) ||
           (g_imports && hg_hash_get(g_imports, root)) ||
           strncmp(root, "__rt_", 5) == 0 ||
           strcmp(root, "panic") == 0 || strcmp(root, "assert") == 0 ||
           strcmp(root, "unreachable") == 0 ||
           strcmp(root, "self") == 0 || strcmp(root, "Self") == 0;
}
static void resolve_node(Resolve *r, HgNode *n);

static void resolve_kids(Resolve *r, HgNode *n) {
    for (size_t i = 0; i < n->kids.len; i++) resolve_node(r, hg_node_kid(n, i));
}
static void resolve_fn(Resolve *r, HgNode *fn, const char *self_type) {
    scope_push(r);
    if (self_type) scope_add(r, "self");
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_PARAM && k->name) scope_add(r, k->name);
        if (k->kind == ND_GENERIC) scope_add(r, k->name);
    }
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_BLOCK) resolve_node(r, k);
        else if (k->kind == ND_TYPE) resolve_node(r, k);
        else if (k->kind == ND_PARAM) resolve_kids(r, k);
    }
    scope_pop(r);
}
static void resolve_node(Resolve *r, HgNode *n) {
    if (!n) return;
    switch (n->kind) {
    case ND_MODULE:
        for (size_t i = 0; i < n->kids.len; i++) resolve_node(r, hg_node_kid(n, i));
        return;
    case ND_FN: resolve_fn(r, n, NULL); return;
    case ND_IMPL: {
        char base[128] = "";
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                hg_type_base(hg_type_string(g_arena, k), base, sizeof base);
        }
        scope_push(r);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_GENERIC) scope_add(r, k->name);
        }
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_FN) resolve_fn(r, k, base);
            else if (k->kind == ND_TYPE) resolve_node(r, k);
        }
        scope_pop(r);
        return;
    }
    case ND_TRAIT:
        scope_push(r);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_GENERIC) scope_add(r, k->name);
        }
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_FN) resolve_fn(r, k, "Self");
            else resolve_node(r, k);
        }
        scope_pop(r);
        return;
    case ND_STRUCT: case ND_ENUM: {
        scope_push(r);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_GENERIC) scope_add(r, k->name);
        }
        resolve_kids(r, n);
        scope_pop(r);
        return;
    }
    case ND_BLOCK:
        scope_push(r);
        resolve_kids(r, n);
        scope_pop(r);
        return;
    case ND_LET: {
        /* type annotation + initializer first, then bind pattern */
        for (size_t i = 1; i < n->kids.len; i++) resolve_node(r, hg_node_kid(n, i));
        bind_pattern(r, hg_node_kid(n, 0));
        return;
    }
    case ND_FOR:
        resolve_node(r, hg_node_kid(n, 1));
        scope_push(r);
        bind_pattern(r, hg_node_kid(n, 0));
        resolve_node(r, hg_node_kid(n, 2));
        scope_pop(r);
        return;
    case ND_MATCH: {
        resolve_node(r, hg_node_kid(n, 0));
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            scope_push(r);
            bind_pattern(r, hg_node_kid(arm, 0));
            for (size_t j = 1; j < arm->kids.len; j++) resolve_node(r, hg_node_kid(arm, j));
            scope_pop(r);
        }
        return;
    }
    case ND_CLOSURE:
        scope_push(r);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_PARAM) { scope_add(r, k->name); resolve_kids(r, k); }
            else resolve_node(r, k);
        }
        scope_pop(r);
        return;
    case ND_IF: case ND_WHILE: {
        HgNode *cond = hg_node_kid(n, 0);
        if (cond && cond->kind == ND_LET) {
            resolve_node(r, hg_node_kid(cond, 1));
            scope_push(r);
            bind_pattern(r, hg_node_kid(cond, 0));
            for (size_t i = 1; i < n->kids.len; i++) resolve_node(r, hg_node_kid(n, i));
            scope_pop(r);
        } else resolve_kids(r, n);
        return;
    }
    case ND_PATH: {
        char root[128];
        snprintf(root, sizeof root, "%s", n->name);
        char *dot = strchr(root, '.'); if (dot) *dot = 0;
        if (!root_known(r, root))
            hg_diag_add(r->diags, "E0202", n->span, "未定义的名字 '%s'", root);
        resolve_kids(r, n); /* generic type args */
        return;
    }
    case ND_TYPE: {
        if (n->name && isalpha((unsigned char)n->name[0])) {
            char root[128];
            snprintf(root, sizeof root, "%s", n->name);
            char *dot = strchr(root, '.'); if (dot) *dot = 0;
            static const char *special[] = {"tuple","array","fn","dyn","ptr","Self",NULL};
            bool is_special = false;
            for (int i = 0; special[i]; i++) if (strcmp(root, special[i]) == 0) is_special = true;
            if (!is_special && !root_known(r, root))
                hg_diag_add(r->diags, "E0202", n->span, "未定义的类型 '%s'", root);
        }
        resolve_kids(r, n);
        return;
    }
    case ND_STRUCT_LIT: {
        char root[128];
        snprintf(root, sizeof root, "%s", n->name);
        char *dot = strchr(root, '.'); if (dot) *dot = 0;
        if (!root_known(r, root))
            hg_diag_add(r->diags, "E0202", n->span, "未定义的类型 '%s'", root);
        resolve_kids(r, n);
        return;
    }
    case ND_PATTERN:
        /* variant names are not value references; sub-patterns only */
        resolve_kids(r, n);
        return;
    default:
        resolve_kids(r, n);
        return;
    }
}

void hg_resolve(HgArena *arena, HgNode *mod, HgDiags *diags) {
    g_arena = arena;
    if (g_decls) hg_hash_free(g_decls);
    if (g_methods) hg_hash_free(g_methods);
    if (g_imports) hg_hash_free(g_imports);
    g_decls = hg_hash_new(); g_methods = hg_hash_new(); g_imports = hg_hash_new();

    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_IMPORT) {
            const char *alias = item->aux;
            if (!alias) {
                const char *dot = strrchr(item->name, '.');
                alias = dot ? dot + 1 : item->name;
            }
            hg_hash_put(g_imports, hg_arena_strdup(arena, alias), item->name);
            if (strncmp(item->name, "std.", 4) != 0 && strcmp(item->name, "std") != 0)
                hg_diag_add(diags, "E0901", item->span,
                            "跨模块 import '%s' 尚未实现（单模块种子，S8）", item->name);
        } else if (item->name && (item->kind == ND_STRUCT || item->kind == ND_ENUM ||
                   item->kind == ND_FN || item->kind == ND_TRAIT ||
                   item->kind == ND_CONST || item->kind == ND_STATIC ||
                   item->kind == ND_TYPE_ALIAS)) {
            if (hg_hash_get(g_decls, item->name))
                hg_diag_add(diags, "E0202", item->span, "重复定义 '%s'", item->name);
            else
                hg_hash_put(g_decls, item->name, item);
        } else if (item->kind == ND_IMPL) {
            char base[128] = "";
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                    hg_type_base(hg_type_string(arena, k), base, sizeof base);
            }
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN && k->name) {
                    char key[256];
                    snprintf(key, sizeof key, "%s.%s", base, k->name);
                    hg_hash_put(g_methods, hg_arena_strdup(arena, key), k);
                }
            }
        }
    }
    Resolve r = { .diags = diags };
    resolve_node(&r, mod);
}


/* ---------------- type checker (S2 basic) ---------------- */
typedef struct {
    HgDiags *diags;
    HgHash *scopes[64]; int depth;
    const char *ret_ty;
    const char *self_ty;
    HgNode *cur_fn;
    int unsafe_depth;
} Check;

static bool ty_arg_fwd(const char *ty, int idx, char *buf, size_t cap);
static bool ty_unknown(const char *t) { return !t || strcmp(t, "?") == 0; }
static bool ty_compat(const char *a, const char *b) {
    if (ty_unknown(a) || ty_unknown(b)) return true;
    if (strcmp(a, "!") == 0 || strcmp(b, "!") == 0) return true; /* bottom type */
    if (strcmp(a, b) == 0) return true;
    /* bare generic variable matches anything (erasure-stage inference) */
    if (strlen(a) == 1 && isupper((unsigned char)a[0])) return true;
    if (strlen(b) == 1 && isupper((unsigned char)b[0])) return true;
    /* structural: Base[args] pairwise, '?' arg matches anything */
    char ba[128], bb[128];
    hg_type_base(a, ba, sizeof ba); hg_type_base(b, bb, sizeof bb);
    if (strcmp(ba, bb) != 0) return false;
    if (!strchr(a, '[') && !strchr(b, '[')) return true; /* fs.File == File */
    if (!strchr(a, '[') || !strchr(b, '[')) return false;
    for (int i = 0; i < 4; i++) {
        char aa[256], ab[256];
        bool ha = ty_arg_fwd(a, i, aa, sizeof aa);
        bool hb = ty_arg_fwd(b, i, ab, sizeof ab);
        if (!ha && !hb) return true;
        if (!ha || !hb) return false;
        if (!ty_compat(aa, ab)) return false;
    }
    return true;
}
static bool is_int_ty(const char *t) {
    static const char *ints[] = {"i8","i16","i32","i64","i128","isize","u8","u16","u32","u64","u128","usize",NULL};
    for (int i = 0; ints[i]; i++) if (strcmp(t, ints[i]) == 0) return true;
    return false;
}
static bool is_float_ty(const char *t) { return strcmp(t,"f32")==0 || strcmp(t,"f64")==0; }
static bool is_numeric(const char *t) { return is_int_ty(t) || is_float_ty(t); }

/* extract i-th type argument from "Base[A,B]" into buf; false if none */
static bool ty_arg_fwd(const char *ty, int idx, char *buf, size_t cap) {
    const char *lb = strchr(ty, '[');
    if (!lb) return false;
    const char *p = lb + 1;
    int depth = 0, cur = 0;
    const char *start = p;
    for (; *p; p++) {
        if (*p == '[' || *p == '(') depth++;
        else if (*p == ']' || *p == ')') { if (depth == 0) break; depth--; }
        else if (*p == ',' && depth == 0) {
            if (cur == idx) { snprintf(buf, cap, "%.*s", (int)(p - start), start); return true; }
            cur++; start = p + 1;
        }
    }
    if (cur == idx) { snprintf(buf, cap, "%.*s", (int)(p - start), start); return true; }
    return false;
}
static void env_push(Check *c) { c->scopes[c->depth++] = hg_hash_new(); }
static void env_pop(Check *c) { hg_hash_free(c->scopes[--c->depth]); }
static void env_add(Check *c, const char *name, const char *ty) {
    if (c->depth) hg_hash_put(c->scopes[c->depth-1], hg_arena_strdup(g_arena, name),
                              (void *)hg_arena_strdup(g_arena, ty));
}
static const char *env_get(Check *c, const char *name) {
    for (int i = c->depth - 1; i >= 0; i--) {
        void *v = hg_hash_get(c->scopes[i], name);
        if (v) return v;
    }
    return NULL;
}
static const char *fn_return_ty(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "return") == 0)
            return hg_type_string(g_arena, k);
    }
    return "()";
}
static HgNode *fn_body(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_BLOCK) return hg_node_kid(fn, i);
    return NULL;
}
static bool fn_has_effect(HgNode *fn, const char *eff) {
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_EFFECT && strcmp(k->name, eff) == 0) return true;
    }
    return false;
}
static bool fn_has_any_effect(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_EFFECT) return true;
    return false;
}
/* field type of struct/enum-variant; NULL if not found */
static const char *field_ty(const char *base, const char *field) {
    HgNode *decl = hg_decl_lookup(base);
    if (!decl) return NULL;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind == ND_FIELD && strcmp(k->name, field) == 0)
            return hg_type_string(g_arena, hg_node_kid(k, 0));
        if (k->kind == ND_VARIANT) {
            for (size_t j = 0; j < k->kids.len; j++) {
                HgNode *f = hg_node_kid(k, j);
                if (f->kind == ND_FIELD && strcmp(f->name, field) == 0)
                    return hg_type_string(g_arena, hg_node_kid(f, 0));
            }
        }
    }
    return NULL;
}
static HgNode *variant_decl(const char *base, const char *variant) {
    HgNode *decl = hg_decl_lookup(base);
    if (!decl || decl->kind != ND_ENUM) return NULL;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind == ND_VARIANT && strcmp(k->name, variant) == 0) return k;
    }
    return NULL;
}

static const char *check_expr(Check *c, HgNode *n, const char *expected);
static void check_stmt(Check *c, HgNode *n);
static const char *check_block(Check *c, HgNode *block);

static void bind_pattern_ty(Check *c, HgNode *pat, const char *ty) {
    if (!pat || pat->kind != ND_PATTERN) return;
    const char *aux = pat->aux ? pat->aux : "";
    char base[128]; hg_type_base(ty ? ty : "?", base, sizeof base);
    if (strcmp(aux, "binding") == 0) { pat->ty = hg_arena_strdup(g_arena, ty ? ty : "?"); env_add(c, pat->name, ty ? ty : "?"); return; }
    if (strcmp(aux, "field") == 0) {
        const char *ft = field_ty(base, pat->name);
        pat->ty = hg_arena_strdup(g_arena, ft ? ft : "?");
        if (pat->kids.len) bind_pattern_ty(c, hg_node_kid(pat, 0), ft ? ft : "?");
        else env_add(c, pat->name, ft ? ft : "?");
        return;
    }
    if (strcmp(aux, "tuple") == 0) {
        /* tuple type "(A,B)": split naive */
        for (size_t i = 0; i < pat->kids.len; i++)
            bind_pattern_ty(c, hg_node_kid(pat, i), "?");
        return;
    }
    if (strcmp(aux, "variant") == 0 || strcmp(aux, "struct") == 0) {
        /* variant name may be Shape.Circle or Some */
        const char *vname = strrchr(pat->name, '.');
        vname = vname ? vname + 1 : pat->name;
        if (strcmp(vname, "Some") == 0 || strcmp(vname, "Ok") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            if (pat->kids.len) bind_pattern_ty(c, hg_node_kid(pat, 0), inner);
            return;
        }
        if (strcmp(vname, "Err") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 1, inner, sizeof inner);
            if (pat->kids.len) bind_pattern_ty(c, hg_node_kid(pat, 0), inner);
            return;
        }
        HgNode *var = variant_decl(base, vname);
        if (var) {
            for (size_t i = 0; i < pat->kids.len; i++) {
                HgNode *sub = hg_node_kid(pat, i);
                if (sub->aux && strcmp(sub->aux, "field") == 0) {
                    bind_pattern_ty(c, sub, ty);
                } else if (i < var->kids.len) {
                    HgNode *f = hg_node_kid(var, i);
                    const char *ft = f->kind == ND_FIELD
                        ? hg_type_string(g_arena, hg_node_kid(f, 0)) : "?";
                    bind_pattern_ty(c, sub, ft);
                } else bind_pattern_ty(c, sub, "?");
            }
            return;
        }
        for (size_t i = 0; i < pat->kids.len; i++)
            bind_pattern_ty(c, hg_node_kid(pat, i), "?");
        return;
    }
    for (size_t i = 0; i < pat->kids.len; i++)
        bind_pattern_ty(c, hg_node_kid(pat, i), "?");
}

static void expect_compat(Check *c, HgNode *n, const char *want, const char *got, const char *what) {
    if (!ty_compat(want, got))
        hg_diag_add(c->diags, "E0200", n->span, "类型不匹配（%s）: 期望 %s，得到 %s", what, want, got);
}

/* substitute generic var in type string (exact or inside brackets) */
static const char *subst_ty(const char *ty, HgHash *map) {
    if (!map) return ty;
    void *v = hg_hash_get(map, ty);
    if (v) return v;
    return ty;
}

static const char *check_call(Check *c, HgNode *n) {
    HgNode *callee = hg_node_kid(n, 0);
    /* method call */
    if (callee->kind == ND_FIELD_ACCESS) {
        const char *recv_ty = check_expr(c, hg_node_kid(callee, 0), NULL);
        const char *method = callee->name;
        char base[128]; hg_type_base(recv_ty, base, sizeof base);
        /* module function: io.println, fs.read_to_string, Shared.new, String.from_char,
           Channel.bounded, task.scope, BufWriter.new ... */
        HgNode *obj = hg_node_kid(callee, 0);
        bool is_module = obj->kind == ND_PATH && !env_get(c, obj->name) &&
                         (hg_hash_get(g_imports, obj->name) || hg_is_prelude_type(obj->name));
        const char *arg_tys[16]; int nargs = 0;
        for (size_t i = 1; i < n->kids.len && nargs < 16; i++)
            arg_tys[nargs++] = check_expr(c, hg_node_kid(n, i), NULL);
        if (is_module) {
            if (strcmp(obj->name, "io") == 0) {
                if (strcmp(method, "read_line") == 0) return "Result[String,io.Error]";
                if (c->cur_fn && (c->cur_fn->flags & HG_FLAG_PUB) && !fn_has_effect(c->cur_fn, "io"))
                    hg_diag_add(c->diags, "E0601", n->span,
                                "公开函数缺少效应标注 !io（SPEC §8.2）");
                else if (c->cur_fn && fn_has_any_effect(c->cur_fn) && !fn_has_effect(c->cur_fn, "io") &&
                         !fn_has_effect(c->cur_fn, "pure") == false) { /* pure handled below */ }
                if (c->cur_fn && fn_has_effect(c->cur_fn, "pure"))
                    hg_diag_add(c->diags, "E0601", n->span, "pure 函数不能调用 io（SPEC §8.2）");
                return "()";
            }
            if (strcmp(method, "new") == 0) {
                if (strcmp(obj->name, "Shared") == 0 || strcmp(obj->name, "SyncShared") == 0) {
                    char buf[300];
                    snprintf(buf, sizeof buf, "%s[%s]", obj->name, nargs ? arg_tys[0] : "?");
                    return hg_arena_strdup(g_arena, buf);
                }
                if (strcmp(obj->name, "BufWriter") == 0) return "BufWriter";
                HgNode *m = hg_method_lookup(obj->name, "new");
                if (m) return fn_return_ty(m);
                return obj->name;
            }
            if (strcmp(obj->name, "String") == 0 && strcmp(method, "from_char") == 0) return "String";
            if (strcmp(obj->name, "Channel") == 0) return "(Sender[?],Receiver[?])";
            if (strcmp(obj->name, "fs") == 0) {
                if (strcmp(method, "read_to_string") == 0) return "Result[String,io.Error]";
                if (strcmp(method, "write_string") == 0) return "Result[(),io.Error]";
                if (strcmp(method, "exists") == 0) return "bool";
                return "Result[?,io.Error]";
            }
            if (strcmp(obj->name, "String") == 0 && strcmp(method, "new") == 0) return "String";
            if (strcmp(obj->name, "List") == 0 && strcmp(method, "new") == 0)
                return nargs ? arg_tys[0] : "List[?]";
            if (strcmp(obj->name, "task") == 0) return "()";
            return "?";
        }
        /* nested module type path: fs.File.create(...) (obj is path "fs.File") */
        if (obj->kind == ND_PATH && strchr(obj->name, '.')) {
            const char *type = strrchr(obj->name, '.') + 1;
            HgNode *mm = hg_method_lookup(type, method);
            if (mm) return fn_return_ty(mm);
            if (strcmp(type, "File") == 0)
                return "Result[File,io.Error]";
        }
        /* user method */
        HgNode *m = hg_method_lookup(base, method);
        if (m) {
            /* check arg types against params (skip self) */
            int ai = 0;
            for (size_t i = 0; i < m->kids.len; i++) {
                HgNode *k = hg_node_kid(m, i);
                if (k->kind != ND_PARAM) continue;
                if (k->name && strcmp(k->name, "self") == 0) continue;
                if (ai < nargs && k->kids.len)
                    expect_compat(c, hg_node_kid(n, ai + 1),
                                  hg_type_string(g_arena, hg_node_kid(k, 0)), arg_tys[ai], "参数");
                ai++;
            }
            const char *rt = fn_return_ty(m);
            if (strcmp(rt, "Self") == 0) return recv_ty;
            return rt;
        }
        /* builtin methods */
        char inner[256];
        if (strcmp(method, "len") == 0 || strcmp(method, "is_empty") == 0)
            return strcmp(method, "len") == 0 ? "usize" : "bool";
        if (strcmp(method, "parse_f64") == 0) return "Option[f64]";
        if (strcmp(method, "unwrap") == 0) {
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) return hg_arena_strdup(g_arena, inner);
            return "?";
        }
        if (strcmp(method, "is_some") == 0 || strcmp(method, "is_digit") == 0 ||
            strcmp(method, "is_alphabetic") == 0 || strcmp(method, "contains") == 0) return "bool";
        if (strcmp(method, "to_digit") == 0) return "i64";
        if (strcmp(method, "cmp") == 0) return "Ordering";
        if (strcmp(method, "get") == 0) {
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) {
                char buf[300]; snprintf(buf, sizeof buf, "Option[%s]", inner);
                return hg_arena_strdup(g_arena, buf);
            }
            return "Option[?]";
        }
        if (strcmp(method, "span") == 0) {
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) {
                char buf[300]; snprintf(buf, sizeof buf, "Span[%s]", inner);
                return hg_arena_strdup(g_arena, buf);
            }
            return "Span[?]";
        }
        if (strcmp(method, "chars") == 0) return "Chars";
        if (strcmp(method, "as_bytes") == 0) return "Bytes";
        if (strcmp(method, "as_string") == 0) return "String";
        if (strcmp(method, "slice") == 0) return recv_ty;
        if (strcmp(method, "is_none") == 0 || strcmp(method, "is_err") == 0) return "bool";
        if (strcmp(method, "expect") == 0) {
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) return hg_arena_strdup(g_arena, inner);
            return "?";
        }
        if (strcmp(method, "read_to_string") == 0) return "Result[String,io.Error]";
        if (strcmp(method, "write") == 0) return "Result[usize,io.Error]";
        if (strcmp(method, "write_line") == 0) return "Result[(),io.Error]";
        if (strcmp(method, "collect") == 0) return "List[char]";
        if (strcmp(method, "copy") == 0) return recv_ty;
        if (strcmp(method, "clone") == 0) return recv_ty;
        if (strcmp(method, "recv") == 0) return "Option[?]";
        if (strcmp(method, "send") == 0) return "Result[(),SendError]";
        if (strcmp(method, "flush") == 0 || strcmp(method, "write_line") == 0 ||
            strcmp(method, "sync") == 0 || strcmp(method, "close") == 0)
            return "Result[(),io.Error]";
        if (strcmp(method, "push") == 0 || strcmp(method, "push_str") == 0 ||
            strcmp(method, "push_char") == 0 || strcmp(method, "sort") == 0 ||
            strcmp(method, "spawn") == 0) return "()";
        return "?";
    }
    /* plain function / constructor */
    if (callee->kind == ND_PATH) {
        const char *path = callee->name;
        const char *last = strrchr(path, '.');
        last = last ? last + 1 : path;
        /* enum variant constructor Token.Ident(x) / Shape.Circle(...) */
        if (last != path) {
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - path - 1), path);
            HgNode *decl = hg_decl_lookup(root);
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            if (decl && decl->kind == ND_ENUM) return hg_arena_strdup(g_arena, root);
            return "?";
        }
        if (strcmp(path, "Some") == 0) {
            const char *a = n->kids.len > 1 ? check_expr(c, hg_node_kid(n, 1), NULL) : "?";
            char buf[300]; snprintf(buf, sizeof buf, "Option[%s]", a);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(path, "Ok") == 0) {
            const char *a = n->kids.len > 1 ? check_expr(c, hg_node_kid(n, 1), NULL) : "()";
            char buf[300]; snprintf(buf, sizeof buf, "Result[%s,?]", a);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(path, "Err") == 0) {
            const char *a = n->kids.len > 1 ? check_expr(c, hg_node_kid(n, 1), NULL) : "?";
            char buf[300]; snprintf(buf, sizeof buf, "Result[?,%s]", a);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strncmp(path, "__rt_", 5) == 0) {
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            if (strcmp(path, "__rt_fs_exists") == 0) return "bool";
            if (strstr(path, "print")) return "()";
            return "bool";
        }
        if (strcmp(path, "panic") == 0 || strcmp(path, "unreachable") == 0) {
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            return "!";
        }
        if (strcmp(path, "assert") == 0) {
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            return "()";
        }
        const char *local = env_get(c, path);
        if (local) { /* closure variable call */
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            return "?";
        }
        HgNode *fn = hg_decl_lookup(path);
        if (fn && fn->kind == ND_FN) {
            /* generic inference: map type vars from arg types */
            HgHash *subst = hg_hash_new();
            int ai = 0;
            for (size_t i = 0; i < fn->kids.len; i++) {
                HgNode *k = hg_node_kid(fn, i);
                if (k->kind != ND_PARAM) continue;
                const char *pty = k->kids.len ? hg_type_string(g_arena, hg_node_kid(k, 0)) : "?";
                if (ai + 1 < (int)n->kids.len) {
                    const char *aty = check_expr(c, hg_node_kid(n, ai + 1), pty);
                    /* if param type is a bare generic var, bind it */
                    bool is_var = false;
                    for (size_t j = 0; j < fn->kids.len; j++) {
                        HgNode *g = hg_node_kid(fn, j);
                        if (g->kind == ND_GENERIC && strcmp(g->name, pty) == 0) is_var = true;
                    }
                    if (is_var) hg_hash_put(subst, hg_arena_strdup(g_arena, pty), (void *)aty);
                    else expect_compat(c, hg_node_kid(n, ai + 1), pty, aty, "参数");
                }
                ai++;
            }
            if (ai != (int)n->kids.len - 1)
                hg_diag_add(c->diags, "E0200", n->span, "参数个数不匹配: %s 期望 %d 个，得到 %zu 个",
                            path, ai, n->kids.len - 1);
            const char *rt = subst_ty(fn_return_ty(fn), subst);
            hg_hash_free(subst);
            return rt;
        }
        for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
        return "?";
    }
    check_expr(c, callee, NULL);
    for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
    return "?";
}

static const char *check_expr(Check *c, HgNode *n, const char *expected) {
    const char *ty = "?";
    if (!n) return "?";
    switch (n->kind) {
    case ND_INT: ty = n->aux && *n->aux ? n->aux : (expected && is_int_ty(expected) ? expected : "i64"); break;
    case ND_FLOAT: ty = n->aux && *n->aux ? n->aux : (expected && is_float_ty(expected) ? expected : "f64"); break;
    case ND_BOOL: ty = "bool"; break;
    case ND_CHAR: ty = "char"; break;
    case ND_BYTES: ty = "Bytes"; break;
    case ND_STRING:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *part = hg_node_kid(n, i);
            if (part->kids.len) check_expr(c, hg_node_kid(part, 0), NULL);
        }
        ty = "String"; break;
    case ND_PATH: {
        const char *local = env_get(c, n->name);
        if (local) { ty = local; break; }
        if (strcmp(n->name, "self") == 0) { ty = c->self_ty ? c->self_ty : "?"; break; }
        if (strcmp(n->name, "None") == 0) { ty = expected ? expected : "Option[?]"; break; }
        const char *last = strrchr(n->name, '.');
        if (last) {
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - n->name), n->name);
            HgNode *decl = hg_decl_lookup(root);
            if (decl && decl->kind == ND_ENUM) { ty = hg_arena_strdup(g_arena, root); break; }
            ty = "?"; break;
        }
        HgNode *decl = hg_decl_lookup(n->name);
        if (decl && (decl->kind == ND_CONST || decl->kind == ND_STATIC))
            ty = hg_type_string(g_arena, hg_node_kid(decl, 0));
        else ty = "?";
        break;
    }
    case ND_CALL: ty = check_call(c, n); break;
    case ND_FIELD_ACCESS: {
        const char *recv = check_expr(c, hg_node_kid(n, 0), NULL);
        char base[128]; hg_type_base(recv, base, sizeof base);
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg_fwd(recv, 0, inner, sizeof inner);
            hg_type_base(inner, base, sizeof base);
        }
        const char *ft = field_ty(base, n->name);
        ty = ft ? ft : "?";
        break;
    }
    case ND_INDEX: {
        const char *recv = check_expr(c, hg_node_kid(n, 0), NULL);
        HgNode *idx = hg_node_kid(n, 1);
        char inner[256];
        if (idx->kind == ND_RANGE) {
            check_expr(c, idx, NULL);
            if (strcmp(recv, "String") == 0 || strcmp(recv, "Bytes") == 0) ty = "Span[u8]";
            else if (ty_arg_fwd(recv, 0, inner, sizeof inner)) {
                char buf[300]; snprintf(buf, sizeof buf, "Span[%s]", inner);
                ty = hg_arena_strdup(g_arena, buf);
            } else ty = "Span[?]";
            break;
        }
        check_expr(c, idx, "usize");
        if (strcmp(recv, "String") == 0) {
            hg_diag_add(c->diags, "E0200", n->span,
                        "String 不能按字节索引（SPEC §4.5）；用 chars() 或 slice(a, b)");
            ty = "u8";
        } else if (strcmp(recv, "Bytes") == 0) ty = "u8";
        else ty = ty_arg_fwd(recv, 0, inner, sizeof inner) ? hg_arena_strdup(g_arena, inner) : "?";
        break;
    }
    case ND_QUESTION: {
        const char *inner_ty = check_expr(c, hg_node_kid(n, 0), NULL);
        char base[128]; hg_type_base(inner_ty, base, sizeof base);
        if (strcmp(base, "Result") != 0 && strcmp(base, "Option") != 0 && !ty_unknown(inner_ty))
            hg_diag_add(c->diags, "E0304", n->span, "? 只能用于 Result/Option，得到 %s", inner_ty);
        if (c->ret_ty) {
            char rbase[128]; hg_type_base(c->ret_ty, rbase, sizeof rbase);
            if (strcmp(rbase, base) != 0 && !ty_unknown(inner_ty))
                hg_diag_add(c->diags, "E0304", n->span,
                            "? 的错误类型与函数返回 %s 不匹配", c->ret_ty);
        }
        char inner[256];
        ty = ty_arg_fwd(inner_ty, 0, inner, sizeof inner) ? hg_arena_strdup(g_arena, inner) : "?";
        break;
    }
    case ND_AS: {
        const char *from = check_expr(c, hg_node_kid(n, 0), NULL);
        const char *to = hg_type_string(g_arena, hg_node_kid(n, 1));
        bool ok = (is_numeric(from) && is_numeric(to)) ||
                  (strcmp(from, "char") == 0 && is_int_ty(to)) ||
                  (is_int_ty(to) && hg_decl_lookup(from) && hg_decl_lookup(from)->kind == ND_ENUM) ||
                  ty_unknown(from);
        if (!ok) hg_diag_add(c->diags, "E0303", n->span, "非法 as 转换: %s as %s", from, to);
        ty = to; break;
    }
    case ND_UNARY: {
        const char *inner_ty = check_expr(c, hg_node_kid(n, 0), NULL);
        ty = strcmp(n->name, "!") == 0 ? "bool" : inner_ty;
        break;
    }
    case ND_BINARY: {
        const char *lt = check_expr(c, hg_node_kid(n, 0), NULL);
        const char *rt = check_expr(c, hg_node_kid(n, 1), lt);
        const char *op = n->name;
        if (strcmp(op,"&&")==0 || strcmp(op,"||")==0) {
            expect_compat(c, n, "bool", lt, "逻辑运算");
            expect_compat(c, n, "bool", rt, "逻辑运算");
            ty = "bool";
        } else if (strcmp(op,"==")==0 || strcmp(op,"!=")==0 || strcmp(op,"<")==0 ||
                   strcmp(op,"<=")==0 || strcmp(op,">")==0 || strcmp(op,">=")==0 ||
                   strcmp(op,"===")==0 || strcmp(op,"!==")==0) {
            if (!ty_compat(lt, rt) && !(is_numeric(lt) && is_numeric(rt) && strcmp(lt,rt)==0))
                expect_compat(c, n, lt, rt, "比较");
            ty = "bool";
        } else {
            if (!ty_compat(lt, rt))
                hg_diag_add(c->diags, "E0200", n->span,
                            "算术类型不匹配: %s %s %s（无隐式转换）", lt, op, rt);
            ty = ty_unknown(lt) ? rt : lt;
        }
        break;
    }
    case ND_RANGE: {
        const char *lt = check_expr(c, hg_node_kid(n, 0), NULL);
        check_expr(c, hg_node_kid(n, 1), lt);
        char buf[300]; snprintf(buf, sizeof buf, "Range[%s]", lt);
        ty = hg_arena_strdup(g_arena, buf);
        break;
    }
    case ND_IF: {
        HgNode *cond = hg_node_kid(n, 0);
        env_push(c);
        if (cond->kind == ND_LET) {
            const char *ct = check_expr(c, hg_node_kid(cond, 1), NULL);
            bind_pattern_ty(c, hg_node_kid(cond, 0), ct);
        } else {
            const char *ct = check_expr(c, cond, "bool");
            expect_compat(c, cond, "bool", ct, "if 条件");
        }
        const char *tt = check_block(c, hg_node_kid(n, 1));
        env_pop(c);
        if (n->kids.len > 2) {
            HgNode *els = hg_node_kid(n, 2);
            const char *et = els->kind == ND_BLOCK ? check_block(c, els) : check_expr(c, els, tt);
            if (!ty_compat(tt, et))
                hg_diag_add(c->diags, "E0200", n->span, "if 分支类型不一致: %s 与 %s", tt, et);
            ty = ty_unknown(tt) ? et : tt;
        } else ty = "()";
        break;
    }
    case ND_MATCH: {
        const char *scrut = check_expr(c, hg_node_kid(n, 0), NULL);
        char base[128]; hg_type_base(scrut, base, sizeof base);
        HgHash *covered = hg_hash_new();
        bool wildcard = false;
        const char *arm_ty = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            HgNode *pat = hg_node_kid(arm, 0);
            bool has_guard = arm->kids.len > 2;
            if (!has_guard && pat->aux) {
                if (strcmp(pat->aux, "wildcard") == 0 || strcmp(pat->aux, "binding") == 0)
                    wildcard = true;
                else if (pat->name) {
                    const char *vname = strrchr(pat->name, '.');
                    hg_hash_put(covered, hg_arena_strdup(g_arena, vname ? vname + 1 : pat->name), (void *)1);
                }
            }
            env_push(c);
            bind_pattern_ty(c, pat, scrut);
            const char *bt = "?";
            for (size_t j = 1; j < arm->kids.len; j++) {
                HgNode *k = hg_node_kid(arm, j);
                if (k->aux && strcmp(k->aux, "guard") == 0) check_expr(c, k, "bool");
                else bt = k->kind == ND_BLOCK ? check_block(c, k) : check_expr(c, k, arm_ty);
            }
            env_pop(c);
            if (!arm_ty) arm_ty = bt;
            else if (!ty_compat(arm_ty, bt))
                hg_diag_add(c->diags, "E0200", arm->span, "match 臂类型不一致: %s 与 %s", arm_ty, bt);
        }
        /* exhaustiveness */
        if (!wildcard) {
            HgNode *decl = hg_decl_lookup(base);
            if (decl && decl->kind == ND_ENUM) {
                char missing[256] = "";
                for (size_t i = 0; i < decl->kids.len; i++) {
                    HgNode *v = hg_node_kid(decl, i);
                    if (v->kind == ND_VARIANT && !hg_hash_get(covered, v->name)) {
                        if (*missing) strcat(missing, ", ");
                        strcat(missing, v->name);
                    }
                }
                if (*missing)
                    hg_diag_add(c->diags, "E0205", n->span, "match 不穷尽，未覆盖变体: %s", missing);
            } else if (strcmp(base, "Option") == 0) {
                if (!hg_hash_get(covered, "Some") || !hg_hash_get(covered, "None"))
                    hg_diag_add(c->diags, "E0205", n->span, "match 不穷尽，未覆盖 Option 变体");
            } else if (strcmp(base, "Result") == 0) {
                if (!hg_hash_get(covered, "Ok") || !hg_hash_get(covered, "Err"))
                    hg_diag_add(c->diags, "E0205", n->span, "match 不穷尽，未覆盖 Result 变体");
            }
        }
        hg_hash_free(covered);
        ty = arm_ty ? arm_ty : "()";
        break;
    }
    case ND_WHILE: {
        HgNode *cond = hg_node_kid(n, 0);
        env_push(c);
        if (cond->kind == ND_LET) {
            const char *ct = check_expr(c, hg_node_kid(cond, 1), NULL);
            bind_pattern_ty(c, hg_node_kid(cond, 0), ct);
        } else expect_compat(c, cond, "bool", check_expr(c, cond, "bool"), "while 条件");
        check_block(c, hg_node_kid(n, 1));
        env_pop(c);
        ty = "()"; break;
    }
    case ND_FOR: {
        const char *iter_ty = check_expr(c, hg_node_kid(n, 1), NULL);
        char base[128]; hg_type_base(iter_ty, base, sizeof base);
        char elem[256] = "?";
        if (strcmp(base, "String") == 0) strcpy(elem, "char");
        else ty_arg_fwd(iter_ty, 0, elem, sizeof elem);
        env_push(c);
        bind_pattern_ty(c, hg_node_kid(n, 0), elem);
        check_block(c, hg_node_kid(n, 2));
        env_pop(c);
        ty = "()"; break;
    }
    case ND_LOOP: check_block(c, hg_node_kid(n, 0)); ty = "?"; break;
    case ND_CLOSURE: {
        env_push(c);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_PARAM)
                env_add(c, k->name, k->kids.len ? hg_type_string(g_arena, hg_node_kid(k, 0)) : "?");
        }
        HgNode *body = hg_node_kid(n, n->kids.len - 1);
        const char *bt = body->kind == ND_BLOCK ? check_block(c, body) : check_expr(c, body, NULL);
        env_pop(c);
        char buf[300]; snprintf(buf, sizeof buf, "fn()->%s", bt);
        ty = hg_arena_strdup(g_arena, buf);
        break;
    }
    case ND_RETURN: {
        if (n->kids.len) {
            const char *rt = check_expr(c, hg_node_kid(n, 0), c->ret_ty);
            if (c->ret_ty) expect_compat(c, n, c->ret_ty, rt, "返回值");
        }
        ty = "!"; break;
    }
    case ND_BREAK:
        if (n->kids.len) check_expr(c, hg_node_kid(n, 0), NULL);
        ty = "!"; break;
    case ND_CONTINUE: ty = "!"; break;
    case ND_UNSAFE:
        c->unsafe_depth++;
        ty = check_block(c, hg_node_kid(n, 0));
        c->unsafe_depth--;
        break;
    case ND_BLOCK: ty = check_block(c, n); break;
    case ND_LIST_LIT: {
        const char *elem = "?";
        if (expected) { char inner[256]; if (ty_arg_fwd(expected, 0, inner, sizeof inner)) elem = hg_arena_strdup(g_arena, inner); }
        for (size_t i = 0; i < n->kids.len; i++) {
            if (n->aux && strcmp(n->aux, "repeat") == 0 && i == 1) {
                check_expr(c, hg_node_kid(n, i), "usize");
                break;
            }
            const char *et = check_expr(c, hg_node_kid(n, i), ty_unknown(elem) ? NULL : elem);
            if (ty_unknown(elem)) elem = et;
            else expect_compat(c, hg_node_kid(n, i), elem, et, "列表元素");
        }
        char buf[300]; snprintf(buf, sizeof buf, "List[%s]", elem);
        ty = hg_arena_strdup(g_arena, buf);
        break;
    }
    case ND_TUPLE_LIT: {
        char buf[512] = "(";
        for (size_t i = 0; i < n->kids.len; i++) {
            if (i) strcat(buf, ",");
            strcat(buf, check_expr(c, hg_node_kid(n, i), NULL));
        }
        strcat(buf, ")");
        ty = n->kids.len ? hg_arena_strdup(g_arena, buf) : "()";
        break;
    }
    case ND_STRUCT_LIT: {
        char root[128]; snprintf(root, sizeof root, "%s", n->name);
        char *dot = strchr(root, '.');
        if (dot && !hg_decl_lookup(root)) {
            /* module-qualified struct lit io.Error {..} vs enum variant Shape.Circle {..} */
            char head[128]; snprintf(head, sizeof head, "%.*s", (int)(dot - root), root);
            if (hg_decl_lookup(head) && hg_decl_lookup(head)->kind == ND_ENUM) *dot = 0;
            else memmove(root, dot + 1, strlen(dot + 1) + 1);
        } else if (dot) *dot = 0;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *fi = hg_node_kid(n, i);
            const char *ft = field_ty(root, fi->name);
            const char *vt = check_expr(c, hg_node_kid(fi, 0), ft);
            if (ft) expect_compat(c, fi, ft, vt, "字段");
        }
        ty = hg_arena_strdup(g_arena, root);
        break;
    }
    default:
        for (size_t i = 0; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
        ty = "?";
        break;
    }
    n->ty = hg_arena_strdup(g_arena, ty);
    return n->ty;
}

static void check_stmt(Check *c, HgNode *n) {
    switch (n->kind) {
    case ND_LET: {
        HgNode *pat = hg_node_kid(n, 0);
        const char *annot = NULL;
        HgNode *init = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE) annot = hg_type_string(g_arena, k);
            else init = k;
        }
        if (annot && annot[0] == '*' && c->unsafe_depth == 0)
            hg_diag_add(c->diags, "E0701", n->span, "裸指针只能出现在 unsafe/extern 上下文（SPEC §11）");
        const char *ity = init ? check_expr(c, init, annot) : "?";
        if (annot) expect_compat(c, n, annot, ity, "变量标注");
        bind_pattern_ty(c, pat, annot ? annot : ity);
        break;
    }
    case ND_ASSIGN: {
        const char *lt = check_expr(c, hg_node_kid(n, 0), NULL);
        const char *rt = check_expr(c, hg_node_kid(n, 1), lt);
        expect_compat(c, n, lt, rt, "赋值");
        break;
    }
    case ND_DEFER: check_expr(c, hg_node_kid(n, 0), NULL); break;
    case ND_EXPR_STMT: check_expr(c, hg_node_kid(n, 0), NULL); break;
    default: check_expr(c, n, NULL); break;
    }
}

static const char *check_block(Check *c, HgNode *block) {
    if (!block) return "()";
    env_push(c);
    const char *ty = "()";
    for (size_t i = 0; i < block->kids.len; i++) {
        HgNode *s = hg_node_kid(block, i);
        if (s->kind == ND_EXPR_STMT && (s->flags & HG_FLAG_TAIL))
            ty = check_expr(c, hg_node_kid(s, 0), NULL);
        else check_stmt(c, s);
    }
    env_pop(c);
    block->ty = hg_arena_strdup(g_arena, ty);
    return ty;
}

static void check_fn(Check *c, HgNode *fn, const char *self_ty) {
    HgNode *body = fn_body(fn);
    if ((fn->flags & HG_FLAG_PUB) && !fn_has_any_effect(fn) && body)
        hg_diag_add(c->diags, "E0601", fn->span,
                    "公开函数 '%s' 必须标注效应（可为 pure，SPEC §8.2）", fn->name);
    if (!body) return;
    const char *save_ret = c->ret_ty, *save_self = c->self_ty;
    HgNode *save_fn = c->cur_fn;
    c->ret_ty = fn_return_ty(fn);
    c->self_ty = self_ty;
    c->cur_fn = fn;
    env_push(c);
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_PARAM && k->name) {
            if (strcmp(k->name, "self") == 0) env_add(c, "self", self_ty ? self_ty : "?");
            else env_add(c, k->name, k->kids.len ? hg_type_string(g_arena, hg_node_kid(k, 0)) : "?");
        }
        if (k->kind == ND_GENERIC) env_add(c, k->name, k->name);
    }
    const char *bt = check_block(c, body);
    if (strcmp(c->ret_ty, "()") != 0 && !ty_compat(c->ret_ty, bt))
        hg_diag_add(c->diags, "E0200", fn->span, "函数 '%s' 返回类型不匹配: 期望 %s，得到 %s",
                    fn->name, c->ret_ty, bt);
    env_pop(c);
    c->ret_ty = save_ret; c->self_ty = save_self; c->cur_fn = save_fn;
}

void hg_check(HgArena *arena, HgNode *mod, HgDiags *diags) {
    g_arena = arena;
    Check c = { .diags = diags };
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_STRUCT) {
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *f = hg_node_kid(item, j);
                if (f->kind != ND_FIELD) continue;
                const char *ft = hg_type_string(arena, hg_node_kid(f, 0));
                char base[128]; hg_type_base(ft, base, sizeof base);
                if (strcmp(base, "Span") == 0)
                    hg_diag_add(diags, "E0401", f->span,
                                "Span 不能作字段类型（借用视图，SPEC §5.4）；改用 List");
                if (ft[0] == '*')
                    hg_diag_add(diags, "E0701", f->span, "裸指针字段只能在 unsafe/extern 上下文");
                if (strcmp(ft, item->name) == 0)
                    hg_diag_add_fix(diags, "E0405", f->span, "经 Option/List/Shared 间接持有",
                                    "结构体 '%s' 直接自包含，尺寸无限", item->name);
            }
        } else if (item->kind == ND_IMPL) {
            char base[128] = "";
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                    hg_type_base(hg_type_string(arena, k), base, sizeof base);
            }
            if (item->name) { /* trait impl: orphan rule */
                bool trait_local = hg_decl_lookup(item->name) &&
                                   hg_decl_lookup(item->name)->kind == ND_TRAIT;
                bool type_local = hg_decl_lookup(base) != NULL;
                if (!trait_local && !type_local)
                    hg_diag_add(diags, "E0207", item->span,
                                "孤儿规则: impl %s for %s 两者都不在本模块", item->name, base);
            }
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) check_fn(&c, k, base);
            }
        } else if (item->kind == ND_FN) {
            check_fn(&c, item, NULL);
        } else if (item->kind == ND_TRAIT) {
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) check_fn(&c, k, "Self");
            }
        } else if (item->kind == ND_CONST || item->kind == ND_STATIC) {
            env_push(&c);
            if (item->kids.len > 1) check_expr(&c, hg_node_kid(item, 1), NULL);
            env_pop(&c);
        } else if (item->kind == ND_TEST) {
            env_push(&c);
            if (item->kids.len) check_block(&c, hg_node_kid(item, 0));
            env_pop(&c);
        }
    }
}
