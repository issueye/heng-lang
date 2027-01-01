#include "check.h"
#include <string.h>
#include <ctype.h>

/* ---------------- registry ---------------- */
static HgHash *g_decls;       /* name -> HgNode* */
static HgHash *g_methods;     /* "Type.method" -> HgNode* (fn) */
static HgHash *g_imports;     /* alias -> module path string */
static HgHash *g_impls;       /* "Trait:Type" -> impl node */
static HgHash *g_method_impl; /* "Type.method" -> impl node */
static HgArena *g_arena;

/* sorted for binary search (root_known consults these per path node) */
static const char *PRIMITIVES[] = {
    "bool","char","f32","f64","i128","i16","i32","i64",
    "i8","isize","u128","u16","u32","u64","u8","usize",
};
static const char *PRELUDE[] = {
    "AtomicBool","AtomicI64","AtomicU64","BufWriter","Bytes","CBox","CStr",
    "CString","Channel","Chars","Debug","Deque","Display","Duration","Eq",
    "Err","Error","File","FmtError","Formatter","Hash","Instant","Iterator",
    "JoinHandle","List","Map","Mutex","MutexGuard","None","Ok","Option",
    "Ord","Ordering","PanicError","Receiver","Result","RwLock","RwReadGuard",
    "RwWriteGuard","Scope","SendError","Sender","Set","Shared","Some","Span",
    "String","SyncShared","Weak",
};
static bool in_sorted_table(const char *const *tab, size_t n, const char *s) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(s, tab[mid]);
        if (c == 0) return true;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return false;
}
bool hg_is_primitive(const char *name) {
    return in_sorted_table(PRIMITIVES, sizeof PRIMITIVES / sizeof *PRIMITIVES, name);
}
bool hg_is_prelude_type(const char *name) {
    return hg_is_primitive(name) ||
           in_sorted_table(PRELUDE, sizeof PRELUDE / sizeof *PRELUDE, name);
}
HgNode *hg_decl_lookup(const char *name) {
    return g_decls ? hg_hash_get(g_decls, name) : NULL;
}
static void join_key(char *key, size_t cap, const char *a, char sep, const char *b) {
    size_t n = 0;
    for (const char *p = a; *p && n + 1 < cap; p++) key[n++] = *p;
    if (n + 1 < cap) key[n++] = sep;
    for (const char *p = b; *p && n + 1 < cap; p++) key[n++] = *p;
    key[n] = 0;
}
HgNode *hg_method_lookup(const char *type, const char *method) {
    if (!g_methods) return NULL;
    char key[256]; join_key(key, sizeof key, type, '.', method);
    return hg_hash_get(g_methods, key);
}
HgNode *hg_method_impl_lookup(const char *type, const char *method) {
    if (!g_method_impl) return NULL;
    char key[256]; join_key(key, sizeof key, type, '.', method);
    return hg_hash_get(g_method_impl, key);
}
HgNode *hg_impl_lookup(const char *trait, const char *type) {
    if (!g_impls) return NULL;
    char key[256]; join_key(key, sizeof key, trait, ':', type);
    return hg_hash_get(g_impls, key);
}

/* Iterator associated Item for a concrete receiver type, or NULL. */
static const char *iterator_item_ty(const char *recv_ty) {
    char base[128]; hg_type_base(recv_ty ? recv_ty : "?", base, sizeof base);
    if (strcmp(base, "Chars") == 0) return "char";
    HgNode *impl = hg_impl_lookup("Iterator", base);
    if (impl) for (size_t i = 0; i < impl->kids.len; i++) {
        HgNode *k = hg_node_kid(impl, i);
        if (k->kind == ND_TYPE_ALIAS && strcmp(k->name, "Item") == 0 && k->kids.len)
            return hg_type_string(g_arena, hg_node_kid(k, 0));
    }
    return NULL;
}

/* ---- core trait method table (SPEC §12.3) ---- */
typedef struct {
    const char *trait, *method, *ret;
    const char *params[3];
    int nparams, self_conv;
} CoreMethod;
static const CoreMethod CORE_METHODS[] = {
    {"Ord", "cmp", "Ordering", {"Self"}, 1, 0},
    {"Eq", "eq", "bool", {"Self"}, 1, 0},
    {"Hash", "hash", "u64", {NULL}, 0, 0},
    {"Clone", "clone", "Self", {NULL}, 0, 0},
    {"Clone", "copy", "Self", {NULL}, 0, 0},
    {"Display", "fmt", "Result<(),FmtError>", {"Formatter"}, 1, 0},
    {"Debug", "fmt", "Result<(),FmtError>", {"Formatter"}, 1, 0},
    {"Iterator", "next", "Option<Self.Item>", {NULL}, 0, 1},
    {"Error", "source", "Option<dyn Error>", {NULL}, 0, 0},
    {NULL, NULL, NULL, {NULL}, 0, 0},
};
static const char *CORE_TRAITS[] = {
    "Ord","Eq","Hash","Clone","Display","Debug","Iterator","Error",
    "Send","Sync","Copy","Drop", NULL
};
bool hg_is_core_trait(const char *trait) {
    for (int i = 0; CORE_TRAITS[i]; i++)
        if (strcmp(trait, CORE_TRAITS[i]) == 0) return true;
    return false;
}
int hg_core_trait_method_count(const char *trait) {
    int n = 0;
    for (int i = 0; CORE_METHODS[i].trait; i++)
        if (strcmp(CORE_METHODS[i].trait, trait) == 0) n++;
    return n;
}
const char *hg_core_trait_method(const char *trait, int idx,
                                 const char **ret_ty, const char **param_tys,
                                 int *nparams, int *self_conv) {
    for (int i = 0; CORE_METHODS[i].trait; i++) {
        if (strcmp(CORE_METHODS[i].trait, trait) != 0) continue;
        if (idx-- > 0) continue;
        if (ret_ty) *ret_ty = CORE_METHODS[i].ret;
        if (param_tys) for (int j = 0; j < 3; j++) param_tys[j] = CORE_METHODS[i].params[j];
        if (nparams) *nparams = CORE_METHODS[i].nparams;
        if (self_conv) *self_conv = CORE_METHODS[i].self_conv;
        return CORE_METHODS[i].method;
    }
    return NULL;
}
void hg_type_base(const char *ty, char *buf, size_t cap) {
    size_t i = 0;
    while (ty && ty[i] && ty[i] != '<' && ty[i] != '[' && ty[i] != '(' && i + 1 < cap) { buf[i] = ty[i]; i++; }
    buf[i] = 0;
    /* strip module qualifier: fs.File -> File */
    char *dot = strrchr(buf, '.');
    if (dot) memmove(buf, dot + 1, strlen(dot + 1) + 1);
}

char *hg_type_string(HgArena *arena, HgNode *t) {
    if (!t) return (char *)"()";
    /* plain named type: the canonical string is the name itself; share
       it (type strings are never mutated) instead of alloc+copy */
    if (t->kids.len == 0 && strcmp(t->name, "tuple") != 0 &&
        strcmp(t->name, "array") != 0 && strcmp(t->name, "ptr") != 0 &&
        strcmp(t->name, "dyn") != 0 && strcmp(t->name, "fn") != 0)
        return t->name;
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
                if (k->name && strcmp(k->name, "...") == 0) {
                    strcat(buf, "...");
                    first = false;
                    continue;
                }
                if (k->flags & HG_FLAG_MUT) strcat(buf, "mut ");
                if (k->flags & HG_FLAG_TAKE) strcat(buf, "take ");
                strcat(buf, hg_type_string(arena, hg_node_kid(k, 0)));
                first = false;
            }
        }
        strcat(buf, ")");
        for (size_t i = 0; i < t->kids.len; i++) {
            HgNode *k = hg_node_kid(t, i);
            if (k->kind == ND_TYPE) { strcat(buf, "->"); strcat(buf, hg_type_string(arena, k)); }
        }
        for (size_t i = 0; i < t->kids.len; i++) {
            HgNode *k = hg_node_kid(t, i);
            if (k->kind == ND_EFFECT) { strcat(buf, "!"); strcat(buf, k->name); }
        }
    } else {
        snprintf(buf, sizeof buf, "%s", t->name);
        if (t->kids.len) {
            strcat(buf, "<");
            for (size_t i = 0; i < t->kids.len; i++) {
                if (i) strcat(buf, ",");
                strcat(buf, hg_type_string(arena, hg_node_kid(t, i)));
            }
            strcat(buf, ">");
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
    if (r->depth) hg_hash_put(r->scopes[r->depth - 1], name, (void *)1); /* AST/literal key */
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
           strcmp(root, "self") == 0 || strcmp(root, "Self") == 0 ||
           strcmp(root, "mem") == 0 || strcmp(root, "chan") == 0; /* S8 mem; M3-b chan.select */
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
    case ND_STRUCT: case ND_ENUM: case ND_TYPE_ALIAS: {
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
    if (g_impls) hg_hash_free(g_impls);
    if (g_method_impl) hg_hash_free(g_method_impl);
    g_decls = hg_hash_new(); g_methods = hg_hash_new(); g_imports = hg_hash_new();
    g_impls = hg_hash_new(); g_method_impl = hg_hash_new();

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
        } else if (item->kind == ND_EXTERN_BLOCK) {
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if ((k->kind != ND_FN && k->kind != ND_STATIC) || !k->name)
                    continue;
                k->flags |= HG_FLAG_EXTERN;
                if (!k->aux) k->aux = item->aux;
                if (hg_hash_get(g_decls, k->name))
                    hg_diag_add(diags, "E0202", k->span, "重复定义 '%s'", k->name);
                else
                    hg_hash_put(g_decls, k->name, k);
            }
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
                    hg_hash_put(g_method_impl, hg_arena_strdup(arena, key), item);
                }
            }
            if (item->name) { /* trait impl */
                char key[256];
                snprintf(key, sizeof key, "%s:%s", item->name, base);
                hg_hash_put(g_impls, hg_arena_strdup(arena, key), item);
            }
        }
    }
    Resolve r = { .diags = diags };
    resolve_node(&r, mod);
}


/* ---------------- type checker (S2 basic) ---------------- */
typedef struct {
    char name[64];
    char bounds[8][64];
    int nbounds;
} GenericVar;
typedef struct {
    HgDiags *diags;
    HgHash *scopes[64]; int depth;
    const char *ret_ty;
    const char *self_ty;
    HgNode *cur_fn;
    int unsafe_depth;
    GenericVar vars[16];
    int nvars;
} Check;

