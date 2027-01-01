#include "own.h"
#include "check.h"
#include <stdio.h>

/* ---------------- types: copy / COW / deep-clone / resource tiers ------- */

static void base_of(const char *ty, char *buf, size_t cap) {
    hg_type_base(ty ? ty : "?", buf, cap);
}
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
static bool is_generic_name(const char *ty, char (*generics)[64], int ngen) {
    for (int i = 0; i < ngen; i++) if (strcmp(ty, generics[i]) == 0) return true;
    return strlen(ty) == 1 && ty[0] >= 'A' && ty[0] <= 'Z' &&
           !hg_decl_lookup(ty); /* single-letter struct names are not vars */
}

typedef struct Own Own;
static int clone_tier(Own *o, const char *ty, int depth);

/* iterate tuple element types; cb returns tier, take max */
static int tuple_tier(Own *o, const char *ty, int depth) {
    int worst = 0;
    const char *q = ty + 1;
    int d = 0;
    const char *start = q;
    if (*q == ')') return 0;
    for (;; q++) {
        if (*q == '[' || *q == '(' || *q == '<') d++;
        else if (*q == ']' || *q == ')' || (*q == '>' && q[-1] != '-')) {
            if (d == 0) {
                char elem[256];
                snprintf(elem, sizeof elem, "%.*s", (int)(q - start), start);
                int t = clone_tier(o, elem, depth + 1);
                if (t > worst) worst = t;
                break;
            }
            d--;
        } else if (*q == ',' && d == 0) {
            char elem[256];
            snprintf(elem, sizeof elem, "%.*s", (int)(q - start), start);
            int t = clone_tier(o, elem, depth + 1);
            if (t > worst) worst = t;
            start = q + 1;
        }
    }
    return worst;
}

#define OWN_CTX_ESCAPE 1
#define OWN_CTX_SPAWN 2
#define OWN_CTX_DEFER 4

struct Own {
    HgArena *arena;
    HgDiags *diags;
    const char *main_file;
    bool strict_global;
    bool fn_strict;
    int budget;
    int tier2_count;
    int seq;
    int scope;
    HgVec vars;        /* Var* */
    HgHash *last_use;  /* name -> (void*)(intptr) seq */
    HgHash *reported;  /* dedupe key -> 1 */
    char generics[16][64];
    char generic_bounds[16][8][64];
    int ngeneric_bounds[16];
    int ngen;
    bool report_enabled;   /* false for std items: annotate only */
    int closure_counter;
    const char *self_ty;
    HgNode *cur_body;
    /* iteration frames for A7 */
    struct { char root[64]; bool reported; } loops[16];
    int nloops;
};

static int clone_tier(Own *o, const char *ty, int depth) {
    if (!ty || depth > 12 || strcmp(ty, "?") == 0) return 1;
    if (is_generic_name(ty, o->generics, o->ngen)) return 1; /* Box retain */
    if (ty[0] == '(') return tuple_tier(o, ty, depth);
    if (strncmp(ty, "dyn ", 4) == 0) return 2; /* deep clone of box content */
    if (strncmp(ty, "fn(", 3) == 0) return 1; /* closure retain */
    char base[128]; base_of(ty, base, sizeof base);
    static const char *copy_tys[] = {"i8","i16","i32","i64","i128","isize",
        "u8","u16","u32","u64","u128","usize","f32","f64","bool","char",
        "Ordering","()","!",NULL};
    for (int i = 0; copy_tys[i]; i++) if (strcmp(ty, copy_tys[i]) == 0) return 0;
    static const char *cow_tys[] = {"String","Bytes","Chars","List","Map","Set",
        "Deque","Shared","SyncShared","Weak","Span",NULL};
    for (int i = 0; cow_tys[i]; i++) if (strcmp(base, cow_tys[i]) == 0) {
        /* container of resources clones resources: tier 3 */
        char a[256];
        if (ty_arg(ty, 0, a, sizeof a) && clone_tier(o, a, depth + 1) == 3 &&
            strcmp(base, "Shared") != 0 && strcmp(base, "SyncShared") != 0 &&
            strcmp(base, "Weak") != 0 && strcmp(base, "Span") != 0)
            return 3;
        return 1;
    }
    static const char *resource_tys[] = {"File","BufWriter","Mutex","RwLock",
        "AtomicI64","AtomicU64","AtomicBool","MutexGuard","RwReadGuard",
        "RwWriteGuard","Sender","Receiver","JoinHandle","Scope",NULL};
    for (int i = 0; resource_tys[i]; i++)
        if (strcmp(base, resource_tys[i]) == 0) return 3;
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
        int worst = 0;
        char a[256];
        for (int i = 0; i < 2; i++)
            if (ty_arg(ty, i, a, sizeof a)) {
                int t = clone_tier(o, a, depth + 1);
                if (t > worst) worst = t;
            }
        return worst == 0 ? 0 : worst == 3 ? 3 : 1; /* payload retain */
    }
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM)) {
        if (hg_method_lookup(base, "deinit")) return 3; /* identity/resource */
        int worst = 0;
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind == ND_FIELD) {
                int t = clone_tier(o, hg_type_string(o->arena, hg_node_kid(k, 0)), depth + 1);
                if (t > worst) worst = t;
            } else if (k->kind == ND_VARIANT) {
                for (size_t j = 0; j < k->kids.len; j++) {
                    HgNode *f = hg_node_kid(k, j);
                    if (f->kind == ND_FIELD) {
                        int t = clone_tier(o, hg_type_string(o->arena, hg_node_kid(f, 0)), depth + 1);
                        if (t > worst) worst = t;
                    }
                }
            }
        }
        if (worst == 0) return 0;
        if (worst == 3) return 3;
        return 2; /* struct/enum clone walks fields */
    }
    return 1; /* unknown: do not error */
}

/* ---------------- variables / state ------------------------------------- */

typedef struct {
    char name[64];
    char ty[256];
    int state; /* 0 owned, 1 moved */
    bool is_var;
    bool active;
    int scope;
    int param_conv; /* -1 local, 0 borrow, 1 mut, 2 take */
    char alias_root[64]; /* borrowed alias of this root var, or "" */
    char span_src[64];   /* Span derived from this root var, or "" */
    HgNode *moved_nodes[4];
    int nmoved;
    HgSpan moved_span;
    char (*partial)[128]; /* lazily allocated [8][128]; most vars never partial-move */
    int npartial;
    bool reported_reuse;
    bool reported_snapshot;
    bool reported_alias_clone;
    HgNode *decl_node;       /* let/param node, for CELL_CAPTURE flag */
    char capture_mode[24];   /* inside a closure body, else "" */
} Var;

static Var *var_lookup(Own *o, const char *name) {
    for (size_t i = o->vars.len; i-- > 0;) {
        Var *v = o->vars.items[i];
        if (v->active && strcmp(v->name, name) == 0) return v;
    }
    return NULL;
}
static Var *var_add(Own *o, const char *name, const char *ty, bool is_var,
                    int param_conv, HgNode *decl_node) {
    Var *old = var_lookup(o, name);
    if (old && old->scope == o->scope) old->active = false;
    Var *v = hg_arena_alloc(o->arena, sizeof *v); /* arena zeroes */
    snprintf(v->name, sizeof v->name, "%s", name);
    snprintf(v->ty, sizeof v->ty, "%s", ty ? ty : "?");
    v->is_var = is_var;
    v->active = true;
    v->scope = o->scope;
    v->param_conv = param_conv;
    v->decl_node = decl_node;
    hg_vec_push(&o->vars, v);
    return v;
}
static void var_partial_add(Own *o, Var *v, const char *field) {
    if (v->npartial >= 8) return;
    if (!v->partial) v->partial = hg_arena_alloc_raw(o->arena, 8 * 128);
    snprintf(v->partial[v->npartial++], 128, "%s", field);
}
static void scope_pop_vars(Own *o, int depth) {
    for (size_t i = 0; i < o->vars.len; i++) {
        Var *v = o->vars.items[i];
        if (v->scope >= depth) v->active = false;
    }
}
/* last use as packed source position (line<<20 | col): comparable with a
   mutation node's span regardless of traversal counting */
static int64_t last_use_of(Own *o, const char *name) {
    void *p = hg_hash_get(o->last_use, name);
    return p ? (int64_t)(intptr_t)p : 0;
}
static int64_t span_pos(HgSpan sp) {
    return ((int64_t)sp.line << 20) | (sp.col & 0xFFFFF);
}

/* snapshot/merge for branches and loops */
typedef struct {
    int state, npartial, nmoved;
    char (*partial)[128]; /* arena blob of npartial entries, or NULL */
    HgNode *moved_nodes[4];
    bool reported_reuse;
} Snap;
static Snap *snap_take(Own *o, size_t *n_out) {
    size_t n = o->vars.len;
    Snap *s = hg_arena_alloc(o->arena, sizeof(Snap) * (n ? n : 1));
    for (size_t i = 0; i < n; i++) {
        Var *v = o->vars.items[i];
        s[i].state = v->state;
        s[i].npartial = v->npartial;
        if (v->npartial > 0) {
            s[i].partial = hg_arena_alloc_raw(o->arena, (size_t)v->npartial * 128);
            memcpy(s[i].partial, v->partial, (size_t)v->npartial * 128);
        }
        s[i].nmoved = v->nmoved;
        memcpy(s[i].moved_nodes, v->moved_nodes, sizeof s[i].moved_nodes);
        s[i].reported_reuse = v->reported_reuse;
    }
    *n_out = n;
    return s;
}
static void snap_restore(Own *o, Snap *s, size_t n) {
    for (size_t i = 0; i < n && i < o->vars.len; i++) {
        Var *v = o->vars.items[i];
        v->state = s[i].state;
        v->npartial = s[i].npartial;
        if (s[i].npartial > 0) {
            if (!v->partial) v->partial = hg_arena_alloc_raw(o->arena, 8 * 128);
            memcpy(v->partial, s[i].partial, (size_t)s[i].npartial * 128);
        }
        v->nmoved = s[i].nmoved;
        memcpy(v->moved_nodes, s[i].moved_nodes, sizeof v->moved_nodes);
        v->reported_reuse = s[i].reported_reuse;
    }
}
/* merge branch-end state `a` (snapshot) with current state: moved wins */
static void snap_merge(Own *o, Snap *a, size_t n) {
    for (size_t i = 0; i < n && i < o->vars.len; i++) {
        Var *v = o->vars.items[i];
        if (a[i].state == 1 && v->state == 0) {
            v->state = 1;
            v->nmoved = a[i].nmoved;
            memcpy(v->moved_nodes, a[i].moved_nodes, sizeof v->moved_nodes);
        } else if (a[i].state == 1 && v->state == 1) {
            for (int j = 0; j < a[i].nmoved && v->nmoved < 4; j++)
                v->moved_nodes[v->nmoved++] = a[i].moved_nodes[j];
        }
        for (int j = 0; j < a[i].npartial; j++) {
            bool have = false;
            for (int k = 0; k < v->npartial; k++)
                if (strcmp(v->partial[k], a[i].partial[j]) == 0) have = true;
            if (!have) var_partial_add(o, v, a[i].partial[j]);
        }
        v->reported_reuse = v->reported_reuse || a[i].reported_reuse;
    }
}

