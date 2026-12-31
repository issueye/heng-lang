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
    "Sender","Receiver","Mutex","RwLock","JoinHandle","Duration","Instant", NULL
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

void hg_check(HgArena *arena, HgNode *mod, HgDiags *diags) {
    (void)arena; (void)mod; (void)diags; /* replaced in type-check commit */
}