static bool ty_arg_fwd(const char *ty, int idx, char *buf, size_t cap);
static bool ty_unknown(const char *t) { return !t || strcmp(t, "?") == 0; }
/* Parse fn(mut A,take B)->R!eff into param types/conventions + return. */
static bool parse_fn_ty(const char *ty, char params[][256], int *convs,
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
        /* strip trailing effect annotations !alloc!io */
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
static bool ty_compat(const char *a, const char *b) {
    if (ty_unknown(a) || ty_unknown(b)) return true;
    if (strcmp(a, "!") == 0 || strcmp(b, "!") == 0) return true; /* bottom type */
    if (strcmp(a, b) == 0) return true;
    if (strncmp(a, "fn(", 3) == 0 || strncmp(b, "fn(", 3) == 0) {
        char pa[8][256], pb[8][256], ra[256], rb[256];
        int ca[8], cb[8], na = 0, nb = 0;
        if (!parse_fn_ty(a, pa, ca, &na, ra, sizeof ra) ||
            !parse_fn_ty(b, pb, cb, &nb, rb, sizeof rb)) return false;
        if (na != nb) return false;
        for (int i = 0; i < na; i++)
            if (ca[i] != cb[i] || !ty_compat(pa[i], pb[i])) return false;
        return ty_compat(ra, rb);
    }
    /* bare generic variable matches anything (erasure-stage inference) */
    if (strlen(a) == 1 && isupper((unsigned char)a[0])) return true;
    if (strlen(b) == 1 && isupper((unsigned char)b[0])) return true;
    if (a[0] == '(' && b[0] == '(') {
        /* tuple pairwise */
        char ea[8][256], eb[8][256];
        int na = 0, nb = 0;
        const char *srcs[2] = {a, b};
        for (int s2 = 0; s2 < 2; s2++) {
            const char *q = srcs[s2] + 1;
            int depth = 0; const char *start = q; int cnt = 0;
            if (*q == ')') { if (s2 == 0) na = 0; else nb = 0; continue; }
            for (;; q++) {
                if (*q == '[' || *q == '(' || *q == '<') depth++;
                else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                    if (depth == 0) {
                        snprintf(s2 ? eb[cnt] : ea[cnt], 256, "%.*s", (int)(q - start), start);
                        cnt++; break;
                    }
                    depth--;
                } else if (*q == ',' && depth == 0) {
                    snprintf(s2 ? eb[cnt] : ea[cnt], 256, "%.*s", (int)(q - start), start);
                    cnt++; start = q + 1;
                    if (cnt >= 8) break;
                }
            }
            if (s2 == 0) na = cnt; else nb = cnt;
        }
        if (na != nb) return false;
        for (int i = 0; i < na; i++) if (!ty_compat(ea[i], eb[i])) return false;
        return true;
    }
    /* structural: Base<args> pairwise, '?' arg matches anything */
    char ba[128], bb[128];
    hg_type_base(a, ba, sizeof ba); hg_type_base(b, bb, sizeof bb);
    if (strcmp(ba, bb) != 0) return false;
    if (!strchr(a, '<') && !strchr(b, '<')) return true; /* fs.File == File */
    if (!strchr(a, '<') || !strchr(b, '<')) return false;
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

/* extract i-th type argument from "Base<A,B>" into buf; false if none */
static bool ty_arg_fwd(const char *ty, int idx, char *buf, size_t cap) {
    const char *lb = strchr(ty, '<');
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
static void env_push(Check *c) { c->scopes[c->depth++] = hg_hash_new(); }
static void env_pop(Check *c) { hg_hash_free(c->scopes[--c->depth]); }
static void env_add(Check *c, const char *name, const char *ty) {
    if (c->depth) hg_hash_put(c->scopes[c->depth-1], name, /* AST/literal key */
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



/* ---- S8: FFI / unsafe helpers (SPEC §11) ---- */
HgNode *hg_node_attr(HgNode *n, const char *name) {
    if (!n) return NULL;
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind == ND_ATTR && k->name && strcmp(k->name, name) == 0) return k;
    }
    return NULL;
}
const char *hg_attr_arg(HgArena *arena, HgNode *attr) {
    if (!attr || !attr->aux) return NULL;
    char buf[256]; snprintf(buf, sizeof buf, "%s", attr->aux);
    for (char *tok = strtok(buf, " ,"); tok; tok = strtok(NULL, " ,")) {
        if (strcmp(tok, "=") == 0 || strcmp(tok, "name") == 0) continue;
        return hg_arena_strdup(arena, tok);
    }
    return NULL;
}
static bool attr_has_token(HgNode *attr, const char *want) {
    if (!attr || !attr->aux) return false;
    char buf[256]; snprintf(buf, sizeof buf, "%s", attr->aux);
    for (char *tok = strtok(buf, " ,"); tok; tok = strtok(NULL, " ,"))
        if (strcmp(tok, want) == 0) return true;
    return false;
}
bool hg_is_repr_c(HgNode *decl, bool *packed_out) {
    HgNode *a = hg_node_attr(decl, "repr");
    if (packed_out) *packed_out = a && attr_has_token(a, "packed");
    return a && attr_has_token(a, "C");
}
bool hg_link_lib_valid(const char *lib) {
    if (!lib || !*lib || lib[0] == '-') return false;
    for (const char *q = lib; *q; q++)
        if (!isalnum((unsigned char)*q) && *q != '_' && *q != '-' && *q != '.')
            return false;
    return true;
}
static bool ffi_safe_rec(const char *ty, bool is_return, int depth) {
    if (!ty || depth > 16) return false;
    if (strcmp(ty, "()") == 0) return is_return;
    if (ty[0] == '*') {
        const char *inner = ty + 1;
        if (strcmp(inner, "()") == 0) return true;
        /* pointer to repr(C) struct: layout by name, do not expand
           fields (self-referential structs stay FFI-safe) */
        HgNode *d = hg_decl_lookup(inner);
        if (d && d->kind == ND_STRUCT && hg_is_repr_c(d, NULL))
            return true;
        if (d && d->kind == ND_TYPE_ALIAS && d->kids.len) {
            const char *target =
                hg_type_string(g_arena, hg_node_kid(d, 0));
            HgNode *td = hg_decl_lookup(target);
            if (td && td->kind == ND_STRUCT && hg_is_repr_c(td, NULL))
                return true;
        }
        return ffi_safe_rec(inner, false, depth + 1);
    }
    if (strncmp(ty, "fn(", 3) == 0) {
        char params[8][256], ret[256]; int convs[8], np = 0;
        if (!parse_fn_ty(ty, params, convs, &np, ret, sizeof ret)) return false;
        for (int i = 0; i < np; i++) {
            if (strcmp(params[i], "...") == 0) {
                if (i != np - 1) return false;
                continue;
            }
            if (convs[i] != 0) return false;
            if (!ffi_safe_rec(params[i], false, depth + 1)) return false;
        }
        return ffi_safe_rec(ret, true, depth + 1);
    }
    static const char *ok[] = {"bool","char","i8","i16","i32","i64","isize",
        "u8","u16","u32","u64","usize","f32","f64", NULL};
    for (int i = 0; ok[i]; i++) if (strcmp(ty, ok[i]) == 0) return true;
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, ty) != 0) return false; /* generic instantiation */
    HgNode *decl = hg_decl_lookup(base);
    if (decl && decl->kind == ND_TYPE_ALIAS && decl->kids.len) {
        /* alias to scalar/fn-ptr/repr(C) struct (bindgen typedefs) */
        const char *target = hg_type_string(g_arena, hg_node_kid(decl, 0));
        if (strcmp(target, ty) != 0)
            return ffi_safe_rec(target, is_return, depth + 1);
    }
    if (decl && decl->kind == ND_STRUCT && hg_is_repr_c(decl, NULL)) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *f = hg_node_kid(decl, i);
            if (f->kind != ND_FIELD) continue;
            const char *ft = hg_type_string(g_arena, hg_node_kid(f, 0));
            if (ft[0] == '[') { /* fixed array field [T; N] */
                char elem[256];
                const char *semi = strchr(ft, ';');
                if (!semi) return false;
                snprintf(elem, sizeof elem, "%.*s", (int)(semi - ft - 1), ft + 1);
                if (!ffi_safe_rec(elem, false, depth + 1)) return false;
            } else if (!ffi_safe_rec(ft, false, depth + 1)) return false;
        }
        return true;
    }
    return false;
}
bool hg_ffi_safe_ty(const char *ty, bool is_return) {
    return ffi_safe_rec(ty, is_return, 0);
}
static bool is_ptr_ty(const char *ty) { return ty && ty[0] == '*'; }
static void unsafe_guard(Check *c, HgNode *n, const char *what, HgNode *decl) {
    if (c->unsafe_depth > 0) return;
    hg_diag_add_fix(c->diags, "E0701", n->span,
                    "把该操作放进 unsafe { ... } 块",
                    "%s只能在 unsafe 块内进行（SPEC §11）", what);
    if (decl)
        hg_diag_label_last(c->diags, decl->span, "声明在此处");
}
static void check_link_attr(HgDiags *diags, HgNode *holder) {
    HgNode *a = hg_node_attr(holder, "link");
    if (!a) return;
    const char *lib = hg_attr_arg(g_arena, a);
    if (!hg_link_lib_valid(lib))
        hg_diag_add(diags, "E0704", a->span,
                    "#[link] 库名不合法: '%s'（只允许字母数字 _ - .）",
                    lib ? lib : "");
}
static void check_ffi_signature(HgDiags *diags, HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_GENERIC)
            hg_diag_add(diags, "E0704", k->span,
                        "extern 函数 '%s' 不能有泛型参数", fn->name);
        if (k->kind == ND_PARAM) {
            if (k->name && strcmp(k->name, "...") == 0) {
                /* variadic: must be the last parameter */
                for (size_t j = i + 1; j < fn->kids.len; j++)
                    if (hg_node_kid(fn, j)->kind == ND_PARAM)
                        hg_diag_add(diags, "E0704", k->span,
                                    "... 必须是最后一个参数");
                continue;
            }
            if (k->name && strcmp(k->name, "self") == 0) {
                hg_diag_add(diags, "E0704", k->span,
                            "extern 函数 '%s' 不能有 self 接收者", fn->name);
                continue;
            }
            if (k->flags & (HG_FLAG_MUT | HG_FLAG_TAKE))
                hg_diag_add(diags, "E0704", k->span,
                            "extern 参数不能用 mut/take 约定；可变性用 *T 表达");
            const char *pty = k->kids.len
                ? hg_type_string(g_arena, hg_node_kid(k, 0)) : "?";
            if (!hg_ffi_safe_ty(pty, false))
                hg_diag_add(diags, "E0704", k->span,
                            "extern 参数类型 %s 不是 FFI 安全类型（SPEC §11）", pty);
        }
    }
    const char *rt = fn_return_ty(fn);
    if (!hg_ffi_safe_ty(rt, true))
        hg_diag_add(diags, "E0704", fn->span,
                    "extern 返回类型 %s 不是 FFI 安全类型（SPEC §11）", rt);
    check_link_attr(diags, fn);
}
static void check_w0702(HgDiags *diags, HgNode *fn) {
    if (!(fn->flags & HG_FLAG_UNSAFE)) return;
    if (fn->flags & HG_FLAG_EXTERN) return; /* C declarations need no doc */
    if (!fn->doc || !strstr(fn->doc, "# Safety"))
        hg_diag_add_fix(diags, "W0702", fn->span,
                        "添加 /// # Safety 文档小节说明调用方须保证的条件",
                        "unsafe fn '%s' 缺少 # Safety 文档（SPEC §11）", fn->name);
}