/* ---------------- reporting ---------------------------------------------- */

static bool report_once(Own *o, const char *rule, HgSpan span, const char *what) {
    char key[256];
    snprintf(key, sizeof key, "%s:%s:%d:%d:%s", rule,
             span.file ? span.file : "", span.line, span.col, what);
    if (hg_hash_get(o->reported, key)) return false;
    hg_hash_put(o->reported, hg_arena_strdup(o->arena, key), (void *)1);
    return true;
}
static const char *strict_code(const char *rule) {
    if (strcmp(rule, "A1") == 0 || strcmp(rule, "A10") == 0) return "E0501";
    if (strcmp(rule, "A2") == 0) return "E0502";
    if (strcmp(rule, "A3") == 0) return "E0503";
    if (strcmp(rule, "A4") == 0) return "E0504";
    if (strcmp(rule, "A5") == 0) return "E0505";
    if (strcmp(rule, "A6") == 0) return "E0506";
    if (strcmp(rule, "A7") == 0) return "E0507";
    if (strcmp(rule, "A8") == 0) return "E0406";
    if (strcmp(rule, "A9") == 0) return "E0509";
    return "E0500";
}
static const char *strict_fix(const char *rule, const char *kind) {
    if (strcmp(rule, "A5") == 0)
        return "显式 .copy() 后捕获副本，或改借用参数传入（严格模式档②不自动修）";
    if (strcmp(rule, "A6") == 0)
        return "显式写 Shared<T> 包装（严格模式档②不自动修）";
    if (strcmp(rule, "A8") == 0 && strcmp(kind, "lock-wrap") == 0)
        return "显式写 SyncShared<Mutex<T>> 并用 with_lock（严格模式档②不自动修）";
    if (strcmp(rule, "A8") == 0)
        return "显式写 SyncShared<T>（严格模式档②不自动修）";
    return "显式写 .copy() 或改借用参数（严格模式档②不自动修）";
}
/* Record an autofix; tier2 warns, strict turns tier2 into an error.
   Returns false when strict rejected it (caller still annotates clone so
   codegen stays sound if the error is somehow bypassed). */
static bool report_fix(Own *o, const char *rule, const char *kind, int tier,
                       HgSpan span, const char *what, const char *msg) {
    if (!o->report_enabled) return true;
    if (!report_once(o, rule, span, what)) return true;
    if (tier == 2) {
        o->tier2_count++;
        if (o->strict_global || o->fn_strict) {
            hg_diag_add_fix(o->diags, strict_code(rule), span,
                            strict_fix(rule, kind),
                            "%s（档②有成本自动修，严格模式转报错）", msg);
            return false;
        }
        hg_diag_add(o->diags, "W0501", span, "%s（档②有成本自动修）", msg);
    }
    hg_diag_autofix_rule(o->diags, rule, kind, tier, span, "%s", msg);
    return true;
}

/* ---------------- place helpers ------------------------------------------ */

/* root var name + field path ("a.b") for place exprs; false if not a place */
static bool place_info(HgNode *n, char *root, size_t rcap, char *field, size_t fcap) {
    if (!n) return false;
    if (n->kind == ND_PATH) {
        if (strchr(n->name, '.')) return false;
        snprintf(root, rcap, "%s", n->name);
        if (field) field[0] = 0;
        return true;
    }
    if (n->kind == ND_FIELD_ACCESS) {
        char sub[128];
        if (!place_info(hg_node_kid(n, 0), root, rcap, sub, sizeof sub)) return false;
        if (field) snprintf(field, fcap, "%.60s%s%.60s", sub, sub[0] ? "." : "", n->name);
        return true;
    }
    return false;
}
static const char *resolve_alias(Own *o, const char *name) {
    Var *v = var_lookup(o, name);
    int guard = 0;
    while (v && v->alias_root[0] && guard++ < 16) {
        if (strcmp(v->alias_root, v->name) == 0) break;
        Var *next = var_lookup(o, v->alias_root);
        if (!next) break;
        v = next;
    }
    return v ? v->name : name;
}

/* ---------------- use-after-move / mutation events ----------------------- */

static void flag_moved_nodes(Var *v) {
    for (int i = 0; i < v->nmoved; i++)
        if (v->moved_nodes[i]) v->moved_nodes[i]->flags |= HG_FLAG_AUTOFIX_CLONE;
}

/* A variable (or field) is read. Handles A1/A10 reuse after take. */
static void check_read(Own *o, Var *v, const char *field, HgNode *node) {
    if (!v) return;
    bool whole_moved = v->state == 1;
    bool field_moved = false;
    if (field && field[0]) {
        for (int i = 0; i < v->npartial; i++)
            if (strcmp(v->partial[i], field) == 0) field_moved = true;
    }
    bool partial_whole = (!field || !field[0]) && v->npartial > 0;
    if (!whole_moved && !field_moved && !partial_whole) return;
    const char *ty = (field && field[0] && node->ty && !whole_moved) ? node->ty : v->ty;
    int tier = clone_tier(o, ty, 0);
    if (tier == 0) return;
    char msg[512];
    if (tier == 3) {
        if (!v->reported_reuse && o->report_enabled) {
            v->reported_reuse = true;
            hg_diag_add_fix(o->diags, "E0501", node->span,
                            "在交出前完成使用，或把接收方改为借用参数",
                            "%s 已交出所有权，不能再使用；%s 为资源/身份类型，不可克隆，无法自动修复",
                            v->name, ty);
        }
        return;
    }
    const char *rule = partial_whole ? "A10" : "A1";
    snprintf(msg, sizeof msg, "%s 交出后又被使用，已在交出点插入%s克隆",
             v->name, tier == 1 ? " COW " : "深");
    report_fix(o, rule, "clone", tier, node->span, v->name, msg);
    flag_moved_nodes(v);
    v->state = 0;
    v->npartial = 0;
    v->nmoved = 0;
}

/* Root var is mutated (mut method/arg, assign, compound). A2/A7 checks. */
static void mutation_event(Own *o, const char *root_name, HgNode *node) {
    Var *v = var_lookup(o, root_name);
    const char *root = resolve_alias(o, root_name);
    /* A7: modifying the iterated container */
    for (int i = 0; i < o->nloops; i++) {
        if (strcmp(o->loops[i].root, root) == 0 && !o->loops[i].reported) {
            o->loops[i].reported = true;
            report_fix(o, "A7", "snapshot", 1, node->span, root,
                       "迭代时修改容器，已快照迭代（COW 缓冲区共享，写入时复制）");
        }
    }
    /* A2: live Span view of the mutated root -> snapshot */
    for (size_t i = 0; i < o->vars.len; i++) {
        Var *sv = o->vars.items[i];
        if (!sv->active || !sv->span_src[0] || sv->reported_snapshot) continue;
        if (strcmp(resolve_alias(o, sv->span_src), root) != 0) continue;
        if (last_use_of(o, sv->name) <= span_pos(node->span)) continue; /* view dead: shrink */
        sv->reported_snapshot = true;
        char msg[512];
        snprintf(msg, sizeof msg,
                 "只读视图 %s 与 %s 的修改重叠，只读侧已快照（COW）",
                 sv->name, root);
        report_fix(o, "A2", "snapshot", 1, node->span, sv->name, msg);
    }
    /* A2/§6.4: mutating an alias while the source is still live -> COW clone */
    if (v && v->alias_root[0] && !v->reported_alias_clone &&
        strcmp(v->alias_root, v->name) != 0 &&
        last_use_of(o, v->alias_root) > span_pos(node->span)) {
        v->reported_alias_clone = true;
        char msg[512];
        snprintf(msg, sizeof msg, "别名 %s 首次写入时 COW 克隆，%s 不受影响",
                 v->name, v->alias_root);
        report_fix(o, "A2", "clone", 1, node->span, v->name, msg);
    }
}

/* Apply take of a place: mark moved (whole or partial field). */
static void apply_take(Own *o, HgNode *node) {
    char root[64], field[128];
    if (!place_info(node, root, sizeof root, field, sizeof field)) return;
    Var *v = var_lookup(o, root);
    if (!v) return;
    if (clone_tier(o, v->ty, 0) == 0) return; /* Copy: no move */
    if (field[0]) {
        bool have = false;
        for (int i = 0; i < v->npartial; i++)
            if (strcmp(v->partial[i], field) == 0) have = true;
        if (!have) var_partial_add(o, v, field);
    } else {
        v->state = 1;
    }
    if (v->nmoved < 4) v->moved_nodes[v->nmoved++] = node;
    v->moved_span = node->span;
}

/* ---------------- expression walk ---------------------------------------- */

static void visit_expr(Own *o, HgNode *n, bool return_ctx);
static void visit_expr_ctx(Own *o, HgNode *n, bool return_ctx, int ctx);
static void visit_block(Own *o, HgNode *block, bool tail_return, int ctx);
static void visit_stmt(Own *o, HgNode *n);

static void add_pattern_vars(Own *o, HgNode *pat, const char *alias_root) {
    if (!pat) return;
    if (pat->kind == ND_PATTERN && pat->aux && strcmp(pat->aux, "binding") == 0 &&
        pat->name) {
        Var *v = var_add(o, pat->name, pat->ty ? pat->ty : "?", false, -1, pat);
        if (alias_root) snprintf(v->alias_root, sizeof v->alias_root, "%s", alias_root);
        return;
    }
    for (size_t i = 0; i < pat->kids.len; i++)
        add_pattern_vars(o, hg_node_kid(pat, i), alias_root);
}

/* A4: returning a borrowed alias / param / span view promotes to owned. */
static void check_return_place(Own *o, HgNode *n) {
    char root[64], field[128];
    if (!place_info(n, root, sizeof root, field, sizeof field)) return;
    Var *v = var_lookup(o, root);
    if (!v) return;
    bool borrowed = v->alias_root[0] || v->span_src[0] ||
                    v->param_conv == 0 || v->param_conv == 1;
    if (!borrowed) return;
    int tier = clone_tier(o, n->ty ? n->ty : v->ty, 0);
    if (tier == 0 || tier == 3) return;
    char msg[512];
    snprintf(msg, sizeof msg, "返回借用别名 %s，已提升为拥有的值（%s克隆）",
             root, tier == 1 ? "COW " : "深");
    report_fix(o, "A4", "clone", tier, n->span, root, msg);
}

/* A9: borrowed alias escaping into a container/field. */
static void check_escape_place(Own *o, HgNode *n) {
    char root[64], field[128];
    if (!place_info(n, root, sizeof root, field, sizeof field)) return;
    Var *v = var_lookup(o, root);
    if (!v || (!v->alias_root[0] && !v->span_src[0])) return;
    int tier = clone_tier(o, n->ty ? n->ty : v->ty, 0);
    if (tier == 0 || tier == 3) return;
    char msg[512];
    snprintf(msg, sizeof msg, "借用别名 %s 逃逸存入容器/字段，已提升克隆", root);
    report_fix(o, "A9", "clone", tier, n->span, root, msg);
}

static const char *own_field_ty(Own *o, const char *recv_ty, const char *field);
static bool parse_fn_ty_own(const char *ty, char params[][256], int *convs,
                            int *nparams, char *ret, size_t ret_cap);

typedef struct {
    HgNode *node;
    int conv; /* 0 borrow 1 mut 2 take */
    char root[64];
    char field[128];
    bool is_place;
    char pure_root[64]; /* provably pure read of this root (S6 reorder) */
} ArgInfo;