/* ---- S4: generics / trait helpers ---- */
static bool is_var_name(const char *ty) {
    return ty && ty[0] && !ty[1] && isupper((unsigned char)ty[0]) &&
           !hg_decl_lookup(ty) && !hg_is_prelude_type(ty);
}
static GenericVar *find_var(Check *c, const char *name) {
    for (int i = 0; i < c->nvars; i++)
        if (strcmp(c->vars[i].name, name) == 0) return &c->vars[i];
    return NULL;
}
static bool var_has_bound(Check *c, const char *var, const char *trait) {
    GenericVar *v = find_var(c, var);
    if (!v) return false;
    for (int i = 0; i < v->nbounds; i++)
        if (strcmp(v->bounds[i], trait) == 0) return true;
    return false;
}
/* substitute type variables (identifier tokens) via map name->type string */
static const char *subst_str(const char *ty, HgHash *map) {
    if (!ty || !map) return ty;
    void *direct = hg_hash_get(map, ty);
    if (direct) return direct;
    char buf[1024]; size_t j = 0;
    for (size_t i = 0; ty[i] && j + 1 < sizeof buf;) {
        if (isalpha((unsigned char)ty[i]) || ty[i] == '_') {
            char ident[128]; size_t k = 0;
            while ((isalnum((unsigned char)ty[i]) || ty[i] == '_') && k + 1 < sizeof ident)
                ident[k++] = ty[i++];
            ident[k] = 0;
            const char *rep = hg_hash_get(map, ident);
            const char *use = rep ? rep : ident;
            size_t n = strlen(use);
            if (j + n >= sizeof buf) break;
            memcpy(buf + j, use, n); j += n;
        } else {
            buf[j++] = ty[i++];
        }
    }
    buf[j] = 0;
    return hg_arena_strdup(g_arena, buf);
}
static int ty_arg_count(const char *ty) {
    char buf[256]; int n = 0;
    while (ty_arg_fwd(ty, n, buf, sizeof buf)) n++;
    return n;
}
static bool decl_derives(HgNode *decl, const char *trait) {
    if (!decl) return false;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind == ND_ATTR && k->name && strcmp(k->name, "derive") == 0 &&
            k->aux && strstr(k->aux, trait))
            return true;
    }
    return false;
}
static bool has_trait_rec(const char *trait, const char *ty, int depth);
static bool fields_have_trait(HgNode *decl, const char *trait, HgHash *subst, int depth) {
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind == ND_FIELD) {
            const char *ft = subst_str(hg_type_string(g_arena, hg_node_kid(k, 0)), subst);
            if (!has_trait_rec(trait, ft, depth + 1)) return false;
        } else if (k->kind == ND_VARIANT) {
            for (size_t j = 0; j < k->kids.len; j++) {
                HgNode *f = hg_node_kid(k, j);
                if (f->kind != ND_FIELD) continue;
                const char *ft = subst_str(hg_type_string(g_arena, hg_node_kid(f, 0)), subst);
                if (!has_trait_rec(trait, ft, depth + 1)) return false;
            }
        }
    }
    return true;
}
static HgHash *decl_subst(HgNode *decl, const char *ty) {
    HgHash *map = hg_hash_new();
    int ai = 0;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind != ND_GENERIC) continue;
        char arg[256];
        if (ty_arg_fwd(ty, ai, arg, sizeof arg))
            hg_hash_put(map, hg_arena_strdup(g_arena, k->name),
                        (void *)hg_arena_strdup(g_arena, arg));
        ai++;
    }
    return map;
}
static bool has_trait_rec(const char *trait, const char *ty, int depth) {
    if (!ty || depth > 16) return false;
    if (ty_unknown(ty)) return true;
    if (strncmp(ty, "dyn ", 4) == 0) return strcmp(ty + 4, trait) == 0;
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (hg_impl_lookup(trait, base)) return true;
    bool prim = hg_is_primitive(base) || strcmp(base, "Ordering") == 0;
    if (strncmp(ty, "fn(", 3) == 0)
        return strcmp(trait, "Clone") == 0 || strcmp(trait, "Send") == 0 ||
               strcmp(trait, "Sync") == 0;
    if (strcmp(base, "Boxed") == 0) {
        char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
        return has_trait_rec(trait, inner, depth + 1);
    }
    if (ty[0] == '(' && strcmp(ty, "()") != 0 &&
        (strcmp(trait, "Send") == 0 ||
                         strcmp(trait, "Sync") == 0 ||
                         strcmp(trait, "Eq") == 0 ||
                         strcmp(trait, "Debug") == 0 ||
                         strcmp(trait, "Ord") == 0 ||
                         strcmp(trait, "Hash") == 0 ||
                         strcmp(trait, "Clone") == 0)) {
        /* tuple: elementwise (codegen emits eq/cmp/hash/debug helpers
           per element; Map<K,V> eq calls the (K,V) tuple helper, so
           the tuple itself must satisfy Eq or that call is undeclared).
           Unit () excluded: it has no C representation or helper, so
           Result<(),E> keeps not satisfying Eq/Debug as before. */
        const char *q = ty + 1; int d = 0; const char *start = q;
        for (;; q++) {
            if (*q == '[' || *q == '(' || *q == '<') d++;
            else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                if (d == 0) {
                    char e[256]; snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                    return !e[0] || has_trait_rec(trait, e, depth + 1);
                }
                d--;
            } else if (*q == ',' && d == 0) {
                char e[256]; snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                if (e[0] && !has_trait_rec(trait, e, depth + 1)) return false;
                start = q + 1;
            }
        }
    }
    if (strcmp(trait, "Send") == 0 || strcmp(trait, "Sync") == 0) {
        bool send = strcmp(trait, "Send") == 0;
        if (strcmp(base, "Shared") == 0 || strcmp(base, "Weak") == 0 ||
            strcmp(base, "File") == 0 || strcmp(base, "BufWriter") == 0 ||
            strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
            strcmp(base, "RwWriteGuard") == 0 ||
            strcmp(base, "Span") == 0) return false; /* guards: unlock on locking task */
        if (!send && (strcmp(base, "Receiver") == 0 ||
                      strcmp(base, "JoinHandle") == 0 ||
                      strcmp(base, "Scope") == 0)) return false;
        if (strcmp(base, "SyncShared") == 0 || strcmp(base, "Mutex") == 0 ||
            strcmp(base, "RwLock") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            return has_trait_rec("Send", inner, depth + 1);
        }
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) return true;
        if (strcmp(base, "Sender") == 0 || strcmp(base, "Receiver") == 0 ||
            strcmp(base, "JoinHandle") == 0 || strcmp(base, "Scope") == 0 ||
            strcmp(base, "Channel") == 0) return true;
        if (prim || strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0 ||
            strcmp(base, "Chars") == 0) return true;
        if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
            strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0 ||
            strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
            for (int i = 0; i < ty_arg_count(ty); i++) {
                char a[256]; ty_arg_fwd(ty, i, a, sizeof a);
                if (!has_trait_rec(trait, a, depth + 1)) return false;
            }
            return true;
        }
        if (ty[0] == '(') {
            /* tuple: reuse field walk via a synthetic check on elements */
            const char *q = ty + 1; int d = 0; const char *start = q;
            if (*q == ')') return true;
            for (;; q++) {
                if (*q == '[' || *q == '(' || *q == '<') d++;
                else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                    if (d == 0) {
                        char e[256]; snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                        return has_trait_rec(trait, e, depth + 1);
                    }
                    d--;
                } else if (*q == ',' && d == 0) {
                    char e[256]; snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                    if (!has_trait_rec(trait, e, depth + 1)) return false;
                    start = q + 1;
                }
            }
        }
        HgNode *d = hg_decl_lookup(base);
        if (d && (d->kind == ND_STRUCT || d->kind == ND_ENUM)) {
            HgHash *m = decl_subst(d, ty);
            bool ok = fields_have_trait(d, trait, m, depth);
            hg_hash_free(m);
            return ok;
        }
        return false;
    }
    if (strcmp(trait, "Copy") == 0) return prim;
    if (strcmp(trait, "Clone") == 0) {
        if (strcmp(base, "File") == 0 || strcmp(base, "BufWriter") == 0 ||
            strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0 ||
            strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0 || strcmp(base, "MutexGuard") == 0 ||
            strcmp(base, "RwReadGuard") == 0 || strcmp(base, "RwWriteGuard") == 0 ||
            strcmp(base, "Receiver") == 0 ||
            strcmp(base, "JoinHandle") == 0 || strcmp(base, "Scope") == 0) return false;
        if (prim || strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0 ||
            strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
            strcmp(base, "Weak") == 0 || strcmp(base, "Sender") == 0 ||
            strcmp(base, "Span") == 0 || strcmp(base, "Chars") == 0) return true;
        if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
            strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0 ||
            strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
            for (int i = 0; i < ty_arg_count(ty); i++) {
                char a[256]; ty_arg_fwd(ty, i, a, sizeof a);
                if (!has_trait_rec(trait, a, depth + 1)) return false;
            }
            return true;
        }
        HgNode *d = hg_decl_lookup(base);
        if (d && (d->kind == ND_STRUCT || d->kind == ND_ENUM)) {
            HgHash *m = decl_subst(d, ty);
            bool ok = fields_have_trait(d, trait, m, depth);
            hg_hash_free(m);
            return ok;
        }
        return false;
    }
    if (strcmp(trait, "Eq") == 0 || strcmp(trait, "Debug") == 0) {
        if (prim || strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) return true;
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
            strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            return has_trait_rec(trait, inner, depth + 1);
        }
        if (strcmp(base, "Weak") == 0) return strcmp(trait, "Eq") == 0;
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) return strcmp(trait, "Eq") == 0;
        if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
            strcmp(base, "Set") == 0 || strcmp(base, "Option") == 0 ||
            strcmp(base, "Result") == 0) {
            for (int i = 0; i < ty_arg_count(ty); i++) {
                char a[256]; ty_arg_fwd(ty, i, a, sizeof a);
                if (!has_trait_rec(trait, a, depth + 1)) return false;
            }
            return true;
        }
        HgNode *d = hg_decl_lookup(base);
        if (d && (d->kind == ND_STRUCT || d->kind == ND_ENUM)) {
            HgHash *m = decl_subst(d, ty);
            bool ok = fields_have_trait(d, trait, m, depth);
            hg_hash_free(m);
            return ok;
        }
        return false;
    }
    if (strcmp(trait, "Ord") == 0) {
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            return has_trait_rec(trait, inner, depth + 1);
        }
        if (is_numeric(base) || strcmp(base, "char") == 0 || strcmp(base, "bool") == 0 ||
            strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0 ||
            strcmp(base, "Ordering") == 0) return true;
        HgNode *d = hg_decl_lookup(base);
        if (d && decl_derives(d, "Ord")) {
            HgHash *m = decl_subst(d, ty);
            bool ok = fields_have_trait(d, "Ord", m, depth);
            hg_hash_free(m);
            return ok;
        }
        return false;
    }
    if (strcmp(trait, "Hash") == 0) {
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            return has_trait_rec(trait, inner, depth + 1);
        }
        if (prim || strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) return true;
        HgNode *d = hg_decl_lookup(base);
        if (d && decl_derives(d, "Hash")) {
            HgHash *m = decl_subst(d, ty);
            bool ok = fields_have_trait(d, "Hash", m, depth);
            hg_hash_free(m);
            return ok;
        }
        return false;
    }
    if (strcmp(trait, "Display") == 0) {
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            return has_trait_rec(trait, inner, depth + 1);
        }
        if (strcmp(base, "SendError") == 0) {
            char inner[256] = "?"; ty_arg_fwd(ty, 0, inner, sizeof inner);
            return has_trait_rec(trait, inner, depth + 1);
        }
        return prim || strcmp(base, "String") == 0 ||
               strcmp(base, "PanicError") == 0;
    }
    if (strcmp(trait, "Iterator") == 0) {
        return strcmp(base, "Chars") == 0 || strcmp(base, "Range") == 0;
    }
    return false;
}
bool hg_type_has_trait(const char *trait, const char *ty) {
    return has_trait_rec(trait, ty, 0);
}
static bool check_has_trait(Check *c, HgNode *n, const char *trait, const char *ty) {
    bool ok;
    if (is_var_name(ty))
        ok = var_has_bound(c, ty, trait) || strcmp(trait, "Clone") == 0 ||
             strcmp(trait, "Send") == 0 || strcmp(trait, "Sync") == 0;
    else
        ok = has_trait_rec(trait, ty, 0);
    if (!ok)
        hg_diag_add_fix(c->diags, "E0206", n->span,
                        "为该类型添加 impl 或 derive",
                        "类型 %s 不满足约束 %s", ty, trait);
    return ok;
}
/* field type with generic substitution from receiver type */
static const char *field_ty_subst(const char *recv_ty, const char *field) {
    char base[128]; hg_type_base(recv_ty, base, sizeof base);
    const char *ft = field_ty(base, field);
    if (!ft) return NULL;
    HgNode *decl = hg_decl_lookup(base);
    if (!decl) return ft;
    HgHash *m = decl_subst(decl, recv_ty);
    const char *out = subst_str(ft, m);
    hg_hash_free(m);
    return out;
}
/* unify pattern type (may contain generic vars) with actual; bind into subst */
static void unify_ty(Check *c, HgNode *n, const char *pat, const char *actual, HgHash *subst) {
    (void)c; (void)n;
    if (!pat || !actual || ty_unknown(actual)) return;
    if (is_var_name(pat)) {
        if (!hg_hash_get(subst, pat))
            hg_hash_put(subst, hg_arena_strdup(g_arena, pat),
                        (void *)hg_arena_strdup(g_arena, actual));
        return;
    }
    if (strncmp(pat, "fn(", 3) == 0 && strncmp(actual, "fn(", 3) == 0) {
        char pp[8][256], ap[8][256], pr[256], ar[256];
        int pc[8], ac[8], np = 0, na2 = 0;
        if (parse_fn_ty(pat, pp, pc, &np, pr, sizeof pr) &&
            parse_fn_ty(actual, ap, ac, &na2, ar, sizeof ar)) {
            for (int i = 0; i < np && i < na2; i++)
                unify_ty(c, n, pp[i], ap[i], subst);
            unify_ty(c, n, pr, ar, subst);
        }
        return;
    }
    char pb[128], ab[128];
    hg_type_base(pat, pb, sizeof pb);
    hg_type_base(actual, ab, sizeof ab);
    if (strcmp(pb, ab) != 0) return;
    int na = ty_arg_count(pat);
    for (int i = 0; i < na; i++) {
        char pa[256], aa[256];
        if (ty_arg_fwd(pat, i, pa, sizeof pa) && ty_arg_fwd(actual, i, aa, sizeof aa))
            unify_ty(c, n, pa, aa, subst);
    }
}
/* encode subst as "T=i64;U=String" on call node aux for codegen dicts */
static void store_subst(HgNode *n, HgNode *decl, HgHash *subst) {
    char buf[1024] = "";
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind != ND_GENERIC) continue;
        const char *v = hg_hash_get(subst, k->name);
        if (!v) continue;
        if (*buf) strcat(buf, ";");
        strcat(buf, k->name); strcat(buf, "="); strcat(buf, v);
    }
    if (*buf) n->aux = hg_arena_strdup(g_arena, buf);
}
static void check_bounds(Check *c, HgNode *n, HgNode *decl, HgHash *subst) {
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *g = hg_node_kid(decl, i);
        if (g->kind != ND_GENERIC) continue;
        const char *actual = hg_hash_get(subst, g->name);
        if (!actual) continue;
        for (size_t j = 0; j < g->kids.len; j++) {
            HgNode *b = hg_node_kid(g, j);
            if (b->kind == ND_TYPE)
                check_has_trait(c, n, b->name, actual);
        }
    }
}

static const char *check_expr(Check *c, HgNode *n, const char *expected);
static void check_stmt(Check *c, HgNode *n);
static const char *check_block(Check *c, HgNode *block);

static void bind_pattern_ty(Check *c, HgNode *pat, const char *ty) {
    if (!pat || pat->kind != ND_PATTERN) return;
    const char *aux = pat->aux ? pat->aux : "";
    char base[128]; hg_type_base(ty ? ty : "?", base, sizeof base);
    if (strcmp(aux, "literal") == 0) { pat->ty = hg_arena_strdup(g_arena, ty ? ty : "?"); return; }
    if (strcmp(aux, "binding") == 0) { pat->ty = hg_arena_strdup(g_arena, ty ? ty : "?"); env_add(c, pat->name, ty ? ty : "?"); return; }
    if (strcmp(aux, "field") == 0) {
        const char *ft = field_ty_subst(ty ? ty : "?", pat->name);
        pat->ty = hg_arena_strdup(g_arena, ft ? ft : "?");
        if (pat->kids.len) bind_pattern_ty(c, hg_node_kid(pat, 0), ft ? ft : "?");
        else env_add(c, pat->name, ft ? ft : "?");
        return;
    }
    if (strcmp(aux, "tuple") == 0) {
        /* tuple type "(A,B)": split top-level */
        char elems[8][256]; int ne = 0;
        if (ty && ty[0] == '(') {
            const char *q = ty + 1; int depth = 0; const char *start = q;
            if (*q != ')') for (;; q++) {
                if (*q == '[' || *q == '(' || *q == '<') depth++;
                else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                    if (depth == 0) {
                        if (ne < 8) snprintf(elems[ne++], 256, "%.*s", (int)(q - start), start);
                        break;
                    }
                    depth--;
                } else if (*q == ',' && depth == 0) {
                    if (ne < 8) snprintf(elems[ne++], 256, "%.*s", (int)(q - start), start);
                    start = q + 1;
                }
            }
        }
        for (size_t i = 0; i < pat->kids.len; i++)
            bind_pattern_ty(c, hg_node_kid(pat, i), i < (size_t)ne ? elems[i] : "?");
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
                    HgNode *dcl = hg_decl_lookup(base);
                    if (dcl) {
                        HgHash *m = decl_subst(dcl, ty);
                        ft = subst_str(ft, m);
                        hg_hash_free(m);
                    }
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
    if (want && strncmp(want, "dyn ", 4) == 0 && got && strncmp(got, "dyn ", 4) != 0 &&
        !ty_unknown(got)) {
        check_has_trait(c, n, want + 4, got);
        return;
    }
    if (!ty_compat(want, got))
        hg_diag_add(c->diags, "E0200", n->span, "类型不匹配（%s）: 期望 %s，得到 %s", what, want, got);
}