static bool is_mut_method(const char *m) {
    static const char *mut_methods[] = {"push","push_str","push_char","sort",
        "insert","remove","clear","write","write_line","flush","sync",
        "read_to_string","next","pop","truncate","reserve",NULL};
    for (int i = 0; mut_methods[i]; i++)
        if (strcmp(m, mut_methods[i]) == 0) return true;
    return false;
}
static bool is_take_method(const char *m) {
    return strcmp(m, "unwrap") == 0 || strcmp(m, "expect") == 0 ||
           strcmp(m, "close") == 0;
}
static int param_conv_of(HgNode *param) {
    return (param->flags & HG_FLAG_MUT) ? 1 :
           (param->flags & HG_FLAG_TAKE) ? 2 : 0;
}

/* Provably side-effect-free read rooted at a variable: place reads,
   len/is_empty, arithmetic/comparison of pure reads. */
static bool pure_read_root(HgNode *n, char *root, size_t cap) {
    if (!n) return false;
    char field[128];
    if (place_info(n, root, cap, field, sizeof field)) return true;
    if (n->kind == ND_CALL) {
        HgNode *callee = hg_node_kid(n, 0);
        if (callee->kind == ND_FIELD_ACCESS && n->kids.len == 1 &&
            (strcmp(callee->name, "len") == 0 ||
             strcmp(callee->name, "is_empty") == 0))
            return pure_read_root(hg_node_kid(callee, 0), root, cap);
        return false;
    }
    if (n->kind == ND_BINARY || n->kind == ND_UNARY) {
        char r2[64] = "";
        bool ok = true;
        for (size_t i = 0; i < n->kids.len; i++) {
            char ri[64] = "";
            if (!pure_read_root(hg_node_kid(n, i), ri, sizeof ri)) {
                /* literal operands are pure but rootless */
                HgNode *k = hg_node_kid(n, i);
                if (k->kind != ND_INT && k->kind != ND_FLOAT &&
                    k->kind != ND_BOOL && k->kind != ND_CHAR) ok = false;
            } else if (!r2[0]) snprintf(r2, sizeof r2, "%s", ri);
            else if (strcmp(r2, ri) != 0) ok = false;
        }
        if (ok && r2[0]) { snprintf(root, cap, "%s", r2); return true; }
        return false;
    }
    return false;
}

/* conflict checks among call arguments (receiver included as arg 0) */
static void check_call_conflicts(Own *o, HgNode *call, ArgInfo *args, int nargs,
                                 bool receiver_mut) {
    for (int i = 0; i < nargs; i++) {
        for (int j = i + 1; j < nargs; j++) {
            ArgInfo *a = &args[i], *b = &args[j];
            /* S6 evaluation reorder: pure read vs mut borrow, same root */
            {
                ArgInfo *mut = a->conv == 1 && a->is_place ? a :
                               b->conv == 1 && b->is_place ? b : NULL;
                ArgInfo *pure = a->conv == 0 && a->pure_root[0] ? a :
                                b->conv == 0 && b->pure_root[0] ? b : NULL;
                if (mut && pure && mut != pure &&
                    clone_tier(o, pure->node->ty, 0) == 0 &&
                    strcmp(resolve_alias(o, mut->root),
                           resolve_alias(o, pure->pure_root)) == 0 &&
                    !(i == 0 && receiver_mut)) {
                    pure->node->flags |= HG_FLAG_EVAL_FIRST;
                    char msg[512];
                    snprintf(msg, sizeof msg,
                             "纯字段读与 mut 借用同根 %s 冲突，已求值重排（只读侧先求值）",
                             mut->root);
                    report_fix(o, "A2", "borrow-shrink", 1, call->span,
                               mut->root, msg);
                    continue;
                }
            }
            if (!a->is_place || !b->is_place) continue;
            const char *ra = resolve_alias(o, a->root);
            const char *rb = resolve_alias(o, b->root);
            if (strcmp(ra, rb) != 0) continue;
            bool same_field = strcmp(a->field, b->field) == 0;
            if (a->conv == 1 && b->conv == 1) {
                if (same_field) {
                    if (o->report_enabled && report_once(o, "A3", call->span, ra))
                        hg_diag_add_fix(o->diags, "E0503", call->span,
                                        "拆成两次调用，或把一侧改为借用参数",
                                        "两个 mut 借用同一位置 %s%s，两处改动无法自动决定可见性",
                                        ra, a->field[0] ? "." : "");
                } else {
                    char msg[512];
                    snprintf(msg, sizeof msg,
                             "同根不相交字段 %s.%s 与 %s.%s 并行 mut 借用，已字段拆分",
                             ra, a->field, rb, b->field);
                    report_fix(o, "A3", "borrow-shrink", 1, call->span, ra, msg);
                }
            } else if ((a->conv == 1 && b->conv == 0) || (a->conv == 0 && b->conv == 1)) {
                ArgInfo *borrow = a->conv == 0 ? a : b;
                if (i == 0 && receiver_mut) {
                    /* xs.push(xs.len()): two-phase borrow */
                    report_fix(o, "A2", "borrow-shrink", 1, call->span, ra,
                               "接收者 mut 借用与参数只读借用同根，已两阶段借用（参数先求值）");
                } else if (same_field) {
                    int tier = clone_tier(o, borrow->node->ty, 0);
                    if (tier == 1 || tier == 2) {
                        borrow->node->flags |= HG_FLAG_AUTOFIX_CLONE;
                        char msg[512];
                        snprintf(msg, sizeof msg,
                                 "只读借用与 mut 借用同根 %s 重叠，只读侧已快照克隆", ra);
                        report_fix(o, "A2", "snapshot", tier, call->span, ra, msg);
                    }
                } else {
                    report_fix(o, "A2", "borrow-shrink", 1, call->span, ra,
                               "同根不相交字段借用重叠，已字段拆分");
                }
            } else if ((a->conv == 2 && b->conv == 0) || (a->conv == 0 && b->conv == 2)) {
                ArgInfo *take = a->conv == 2 ? a : b;
                take->node->flags |= HG_FLAG_AUTOFIX_CLONE;
                char msg[512];
                snprintf(msg, sizeof msg,
                         "take 与只读借用同根 %s 同调用，已克隆交出值、借用读原值", ra);
                report_fix(o, "A2", "clone", 1, call->span, ra, msg);
            }
        }
    }
}

static void visit_call(Own *o, HgNode *n, int ctx) {
    (void)ctx;
    HgNode *callee = hg_node_kid(n, 0);
    ArgInfo args[24];
    int nargs = 0;
    bool receiver_mut = false;
    /* conventions per argument index (excluding receiver) */
    int arg_convs[24];
    int arg_ctx[24];
    for (int i = 0; i < 24; i++) { arg_convs[i] = 0; arg_ctx[i] = 0; }

    if (callee->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(callee, 0);
        const char *method = callee->name;
        char base[128]; base_of(obj->ty, base, sizeof base);
        bool obj_is_var = obj->kind == ND_PATH && var_lookup(o, obj->name) != NULL;
        bool is_module = !obj_is_var &&
            (obj->kind == ND_FIELD_ACCESS ||
             (obj->kind == ND_PATH && (strchr(obj->name, '.') ||
              !hg_decl_lookup(obj->name))));
        if (is_module) {
            /* Shared.new / BufWriter.new take their argument */
            const char *mod = obj->kind == ND_PATH ? obj->name : obj->name;
            if (strcmp(method, "new") == 0 &&
                (strcmp(mod, "Shared") == 0 || strcmp(mod, "SyncShared") == 0 ||
                 strcmp(mod, "Mutex") == 0 || strcmp(mod, "RwLock") == 0 ||
                 strcmp(mod, "BufWriter") == 0))
                arg_convs[0] = 2;
            if (strcmp(mod, "task") == 0 && strcmp(method, "spawn") == 0)
                arg_ctx[0] = OWN_CTX_SPAWN;
            for (size_t i = 1; i < n->kids.len && nargs < 24; i++) {
                ArgInfo *ai = &args[nargs++];
                memset(ai, 0, sizeof *ai);
                ai->node = hg_node_kid(n, i);
                ai->conv = arg_convs[i - 1];
                ai->is_place = place_info(ai->node, ai->root, sizeof ai->root,
                                          ai->field, sizeof ai->field);
            }
        } else {
            int self_conv = 0;
            if (strcmp(base, "Scope") == 0 && strcmp(method, "spawn") == 0)
                arg_ctx[0] = OWN_CTX_SPAWN;
            {
                const char *ft = own_field_ty(o, obj->ty ? obj->ty : "?", method);
                if (ft && strncmp(ft, "fn(", 3) == 0) {
                    char params[8][256], ret[256]; int convs[8], np = 0;
                    parse_fn_ty_own(ft, params, convs, &np, ret, sizeof ret);
                    for (int i = 0; i < np && i < 24; i++) arg_convs[i] = convs[i];
                }
            }
            HgNode *m = hg_method_lookup(base, method);
            if (m) {
                int ai = 0;
                for (size_t i = 0; i < m->kids.len; i++) {
                    HgNode *k = hg_node_kid(m, i);
                    if (k->kind != ND_PARAM) continue;
                    if (k->name && strcmp(k->name, "self") == 0)
                        self_conv = param_conv_of(k);
                    else if (ai < 24) arg_convs[ai++] = param_conv_of(k);
                }
                if ((m->flags & HG_FLAG_MUT) && self_conv == 0) self_conv = 1;
            } else if (is_take_method(method)) self_conv = 2;
            else if (is_mut_method(method)) self_conv = 1;
            if (strcmp(method, "push") == 0 || strcmp(method, "insert") == 0 ||
                strcmp(method, "send") == 0 || strcmp(method, "try_send") == 0)
                arg_convs[0] = 2;
            if (strcmp(method, "insert") == 0) arg_convs[1] = 2;
            /* Sync primitives borrow their handle (interior synchronization);
               guard.set takes the new value. */
            if (strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0 ||
                strcmp(base, "AtomicI64") == 0 || strcmp(base, "AtomicU64") == 0 ||
                strcmp(base, "AtomicBool") == 0 || strcmp(base, "MutexGuard") == 0 ||
                strcmp(base, "RwReadGuard") == 0 || strcmp(base, "RwWriteGuard") == 0)
                self_conv = 0;
            if ((strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwWriteGuard") == 0) &&
                strcmp(method, "set") == 0)
                arg_convs[0] = 2;
            if ((strcmp(base, "MutexGuard") == 0 || strcmp(base, "RwReadGuard") == 0 ||
                 strcmp(base, "RwWriteGuard") == 0) && strcmp(method, "drop") == 0)
                self_conv = 2; /* early unlock consumes the guard */
            receiver_mut = self_conv == 1;
            if (strcmp(base, "SyncShared") == 0 &&
                (self_conv == 1 || strcmp(method, "with_lock") == 0 ||
                 strcmp(method, "with_read") == 0 ||
                 strcmp(method, "with_write") == 0)) {
                char msg[512];
                snprintf(msg, sizeof msg,
                         "SyncShared 可变访问 %s 已锁包装（锁点为本次访问）", method);
                report_fix(o, "A8", "lock-wrap", 2, n->span, method, msg);
            }
            if ((strcmp(base, "Mutex") == 0 && strcmp(method, "with_lock") == 0) ||
                (strcmp(base, "RwLock") == 0 &&
                 (strcmp(method, "with_read") == 0 ||
                  strcmp(method, "with_write") == 0))) {
                char msg[512];
                snprintf(msg, sizeof msg, "%s.%s 已锁包装（锁点为闭包调用）",
                         base, method);
                report_fix(o, "A8", "lock-wrap", 2, n->span, method, msg);
            }
            if ((strcmp(method, "send") == 0 || strcmp(method, "try_send") == 0) &&
                n->kids.len > 1) {
                HgNode *sent = hg_node_kid(n, 1);
                char sb[128]; base_of(sent->ty, sb, sizeof sb);
                if (strcmp(sb, "Shared") == 0) {
                    sent->flags |= HG_FLAG_SYNC_UPGRADE;
                    report_fix(o, "A8", "shared", 2, n->span, "send",
                               "经 channel 发送 Shared，已原地升级 SyncShared");
                } else if (clone_tier(o, sent->ty, 0) == 3 &&
                           strcmp(sb, "Sender") != 0 && strcmp(sb, "Mutex") != 0 &&
                           strcmp(sb, "RwLock") != 0 && strcmp(sb, "AtomicI64") != 0 &&
                           strcmp(sb, "AtomicU64") != 0 && strcmp(sb, "AtomicBool") != 0 &&
                           o->report_enabled) {
                    hg_diag_add_fix(o->diags, "E0406", n->span,
                                    "改用 SyncShared<Mutex<T>> 共享",
                                    "经 channel 发送非 Send 资源 %s，无法自动升级",
                                    sent->ty ? sent->ty : "?");
                }
            }
            ArgInfo *recv = &args[nargs++];
            memset(recv, 0, sizeof *recv);
            recv->node = obj;
            recv->conv = self_conv;
            recv->is_place = place_info(obj, recv->root, sizeof recv->root,
                                        recv->field, sizeof recv->field);
            for (size_t i = 1; i < n->kids.len && nargs < 24; i++) {
                ArgInfo *ai = &args[nargs++];
                memset(ai, 0, sizeof *ai);
                ai->node = hg_node_kid(n, i);
                ai->conv = arg_convs[i - 1];
                ai->is_place = place_info(ai->node, ai->root, sizeof ai->root,
                                          ai->field, sizeof ai->field);
            }
        }
    } else if (callee->kind == ND_PATH) {
        Var *lv = var_lookup(o, callee->name);
        if (lv && strncmp(lv->ty, "fn(", 3) == 0) {
            char params[8][256], ret[256]; int convs[8], np = 0;
            parse_fn_ty_own(lv->ty, params, convs, &np, ret, sizeof ret);
            for (int i = 0; i < np && i < 24; i++) arg_convs[i] = convs[i];
        }
        HgNode *fn = hg_decl_lookup(callee->name);
        if (fn && fn->kind == ND_FN) {
            int ai = 0;
            for (size_t i = 0; i < fn->kids.len && ai < 24; i++) {
                HgNode *k = hg_node_kid(fn, i);
                if (k->kind == ND_PARAM) arg_convs[ai++] = param_conv_of(k);
            }
        }
        for (size_t i = 1; i < n->kids.len && nargs < 24; i++) {
            ArgInfo *ai = &args[nargs++];
            memset(ai, 0, sizeof *ai);
            ai->node = hg_node_kid(n, i);
            ai->conv = arg_convs[i - 1];
            ai->is_place = place_info(ai->node, ai->root, sizeof ai->root,
                                      ai->field, sizeof ai->field);
        }
    } else {
        if (callee->ty && strncmp(callee->ty, "fn(", 3) == 0) {
            char params[8][256], ret[256]; int convs[8], np = 0;
            parse_fn_ty_own(callee->ty, params, convs, &np, ret, sizeof ret);
            for (int i = 0; i < np && i < 24; i++) arg_convs[i] = convs[i];
        }
        visit_expr(o, callee, false);
        for (size_t i = 1; i < n->kids.len && nargs < 24; i++) {
            ArgInfo *ai = &args[nargs++];
            memset(ai, 0, sizeof *ai);
            ai->node = hg_node_kid(n, i);
            ai->is_place = place_info(ai->node, ai->root, sizeof ai->root,
                                      ai->field, sizeof ai->field);
        }
    }

    for (int i = 0; i < nargs; i++)
        if (args[i].conv == 0)
            pure_read_root(args[i].node, args[i].pure_root,
                           sizeof args[i].pure_root);
    check_call_conflicts(o, n, args, nargs, receiver_mut);
    /* visit in evaluation order; take effects applied after all args.
       Receiver (when present) is args[0] only for method calls; arg_ctx
       indexes call arguments, so offset by whether a receiver was added. */
    {
        int offset = (callee->kind == ND_FIELD_ACCESS &&
                      nargs > 0 && args[0].node == hg_node_kid(callee, 0) &&
                      !(hg_node_kid(callee, 0)->kind == ND_PATH &&
                        !var_lookup(o, hg_node_kid(callee, 0)->name) &&
                        (strchr(hg_node_kid(callee, 0)->name, '.') ||
                         !hg_decl_lookup(hg_node_kid(callee, 0)->name)))) ? 1 : 0;
        for (int i = 0; i < nargs; i++) {
            ArgInfo *ai = &args[i];
            int actx = 0;
            if (i >= offset && i - offset < 24) actx = arg_ctx[i - offset];
            if (ai->conv == 2 && !actx) actx = OWN_CTX_ESCAPE;
            visit_expr_ctx(o, ai->node, false, actx);
            if (ai->conv == 1 && ai->is_place)
                mutation_event(o, ai->root, ai->node);
        }
    }
    for (int i = 0; i < nargs; i++)
        if (args[i].conv == 2 && args[i].is_place)
            apply_take(o, args[i].node);
}

/* ---------------- closure capture inference (S6 A5/A8) ------------------- */

static bool parse_fn_ty_own(const char *ty, char params[][256], int *convs,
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
                if (!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || *q == '_'))
                    eff = false;
            if (!eff) break;
            *bang = 0;
        }
    }
    return true;
}

/* field type of a struct receiver (generic args substituted crudely) */
static const char *own_field_ty(Own *o, const char *recv_ty, const char *field) {
    char base[128]; base_of(recv_ty, base, sizeof base);
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
        char inner[256] = "?";
        ty_arg(recv_ty, 0, inner, sizeof inner);
        return own_field_ty(o, hg_arena_strdup(o->arena, inner), field);
    }
    HgNode *decl = hg_decl_lookup(base);
    if (!decl || decl->kind != ND_STRUCT) return NULL;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *f = hg_node_kid(decl, i);
        if (f->kind != ND_FIELD || strcmp(f->name, field) != 0 || !f->kids.len)
            continue;
        const char *ft = hg_type_string(o->arena, hg_node_kid(f, 0));
        /* substitute decl generics with receiver args (token-wise) */
        char buf[512]; size_t j = 0;
        int gi = 0;
        const char *gname[8]; char garg[8][256];
        for (size_t q = 0; q < decl->kids.len && gi < 8; q++) {
            HgNode *g = hg_node_kid(decl, q);
            if (g->kind != ND_GENERIC) continue;
            gname[gi] = g->name;
            if (!ty_arg(recv_ty, gi, garg[gi], sizeof garg[gi]))
                snprintf(garg[gi], sizeof garg[gi], "%s", g->name);
            gi++;
        }
        for (size_t q = 0; ft[q] && j + 1 < sizeof buf;) {
            if ((ft[q] >= 'A' && ft[q] <= 'Z') || (ft[q] >= 'a' && ft[q] <= 'z') || ft[q] == '_') {
                char ident[128]; size_t k = 0;
                while ((ft[q] >= 'A' && ft[q] <= 'Z') || (ft[q] >= 'a' && ft[q] <= 'z') ||
                       (ft[q] >= '0' && ft[q] <= '9') || ft[q] == '_') {
                    if (k + 1 < sizeof ident) ident[k++] = ft[q];
                    q++;
                }
                ident[k] = 0;
                const char *use = ident;
                for (int w = 0; w < gi; w++)
                    if (strcmp(gname[w], ident) == 0) use = garg[w];
                size_t nn = strlen(use);
                if (j + nn >= sizeof buf) break;
                memcpy(buf + j, use, nn); j += nn;
            } else buf[j++] = ft[q++];
        }
        buf[j] = 0;
        return hg_arena_strdup(o->arena, buf);
    }
    return NULL;
}

typedef struct {
    char name[64];
    char ty[256];
    bool is_var;
    int param_conv;
    HgNode *decl_node;
    bool mutated;
    bool taken;
    bool nested_escape;
    bool nested_spawn;
    char mode[24];
} Capture;

typedef struct {
    Own *o;
    Capture caps[32];
    int ncaps;
    char bound[64][64];
    int nbound;
} CapScan;

static bool cap_bound(CapScan *s, const char *name) {
    for (int i = 0; i < s->nbound; i++)
        if (strcmp(s->bound[i], name) == 0) return true;
    return false;
}
static Capture *cap_get(CapScan *s, const char *name) {
    if (cap_bound(s, name)) return NULL;
    for (int i = 0; i < s->ncaps; i++)
        if (strcmp(s->caps[i].name, name) == 0) return &s->caps[i];
    Var *v = var_lookup(s->o, name);
    if (!v || s->ncaps >= 32) return NULL;
    Capture *c = &s->caps[s->ncaps++];
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
    snprintf(c->ty, sizeof c->ty, "%s", v->ty);
    c->is_var = v->is_var;
    c->param_conv = v->param_conv;
    c->decl_node = v->decl_node;
    return c;
}
static void cap_bind_pattern(CapScan *s, HgNode *pat) {
    if (!pat) return;
    if (pat->kind == ND_PATTERN && pat->aux && strcmp(pat->aux, "binding") == 0 &&
        pat->name && s->nbound < 64)
        snprintf(s->bound[s->nbound++], 64, "%s", pat->name);
    if (pat->kind == ND_PATTERN && pat->aux && strcmp(pat->aux, "field") == 0 &&
        pat->kids.len == 0 && pat->name && s->nbound < 64)
        snprintf(s->bound[s->nbound++], 64, "%s", pat->name);
    for (size_t i = 0; i < pat->kids.len; i++)
        cap_bind_pattern(s, hg_node_kid(pat, i));
}