/* Find trait method signature; Self substituted with self_ty.
   Returns return type or NULL. Param types (excl self) into params[]. */
static const char *trait_method_sig(const char *trait, const char *method,
                                    const char *self_ty,
                                    const char **params, int *nparams) {
    HgHash *m = hg_hash_new();
    hg_hash_put(m, hg_arena_strdup(g_arena, "Self"), (void *)self_ty);
    const char *ret = NULL;
    *nparams = 0;
    HgNode *decl = hg_decl_lookup(trait);
    if (decl && decl->kind == ND_TRAIT) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind != ND_FN || strcmp(k->name, method) != 0) continue;
            ret = subst_str(fn_return_ty(k), m);
            for (size_t j = 0; j < k->kids.len && *nparams < 8; j++) {
                HgNode *prm = hg_node_kid(k, j);
                if (prm->kind != ND_PARAM) continue;
                if (prm->name && strcmp(prm->name, "self") == 0) continue;
                params[(*nparams)++] = subst_str(
                    prm->kids.len ? hg_type_string(g_arena, hg_node_kid(prm, 0)) : "?", m);
            }
            break;
        }
    } else if (hg_is_core_trait(trait)) {
        int cnt = hg_core_trait_method_count(trait);
        for (int i = 0; i < cnt; i++) {
            const char *rt, *pts[3]; int np, conv;
            const char *name = hg_core_trait_method(trait, i, &rt, pts, &np, &conv);
            if (strcmp(name, method) != 0) continue;
            ret = subst_str(rt, m);
            for (int j = 0; j < np && *nparams < 8; j++)
                params[(*nparams)++] = subst_str(pts[j], m);
            break;
        }
    }
    hg_hash_free(m);
    return ret;
}

/* Check a call through a fn(...) type; returns the return type. */
static const char *check_fn_call(Check *c, HgNode *n, const char *fn_ty) {
    char params[8][256], ret[256];
    int convs[8], np = 0;
    if (!parse_fn_ty(fn_ty, params, convs, &np, ret, sizeof ret)) {
        for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
        return "?";
    }
    if (np != (int)n->kids.len - 1)
        hg_diag_add(c->diags, "E0200", n->span,
                    "闭包参数个数不匹配: 期望 %d 个，得到 %zu 个", np, n->kids.len - 1);
    for (int i = 0; i < np && i + 1 < (int)n->kids.len; i++) {
        const char *aty = check_expr(c, hg_node_kid(n, i + 1), params[i]);
        expect_compat(c, hg_node_kid(n, i + 1), params[i], aty, "闭包参数");
    }
    for (size_t i = (size_t)np + 1; i < n->kids.len; i++)
        check_expr(c, hg_node_kid(n, i), NULL);
    return hg_arena_strdup(g_arena, ret);
}

static const char *check_call(Check *c, HgNode *n, const char *expected) {
    HgNode *callee = hg_node_kid(n, 0);
    /* mem.alloc<T>(n) -> *T (unsafe, SPEC §11) */
    if (callee->kind == ND_FIELD_ACCESS && callee->kids.len > 1) {
        HgNode *o0 = hg_node_kid(callee, 0);
        if (o0->kind == ND_PATH && strcmp(o0->name, "mem") == 0 &&
            strcmp(callee->name, "alloc") == 0 && !env_get(c, "mem")) {
            unsafe_guard(c, n, "mem.alloc", NULL);
            HgNode *ta = hg_node_kid(callee, 1);
            const char *elem = ta->kind == ND_TYPE
                ? hg_type_string(g_arena, ta) : "?";
            for (size_t i = 1; i < n->kids.len; i++)
                check_expr(c, hg_node_kid(n, i), "usize");
            char buf[300]; snprintf(buf, sizeof buf, "*%s", elem);
            return hg_arena_strdup(g_arena, buf);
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
                ? hg_type_string(g_arena, ta) : "?";
            for (size_t i = 1; i < n->kids.len; i++)
                check_expr(c, hg_node_kid(n, i), "usize");
            char buf[512];
            snprintf(buf, sizeof buf, "(Sender<%s>,Receiver<%s>)", elem, elem);
            return hg_arena_strdup(g_arena, buf);
        }
    }
    /* method call */
    if (callee->kind == ND_FIELD_ACCESS) {
        /* chan.select([rx...]) -> Option<(i64,T)> (SPEC S9.4; stage1
           parity, M3-b: seed frontend learns the chan module) */
        HgNode *cobj = hg_node_kid(callee, 0);
        if (cobj->kind == ND_PATH && strcmp(cobj->name, "chan") == 0 &&
            !env_get(c, "chan") && strcmp(callee->name, "select") == 0 &&
            n->kids.len > 1) {
            const char *aty = check_expr(c, hg_node_kid(n, 1), NULL);
            char elem[256] = "?";
            ty_arg_fwd(aty, 0, elem, sizeof elem); /* Receiver<T> */
            char inner[256] = "?";
            ty_arg_fwd(elem, 0, inner, sizeof inner);
            char buf[600];
            snprintf(buf, sizeof buf, "Option<(i64,%s)>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        const char *recv_ty = check_expr(c, hg_node_kid(callee, 0), NULL);
        const char *method = callee->name;
        char base[128]; hg_type_base(recv_ty, base, sizeof base);
        /* module function: io.println, fs.read_to_string, Shared.new, String.from_char,
           Channel.bounded, task.scope, BufWriter.new ... */
        HgNode *obj = hg_node_kid(callee, 0);
        bool is_module = obj->kind == ND_PATH && !env_get(c, obj->name) &&
                         (strcmp(obj->name, "mem") == 0 ||
                          hg_hash_get(g_imports, obj->name) || hg_is_prelude_type(obj->name) ||
                          (hg_decl_lookup(obj->name) &&
                           (hg_decl_lookup(obj->name)->kind == ND_STRUCT ||
                            hg_decl_lookup(obj->name)->kind == ND_ENUM)));
        /* S6 special forms needing expected closure types before arg check */
        if (is_module && strcmp(obj->name, "task") == 0 &&
            (strcmp(method, "spawn") == 0 || strcmp(method, "scope") == 0) &&
            n->kids.len > 1) {
            bool is_scope = strcmp(method, "scope") == 0;
            const char *cty = check_expr(c, hg_node_kid(n, 1),
                                         is_scope ? "fn(Scope)->?" : "fn()->?");
            char params[8][256], ret[256]; int convs[8], np = 0;
            parse_fn_ty(cty, params, convs, &np, ret, sizeof ret);
            if (is_scope) return hg_arena_strdup(g_arena, ret);
            char buf[300];
            snprintf(buf, sizeof buf, "JoinHandle<%s>", ret);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Scope") == 0 && strcmp(method, "spawn") == 0 &&
            n->kids.len > 1) {
            const char *cty = check_expr(c, hg_node_kid(n, 1), "fn()->?");
            char params[8][256], ret[256]; int convs[8], np = 0;
            parse_fn_ty(cty, params, convs, &np, ret, sizeof ret);
            char buf[300];
            snprintf(buf, sizeof buf, "JoinHandle<%s>", ret);
            return hg_arena_strdup(g_arena, buf);
        }
        {
            /* Scoped lock APIs (SPEC §9.3): Mutex.with_lock,
               RwLock.with_read/with_write, guard.with, and the
               SyncShared<Mutex/RwLock> forms. Closure param is mut T
               for exclusive access, T (borrow) for shared read. */
            const char *lock_inner = NULL;
            bool lock_mut = true;
            char inner1[256] = "?", inner2[256] = "?";
            const char *eff_base = base;
            const char *eff_ty = recv_ty;
            if (strcmp(base, "SyncShared") == 0) {
                ty_arg_fwd(recv_ty, 0, inner1, sizeof inner1);
                char ib[128]; hg_type_base(inner1, ib, sizeof ib);
                if (strcmp(ib, "Mutex") == 0 || strcmp(ib, "RwLock") == 0) {
                    eff_base = hg_arena_strdup(g_arena, ib);
                    eff_ty = inner1;
                }
            }
            if (strcmp(eff_base, "Mutex") == 0 && strcmp(method, "with_lock") == 0) {
                ty_arg_fwd(eff_ty, 0, inner2, sizeof inner2);
                lock_inner = inner2;
            } else if (strcmp(eff_base, "RwLock") == 0 &&
                       (strcmp(method, "with_read") == 0 ||
                        strcmp(method, "with_write") == 0)) {
                ty_arg_fwd(eff_ty, 0, inner2, sizeof inner2);
                lock_inner = inner2;
                lock_mut = strcmp(method, "with_write") == 0;
            } else if ((strcmp(base, "MutexGuard") == 0 ||
                        strcmp(base, "RwWriteGuard") == 0 ||
                        strcmp(base, "RwReadGuard") == 0) &&
                       strcmp(method, "with") == 0) {
                ty_arg_fwd(recv_ty, 0, inner2, sizeof inner2);
                lock_inner = inner2;
                lock_mut = strcmp(base, "RwReadGuard") != 0;
            }
            if (lock_inner && n->kids.len > 1) {
                char exp[320];
                snprintf(exp, sizeof exp, lock_mut ? "fn(mut %s)->?" : "fn(%s)->?",
                         lock_inner);
                const char *cty = check_expr(c, hg_node_kid(n, 1), exp);
                char params[8][256], ret[256]; int convs[8], np = 0;
                parse_fn_ty(cty, params, convs, &np, ret, sizeof ret);
                return hg_arena_strdup(g_arena, ret);
            }
        }
        if (!is_module) {
            /* closure stored in a field: h.f(args) */
            const char *eff_recv = recv_ty;
            char eff_buf[256];
            if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
                ty_arg_fwd(recv_ty, 0, eff_buf, sizeof eff_buf);
                eff_recv = eff_buf;
            }
            const char *ft = field_ty_subst(eff_recv, method);
            if (ft && strncmp(ft, "fn(", 3) == 0)
                return check_fn_call(c, n, ft);
        }
        /* std.time/process: expected arg types for literals (SPEC §12.3) */
        if (is_module && strcmp(obj->name, "process") == 0 &&
            strcmp(method, "run") == 0 && n->kids.len > 2) {
            check_expr(c, hg_node_kid(n, 1), "String");
            check_expr(c, hg_node_kid(n, 2), "List<String>");
            return "Result<Output,io.Error>";
        }
        if (is_module && strcmp(obj->name, "time") == 0 &&
            strcmp(method, "sleep") == 0 && n->kids.len > 1) {
            check_expr(c, hg_node_kid(n, 1), "Duration");
            return "()";
        }
        /* Option/Result.map: closure param type from receiver (SPEC §12.3) */
        if ((strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) &&
            strcmp(method, "map") == 0 && n->kids.len > 1) {
            char inner[256] = "?", err[256] = "?";
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            ty_arg_fwd(recv_ty, 1, err, sizeof err);
            char exp[320]; snprintf(exp, sizeof exp, "fn(%s)->?", inner);
            const char *cty = check_expr(c, hg_node_kid(n, 1), exp);
            char params[8][256], ret[256]; int convs[8], np = 0;
            if (!parse_fn_ty(cty, params, convs, &np, ret, sizeof ret))
                snprintf(ret, sizeof ret, "?");
            char buf[600];
            if (strcmp(base, "Option") == 0)
                snprintf(buf, sizeof buf, "Option<%s>", ret);
            else
                snprintf(buf, sizeof buf, "Result<%s,%s>", ret, err);
            return hg_arena_strdup(g_arena, buf);
        }
        const char *arg_tys[16]; int nargs = 0;
        for (size_t i = 1; i < n->kids.len && nargs < 16; i++)
            arg_tys[nargs++] = check_expr(c, hg_node_kid(n, i), NULL);
        if (is_module) {
            if (strcmp(obj->name, "io") == 0) {
                if (strcmp(method, "read_line") == 0) return "Result<String,io.Error>";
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
                    snprintf(buf, sizeof buf, "%s<%s>", obj->name, nargs ? arg_tys[0] : "?");
                    return hg_arena_strdup(g_arena, buf);
                }
                if (strcmp(obj->name, "Mutex") == 0 || strcmp(obj->name, "RwLock") == 0) {
                    char buf[300];
                    snprintf(buf, sizeof buf, "%s<%s>", obj->name,
                             nargs ? arg_tys[0] : "?");
                    return hg_arena_strdup(g_arena, buf);
                }
                if (strcmp(obj->name, "AtomicI64") == 0 ||
                    strcmp(obj->name, "AtomicU64") == 0 ||
                    strcmp(obj->name, "AtomicBool") == 0) {
                    const char *want = strcmp(obj->name, "AtomicI64") == 0 ? "i64"
                        : strcmp(obj->name, "AtomicU64") == 0 ? "u64" : "bool";
                    if (nargs && !ty_unknown(arg_tys[0]) &&
                        hg_node_kid(n, 1)->kind != ND_INT)
                        expect_compat(c, hg_node_kid(n, 1), want, arg_tys[0],
                                      "Atomic 初值");
                    return obj->name;
                }
                if (strcmp(obj->name, "BufWriter") == 0) return "BufWriter";
                if (strcmp(obj->name, "List") == 0 ||
                    strcmp(obj->name, "Map") == 0 ||
                    strcmp(obj->name, "Set") == 0) {
                    /* element types from the expected annotation
                       (var xs: List<i64> = List.new()); without one the
                       type stays List<?> etc. and later push/insert
                       cannot refine it (documented, STD-AUDIT) */
                    if (expected) {
                        char eb[128]; hg_type_base(expected, eb, sizeof eb);
                        if (strcmp(eb, obj->name) == 0)
                            return hg_arena_strdup(g_arena, expected);
                    }
                    return strcmp(obj->name, "Map") == 0 ? "Map<?,?>"
                         : strcmp(obj->name, "Set") == 0 ? "Set<?>" : "List<?>";
                }
                HgNode *m = hg_method_lookup(obj->name, "new");
                if (m) return fn_return_ty(m);
                return obj->name;
            }
            if (strcmp(obj->name, "String") == 0 && strcmp(method, "from_char") == 0) return "String";
            if (strcmp(obj->name, "Channel") == 0) {
                const char *elem = "?";
                if (obj->kids.len && hg_node_kid(obj, 0)->kind == ND_TYPE)
                    elem = hg_type_string(g_arena, hg_node_kid(obj, 0));
                char buf[512];
                snprintf(buf, sizeof buf, "(Sender<%s>,Receiver<%s>)", elem, elem);
                return hg_arena_strdup(g_arena, buf);
            }
            if (strcmp(obj->name, "fs") == 0) {
                if (strcmp(method, "read_to_string") == 0) return "Result<String,io.Error>";
                if (strcmp(method, "write_string") == 0) return "Result<(),io.Error>";
                if (strcmp(method, "exists") == 0) return "bool";
                return "Result<?,io.Error>";
            }
            if (strcmp(obj->name, "String") == 0 && strcmp(method, "new") == 0) return "String";
            if (strcmp(obj->name, "List") == 0 && strcmp(method, "new") == 0)
                return nargs ? arg_tys[0] : "List<?>";
            if (strcmp(obj->name, "task") == 0) return "()";
            if (strcmp(obj->name, "time") == 0) {
                if (strcmp(method, "now") == 0) return "Instant";
                if (strcmp(method, "sleep") == 0) return "()";
            }
            if (strcmp(obj->name, "process") == 0) {
                if (strcmp(method, "args") == 0) return "List<String>";
                if (strcmp(method, "exit") == 0) return "!";
                if (strcmp(method, "run") == 0) return "Result<Output,io.Error>";
            }
            if (strcmp(obj->name, "mem") == 0) {
                if (strcmp(method, "free") == 0) {
                    unsafe_guard(c, n, "mem.free", NULL);
                    if (nargs && !is_ptr_ty(arg_tys[0]) && !ty_unknown(arg_tys[0]))
                        hg_diag_add(c->diags, "E0200", n->span,
                                    "mem.free 期望裸指针，得到 %s", arg_tys[0]);
                    return "()";
                }
                if (strcmp(method, "alloc") == 0) {
                    unsafe_guard(c, n, "mem.alloc", NULL);
                    hg_diag_add(c->diags, "E0200", n->span,
                                "mem.alloc 需要显式元素类型: mem.alloc<T](n)");
                    return "*()";
                }
                hg_diag_add(c->diags, "E0200", n->span, "mem 没有成员 %s", method);
                return "?";
            }
            if (strcmp(obj->name, "CString") == 0 &&
                strcmp(method, "from_string") == 0)
                return "Option<CString>";
            if (strcmp(obj->name, "CStr") == 0 &&
                strcmp(method, "from_ptr") == 0) {
                unsafe_guard(c, n, "CStr.from_ptr", NULL);
                if (nargs && strcmp(arg_tys[0], "*u8") != 0 && !ty_unknown(arg_tys[0]))
                    hg_diag_add(c->diags, "E0200", n->span,
                                "CStr.from_ptr 期望 *u8，得到 %s", arg_tys[0]);
                return "CStr";
            }
            if (strcmp(obj->name, "CBox") == 0 &&
                strcmp(method, "from_ptr") == 0) {
                unsafe_guard(c, n, "CBox.from_ptr", NULL);
                char buf[300];
                snprintf(buf, sizeof buf, "CBox<%s>",
                         nargs && is_ptr_ty(arg_tys[0]) ? arg_tys[0] + 1 : "?");
                return hg_arena_strdup(g_arena, buf);
            }
            {
                /* associated function Type.method(...) from user impl */
                HgNode *m = hg_method_lookup(obj->name, method);
                if (m) {
                    if (m->flags & HG_FLAG_UNSAFE)
                        unsafe_guard(c, n, "unsafe fn 调用", m);
                    return fn_return_ty(m);
                }
            }
            return "?";
        }
        /* nested module type path: fs.File.create(...) (obj is path "fs.File") */
        if (obj->kind == ND_PATH && strchr(obj->name, '.')) {
            const char *type = strrchr(obj->name, '.') + 1;
            HgNode *mm = hg_method_lookup(type, method);
            if (mm) return fn_return_ty(mm);
            if (strcmp(type, "File") == 0)
                return "Result<File,io.Error>";
        }
        /* generic variable receiver: dispatch via bound trait */
        if (is_var_name(recv_ty)) {
            GenericVar *v = find_var(c, recv_ty);
            if (strcmp(method, "clone") == 0 || strcmp(method, "copy") == 0)
                return recv_ty;
            if (v) {
                for (int bi = 0; bi < v->nbounds; bi++) {
                    const char *params[8]; int np = 0;
                    const char *rt = trait_method_sig(v->bounds[bi], method, recv_ty, params, &np);
                    if (!rt) continue;
                    for (int ai = 0; ai < np && ai < nargs; ai++)
                        expect_compat(c, hg_node_kid(n, ai + 1), params[ai], arg_tys[ai], "参数");
                    /* record bound trait for codegen dict selection */
                    char buf[128];
                    snprintf(buf, sizeof buf, "bound=%s", v->bounds[bi]);
                    n->aux = hg_arena_strdup(g_arena, buf);
                    return rt;
                }
            }
            hg_diag_add(c->diags, "E0206", n->span,
                        "类型参数 %s 的约束不提供方法 %s", recv_ty, method);
            return "?";
        }
        /* dyn receiver: dispatch via trait */
        if (strncmp(recv_ty, "dyn ", 4) == 0) {
            const char *params[8]; int np = 0;
            const char *rt = trait_method_sig(recv_ty + 4, method, recv_ty, params, &np);
            if (!rt) {
                hg_diag_add(c->diags, "E0206", n->span,
                            "trait %s 不提供方法 %s", recv_ty + 4, method);
                return "?";
            }
            for (int ai = 0; ai < np && ai < nargs; ai++)
                expect_compat(c, hg_node_kid(n, ai + 1), params[ai], arg_tys[ai], "参数");
            return rt;
        }
        /* Shared/SyncShared: methods of the inner type are direct (SPEC §6.6) */
        if ((strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) &&
            !hg_method_lookup(base, method) &&
            strcmp(method, "get") != 0 && strcmp(method, "downgrade") != 0 &&
            strcmp(method, "clone") != 0 && strcmp(method, "copy") != 0 &&
            strcmp(method, "with_lock") != 0) {
            char inner[256];
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) {
                recv_ty = hg_arena_strdup(g_arena, inner);
                hg_type_base(recv_ty, base, sizeof base);
            }
        }
        /* user method (inherent or trait impl), with impl/fn generic subst */
        HgNode *m = hg_method_lookup(base, method);
        if (m) {
            if (m->flags & HG_FLAG_UNSAFE)
                unsafe_guard(c, n, "unsafe fn 调用", m);
            HgHash *subst = hg_hash_new();
            char key[256]; snprintf(key, sizeof key, "%s.%s", base, method);
            HgNode *impl = g_method_impl ? hg_hash_get(g_method_impl, key) : NULL;
            if (impl) {
                /* bind impl generics from receiver type args via target type */
                for (size_t i = 0; i < impl->kids.len; i++) {
                    HgNode *k = hg_node_kid(impl, i);
                    if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                        unify_ty(c, n, hg_type_string(g_arena, k), recv_ty, subst);
                }
            }
            /* bind method's own generics from args */
            {
                int ai = 0;
                for (size_t i = 0; i < m->kids.len; i++) {
                    HgNode *k = hg_node_kid(m, i);
                    if (k->kind != ND_PARAM) continue;
                    if (k->name && strcmp(k->name, "self") == 0) continue;
                    if (ai < nargs && k->kids.len)
                        unify_ty(c, n, hg_type_string(g_arena, hg_node_kid(k, 0)),
                                 arg_tys[ai], subst);
                    ai++;
                }
            }
            int ai = 0;
            for (size_t i = 0; i < m->kids.len; i++) {
                HgNode *k = hg_node_kid(m, i);
                if (k->kind != ND_PARAM) continue;
                if (k->name && strcmp(k->name, "self") == 0) continue;
                if (ai < nargs && k->kids.len)
                    expect_compat(c, hg_node_kid(n, ai + 1),
                                  subst_str(hg_type_string(g_arena, hg_node_kid(k, 0)), subst),
                                  arg_tys[ai], "参数");
                ai++;
            }
            if (impl) check_bounds(c, n, impl, subst);
            check_bounds(c, n, m, subst);
            if (impl) store_subst(n, impl, subst);
            const char *rt = subst_str(fn_return_ty(m), subst);
            if (strcmp(rt, "Self") == 0) rt = recv_ty;
            hg_hash_free(subst);
            return rt;
        }
        /* builtin methods */
        char inner[256];
        if (strcmp(method, "len") == 0 || strcmp(method, "is_empty") == 0)
            return strcmp(method, "len") == 0 ? "usize" : "bool";
        if (strcmp(method, "parse_f64") == 0) return "Option<f64>";
        if (strcmp(method, "unwrap") == 0) {
            if (strcmp(base, "Option") != 0 && strcmp(base, "Result") != 0 &&
                !ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "unwrap 只适用于 Option/Result，得到 %s", recv_ty);
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) return hg_arena_strdup(g_arena, inner);
            return "?";
        }
        if (strcmp(method, "is_digit") == 0 || strcmp(method, "is_alphabetic") == 0) {
            if (strcmp(recv_ty, "char") != 0 && !ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "%s 只适用于 char，得到 %s", method, recv_ty);
            return "bool";
        }
        if (strcmp(method, "is_some") == 0 || strcmp(method, "contains") == 0) return "bool";
        if (strcmp(method, "to_digit") == 0) {
            if (strcmp(recv_ty, "char") != 0 && !ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "to_digit 只适用于 char，得到 %s", recv_ty);
            return "i64";
        }
        if (strcmp(method, "cmp") == 0) {
            check_has_trait(c, n, "Ord", recv_ty);
            return "Ordering";
        }
        if (strcmp(method, "eq") == 0) {
            check_has_trait(c, n, "Eq", recv_ty);
            return "bool";
        }
        if (strcmp(method, "hash") == 0) {
            check_has_trait(c, n, "Hash", recv_ty);
            return "u64";
        }
        if ((strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) &&
            strcmp(method, "get") == 0) {
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner))
                return hg_arena_strdup(g_arena, inner);
            return "?";
        }
        if ((strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) &&
            strcmp(method, "downgrade") == 0) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[300]; snprintf(buf, sizeof buf, "Weak<%s>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Weak") == 0 && strcmp(method, "upgrade") == 0) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[300]; snprintf(buf, sizeof buf, "Option<Shared<%s>>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Sender") == 0 &&
            (strcmp(method, "send") == 0 || strcmp(method, "try_send") == 0)) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            if (nargs) expect_compat(c, hg_node_kid(n, 1), inner, arg_tys[0], "send 值");
            char buf[320];
            snprintf(buf, sizeof buf, "Result<(),SendError<%s>>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Receiver") == 0 && strcmp(method, "recv") == 0) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[300]; snprintf(buf, sizeof buf, "Option<%s>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Receiver") == 0 && strcmp(method, "try_recv") == 0) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[320]; snprintf(buf, sizeof buf, "Result<Option<%s>,()>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "JoinHandle") == 0 && strcmp(method, "join") == 0) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[320];
            snprintf(buf, sizeof buf, "Result<%s,PanicError>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        /* SPEC §9.3: lock guards + atomics. Receiver may arrive via
           Shared/SyncShared inner forwarding above (base is inner). */
        if (strcmp(base, "Mutex") == 0 && strcmp(method, "lock") == 0) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[300]; snprintf(buf, sizeof buf, "MutexGuard<%s>", inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "RwLock") == 0 &&
            (strcmp(method, "read") == 0 || strcmp(method, "write") == 0)) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            char buf[300];
            snprintf(buf, sizeof buf, "%s<%s>",
                     strcmp(method, "read") == 0 ? "RwReadGuard" : "RwWriteGuard",
                     inner);
            return hg_arena_strdup(g_arena, buf);
        }
        if ((strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
             strcmp(base, "RwWriteGuard") == 0) &&
            (strcmp(method, "get") == 0 || strcmp(method, "set") == 0 ||
             strcmp(method, "drop") == 0)) {
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            if (strcmp(method, "drop") == 0) return "()";
            if (strcmp(method, "get") == 0)
                return hg_arena_strdup(g_arena, inner);
            if (strcmp(base, "RwReadGuard") == 0)
                hg_diag_add(c->diags, "E0200", n->span,
                            "RwReadGuard 只读，不能 set；改用 write() 守卫");
            else if (nargs && hg_node_kid(n, 1)->kind != ND_INT)
                expect_compat(c, hg_node_kid(n, 1), inner, arg_tys[0], "guard.set 值");
            return "()";
        }
        if (strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
            strcmp(base, "AtomicBool") == 0) {
            const char *vt = strcmp(base, "AtomicI64") == 0 ? "i64"
                : strcmp(base, "AtomicU64") == 0 ? "u64" : "bool";
            bool is_bool = strcmp(vt, "bool") == 0;
            for (int ai = 0; ai < nargs; ai++)
                if (hg_node_kid(n, ai + 1)->kind != ND_INT)
                    expect_compat(c, hg_node_kid(n, ai + 1), vt, arg_tys[ai],
                                  "Atomic 参数");
            if (strcmp(method, "load") == 0 || strcmp(method, "swap") == 0)
                return vt;
            if (strcmp(method, "store") == 0) return "()";
            if (strcmp(method, "compare_exchange") == 0) {
                char buf[128];
                snprintf(buf, sizeof buf, "Result<%s,%s>", vt, vt);
                return hg_arena_strdup(g_arena, buf);
            }
            if (strcmp(method, "fetch_add") == 0 || strcmp(method, "fetch_sub") == 0) {
                if (is_bool)
                    hg_diag_add(c->diags, "E0200", n->span,
                                "AtomicBool 没有 %s；用 fetch_and/or/xor", method);
                return vt;
            }
            if (strcmp(method, "fetch_and") == 0 || strcmp(method, "fetch_or") == 0 ||
                strcmp(method, "fetch_xor") == 0) {
                if (!is_bool)
                    hg_diag_add(c->diags, "E0200", n->span,
                                "%s 只适用于 AtomicBool", method);
                return vt;
            }
            hg_diag_add(c->diags, "E0200", n->span, "%s 没有方法 %s", base, method);
            return "?";
        }
        if ((strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) &&
            strcmp(method, "map") == 0) {
            /* closure arg was checked without expected type above;
               its fn type carries param/return (SPEC §12.3) */
            char inner[256] = "?", err[256] = "?";
            ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
            ty_arg_fwd(recv_ty, 1, err, sizeof err);
            const char *fty = nargs ? arg_tys[0] : "?";
            char params[8][256], ret[256]; int convs[8], np = 0;
            if (!parse_fn_ty(fty, params, convs, &np, ret, sizeof ret))
                snprintf(ret, sizeof ret, "?");
            char buf[600];
            if (strcmp(base, "Option") == 0)
                snprintf(buf, sizeof buf, "Option<%s>", ret);
            else
                snprintf(buf, sizeof buf, "Result<%s,%s>", ret, err);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Map") == 0 &&
            (strcmp(method, "get") == 0 || strcmp(method, "insert") == 0 ||
             strcmp(method, "remove") == 0 || strcmp(method, "contains") == 0)) {
            char k[256] = "?", v[256] = "?";
            ty_arg_fwd(recv_ty, 0, k, sizeof k);
            ty_arg_fwd(recv_ty, 1, v, sizeof v);
            if (nargs && hg_node_kid(n, 1)->kind != ND_INT)
                expect_compat(c, hg_node_kid(n, 1), k, arg_tys[0], "Map 键");
            if (strcmp(method, "contains") == 0) return "bool";
            if (strcmp(method, "insert") == 0 && nargs > 1 &&
                hg_node_kid(n, 2)->kind != ND_INT)
                expect_compat(c, hg_node_kid(n, 2), v, arg_tys[1], "Map 值");
            char buf[300]; snprintf(buf, sizeof buf, "Option<%s>", v);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(base, "Set") == 0 &&
            (strcmp(method, "insert") == 0 || strcmp(method, "remove") == 0 ||
             strcmp(method, "contains") == 0)) {
            char k[256] = "?";
            ty_arg_fwd(recv_ty, 0, k, sizeof k);
            if (nargs && hg_node_kid(n, 1)->kind != ND_INT)
                expect_compat(c, hg_node_kid(n, 1), k, arg_tys[0], "Set 元素");
            return "bool"; /* insert/remove: true if the set changed */
        }
        if (strcmp(base, "Chars") == 0 && strcmp(method, "next") == 0)
            return "Option<char>";
        if (strcmp(method, "get") == 0) {
            if (strcmp(base, "CBox") == 0) {
                unsafe_guard(c, n, "CBox.get", NULL);
                if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner))
                    return hg_arena_strdup(g_arena, inner);
                return "?";
            }
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) {
                char buf[300]; snprintf(buf, sizeof buf, "Option<%s>", inner);
                return hg_arena_strdup(g_arena, buf);
            }
            return "Option<?>";
        }
        if (strcmp(method, "get_unchecked") == 0) {
            unsafe_guard(c, n, "get_unchecked", NULL);
            if (strcmp(base, "List") != 0 && strcmp(base, "Span") != 0 &&
                !ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "get_unchecked 只适用于 List/Span，得到 %s", recv_ty);
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner))
                return hg_arena_strdup(g_arena, inner);
            return "?";
        }
        if (strcmp(method, "as_ptr") == 0) {
            if (strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0)
                return "*u8";
            if (strcmp(base, "CBox") == 0) {
                char buf[300];
                ty_arg_fwd(recv_ty, 0, inner, sizeof inner);
                snprintf(buf, sizeof buf, "*%s", inner);
                return hg_arena_strdup(g_arena, buf);
            }
            if (!ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "as_ptr 只适用于 CString/CStr/CBox，得到 %s", recv_ty);
            return "*()";
        }
        if (strcmp(method, "to_string") == 0 &&
            (strcmp(base, "CString") == 0 || strcmp(base, "CStr") == 0))
            return "String";
        if (strcmp(method, "span") == 0) {
            if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0)
                return "Span<u8>";
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) {
                char buf[300]; snprintf(buf, sizeof buf, "Span<%s>", inner);
                return hg_arena_strdup(g_arena, buf);
            }
            return "Span<?>";
        }
        if (strcmp(method, "chars") == 0) {
            if (strcmp(base, "String") != 0 && strcmp(base, "Bytes") != 0 &&
                !ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "chars() 只适用于 String，得到 %s", recv_ty);
            return "Chars";
        }
        if (strcmp(method, "as_bytes") == 0) return "Bytes";
        if (strcmp(method, "as_string") == 0) return "String";
        if (strcmp(method, "slice") == 0) return recv_ty;
        if (strcmp(method, "is_none") == 0 || strcmp(method, "is_err") == 0 ||
            strcmp(method, "is_some") == 0 || strcmp(method, "is_ok") == 0)
            return "bool";
        if (strcmp(method, "expect") == 0) {
            if (ty_arg_fwd(recv_ty, 0, inner, sizeof inner)) return hg_arena_strdup(g_arena, inner);
            return "?";
        }
        if (strcmp(method, "read_to_string") == 0) return "Result<String,io.Error>";
        if (strcmp(method, "write") == 0) return "Result<usize,io.Error>";
        if (strcmp(method, "write_line") == 0) return "Result<(),io.Error>";
        if (strcmp(method, "collect") == 0) {
            const char *item = iterator_item_ty(recv_ty);
            if (!item && !ty_unknown(recv_ty))
                hg_diag_add(c->diags, "E0200", n->span,
                            "collect() 需要 Iterator 实现，得到 %s", recv_ty);
            char buf[300];
            snprintf(buf, sizeof buf, "List<%s>", item ? item : "?");
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(method, "copy") == 0) return recv_ty;
        if (strcmp(method, "clone") == 0) return recv_ty;
        if (strcmp(method, "recv") == 0) return "Option<?>";
        if (strcmp(method, "send") == 0) return "Result<(),SendError>";
        if (strcmp(method, "flush") == 0 || strcmp(method, "write_line") == 0 ||
            strcmp(method, "sync") == 0 || strcmp(method, "close") == 0)
            return "Result<(),io.Error>";
        if (strcmp(method, "sort") == 0) {
            char elem[256] = "?";
            ty_arg_fwd(recv_ty, 0, elem, sizeof elem);
            check_has_trait(c, n, "Ord", elem);
            return "()";
        }
        if (strcmp(base, "Formatter") == 0 &&
            (strcmp(method, "write_str") == 0 || strcmp(method, "write_char") == 0))
            return "()";
        if (strcmp(method, "push") == 0 || strcmp(method, "push_str") == 0 ||
            strcmp(method, "push_char") == 0 ||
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
            HgHash *subst = hg_hash_new();
            HgNode *var = decl && decl->kind == ND_ENUM ? variant_decl(root, last + 1) : NULL;
            for (size_t i = 1; i < n->kids.len; i++) {
                const char *aty = check_expr(c, hg_node_kid(n, i), NULL);
                if (var && i - 1 < var->kids.len) {
                    HgNode *f = hg_node_kid(var, i - 1);
                    if (f->kind == ND_FIELD)
                        unify_ty(c, n, hg_type_string(g_arena, hg_node_kid(f, 0)), aty, subst);
                }
            }
            const char *rt = "?";
            if (decl && decl->kind == ND_ENUM) {
                char buf[512]; snprintf(buf, sizeof buf, "%s", root);
                bool first = true;
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *g = hg_node_kid(decl, j);
                    if (g->kind != ND_GENERIC) continue;
                    const char *v = hg_hash_get(subst, g->name);
                    strcat(buf, first ? "<" : ",");
                    strcat(buf, v ? v : "?");
                    first = false;
                }
                if (!first) strcat(buf, ">");
                rt = hg_arena_strdup(g_arena, buf);
            }
            hg_hash_free(subst);
            return rt;
        }
        if (strcmp(path, "Some") == 0) {
            const char *a = n->kids.len > 1 ? check_expr(c, hg_node_kid(n, 1), NULL) : "?";
            char buf[300]; snprintf(buf, sizeof buf, "Option<%s>", a);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(path, "Ok") == 0) {
            const char *a = n->kids.len > 1 ? check_expr(c, hg_node_kid(n, 1), NULL) : "()";
            char buf[300]; snprintf(buf, sizeof buf, "Result<%s,?>", a);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strcmp(path, "Err") == 0) {
            const char *a = n->kids.len > 1 ? check_expr(c, hg_node_kid(n, 1), NULL) : "?";
            char buf[300]; snprintf(buf, sizeof buf, "Result<?,%s>", a);
            return hg_arena_strdup(g_arena, buf);
        }
        if (strncmp(path, "__rt_", 5) == 0) {
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            if (strcmp(path, "__rt_fs_exists") == 0) return "bool";
            if (strcmp(path, "__rt_time_now_ns") == 0) return "i64";
            if (strcmp(path, "__rt_time_sleep_ns") == 0) return "()";
            if (strcmp(path, "__rt_process_args") == 0) return "List<String>";
            if (strcmp(path, "__rt_process_exit") == 0) return "!";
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
            if (strncmp(local, "fn(", 3) == 0) return check_fn_call(c, n, local);
            for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
            return "?";
        }
        HgNode *fn = hg_decl_lookup(path);
        if (fn && fn->kind == ND_FN) {
            if ((fn->flags & HG_FLAG_UNSAFE) ||
                ((fn->flags & HG_FLAG_EXTERN) && !fn_body(fn)))
                unsafe_guard(c, n, (fn->flags & HG_FLAG_EXTERN)
                             ? "extern 函数调用" : "unsafe fn 调用", fn);
            /* generic inference: explicit type args, then unify params */
            HgHash *subst = hg_hash_new();
            {
                int gi = 0;
                for (size_t j = 0; j < fn->kids.len; j++) {
                    HgNode *g = hg_node_kid(fn, j);
                    if (g->kind != ND_GENERIC) continue;
                    if (gi < (int)callee->kids.len) {
                        HgNode *ta = hg_node_kid(callee, gi);
                        if (ta->kind == ND_TYPE)
                            hg_hash_put(subst, hg_arena_strdup(g_arena, g->name),
                                        (void *)hg_type_string(g_arena, ta));
                    }
                    gi++;
                }
            }
            int ai = 0;
            bool variadic = false;
            for (size_t i = 0; i < fn->kids.len; i++) {
                HgNode *k = hg_node_kid(fn, i);
                if (k->kind != ND_PARAM) continue;
                if (k->name && strcmp(k->name, "...") == 0) {
                    variadic = true;
                    continue;
                }
                const char *pty = k->kids.len ? hg_type_string(g_arena, hg_node_kid(k, 0)) : "?";
                if (ai + 1 < (int)n->kids.len) {
                    const char *aty = check_expr(c, hg_node_kid(n, ai + 1),
                                                 subst_str(pty, subst));
                    unify_ty(c, n, pty, aty, subst);
                    expect_compat(c, hg_node_kid(n, ai + 1),
                                  subst_str(pty, subst), aty, "参数");
                }
                ai++;
            }
            if (variadic) {
                /* extra args: unchecked types (C variadic), still visited */
                for (int q = ai + 1; q < (int)n->kids.len; q++)
                    check_expr(c, hg_node_kid(n, q), NULL);
                if ((int)n->kids.len - 1 < ai)
                    hg_diag_add(c->diags, "E0200", n->span,
                                "参数个数不匹配: %s 至少期望 %d 个，得到 %zu 个",
                                path, ai, n->kids.len - 1);
            } else if (ai != (int)n->kids.len - 1)
                hg_diag_add(c->diags, "E0200", n->span, "参数个数不匹配: %s 期望 %d 个，得到 %zu 个",
                            path, ai, n->kids.len - 1);
            check_bounds(c, n, fn, subst);
            store_subst(n, fn, subst);
            const char *rt = subst_str(fn_return_ty(fn), subst);
            hg_hash_free(subst);
            return rt;
        }
        for (size_t i = 1; i < n->kids.len; i++) check_expr(c, hg_node_kid(n, i), NULL);
        return "?";
    }
    {
        const char *cty = check_expr(c, callee, NULL);
        if (cty && strncmp(cty, "fn(", 3) == 0) return check_fn_call(c, n, cty);
    }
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
            if (part->kids.len) {
                const char *et = check_expr(c, hg_node_kid(part, 0), NULL);
                bool debug = part->aux && strcmp(part->aux, "?") == 0;
                if (!ty_unknown(et))
                    check_has_trait(c, part, debug ? "Debug" : "Display", et);
            }
        }
        ty = "String"; break;
    case ND_PATH: {
        const char *local = env_get(c, n->name);
        if (local) { ty = local; break; }
        if (strcmp(n->name, "self") == 0) { ty = c->self_ty ? c->self_ty : "?"; break; }
        if (strcmp(n->name, "None") == 0) { ty = expected ? expected : "Option<?>"; break; }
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
        else if (decl && decl->kind == ND_FN) {
            /* function name as callback value: fn(P...)->R */
            char buf[1024] = "fn(";
            bool first = true;
            for (size_t i = 0; i < decl->kids.len; i++) {
                HgNode *k = hg_node_kid(decl, i);
                if (k->kind != ND_PARAM) continue;
                if (!first) strcat(buf, ",");
                first = false;
                strcat(buf, k->kids.len
                       ? hg_type_string(g_arena, hg_node_kid(k, 0)) : "?");
            }
            strcat(buf, ")->");
            strcat(buf, fn_return_ty(decl));
            ty = hg_arena_strdup(g_arena, buf);
        }
        else ty = "?";
        break;
    }
    case ND_CALL: ty = check_call(c, n, expected); break;
    case ND_FIELD_ACCESS: {
        const char *recv = check_expr(c, hg_node_kid(n, 0), NULL);
        if (is_ptr_ty(recv)) {
            unsafe_guard(c, n, "裸指针字段访问", NULL);
            const char *pointee = recv + 1;
            char pb[128]; hg_type_base(pointee, pb, sizeof pb);
            const char *ft = field_ty_subst(pointee, n->name);
            ty = ft ? ft : "?";
            break;
        }
        char base[128]; hg_type_base(recv, base, sizeof base);
        const char *eff_recv = recv;
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg_fwd(recv, 0, inner, sizeof inner);
            eff_recv = hg_arena_strdup(g_arena, inner);
            hg_type_base(inner, base, sizeof base);
        }
        if (recv[0] == '(' && isdigit((unsigned char)n->name[0])) {
            /* tuple field .0 */
            char elems[8][256]; int ne = 0;
            const char *q = recv + 1; int depth = 0; const char *start = q;
            if (*q != ')') for (;; q++) {
                if (*q == '[' || *q == '(' || *q == '<') depth++;
                else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
                    if (depth == 0) {
                        if (ne < 8) snprintf(elems[ne++], 256, "%.*s", (int)(q - start), start);
                        break;
                    }
                    depth--;
                } else if (*q == ',' && depth == 0) {
                    if (ne < 8) snprintf(elems[ne++], 256, "%.*s", (int)(q - start), start);
                    start = q + 1;
                }
            }
            int idx = atoi(n->name);
            ty = idx < ne ? hg_arena_strdup(g_arena, elems[idx]) : "?";
            break;
        }
        const char *ft = field_ty_subst(eff_recv, n->name);
        ty = ft ? ft : "?";
        break;
    }
    case ND_INDEX: {
        const char *recv = check_expr(c, hg_node_kid(n, 0), NULL);
        HgNode *idx = hg_node_kid(n, 1);
        char inner[256];
        if (idx->kind == ND_RANGE) {
            check_expr(c, idx, NULL);
            if (strcmp(recv, "String") == 0 || strcmp(recv, "Bytes") == 0) ty = "Span<u8>";
            else if (ty_arg_fwd(recv, 0, inner, sizeof inner)) {
                char buf[300]; snprintf(buf, sizeof buf, "Span<%s>", inner);
                ty = hg_arena_strdup(g_arena, buf);
            } else ty = "Span<?>";
            break;
        }
        check_expr(c, idx, "usize");
        if (is_ptr_ty(recv)) {
            unsafe_guard(c, n, "裸指针索引", NULL);
            ty = hg_arena_strdup(g_arena, recv + 1);
        } else if (strcmp(recv, "String") == 0) {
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
        bool ptr_cast = (is_ptr_ty(from) && (is_ptr_ty(to) || is_int_ty(to))) ||
                        (is_int_ty(from) && is_ptr_ty(to));
        if (ptr_cast) unsafe_guard(c, n, "裸指针 as 转换", NULL);
        bool ok = ptr_cast ||
                  (is_numeric(from) && is_numeric(to)) ||
                  (strcmp(from, "char") == 0 && is_int_ty(to)) ||
                  (is_int_ty(to) && hg_decl_lookup(from) && hg_decl_lookup(from)->kind == ND_ENUM) ||
                  ty_unknown(from);
        if (!ok) hg_diag_add(c->diags, "E0303", n->span, "非法 as 转换: %s as %s", from, to);
        ty = to; break;
    }
    case ND_UNARY: {
        const char *inner_ty = check_expr(c, hg_node_kid(n, 0),
                                          strcmp(n->name, "-") == 0 ? expected : NULL);
        if (strcmp(n->name, "*") == 0) {
            unsafe_guard(c, n, "裸指针解引用", NULL);
            if (is_ptr_ty(inner_ty)) ty = hg_arena_strdup(g_arena, inner_ty + 1);
            else {
                if (!ty_unknown(inner_ty))
                    hg_diag_add(c->diags, "E0200", n->span,
                                "解引用 * 只适用于裸指针，得到 %s", inner_ty);
                ty = "?";
            }
        } else ty = strcmp(n->name, "!") == 0 ? "bool" : inner_ty;
        break;
    }
    case ND_BINARY: {
        const char *lt = check_expr(c, hg_node_kid(n, 0), NULL);
        const char *rt = check_expr(c, hg_node_kid(n, 1),
                                      is_ptr_ty(lt) ? NULL : lt);
        const char *op = n->name;
        if (is_ptr_ty(lt) || is_ptr_ty(rt)) {
            unsafe_guard(c, n, "裸指针算术/比较", NULL);
            bool cmp = strcmp(op,"==")==0 || strcmp(op,"!=")==0 ||
                       strcmp(op,"<")==0 || strcmp(op,"<=")==0 ||
                       strcmp(op,">")==0 || strcmp(op,">=")==0;
            if (cmp) ty = "bool";
            else if (is_ptr_ty(lt) && is_int_ty(rt) &&
                     (strcmp(op,"+")==0 || strcmp(op,"-")==0)) ty = lt;
            else if (is_int_ty(lt) && is_ptr_ty(rt) && strcmp(op,"+")==0) ty = rt;
            else if (is_ptr_ty(lt) && is_ptr_ty(rt) && strcmp(op,"-")==0) ty = "isize";
            else {
                hg_diag_add(c->diags, "E0200", n->span,
                            "非法裸指针运算: %s %s %s", lt, op, rt);
                ty = "?";
            }
            break;
        }
        if (strcmp(op,"&&")==0 || strcmp(op,"||")==0) {
            expect_compat(c, n, "bool", lt, "逻辑运算");
            expect_compat(c, n, "bool", rt, "逻辑运算");
            ty = "bool";
        } else if (strcmp(op,"==")==0 || strcmp(op,"!=")==0 || strcmp(op,"<")==0 ||
                   strcmp(op,"<=")==0 || strcmp(op,">")==0 || strcmp(op,">=")==0 ||
                   strcmp(op,"===")==0 || strcmp(op,"!==")==0) {
            if (!ty_compat(lt, rt) && !(is_numeric(lt) && is_numeric(rt) && strcmp(lt,rt)==0))
                expect_compat(c, n, lt, rt, "比较");
            if (strcmp(op,"===")!=0 && strcmp(op,"!==")!=0 && !ty_unknown(lt)) {
                bool ord_op = strcmp(op,"==")!=0 && strcmp(op,"!=")!=0;
                check_has_trait(c, n, ord_op ? "Ord" : "Eq", lt);
            }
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
        char buf[300]; snprintf(buf, sizeof buf, "Range<%s>", lt);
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
        else if (iterator_item_ty(iter_ty))
            snprintf(elem, sizeof elem, "%s", iterator_item_ty(iter_ty));
        else ty_arg_fwd(iter_ty, 0, elem, sizeof elem);
        env_push(c);
        bind_pattern_ty(c, hg_node_kid(n, 0), elem);
        check_block(c, hg_node_kid(n, 2));
        env_pop(c);
        ty = "()"; break;
    }
    case ND_LOOP: check_block(c, hg_node_kid(n, 0)); ty = "?"; break;
    case ND_CLOSURE: {
        /* expected fn type supplies parameter/return types (S6) */
        char exp_params[8][256], exp_ret[256];
        int exp_convs[8], exp_np = 0;
        bool has_exp = expected && parse_fn_ty(expected, exp_params, exp_convs,
                                              &exp_np, exp_ret, sizeof exp_ret);
        env_push(c);
        char sig[1024] = "fn(";
        int pi = 0;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind != ND_PARAM) continue;
            const char *pty = k->kids.len
                ? hg_type_string(g_arena, hg_node_kid(k, 0))
                : (has_exp && pi < exp_np ? exp_params[pi] : "?");
            int conv = (k->flags & HG_FLAG_MUT) ? 1 : (k->flags & HG_FLAG_TAKE) ? 2 : 0;
            if (conv == 0 && has_exp && pi < exp_np) conv = exp_convs[pi];
            k->ty = hg_arena_strdup(g_arena, pty);
            env_add(c, k->name, pty);
            if (pi) strcat(sig, ",");
            if (conv == 1) strcat(sig, "mut ");
            else if (conv == 2) strcat(sig, "take ");
            strcat(sig, pty);
            pi++;
        }
        strcat(sig, ")->");
        HgNode *body = hg_node_kid(n, n->kids.len - 1);
        const char *save_ret = c->ret_ty;
        c->ret_ty = has_exp && !ty_unknown(exp_ret) ? exp_ret : NULL;
        const char *bt = body->kind == ND_BLOCK
            ? check_block(c, body)
            : check_expr(c, body, has_exp ? exp_ret : NULL);
        c->ret_ty = save_ret;
        env_pop(c);
        const char *ret = has_exp && !ty_unknown(exp_ret) ? exp_ret : bt;
        if (has_exp && !ty_unknown(exp_ret) && body->kind == ND_BLOCK &&
            strcmp(exp_ret, "()") != 0)
            expect_compat(c, n, exp_ret, bt, "闭包返回");
        strcat(sig, ret);
        ty = hg_arena_strdup(g_arena, sig);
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
        char buf[300]; snprintf(buf, sizeof buf, "List<%s>", elem);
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
        {
            HgNode *decl = hg_decl_lookup(root);
            HgHash *subst = hg_hash_new();
            if (expected && decl) unify_ty(c, n, root, expected, subst); /* no-op safeguard */
            if (expected && decl) {
                /* bind decl generics from expected type args */
                int ai = 0;
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *g = hg_node_kid(decl, j);
                    if (g->kind != ND_GENERIC) continue;
                    char arg[256];
                    if (ty_arg_fwd(expected, ai, arg, sizeof arg))
                        hg_hash_put(subst, hg_arena_strdup(g_arena, g->name),
                                    (void *)hg_arena_strdup(g_arena, arg));
                    ai++;
                }
            }
            if (decl) { /* explicit Pair<T> { ... } type args */
                int ai = 0;
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *g = hg_node_kid(decl, j);
                    if (g->kind != ND_GENERIC) continue;
                    int ti = 0;
                    for (size_t q = 0; q < n->kids.len; q++) {
                        HgNode *ta = hg_node_kid(n, q);
                        if (ta->kind != ND_TYPE) continue;
                        if (ti++ == ai)
                            hg_hash_put(subst, hg_arena_strdup(g_arena, g->name),
                                        (void *)hg_type_string(g_arena, ta));
                    }
                    ai++;
                }
            }
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (fi->kind != ND_FIELD_INIT) continue;
                const char *ft = field_ty(root, fi->name);
                const char *vt = check_expr(c, hg_node_kid(fi, 0),
                                            ft ? subst_str(ft, subst) : NULL);
                if (ft) {
                    unify_ty(c, n, ft, vt, subst);
                    expect_compat(c, fi, subst_str(ft, subst), vt, "字段");
                }
            }
            if (decl) check_bounds(c, n, decl, subst);
            char buf[512]; snprintf(buf, sizeof buf, "%s", root);
            bool first = true;
            if (decl) for (size_t j = 0; j < decl->kids.len; j++) {
                HgNode *g = hg_node_kid(decl, j);
                if (g->kind != ND_GENERIC) continue;
                const char *v = hg_hash_get(subst, g->name);
                strcat(buf, first ? "<" : ",");
                strcat(buf, v ? v : "?");
                first = false;
            }
            if (!first) strcat(buf, ">");
            ty = hg_arena_strdup(g_arena, buf);
            hg_hash_free(subst);
        }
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
        {
            HgNode *lhs = hg_node_kid(n, 0);
            if (lhs->kind == ND_PATH && !env_get(c, lhs->name)) {
                HgNode *d = hg_decl_lookup(lhs->name);
                if (d && d->kind == ND_STATIC &&
                    (d->flags & HG_FLAG_EXTERN)) {
                    if (c->unsafe_depth == 0)
                        hg_diag_add(c->diags, "E0701", n->span,
                                    "写 extern 变量 '%s' 须在 unsafe 块内",
                                    lhs->name);
                } else if (d && (d->kind == ND_CONST ||
                                 d->kind == ND_STATIC))
                    hg_diag_add(c->diags, "E0402", n->span,
                                "%s '%s' 不可赋值（SPEC §5.9）",
                                d->kind == ND_CONST ? "const" : "static", lhs->name);
            }
        }
        const char *lt = check_expr(c, hg_node_kid(n, 0), NULL);
        bool ptr_compound = is_ptr_ty(lt) && n->name &&
            (strcmp(n->name, "+=") == 0 || strcmp(n->name, "-=") == 0);
        const char *rt = check_expr(c, hg_node_kid(n, 1),
                                    ptr_compound ? NULL : lt);
        if (ptr_compound) {
            unsafe_guard(c, n, "裸指针算术", NULL);
            if (!is_int_ty(rt) && !ty_unknown(rt))
                hg_diag_add(c->diags, "E0200", n->span,
                            "裸指针 +=/-= 期望整数，得到 %s", rt);
        } else expect_compat(c, n, lt, rt, "赋值");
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