/* argument conventions of a call, for capture scan; returns self conv */
static int cap_call_convs(Own *o, HgNode *n, int *arg_convs, bool *is_spawn_call) {
    *is_spawn_call = false;
    for (int i = 0; i < 24; i++) arg_convs[i] = 0;
    HgNode *callee = hg_node_kid(n, 0);
    if (callee->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(callee, 0);
        const char *method = callee->name;
        char base[128]; base_of(obj->ty, base, sizeof base);
        bool obj_is_var = obj->kind == ND_PATH && var_lookup(o, obj->name) != NULL;
        if (!obj_is_var && obj->kind == ND_PATH &&
            (strcmp(obj->name, "task") == 0 || strcmp(obj->name, "Shared") == 0 ||
             strcmp(obj->name, "SyncShared") == 0 || strcmp(obj->name, "Mutex") == 0 ||
             strcmp(obj->name, "RwLock") == 0 || strcmp(obj->name, "AtomicI64") == 0 ||
             strcmp(obj->name, "AtomicU64") == 0 || strcmp(obj->name, "AtomicBool") == 0 ||
             strcmp(obj->name, "BufWriter") == 0 || strcmp(obj->name, "Channel") == 0 ||
             strcmp(obj->name, "io") == 0 || strcmp(obj->name, "fs") == 0)) {
            if (strcmp(obj->name, "task") == 0 && strcmp(method, "spawn") == 0)
                *is_spawn_call = true;
            if (strcmp(method, "new") == 0) arg_convs[0] = 2;
            return 0;
        }
        if (strcmp(base, "Scope") == 0 && strcmp(method, "spawn") == 0) {
            *is_spawn_call = true;
            return 0;
        }
        const char *ft = own_field_ty(o, obj->ty ? obj->ty : "?", method);
        if (ft && strncmp(ft, "fn(", 3) == 0) {
            char params[8][256], ret[256]; int convs[8], np = 0;
            parse_fn_ty_own(ft, params, convs, &np, ret, sizeof ret);
            for (int i = 0; i < np && i < 24; i++) arg_convs[i] = convs[i];
            return 0;
        }
        HgNode *m = hg_method_lookup(base, method);
        if (m) {
            int self_conv = 0, ai = 0;
            for (size_t i = 0; i < m->kids.len; i++) {
                HgNode *k = hg_node_kid(m, i);
                if (k->kind != ND_PARAM) continue;
                if (k->name && strcmp(k->name, "self") == 0)
                    self_conv = param_conv_of(k);
                else if (ai < 24) arg_convs[ai++] = param_conv_of(k);
            }
            if ((m->flags & HG_FLAG_MUT) && self_conv == 0) self_conv = 1;
            return self_conv;
        }
        if (strcmp(method, "push") == 0 || strcmp(method, "insert") == 0 ||
            strcmp(method, "send") == 0)
            arg_convs[0] = 2;
        if (strcmp(method, "insert") == 0) arg_convs[1] = 2;
        if (is_take_method(method)) return 2;
        if (is_mut_method(method)) return 1;
        return 0;
    }
    if (callee->kind == ND_PATH) {
        Var *v = var_lookup(o, callee->name);
        if (v && strncmp(v->ty, "fn(", 3) == 0) {
            char params[8][256], ret[256]; int convs[8], np = 0;
            parse_fn_ty_own(v->ty, params, convs, &np, ret, sizeof ret);
            for (int i = 0; i < np && i < 24; i++) arg_convs[i] = convs[i];
            return 0;
        }
        HgNode *fn = hg_decl_lookup(callee->name);
        if (fn && fn->kind == ND_FN) {
            int ai = 0;
            for (size_t i = 0; i < fn->kids.len && ai < 24; i++) {
                HgNode *k = hg_node_kid(fn, i);
                if (k->kind == ND_PARAM) arg_convs[ai++] = param_conv_of(k);
            }
        }
    } else if (callee->ty && strncmp(callee->ty, "fn(", 3) == 0) {
        char params[8][256], ret[256]; int convs[8], np = 0;
        parse_fn_ty_own(callee->ty, params, convs, &np, ret, sizeof ret);
        for (int i = 0; i < np && i < 24; i++) arg_convs[i] = convs[i];
    }
    return 0;
}

static void cap_scan(CapScan *s, HgNode *n, int ctx) {
    if (!n) return;
    switch (n->kind) {
    case ND_PATH: {
        if (!strchr(n->name, '.')) {
            Capture *c = cap_get(s, n->name);
            if (c) {
                if (ctx & OWN_CTX_ESCAPE) c->nested_escape = true;
                if (ctx & OWN_CTX_SPAWN) c->nested_spawn = true;
            }
        }
        return;
    }
    case ND_FIELD_ACCESS: {
        char root[64], field[128];
        if (place_info(n, root, sizeof root, field, sizeof field)) {
            Capture *c = cap_get(s, root);
            if (c) {
                if (ctx & OWN_CTX_ESCAPE) c->nested_escape = true;
                if (ctx & OWN_CTX_SPAWN) c->nested_spawn = true;
            }
            return;
        }
        cap_scan(s, hg_node_kid(n, 0), 0);
        return;
    }
    case ND_CLOSURE: {
        int save = s->nbound;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_PARAM && k->name && s->nbound < 64)
                snprintf(s->bound[s->nbound++], 64, "%s", k->name);
        }
        HgNode *body = hg_node_kid(n, n->kids.len - 1);
        cap_scan(s, body, ctx);
        s->nbound = save;
        return;
    }
    case ND_CALL: {
        HgNode *callee = hg_node_kid(n, 0);
        int arg_convs[24];
        bool spawn_call = false;
        int self_conv = cap_call_convs(s->o, n, arg_convs, &spawn_call);
        if (callee->kind == ND_FIELD_ACCESS) {
            HgNode *obj = hg_node_kid(callee, 0);
            char root[64], field[128];
            if (place_info(obj, root, sizeof root, field, sizeof field)) {
                Capture *c = cap_get(s, root);
                if (c) {
                    if (self_conv == 1) c->mutated = true;
                    if (self_conv == 2) c->taken = true;
                }
            } else cap_scan(s, obj, 0);
        } else if (callee->kind == ND_PATH) {
            if (!strchr(callee->name, '.')) cap_get(s, callee->name);
        } else cap_scan(s, callee, 0);
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *a = hg_node_kid(n, i);
            int conv = i - 1 < 24 ? arg_convs[i - 1] : 0;
            int actx = spawn_call ? OWN_CTX_SPAWN :
                       conv == 2 ? OWN_CTX_ESCAPE : 0;
            char root[64], field[128];
            if (place_info(a, root, sizeof root, field, sizeof field)) {
                Capture *c = cap_get(s, root);
                if (c) {
                    if (conv == 1) c->mutated = true;
                    if (conv == 2) c->taken = true;
                    if (actx & OWN_CTX_ESCAPE) c->nested_escape = true;
                    if (actx & OWN_CTX_SPAWN) c->nested_spawn = true;
                }
            } else cap_scan(s, a, actx);
        }
        return;
    }
    case ND_LET: {
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind != ND_TYPE) cap_scan(s, k, 0);
        }
        cap_bind_pattern(s, hg_node_kid(n, 0));
        return;
    }
    case ND_ASSIGN: {
        HgNode *place = hg_node_kid(n, 0);
        HgNode *rhs = hg_node_kid(n, 1);
        char root[64], field[128];
        bool is_place = place_info(place, root, sizeof root, field, sizeof field);
        cap_scan(s, rhs, is_place && field[0] ? OWN_CTX_ESCAPE : 0);
        if (is_place) {
            Capture *c = cap_get(s, root);
            if (c) c->mutated = true;
        } else cap_scan(s, place, 0);
        return;
    }
    case ND_RETURN:
        if (n->kids.len) cap_scan(s, hg_node_kid(n, 0), OWN_CTX_ESCAPE);
        return;
    case ND_STRUCT_LIT:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *fi = hg_node_kid(n, i);
            if (fi->kind == ND_FIELD_INIT && fi->kids.len)
                cap_scan(s, hg_node_kid(fi, 0), OWN_CTX_ESCAPE);
        }
        return;
    case ND_LIST_LIT: case ND_TUPLE_LIT:
        for (size_t i = 0; i < n->kids.len; i++)
            cap_scan(s, hg_node_kid(n, i), OWN_CTX_ESCAPE);
        return;
    case ND_FOR: {
        cap_scan(s, hg_node_kid(n, 1), 0);
        int save = s->nbound;
        cap_bind_pattern(s, hg_node_kid(n, 0));
        cap_scan(s, hg_node_kid(n, 2), 0);
        s->nbound = save;
        return;
    }
    case ND_MATCH: {
        cap_scan(s, hg_node_kid(n, 0), 0);
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            int save = s->nbound;
            cap_bind_pattern(s, hg_node_kid(arm, 0));
            for (size_t j = 1; j < arm->kids.len; j++)
                cap_scan(s, hg_node_kid(arm, j), ctx);
            s->nbound = save;
        }
        return;
    }
    case ND_BLOCK: {
        int save = s->nbound;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *st = hg_node_kid(n, i);
            if (st->kind == ND_EXPR_STMT && (st->flags & HG_FLAG_TAIL))
                cap_scan(s, hg_node_kid(st, 0), ctx);
            else cap_scan(s, st, 0);
        }
        s->nbound = save;
        return;
    }
    case ND_DEFER:
        cap_scan(s, hg_node_kid(n, 0), 0);
        return;
    default:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE || k->kind == ND_PARAM ||
                k->kind == ND_PATTERN || k->kind == ND_GENERIC ||
                k->kind == ND_EFFECT || k->kind == ND_ATTR)
                continue;
            cap_scan(s, k, ctx);
        }
        return;
    }
}

/* Does `name` escape / cross a task boundary anywhere in the current body?
   Approximation for let/assign of closure values (shadowing may over-report
   escape, which only upgrades capture mode). */
static int usage_ctx_scan(Own *o, HgNode *n, const char *name, int ctx) {
    if (!n) return 0;
    int found = 0;
    if (n->kind == ND_PATH && strcmp(n->name, name) == 0) return ctx;
    if (n->kind == ND_CALL) {
        int arg_convs[24];
        bool spawn_call = false;
        cap_call_convs(o, n, arg_convs, &spawn_call);
        found |= usage_ctx_scan(o, hg_node_kid(n, 0), name, 0);
        for (size_t i = 1; i < n->kids.len; i++) {
            int conv = i - 1 < 24 ? arg_convs[i - 1] : 0;
            int actx = spawn_call ? OWN_CTX_SPAWN :
                       conv == 2 ? OWN_CTX_ESCAPE : 0;
            found |= usage_ctx_scan(o, hg_node_kid(n, i), name, actx);
        }
        return found;
    }
    if (n->kind == ND_RETURN && n->kids.len)
        return usage_ctx_scan(o, hg_node_kid(n, 0), name, OWN_CTX_ESCAPE);
    if (n->kind == ND_STRUCT_LIT || n->kind == ND_LIST_LIT ||
        n->kind == ND_TUPLE_LIT) {
        for (size_t i = 0; i < n->kids.len; i++)
            found |= usage_ctx_scan(o, hg_node_kid(n, i), name, OWN_CTX_ESCAPE);
        return found;
    }
    if (n->kind == ND_ASSIGN) {
        HgNode *place = hg_node_kid(n, 0);
        char root[64], field[128];
        bool is_place = place_info(place, root, sizeof root, field, sizeof field);
        found |= usage_ctx_scan(o, hg_node_kid(n, 1), name,
                                is_place && field[0] ? OWN_CTX_ESCAPE : 0);
        return found;
    }
    if (n->kind == ND_BLOCK) {
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *st = hg_node_kid(n, i);
            if (st->kind == ND_EXPR_STMT && (st->flags & HG_FLAG_TAIL))
                found |= usage_ctx_scan(o, hg_node_kid(st, 0), name, ctx);
            else found |= usage_ctx_scan(o, st, name, 0);
        }
        return found;
    }
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind == ND_TYPE || k->kind == ND_PARAM ||
            k->kind == ND_PATTERN || k->kind == ND_GENERIC ||
            k->kind == ND_EFFECT || k->kind == ND_ATTR)
            continue;
        found |= usage_ctx_scan(o, k, name, ctx);
    }
    return found;
}
static int usage_ctx_for_name(Own *o, const char *name) {
    if (!o->cur_body || !name) return 0;
    return usage_ctx_scan(o, o->cur_body, name, OWN_CTX_ESCAPE);
}


/* uses of `name` in body after pos, outside the except subtree */
static int uses_after_except(HgNode *n, const char *name, HgNode *except,
                             int64_t after) {
    if (!n || n == except) return 0;
    int found = 0;
    if (n->kind == ND_PATH && strcmp(n->name, name) == 0 &&
        span_pos(n->span) > after)
        found++;
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind == ND_TYPE || k->kind == ND_PARAM ||
            k->kind == ND_PATTERN || k->kind == ND_GENERIC)
            continue;
        found += uses_after_except(k, name, except, after);
    }
    return found;
}

static bool ty_base_is(const char *ty, const char *base) {
    char b[128]; base_of(ty, b, sizeof b);
    return strcmp(b, base) == 0;
}

static void analyze_closure(Own *o, HgNode *n, int ctx) {
    bool escape = (ctx & OWN_CTX_ESCAPE) != 0;
    bool spawn = (ctx & OWN_CTX_SPAWN) != 0;
    if (spawn) escape = true;
    CapScan scan = {0};
    scan.o = o;
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind == ND_PARAM && k->name && scan.nbound < 64)
            snprintf(scan.bound[scan.nbound++], 64, "%s", k->name);
    }
    HgNode *body = hg_node_kid(n, n->kids.len - 1);
    cap_scan(&scan, body, OWN_CTX_ESCAPE /* tail/return escape the closure */);

    char plan[8192];
    int id = o->closure_counter++;
    snprintf(plan, sizeof plan, "%d\n", id);
    for (int gi = 0; gi < o->ngen; gi++)
        for (int bi = 0; bi < o->ngeneric_bounds[gi]; bi++) {
            char line[192];
            snprintf(line, sizeof line, "dict\t%s\t%s\n",
                     o->generics[gi], o->generic_bounds[gi][bi]);
            strncat(plan, line, sizeof plan - strlen(plan) - 1);
        }

    for (int i = 0; i < scan.ncaps; i++) {
        Capture *c = &scan.caps[i];
        Var *v = var_lookup(o, c->name);
        if (v) check_read(o, v, "", n);
        int tier = clone_tier(o, c->ty, 0);
        bool is_shared = ty_base_is(c->ty, "Shared");
        bool is_sync = ty_base_is(c->ty, "SyncShared");
        bool is_sender = ty_base_is(c->ty, "Sender");
        bool sync_handle = ty_base_is(c->ty, "Mutex") || ty_base_is(c->ty, "RwLock") ||
                           ty_base_is(c->ty, "AtomicI64") ||
                           ty_base_is(c->ty, "AtomicU64") ||
                           ty_base_is(c->ty, "AtomicBool");
        bool resource = tier == 3 && !is_sender && !sync_handle &&
                        !ty_base_is(c->ty, "Receiver") &&
                        !ty_base_is(c->ty, "JoinHandle") &&
                        !ty_base_is(c->ty, "Scope");
        char msg[640];
        if (spawn) {
            if (resource) {
                if (o->report_enabled)
                    hg_diag_add_fix(o->diags, "E0406", n->span,
                                    "改用 SyncShared<Mutex<T>> 共享，或在 spawn 前完成使用",
                                    "跨任务闭包捕获非 Send 资源 %s（%s），无法自动升级",
                                    c->name, c->ty);
                snprintf(c->mode, sizeof c->mode, "clone");
            } else if (is_shared) {
                snprintf(c->mode, sizeof c->mode, "sync-shared");
                snprintf(msg, sizeof msg,
                         "跨任务捕获 Shared %s，已原地升级 SyncShared（原子计数+锁）",
                         c->name);
                report_fix(o, "A8", "shared", 2, n->span, c->name, msg);
            } else if (is_sync || is_sender || sync_handle ||
                       ty_base_is(c->ty, "Receiver") ||
                       ty_base_is(c->ty, "JoinHandle") ||
                       ty_base_is(c->ty, "Scope")) {
                /* handle capture: move when this is the last use, so e.g.
                   a Sender moved into a task closes the channel when the
                   task ends (clone would keep the original alive) */
                bool handle = is_sender || sync_handle ||
                              ty_base_is(c->ty, "Receiver") ||
                              ty_base_is(c->ty, "JoinHandle") ||
                              ty_base_is(c->ty, "Scope");
                if (handle && o->cur_body &&
                    uses_after_except(o->cur_body, c->name, n,
                                      span_pos(n->span)) == 0) {
                    snprintf(c->mode, sizeof c->mode, "move");
                    if (v) { v->state = 1; v->moved_span = n->span; }
                } else {
                    snprintf(c->mode, sizeof c->mode, "clone");
                }
            } else if (c->is_var) {
                snprintf(c->mode, sizeof c->mode, "shared-mutex");
                snprintf(msg, sizeof msg,
                         "跨任务捕获可变变量 %s，已包装共享单元+锁（锁点为闭包调用）",
                         c->name);
                report_fix(o, "A8", "lock-wrap", 2, n->span, c->name, msg);
            } else if (tier == 0) {
                snprintf(c->mode, sizeof c->mode, "clone");
            } else {
                snprintf(c->mode, sizeof c->mode, "clone-sync");
                snprintf(msg, sizeof msg,
                         "跨任务捕获不可变值 %s，已升级 SyncShared 快照", c->name);
                report_fix(o, "A8", "shared", 2, n->span, c->name, msg);
            }
        } else if (escape) {
            if (resource) {
                if (o->report_enabled)
                    hg_diag_add_fix(o->diags, "E0404", n->span,
                                    "先 let g = Shared.new(资源) 再捕获，或改参数传入",
                                    "逃逸闭包捕获资源 %s（%s），析构时机无法自动决定",
                                    c->name, c->ty);
                snprintf(c->mode, sizeof c->mode, "clone");
            } else if (c->is_var) {
                snprintf(c->mode, sizeof c->mode, "shared-cell");
                snprintf(msg, sizeof msg,
                         "逃逸闭包捕获 var %s，已改共享单元（闭包内改动外部可见）",
                         c->name);
                report_fix(o, "A5", "shared", 2, n->span, c->name, msg);
            } else {
                snprintf(c->mode, sizeof c->mode, "clone");
                int ctier = (tier == 0 || is_shared || is_sync || is_sender ||
                             ty_base_is(c->ty, "Weak") ||
                             strncmp(c->ty, "fn(", 3) == 0 ||
                             is_generic_name(c->ty, o->generics, o->ngen)) ? 1 : 2;
                snprintf(msg, sizeof msg, "逃逸闭包克隆捕获 %s", c->name);
                report_fix(o, "A5", "clone", ctier, n->span, c->name, msg);
            }
        } else {
            snprintf(c->mode, sizeof c->mode, "borrow");
            snprintf(msg, sizeof msg, "不逃逸闭包借捕获 %s", c->name);
            report_fix(o, "A5", "borrow-shrink", 1, n->span, c->name, msg);
            if (resource && c->taken && o->report_enabled)
                hg_diag_add_fix(o->diags, "E0501", n->span,
                                "在闭包外完成消费，或改 take 参数传入",
                                "借捕获资源 %s 在闭包内被交出，重复调用将双消费",
                                c->name);
        }
        if (c->mutated && !c->is_var && c->param_conv == -1 &&
            strcmp(c->mode, "borrow") == 0 && o->report_enabled) {
            /* assignment to a let capture: only when actually assigned;
               mut-method mutation of a let container is COW-cloned instead */
        }
        if ((strcmp(c->mode, "shared-cell") == 0 ||
             strcmp(c->mode, "shared-mutex") == 0) && c->decl_node)
            c->decl_node->flags |= HG_FLAG_CELL_CAPTURE;
        if (c->mutated) mutation_event(o, c->name, n);
        char line[640];
        snprintf(line, sizeof line, "cap\t%s\t%s\t%s\n", c->name, c->mode, c->ty);
        strncat(plan, line, sizeof plan - strlen(plan) - 1);
    }
    n->aux = hg_arena_strdup(o->arena, plan);

    /* analyze body with params + capture bindings */
    size_t save_vars = o->vars.len;
    int save_scope = o->scope;
    o->scope++;
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind != ND_PARAM || !k->name) continue;
        const char *pty = k->ty ? k->ty :
            (k->kids.len ? hg_type_string(o->arena, hg_node_kid(k, 0)) : "?");
        var_add(o, k->name, pty, (k->flags & HG_FLAG_MUT) != 0,
                param_conv_of(k), k);
    }
    for (int i = 0; i < scan.ncaps; i++) {
        Capture *c = &scan.caps[i];
        char vty[300];
        snprintf(vty, sizeof vty, "%s", c->ty);
        int conv = -1;
        bool is_var = c->is_var;
        if (strcmp(c->mode, "borrow") == 0) {
            conv = c->mutated ? 1 : 0;
            is_var = c->mutated;
        } else if (strcmp(c->mode, "shared-cell") == 0 ||
                   strcmp(c->mode, "shared-mutex") == 0) {
            conv = 1;
            is_var = true;
        } else if (strcmp(c->mode, "sync-shared") == 0) {
            char inner[256] = "?";
            ty_arg(c->ty, 0, inner, sizeof inner);
            snprintf(vty, sizeof vty, "SyncShared<%s>", inner);
            is_var = false;
        } else {
            is_var = false;
        }
        Var *cv = var_add(o, c->name, vty, is_var, conv, c->decl_node);
        snprintf(cv->capture_mode, sizeof cv->capture_mode, "%s", c->mode);
    }
    if (body->kind == ND_BLOCK) visit_block(o, body, true, OWN_CTX_ESCAPE);
    else visit_expr_ctx(o, body, true, OWN_CTX_ESCAPE);
    o->vars.len = save_vars;
    o->scope = save_scope;
}