static void check_fn(Check *c, HgNode *fn, const char *self_ty, HgNode *impl) {
    HgNode *body = fn_body(fn);
    check_w0702(c->diags, fn);
    if ((fn->flags & HG_FLAG_PUB) && !fn_has_any_effect(fn) && body)
        hg_diag_add(c->diags, "E0601", fn->span,
                    "公开函数 '%s' 必须标注效应（可为 pure，SPEC §8.2）", fn->name);
    if (!body) return;
    const char *save_ret = c->ret_ty, *save_self = c->self_ty;
    HgNode *save_fn = c->cur_fn;
    int save_nvars = c->nvars;
    c->ret_ty = fn_return_ty(fn);
    c->self_ty = self_ty;
    c->cur_fn = fn;
    /* generic context: impl generics then fn generics, with bounds */
    for (int src = 0; src < 2; src++) {
        HgNode *holder = src == 0 ? impl : fn;
        if (!holder) continue;
        for (size_t i = 0; i < holder->kids.len && c->nvars < 16; i++) {
            HgNode *g = hg_node_kid(holder, i);
            if (g->kind != ND_GENERIC) continue;
            GenericVar *v = &c->vars[c->nvars++];
            memset(v, 0, sizeof *v);
            snprintf(v->name, sizeof v->name, "%s", g->name);
            for (size_t j = 0; j < g->kids.len && v->nbounds < 8; j++) {
                HgNode *b = hg_node_kid(g, j);
                if (b->kind == ND_TYPE)
                    snprintf(v->bounds[v->nbounds++], 64, "%s", b->name);
            }
        }
    }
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
    if (strcmp(c->ret_ty, "()") != 0)
        expect_compat(c, fn, c->ret_ty, bt, "函数返回");
    env_pop(c);
    c->nvars = save_nvars;
    c->ret_ty = save_ret; c->self_ty = save_self; c->cur_fn = save_fn;
}