static void visit_expr(Own *o, HgNode *n, bool return_ctx) {
    visit_expr_ctx(o, n, return_ctx, 0);
}
static void visit_expr_ctx(Own *o, HgNode *n, bool return_ctx, int ctx) {
    if (!n) return;
    o->seq++;
    switch (n->kind) {
    case ND_PATH: {
        Var *v = var_lookup(o, n->name);
        if (v) check_read(o, v, "", n);
        break;
    }
    case ND_FIELD_ACCESS: {
        char root[64], field[128];
        if (place_info(n, root, sizeof root, field, sizeof field)) {
            Var *v = var_lookup(o, root);
            if (v) { check_read(o, v, field, n); break; }
        }
        visit_expr(o, hg_node_kid(n, 0), false);
        break;
    }
    case ND_INDEX: {
        HgNode *obj = hg_node_kid(n, 0);
        char root[64], field[128];
        if (place_info(obj, root, sizeof root, field, sizeof field)) {
            Var *v = var_lookup(o, root);
            if (v) check_read(o, v, field, obj);
            else visit_expr(o, obj, false);
        } else visit_expr(o, obj, false);
        visit_expr(o, hg_node_kid(n, 1), false);
        break;
    }
    case ND_CALL: visit_call(o, n, ctx); break;
    case ND_STRING:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *part = hg_node_kid(n, i);
            for (size_t j = 0; j < part->kids.len; j++)
                visit_expr(o, hg_node_kid(part, j), false);
        }
        break;
    case ND_BINARY: {
        visit_expr(o, hg_node_kid(n, 0), false);
        if (strcmp(n->name, "&&") == 0 || strcmp(n->name, "||") == 0) {
            size_t sn;
            Snap *snap = snap_take(o, &sn);
            visit_expr_ctx(o, hg_node_kid(n, 1), false, ctx);
            size_t sn2; Snap *after = snap_take(o, &sn2); (void)sn2;
            snap_restore(o, snap, sn);
            snap_merge(o, after, sn);
        } else visit_expr(o, hg_node_kid(n, 1), false);
        break;
    }
    case ND_IF: {
        HgNode *cond = hg_node_kid(n, 0);
        o->scope++;
        if (cond->kind == ND_LET) {
            HgNode *init = hg_node_kid(cond, cond->kids.len - 1);
            visit_expr(o, init, false);
            char root[64], field[128];
            const char *alias = place_info(init, root, sizeof root, field, sizeof field)
                                ? root : NULL;
            add_pattern_vars(o, hg_node_kid(cond, 0), alias);
        } else visit_expr(o, cond, false);
        size_t sn;
        Snap *snap = snap_take(o, &sn);
        visit_block(o, hg_node_kid(n, 1), return_ctx, ctx);
        size_t sn2; Snap *after_then = snap_take(o, &sn2); (void)sn2;
        snap_restore(o, snap, sn);
        if (n->kids.len > 2) {
            HgNode *els = hg_node_kid(n, 2);
            if (els->kind == ND_BLOCK) visit_block(o, els, return_ctx, ctx);
            else visit_expr_ctx(o, els, return_ctx, ctx);
        }
        snap_merge(o, after_then, sn);
        scope_pop_vars(o, o->scope);
        o->scope--;
        break;
    }
    case ND_MATCH: {
        HgNode *scrut = hg_node_kid(n, 0);
        visit_expr(o, scrut, false);
        char root[64], field[128];
        const char *alias = place_info(scrut, root, sizeof root, field, sizeof field)
                            ? root : NULL;
        size_t sn;
        Snap *snap = snap_take(o, &sn);
        Snap *merged = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            snap_restore(o, snap, sn);
            o->scope++;
            add_pattern_vars(o, hg_node_kid(arm, 0), alias);
            for (size_t j = 1; j < arm->kids.len; j++) {
                HgNode *k = hg_node_kid(arm, j);
                if (k->kind == ND_BLOCK) visit_block(o, k, return_ctx, ctx);
                else visit_expr_ctx(o, k, return_ctx, ctx);
            }
            scope_pop_vars(o, o->scope);
            o->scope--;
            size_t sn2; Snap *after = snap_take(o, &sn2); (void)sn2;
            if (!merged) merged = after;
            else {
                /* fold this arm into merged */
                size_t sn2; Snap *cur = snap_take(o, &sn2); (void)sn2;
                snap_restore(o, merged, sn);
                snap_merge(o, cur, sn);
                { size_t sn2; merged = snap_take(o, &sn2); (void)sn2; }
            }
        }
        if (merged) {
            snap_restore(o, snap, sn);
            snap_merge(o, merged, sn);
        }
        break;
    }
    case ND_WHILE: {
        HgNode *cond = hg_node_kid(n, 0);
        o->scope++;
        if (cond->kind == ND_LET) {
            HgNode *init = hg_node_kid(cond, cond->kids.len - 1);
            visit_expr(o, init, false);
            add_pattern_vars(o, hg_node_kid(cond, 0), NULL);
        } else visit_expr(o, cond, false);
        size_t sn;
        Snap *snap = snap_take(o, &sn);
        visit_block(o, hg_node_kid(n, 1), false, 0);
        size_t sn2; Snap *after = snap_take(o, &sn2); (void)sn2;
        snap_restore(o, snap, sn);
        snap_merge(o, after, sn);
        scope_pop_vars(o, o->scope);
        o->scope--;
        break;
    }
    case ND_FOR: {
        HgNode *iter = hg_node_kid(n, 1);
        visit_expr(o, iter, false);
        char root[64], field[128];
        bool have_root = place_info(iter, root, sizeof root, field, sizeof field);
        if (!have_root && iter->kind == ND_CALL) {
            /* for x in xs.span() / xs.iter() */
            HgNode *callee = hg_node_kid(iter, 0);
            if (callee->kind == ND_FIELD_ACCESS)
                have_root = place_info(hg_node_kid(callee, 0), root, sizeof root,
                                       field, sizeof field);
        }
        o->scope++;
        add_pattern_vars(o, hg_node_kid(n, 0), NULL);
        if (have_root && o->nloops < 16) {
            snprintf(o->loops[o->nloops].root, 64, "%s", resolve_alias(o, root));
            o->loops[o->nloops].reported = false;
            o->nloops++;
        }
        size_t sn;
        Snap *snap = snap_take(o, &sn);
        visit_block(o, hg_node_kid(n, 2), false, 0);
        size_t sn2; Snap *after = snap_take(o, &sn2); (void)sn2;
        snap_restore(o, snap, sn);
        snap_merge(o, after, sn);
        if (have_root && o->nloops > 0) o->nloops--;
        scope_pop_vars(o, o->scope);
        o->scope--;
        break;
    }
    case ND_LOOP: {
        size_t sn;
        Snap *snap = snap_take(o, &sn);
        visit_block(o, hg_node_kid(n, 0), false, 0);
        size_t sn2; Snap *after = snap_take(o, &sn2); (void)sn2;
        snap_restore(o, snap, sn);
        snap_merge(o, after, sn);
        break;
    }
    case ND_RETURN:
        if (n->kids.len) {
            HgNode *e = hg_node_kid(n, 0);
            check_return_place(o, e);
            visit_expr_ctx(o, e, true, OWN_CTX_ESCAPE);
        }
        break;
    case ND_CLOSURE:
        analyze_closure(o, n, ctx);
        break;
    case ND_STRUCT_LIT:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *fi = hg_node_kid(n, i);
            if (fi->kind == ND_FIELD_INIT && fi->kids.len) {
                check_escape_place(o, hg_node_kid(fi, 0));
                visit_expr_ctx(o, hg_node_kid(fi, 0), false, OWN_CTX_ESCAPE);
            }
        }
        break;
    case ND_LIST_LIT:
    case ND_TUPLE_LIT:
        for (size_t i = 0; i < n->kids.len; i++) {
            check_escape_place(o, hg_node_kid(n, i));
            visit_expr_ctx(o, hg_node_kid(n, i), false, OWN_CTX_ESCAPE);
        }
        break;
    case ND_BLOCK: visit_block(o, n, return_ctx, ctx); break;
    case ND_UNSAFE: visit_block(o, hg_node_kid(n, 0), return_ctx, ctx); break;
    default:
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE || k->kind == ND_PARAM ||
                k->kind == ND_PATTERN || k->kind == ND_GENERIC ||
                k->kind == ND_EFFECT || k->kind == ND_ATTR)
                continue;
            visit_expr_ctx(o, k, false, ctx);
        }
        break;
    }
    if (return_ctx && (n->kind == ND_PATH || n->kind == ND_FIELD_ACCESS))
        check_return_place(o, n);
}

static void visit_stmt(Own *o, HgNode *n) {
    o->seq++;
    switch (n->kind) {
    case ND_LET: {
        HgNode *pat = hg_node_kid(n, 0);
        HgNode *init = NULL;
        const char *annot = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE) annot = hg_type_string(o->arena, k);
            else init = k;
        }
        if (init) {
            int ictx = 0;
            if (pat->aux && strcmp(pat->aux, "binding") == 0 && pat->name)
                ictx = usage_ctx_for_name(o, pat->name);
            visit_expr_ctx(o, init, false, ictx);
        }
        bool is_var = (n->flags & HG_FLAG_VAR) != 0;
        if (pat->aux && strcmp(pat->aux, "binding") == 0 && pat->name) {
            const char *ty = annot ? annot : (pat->ty ? pat->ty :
                             (init && init->ty ? init->ty : "?"));
            Var *v = var_add(o, pat->name, ty, is_var, -1, n);
            if (init) {
                char root[64], field[128];
                if (place_info(init, root, sizeof root, field, sizeof field) &&
                    var_lookup(o, root))
                    snprintf(v->alias_root, sizeof v->alias_root, "%s", root);
                /* Span derivation: xs.span(), xs[a..b], xs.slice(..) */
                HgNode *src = NULL;
                if (init->kind == ND_INDEX &&
                    hg_node_kid(init, 1)->kind == ND_RANGE)
                    src = hg_node_kid(init, 0);
                else if (init->kind == ND_CALL) {
                    HgNode *callee = hg_node_kid(init, 0);
                    if (callee->kind == ND_FIELD_ACCESS &&
                        (strcmp(callee->name, "span") == 0 ||
                         strcmp(callee->name, "slice") == 0))
                        src = hg_node_kid(callee, 0);
                }
                if (src && place_info(src, root, sizeof root, field, sizeof field))
                    snprintf(v->span_src, sizeof v->span_src, "%s", root);
                else if (init->kind == ND_PATH) {
                    Var *iv = var_lookup(o, init->name);
                    if (iv && iv->span_src[0])
                        snprintf(v->span_src, sizeof v->span_src, "%s", iv->span_src);
                }
            }
        } else {
            char root[64], field[128];
            const char *alias = init &&
                place_info(init, root, sizeof root, field, sizeof field)
                ? root : NULL;
            add_pattern_vars(o, pat, alias);
        }
        break;
    }
    case ND_ASSIGN: {
        HgNode *place = hg_node_kid(n, 0);
        HgNode *rhs = hg_node_kid(n, 1);
        char root[64], field[128];
        bool is_place = place_info(place, root, sizeof root, field, sizeof field);
        {
            int rctx = 0;
            if (is_place && field[0]) rctx = OWN_CTX_ESCAPE;
            else if (is_place) rctx = usage_ctx_for_name(o, root);
            visit_expr_ctx(o, rhs, false, rctx);
        }
        if (strcmp(n->name, "=") != 0) {
            /* compound: read + mutate */
            if (is_place) {
                Var *v = var_lookup(o, root);
                if (v) check_read(o, v, field, place);
                mutation_event(o, root, place);
            } else visit_expr(o, place, false);
        } else if (is_place && !field[0]) {
            Var *v = var_lookup(o, root);
            mutation_event(o, root, place);
            if (v) {
                v->state = 0;
                v->npartial = 0;
                v->nmoved = 0;
                v->reported_reuse = false;
                v->alias_root[0] = 0;
                v->span_src[0] = 0;
                char rroot[64], rfield[128];
                if (place_info(rhs, rroot, sizeof rroot, rfield, sizeof rfield) &&
                    var_lookup(o, rroot))
                    snprintf(v->alias_root, sizeof v->alias_root, "%s", rroot);
            }
        } else if (is_place) {
            check_escape_place(o, rhs);
            {
                HgNode *pobj = hg_node_kid(place, 0);
                char pb[128]; base_of(pobj->ty, pb, sizeof pb);
                if (strcmp(pb, "SyncShared") == 0)
                    report_fix(o, "A8", "lock-wrap", 2, place->span, root,
                               "SyncShared 字段写入已锁包装（锁点为本次写入）");
            }
            mutation_event(o, root, place);
            Var *v = var_lookup(o, root);
            if (v) { /* field rebind clears partial move of that field */
                for (int i = 0; i < v->npartial; i++)
                    if (strcmp(v->partial[i], field) == 0) {
                        memmove(&v->partial[i], &v->partial[i + 1],
                                sizeof v->partial[0] * (v->npartial - i - 1));
                        v->npartial--;
                        break;
                    }
            }
        } else {
            visit_expr(o, place, false);
        }
        break;
    }
    case ND_DEFER:
        /* defer captures borrow at registration, evaluates at block exit
           (SPEC §4.4): closures inside are non-escaping borrow captures */
        visit_expr_ctx(o, hg_node_kid(n, 0), false, OWN_CTX_DEFER);
        break;
    case ND_EXPR_STMT:
        visit_expr(o, hg_node_kid(n, 0), false);
        break;
    default:
        visit_expr(o, n, false);
        break;
    }
}

static void visit_block(Own *o, HgNode *block, bool tail_return, int ctx) {
    if (!block) return;
    o->scope++;
    for (size_t i = 0; i < block->kids.len; i++) {
        HgNode *s = hg_node_kid(block, i);
        if (s->kind == ND_EXPR_STMT && (s->flags & HG_FLAG_TAIL)) {
            HgNode *e = hg_node_kid(s, 0);
            if (tail_return) check_return_place(o, e);
            visit_expr_ctx(o, e, tail_return,
                           tail_return ? ctx | OWN_CTX_ESCAPE : ctx);
        } else visit_stmt(o, s);
    }
    scope_pop_vars(o, o->scope);
    o->scope--;
}

/* ---------------- last-use pre-pass --------------------------------------- */

static void last_use_walk(Own *o, HgNode *n) {
    if (!n) return;
    o->seq++;
    if (n->kind == ND_PATH && n->name && !strchr(n->name, '.'))
        hg_hash_put(o->last_use, hg_arena_strdup(o->arena, n->name),
                    (void *)(intptr_t)span_pos(n->span));
    if (n->kind == ND_FIELD_ACCESS) {
        char root[64], field[128];
        if (place_info(n, root, sizeof root, field, sizeof field))
            hg_hash_put(o->last_use, hg_arena_strdup(o->arena, root),
                        (void *)(intptr_t)span_pos(n->span));
    }
    for (size_t i = 0; i < n->kids.len; i++)
        last_use_walk(o, hg_node_kid(n, i));
}

/* ---------------- A6 recursive types -------------------------------------- */

static bool ty_mentions_base(const char *ty, const char *base) {
    /* identifier-token scan */
    for (const char *p = ty; *p;) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p == '_') {
            char ident[128];
            size_t k = 0;
            while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') {
                if (k + 1 < sizeof ident) ident[k++] = *p;
                p++;
            }
            ident[k] = 0;
            if (strcmp(ident, base) == 0) return true;
        } else p++;
    }
    return false;
}
/* Does the field type reach `base` without heap indirection?
   Option/Result/tuple layers are value containers, so the field is
   heap-boxed; List/Shared/Weak/fn/dyn already indirect. */
static bool contains_unboxed_self(const char *ty, const char *base) {
    if (strcmp(ty, base) == 0) return true;
    char fb[128]; base_of(ty, fb, sizeof fb);
    static const char *heap[] = {"List","Map","Set","Deque","Shared",
        "SyncShared","Weak","Span","Channel","Sender","Receiver",NULL};
    for (int i = 0; heap[i]; i++) if (strcmp(fb, heap[i]) == 0) return false;
    if (strncmp(ty, "fn(", 3) == 0 || strncmp(ty, "dyn ", 4) == 0) return false;
    if (strcmp(fb, "Option") == 0 || strcmp(fb, "Result") == 0) {
        char a[256];
        for (int i = 0; i < 2; i++)
            if (ty_arg(ty, i, a, sizeof a) && contains_unboxed_self(a, base))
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
                    return contains_unboxed_self(e, base);
                }
                d--;
            } else if (*q == ',' && d == 0) {
                char e[256];
                snprintf(e, sizeof e, "%.*s", (int)(q - start), start);
                if (contains_unboxed_self(e, base)) return true;
                start = q + 1;
            }
        }
    }
    return false;
}
static void check_recursive_decl(Own *o, HgNode *decl) {
    const char *base = decl->name;
    for (size_t i = 0; i < decl->kids.len; i++) {
        HgNode *k = hg_node_kid(decl, i);
        HgNode *fields[32];
        int nf = 0;
        if (k->kind == ND_FIELD) fields[nf++] = k;
        else if (k->kind == ND_VARIANT)
            for (size_t j = 0; j < k->kids.len && nf < 32; j++) {
                HgNode *f = hg_node_kid(k, j);
                if (f->kind == ND_FIELD) fields[nf++] = f;
            }
        for (int fi = 0; fi < nf; fi++) {
            HgNode *f = fields[fi];
            if (!f->kids.len) continue;
            const char *ft = hg_type_string(o->arena, hg_node_kid(f, 0));
            if (decl->kind == ND_STRUCT && strcmp(ft, base) != 0) {
                HgNode *other = hg_decl_lookup(ft);
                if (other && other->kind == ND_STRUCT) {
                    for (size_t q = 0; q < other->kids.len; q++) {
                        HgNode *of = hg_node_kid(other, q);
                        if (of->kind == ND_FIELD && of->kids.len &&
                            strcmp(hg_type_string(o->arena, hg_node_kid(of, 0)),
                                   base) == 0 &&
                            o->report_enabled)
                            hg_diag_add_fix(o->diags, "E0405", f->span,
                                            "经 Option/List/Shared 间接持有",
                                            "结构体 '%s' 与 '%s' 直接互包含，尺寸无限",
                                            base, ft);
                    }
                }
            }
            if (!ty_mentions_base(ft, base)) continue;
            char fb[128]; base_of(ft, fb, sizeof fb);
            if (strcmp(ft, base) == 0 && decl->kind == ND_STRUCT) {
                /* direct self-contain already E0405 in checker */
            } else if (contains_unboxed_self(ft, base)) {
                char msg[512];
                snprintf(msg, sizeof msg,
                         "递归类型 %s 的字段 %s 已自动堆装箱", base, ft);
                report_fix(o, "A6", "box", 1, f->span, base, msg);
            } else if (strcmp(fb, "List") == 0 || strcmp(fb, "Map") == 0 ||
                       strcmp(fb, "Set") == 0 || strcmp(fb, "Deque") == 0) {
                char msg[512];
                snprintf(msg, sizeof msg,
                         "递归类型 %s 经容器 %s 间接持有，已自动装箱", base, fb);
                report_fix(o, "A6", "box", 1, f->span, base, msg);
            }
            /* explicit Shared/Weak/container indirection: already heap */
        }
    }
}

/* ---------------- driver --------------------------------------------------- */

static bool in_main_file(Own *o, HgNode *item) {
    return item->span.file && o->main_file &&
           strcmp(item->span.file, o->main_file) == 0;
}
static bool fn_is_strict(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_ATTR && k->name && strcmp(k->name, "strict") == 0)
            return true;
    }
    return false;
}
static void analyze_fn(Own *o, HgNode *fn, const char *self_ty, HgNode *impl) {
    HgNode *body = NULL;
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_BLOCK) body = hg_node_kid(fn, i);
    if (!body) return;
    o->fn_strict = fn_is_strict(fn);
    o->ngen = 0;
    for (int src = 0; src < 2; src++) {
        HgNode *holder = src == 0 ? impl : fn;
        if (!holder) continue;
        for (size_t i = 0; i < holder->kids.len && o->ngen < 16; i++) {
            HgNode *g = hg_node_kid(holder, i);
            if (g->kind == ND_GENERIC) {
                int gi = o->ngen++;
                snprintf(o->generics[gi], 64, "%s", g->name);
                o->ngeneric_bounds[gi] = 0;
                for (size_t j = 0; j < g->kids.len &&
                     o->ngeneric_bounds[gi] < 8; j++) {
                    HgNode *b = hg_node_kid(g, j);
                    if (b->kind == ND_TYPE)
                        snprintf(o->generic_bounds[gi][o->ngeneric_bounds[gi]++],
                                 64, "%s", b->name);
                }
            }
        }
    }
    o->vars.len = 0;
    o->last_use = hg_hash_new();
    o->seq = 0;
    last_use_walk(o, body);
    o->seq = 0;
    o->scope = 0;
    o->nloops = 0;
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM || !k->name) continue;
        const char *pty = strcmp(k->name, "self") == 0
            ? (self_ty ? self_ty : "?")
            : (k->kids.len ? hg_type_string(o->arena, hg_node_kid(k, 0)) : "?");
        var_add(o, k->name, pty, (k->flags & HG_FLAG_MUT) != 0, param_conv_of(k), k);
    }
    o->self_ty = self_ty;
    o->cur_body = body;
    visit_block(o, body, true, OWN_CTX_ESCAPE);
    o->cur_body = NULL;
    hg_hash_free(o->last_use);
    o->last_use = NULL;
}

void hg_analyze_ownership(HgArena *arena, HgNode *mod, HgDiags *diags,
                          const char *main_file, bool strict, int autofix_budget) {
    Own o = {0};
    o.arena = arena;
    o.diags = diags;
    o.main_file = main_file;
    o.strict_global = strict;
    o.budget = autofix_budget;
    o.reported = hg_hash_new();
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        o.report_enabled = in_main_file(&o, item);
        if (item->kind == ND_STRUCT || item->kind == ND_ENUM) {
            if (o.report_enabled) check_recursive_decl(&o, item);
        }
        else if (item->kind == ND_FN)
            analyze_fn(&o, item, NULL, NULL);
        else if (item->kind == ND_IMPL) {
            const char *target = "?";
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                    target = hg_type_string(arena, k);
            }
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) {
                    o.report_enabled = in_main_file(&o, k);
                    analyze_fn(&o, k, target, item);
                }
            }
        } else if (item->kind == ND_TRAIT) {
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) analyze_fn(&o, k, "Self", item);
            }
        } else if (item->kind == ND_TEST) {
            o.fn_strict = false;
            o.ngen = 0;
            o.vars.len = 0;
            o.last_use = hg_hash_new();
            o.seq = 0;
            if (item->kids.len) last_use_walk(&o, hg_node_kid(item, 0));
            o.seq = 0;
            o.scope = 0;
            if (item->kids.len) visit_block(&o, hg_node_kid(item, 0), false, 0);
            hg_hash_free(o.last_use);
            o.last_use = NULL;
        }
    }
    if (o.budget >= 0 && o.tier2_count > o.budget)
        hg_diag_add_fix(diags, "E0508", mod->span,
                        "显式写 .copy() 降低档②处数，或调高 --autofix-budget",
                        "档②自动修 %d 处，超过预算 %d", o.tier2_count, o.budget);
    hg_vec_free(&o.vars);
    hg_hash_free(o.reported);
}