void hg_check(HgArena *arena, HgNode *mod, HgDiags *diags) {
    g_arena = arena;
    Check c = { .diags = diags };
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_STRUCT) {
            bool packed = false;
            bool repr_c = hg_is_repr_c(item, &packed);
            HgNode *ra = hg_node_attr(item, "repr");
            if (ra && !repr_c)
                hg_diag_add(diags, "E0704", ra->span,
                            "#[repr] 只支持 C / C,packed（SPEC §11）");
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *f = hg_node_kid(item, j);
                if (f->kind != ND_FIELD) continue;
                const char *ft = hg_type_string(arena, hg_node_kid(f, 0));
                char base[128]; hg_type_base(ft, base, sizeof base);
                if (strcmp(base, "Span") == 0)
                    hg_diag_add(diags, "E0401", f->span,
                                "Span 不能作字段类型（借用视图，SPEC §5.4）；改用 List");
                if (ft[0] == '*' && !repr_c)
                    hg_diag_add_fix(diags, "E0703", f->span,
                                    "改用 CBox<T> 持有，或把结构体标为 #[repr(C)>",
                                    "safe 结构体字段不能是裸指针 %s（SPEC §11）", ft);
                if (repr_c && !hg_ffi_safe_ty(item->name, false)) {
                    /* report once per struct, on first bad field */
                    bool field_ok;
                    if (ft[0] == '[') {
                        char elem[256]; const char *semi = strchr(ft, ';');
                        field_ok = semi && (snprintf(elem, sizeof elem, "%.*s",
                            (int)(semi - ft - 1), ft + 1),
                            hg_ffi_safe_ty(elem, false));
                    } else field_ok = hg_ffi_safe_ty(ft, false);
                    if (!field_ok)
                        hg_diag_add(diags, "E0704", f->span,
                                    "#[repr(C)] 字段类型 %s 不是 FFI 安全类型", ft);
                }
                if (strcmp(ft, item->name) == 0)
                    hg_diag_add_fix(diags, "E0405", f->span, "经 Option/List/Shared 间接持有",
                                    "结构体 '%s' 直接自包含，尺寸无限", item->name);
            }
        } else if (item->kind == ND_ENUM) {
            if (hg_node_attr(item, "repr"))
                hg_diag_add(diags, "E0704", item->span,
                            "#[repr(C)] enum 尚未支持（S8 边界，见 docs/FFI.md）");
        } else if (item->kind == ND_EXTERN_BLOCK) {
            if (!item->aux || strcmp(item->aux, "C") != 0)
                hg_diag_add(diags, "E0704", item->span,
                            "extern 块只支持 \"C\" ABI，得到 \"%s\"",
                            item->aux ? item->aux : "");
            check_link_attr(diags, item);
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind != ND_FN && k->kind != ND_STATIC) continue;
                if (k->kind == ND_FN && fn_body(k))
                    hg_diag_add(diags, "E0704", k->span,
                                "extern 块内 '%s' 不能有函数体", k->name);
                if (k->kind == ND_STATIC) {
                    const char *sty = k->kids.len
                        ? hg_type_string(arena, hg_node_kid(k, 0)) : "?";
                    if (!hg_ffi_safe_ty(sty, false))
                        hg_diag_add(diags, "E0704", k->span,
                                    "extern 变量类型 %s 不是 FFI 安全类型（SPEC §11）",
                                    sty);
                    check_link_attr(diags, k);
                } else {
                    check_ffi_signature(diags, k);
                }
            }
        } else if (item->kind == ND_IMPL) {
            char base[128] = "";
            const char *target_ty = "?";
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0) {
                    target_ty = hg_type_string(arena, k);
                    hg_type_base(target_ty, base, sizeof base);
                }
            }
            if (item->name) { /* trait impl: orphan rule + completeness */
                bool trait_local = hg_decl_lookup(item->name) &&
                                   hg_decl_lookup(item->name)->kind == ND_TRAIT;
                bool type_local = hg_decl_lookup(base) != NULL;
                if (!trait_local && !type_local)
                    hg_diag_add(diags, "E0207", item->span,
                                "孤儿规则: impl %s for %s 两者都不在本模块", item->name, base);
                HgNode *tdecl = hg_decl_lookup(item->name);
                if (tdecl && tdecl->kind == ND_TRAIT) {
                    for (size_t j = 0; j < tdecl->kids.len; j++) {
                        HgNode *tm = hg_node_kid(tdecl, j);
                        if (tm->kind != ND_FN) continue;
                        bool has_default = fn_body(tm) != NULL;
                        bool provided = false;
                        for (size_t q = 0; q < item->kids.len; q++) {
                            HgNode *k = hg_node_kid(item, q);
                            if (k->kind == ND_FN && strcmp(k->name, tm->name) == 0)
                                provided = true;
                        }
                        if (!provided && !has_default)
                            hg_diag_add(diags, "E0206", item->span,
                                        "impl %s for %s 缺少方法 %s",
                                        item->name, base, tm->name);
                    }
                }
            }
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) check_fn(&c, k, target_ty, item);
            }
        } else if (item->kind == ND_FN) {
            if (!(item->flags & HG_FLAG_EXTERN)) {
                for (size_t j = 0; j < item->kids.len; j++) {
                    HgNode *k = hg_node_kid(item, j);
                    if (k->kind == ND_PARAM && k->name &&
                        strcmp(k->name, "...") == 0)
                        hg_diag_add(diags, "E0704", k->span,
                                    "变参 ... 只允许 extern \"C\" 声明");
                }
            }
            if (item->flags & HG_FLAG_EXTERN) {
                if (!item->aux || strcmp(item->aux, "C") != 0)
                    hg_diag_add(diags, "E0704", item->span,
                                "extern fn 只支持 \"C\" ABI，得到 \"%s\"",
                                item->aux ? item->aux : "");
                if (!fn_body(item))
                    hg_diag_add(diags, "E0704", item->span,
                                "extern \"C\" fn \'%s\' 定义缺少函数体；声明请放进 extern 块",
                                item->name);
                check_ffi_signature(diags, item);
            }
            check_fn(&c, item, NULL, NULL);
        } else if (item->kind == ND_TRAIT) {
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) check_fn(&c, k, "Self", item);
            }
        } else if (item->kind == ND_CONST || item->kind == ND_STATIC) {
            const char *dty = item->kids.len
                ? hg_type_string(arena, hg_node_kid(item, 0)) : "?";
            if (item->kind == ND_STATIC) {
                char base[128]; hg_type_base(dty, base, sizeof base);
                bool ok = is_numeric(base) || strcmp(base, "bool") == 0 ||
                    strcmp(base, "char") == 0 || strcmp(base, "String") == 0 ||
                    strcmp(base, "Bytes") == 0 || strcmp(base, "Mutex") == 0 ||
                    strcmp(base, "RwLock") == 0 || strcmp(base, "AtomicI64") == 0 ||
                    strcmp(base, "AtomicU64") == 0 || strcmp(base, "AtomicBool") == 0 ||
                    strcmp(base, "SyncShared") == 0;
                if (!ok)
                    hg_diag_add(diags, "E0402", item->span,
                                "static 必须不可变标量/String，或 Mutex/RwLock/Atomic*/SyncShared，得到 %s（SPEC §5.9）",
                                dty);
            }
            env_push(&c);
            if (item->kids.len > 1) {
                const char *ity = check_expr(&c, hg_node_kid(item, 1), dty);
                expect_compat(&c, item, dty, ity, "const/static 初始化");
            }
            env_pop(&c);
        } else if (item->kind == ND_TEST) {
            env_push(&c);
            if (item->kids.len) check_block(&c, hg_node_kid(item, 0));
            env_pop(&c);
        }
    }
}
