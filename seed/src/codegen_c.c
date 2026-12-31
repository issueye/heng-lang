#define _DEFAULT_SOURCE 1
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
    HgArena *arena;
    HgDiags *diags;
    HgNode *mod;
    char *buf; size_t len, cap;
    int tmp_counter;
    int guard_counter;
    const char *ret_ty;
    const char *self_ty;
    HgVec scopes;      /* Scope* */
    HgVec cleanups;    /* Cleanup* */
    HgVec decls;       /* char* hoisted declarations for current fn */
    HgVec loops;       /* LoopInfo* */
    bool failed;
} Gen;

static void emit(Gen *g, const char *fmt, ...) {
    char tmp[8192];
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    size_t n = strlen(tmp);
    if (g->len + n + 1 > g->cap) {
        g->cap = (g->len + n + 1) * 2 + 4096;
        g->buf = realloc(g->buf, g->cap);
        if (!g->buf) { fprintf(stderr, "heng: out of memory\n"); exit(1); }
    }
    memcpy(g->buf + g->len, tmp, n + 1);
    g->len += n;
}
static char *arena_printf(Gen *g, const char *fmt, ...) {
    char tmp[4096];
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    return hg_arena_strdup(g->arena, tmp);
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
    const char *lb = ty ? strchr(ty, '[') : NULL;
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
static const char *c_type(Gen *g, const char *ty) {
    if (!ty || strcmp(ty, "?") == 0) return "int64_t";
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
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0 ||
        strcmp(ty, "Chars") == 0) return "HgString";
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
        strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0)
        return "HgList";
    if (strcmp(base, "Span") == 0) return "HgSpan";
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Weak") == 0 || strcmp(base, "dyn") == 0)
        return "void *";
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0)
        return arena_printf(g, "Hg_%s", mangle(g, ty));
    if (ty[0] == '*') return "void *";
    if (ty[0] == '(') return "int64_t"; /* tuple values: E0901 at use site */
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM))
        return hg_arena_strdup(g->arena, base);
    if (strcmp(base, "Error") == 0 && hg_decl_lookup("Error"))
        return "Error";
    return "int64_t";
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
static bool is_droppable_rec(Gen *g, const char *ty, int depth) {
    if (!ty || depth > 16) return false;
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) return true;
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "List") == 0 || strcmp(base, "Shared") == 0 ||
        strcmp(base, "SyncShared") == 0)
        return true;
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
                is_droppable_rec(g, hg_type_string(g->arena, hg_node_kid(f, 0)), depth + 1))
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
                    is_droppable_rec(g, hg_type_string(g->arena, hg_node_kid(f, 0)), depth + 1))
                    return true;
            }
        }
    }
    return false;
}
static bool is_droppable(Gen *g, const char *ty) { return is_droppable_rec(g, ty, 0); }
static char *clone_fn(Gen *g, const char *ty) { return arena_printf(g, "hg_clone_%s", mangle(g, ty)); }
static char *drop_fn(Gen *g, const char *ty) { return arena_printf(g, "hg_drop_%s", mangle(g, ty)); }
static char *clone_elem_fn(Gen *g, const char *ty) {
    return is_droppable(g, ty) ? arena_printf(g, "hg_clone_elem_%s", mangle(g, ty)) : NULL;
}
static char *drop_elem_fn(Gen *g, const char *ty) {
    return is_droppable(g, ty) ? arena_printf(g, "hg_drop_elem_%s", mangle(g, ty)) : NULL;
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
        hg_vec_push(&g->decls, arena_printf(g, "%s %s = {0};\n", c_type(g, ty), b->cname));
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
typedef struct { char *name; char *guard; } Temp;
static Temp new_temp(Gen *g, const char *ty, bool cleanup) {
    Temp t;
    t.name = arena_printf(g, "__t%d", g->tmp_counter++);
    hg_vec_push(&g->decls, arena_printf(g, "%s %s = {0};\n", c_type(g, ty), t.name));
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
static bool is_place(HgNode *n) {
    return n->kind == ND_PATH || n->kind == ND_FIELD_ACCESS || n->kind == ND_INDEX;
}
/* Emit an owned value: places are cloned (COW retain), temporaries transfer. */
static void gen_owned(Gen *g, HgNode *n, const char *ty) {
    const char *t = ty ? ty : (n->ty ? n->ty : "?");
    if (is_place(n) && is_droppable(g, t)) {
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
        if (b && b->guard) emit(g, "%s = 0;\n", b->guard);
    }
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
                gen_owned(g, v, g->ret_ty);
                emit(g, ";\n");
            }
        } else {
            gen_expr(g, v, NULL);
            emit(g, ";\n");
        }
    }
    emit_cleanups_from(g, 0);
    emit(g, "hg_panic_pop(&__pf);\n");
    if (strcmp(g->ret_ty, "()") == 0) emit(g, "return;\n");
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
    if (n->kind == ND_PATH) {
        Binding *b = lookup(g, n->name);
        if (b && b->mut_param) emit(g, "%s", b->cname);
        else if (b) emit(g, "&%s", b->cname);
        else emit(g, "&%s", n->name);
        return;
    }
    if (n->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(n, 0);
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
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        bool uniq = strcmp(base, "List") == 0 && is_place(obj);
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
    const char *ty;
    int conv;          /* 0 borrow, 1 mut, 2 take, 3 out-pointer (intrinsic) */
    Temp temp;
    bool use_temp;
    bool drop_after;
} ArgPlan;

static void emit_call_plans(Gen *g, HgNode *call, const char *fn_name,
                            ArgPlan *plans, int nplans, const char *ret_ty) {
    bool any_temp = false;
    for (int i = 0; i < nplans; i++) if (plans[i].use_temp) any_temp = true;
    bool is_void = !ret_ty || strcmp(ret_ty, "()") == 0;
    Temp result = {0};
    if (any_temp) emit(g, "({ ");
    for (int i = 0; i < nplans; i++) {
        ArgPlan *p = &plans[i];
        if (!p->use_temp) continue;
        emit(g, "%s = ", p->temp.name);
        if (p->conv == 2) gen_owned(g, p->node, p->ty);
        else gen_expr(g, p->node, p->ty);
        emit(g, "; ");
        temp_activate(g, p->temp);
        if (p->conv == 2) mark_moved(g, p->node);
    }
    if (!is_void && any_temp) {
        result = new_temp(g, ret_ty, false);
        emit(g, "%s = ", result.name);
    }
    emit(g, "%s(", fn_name);
    for (int i = 0; i < nplans; i++) {
        ArgPlan *p = &plans[i];
        if (i) emit(g, ", ");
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
        for (int i = nplans; i-- > 0;) {
            if (plans[i].use_temp && plans[i].drop_after)
                temp_drop_now(g, plans[i].temp, plans[i].ty);
        }
        if (!is_void) emit(g, "%s; ", result.name);
        else emit(g, "0; ");
        emit(g, "})");
    }
    (void)call;
}
static ArgPlan make_plan(Gen *g, HgNode *node, const char *ty, int conv) {
    ArgPlan p = {0};
    p.node = node;
    p.ty = ty ? ty : (node->ty ? node->ty : "?");
    p.conv = conv;
    if (conv == 1 || conv == 3) {
        p.use_temp = !is_place(node);
        p.drop_after = p.use_temp;
    } else if (conv == 2) {
        p.use_temp = true;
        p.drop_after = false; /* ownership transfers to callee */
    } else {
        p.use_temp = !is_place(node) && is_droppable(g, p.ty);
        p.drop_after = p.use_temp;
    }
    if (p.use_temp) p.temp = new_temp(g, p.ty, true);
    return p;
}
/* Call a declared fn/method: self_node NULL for plain functions. */
static void emit_decl_call(Gen *g, HgNode *call, const char *fn_name, HgNode *decl,
                           HgNode *self_node, const char *self_ty) {
    ArgPlan plans[24];
    int np = 0;
    int ai = 1;
    if (decl) {
        for (size_t i = 0; i < decl->kids.len && np < 24; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind != ND_PARAM) continue;
            int conv = (k->flags & HG_FLAG_MUT) ? 1 : (k->flags & HG_FLAG_TAKE) ? 2 : 0;
            if (k->name && strcmp(k->name, "self") == 0) {
                if (self_node) plans[np++] = make_plan(g, self_node, self_ty, conv);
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
    emit_call_plans(g, call, fn_name, plans, np, call->ty);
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
            } else {
                HgNode tmp = *part;
                tmp.aux = NULL;
                gen_string_part(g, &tmp);
            }
            return;
        }
        if (strcmp(ety, "String") == 0 || strcmp(ety, "Bytes") == 0) {
            if (fmt) {
                emit(g, "hg_string_pad(");
                if (is_place(e)) { emit(g, "%s(", clone_fn(g, "String")); gen_expr(g, e, NULL); emit(g, ")"); }
                else gen_expr(g, e, NULL);
                emit(g, ", \"%s\")", fmt);
            } else if (is_place(e)) {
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
        } else {
            unsupported(g, e, "插值 Display（struct/enum 格式化，S4）");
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
    emit(g, "hg_string_concat2(");
    gen_string_part(g, hg_node_kid(n, idx));
    emit(g, ", ");
    gen_string_from(g, n, idx + 1);
    emit(g, ", true, true)");
}

/* ---- method / module calls ---- */
static bool is_module_name(const char *name) {
    static const char *mods[] = {"io","fs","task","chan","sync","time","process",
        "Shared","SyncShared","String","Bytes","List","Map","Set","BufWriter",
        "Channel","File","Mutex",NULL};
    for (int i = 0; mods[i]; i++) if (strcmp(name, mods[i]) == 0) return true;
    return false;
}
static void gen_call(Gen *g, HgNode *n, const char *expected) {
    HgNode *callee = hg_node_kid(n, 0);
    if (callee->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(callee, 0);
        const char *method = callee->name;
        /* nested module type: fs.File.create(...) */
        if (obj->kind == ND_FIELD_ACCESS && hg_node_kid(obj, 0)->kind == ND_PATH &&
            is_module_name(hg_node_kid(obj, 0)->name)) {
            HgNode *m = hg_method_lookup(obj->name, method);
            if (m) {
                emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", obj->name, method),
                               m, NULL, NULL);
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
                                   m, NULL, NULL);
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
                                   hg_decl_lookup(arena_printf(g, "io_%s", method)), NULL, NULL);
                    return;
                }
            }
            if (strcmp(mod, "fs") == 0) {
                if (strcmp(method, "read_to_string") == 0 || strcmp(method, "write_string") == 0 ||
                    strcmp(method, "exists") == 0) {
                    emit_decl_call(g, n, arena_printf(g, "hg_fs_%s", method),
                                   hg_decl_lookup(arena_printf(g, "fs_%s", method)), NULL, NULL);
                    return;
                }
            }
            if ((strcmp(mod, "Shared") == 0 || strcmp(mod, "SyncShared") == 0) &&
                strcmp(method, "new") == 0) {
                HgNode *arg = hg_node_kid(n, 1);
                ArgPlan p = make_plan(g, arg, arg->ty, 2);
                char *df = drop_elem_fn(g, arg->ty);
                emit(g, "({ %s = ", p.temp.name);
                gen_owned(g, arg, arg->ty);
                emit(g, "; ");
                temp_activate(g, p.temp);
                mark_moved(g, arg);
                emit(g, "void *__sh = hg_shared_new_typed(&%s, sizeof %s, %s); ",
                     p.temp.name, p.temp.name, df ? df : "NULL");
                if (p.temp.guard) emit(g, "%s = 0; ", p.temp.guard);
                emit(g, "__sh; })");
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
            if (strcmp(mod, "List") == 0 && strcmp(method, "new") == 0) {
                char elem[256] = "i64";
                ty_arg(n->ty, 0, elem, sizeof elem);
                char *cf = clone_elem_fn(g, elem), *df = drop_elem_fn(g, elem);
                emit(g, "hg_list_new_typed(sizeof(%s), %s, %s)",
                     c_type(g, elem), cf ? cf : "NULL", df ? df : "NULL");
                return;
            }
            /* associated function Type.new(...) from lib/user impl */
            HgNode *m = hg_method_lookup(mod, method);
            if (m) {
                emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", mod, method), m, NULL, NULL);
                return;
            }
            unsupported(g, n, "std 模块函数（task/chan/sync 等后续批次）");
            emit(g, "0");
            return;
        }
        /* method call on value */
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        const char *recv_ty = obj->ty ? obj->ty : "?";
        /* user/lib method first (File/BufWriter/struct methods) */
        HgNode *m = hg_method_lookup(base, method);
        if (m && strcmp(method, "deinit") != 0) {
            emit_decl_call(g, n, arena_printf(g, "hg_%s_%s", base, method), m, obj, recv_ty);
            return;
        }
        if (strcmp(method, "len") == 0) {
            if (strcmp(base, "Span") == 0) { emit(g, "("); gen_expr(g, obj, NULL); emit(g, ").len"); }
            else if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
                emit(g, "hg_string_len("); gen_expr(g, obj, NULL); emit(g, ")");
            } else { emit(g, "hg_list_len("); gen_expr(g, obj, NULL); emit(g, ")"); }
            return;
        }
        if (strcmp(method, "is_empty") == 0) {
            if (strcmp(base, "Span") == 0) { emit(g, "(("); gen_expr(g, obj, NULL); emit(g, ").len == 0)"); }
            else if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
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
            emit_call_plans(g, n, "hg_string_contains", plans, 2, "bool");
            return;
        }
        if (strcmp(method, "parse_f64") == 0) {
            Temp t = new_temp(g, "f64", false);
            emit(g, "({ bool __ok = hg_parse_f64(");
            gen_expr(g, obj, NULL);
            emit(g, ", &%s); (%s){ .tag = __ok ? 1 : 0, .val = %s }; })",
                 t.name, c_type(g, "Option[f64]"), t.name);
            return;
        }
        if (strcmp(method, "unwrap") == 0 || strcmp(method, "expect") == 0) {
            bool is_result = strcmp(base, "Result") == 0;
            Temp t = new_temp(g, recv_ty, true);
            emit(g, "({ %s = ", t.name);
            gen_owned(g, obj, recv_ty);
            emit(g, "; ");
            temp_activate(g, t);
            if (is_place(obj)) mark_moved(g, obj);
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
            emit(g, "%s.%s; })", t.name, is_result ? "ok" : "val");
            return;
        }
        if (strcmp(method, "is_some") == 0 || strcmp(method, "is_none") == 0 ||
            strcmp(method, "is_ok") == 0 || strcmp(method, "is_err") == 0) {
            int want = (strcmp(method, "is_some") == 0 || strcmp(method, "is_ok") == 0) ? 1 : 0;
            emit(g, "(("); gen_expr(g, obj, NULL); emit(g, ").tag == %d)", want);
            return;
        }
        if (strcmp(method, "get") == 0 &&
            (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0)) {
            char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
            if (is_droppable(g, inner)) {
                emit(g, "%s(*(%s *)hg_shared_data(", clone_fn(g, inner), c_type(g, inner));
                gen_expr(g, obj, NULL);
                emit(g, "))");
            } else {
                emit(g, "(*(%s *)hg_shared_data(", c_type(g, inner));
                gen_expr(g, obj, NULL);
                emit(g, "))");
            }
            return;
        }
        if (strcmp(method, "get") == 0) {
            char elem[256] = "?";
            ty_arg(recv_ty, 0, elem, sizeof elem);
            const char *opt_ty = n->ty ? n->ty : "Option[?]";
            if (strcmp(base, "Span") == 0) {
                Temp p = new_temp(g, "void *", false);
                emit(g, "({ %s = hg_span_get_opt(", p.name);
                gen_expr(g, obj, NULL);
                emit(g, ", (size_t)("); gen_expr(g, hg_node_kid(n, 1), NULL);
                emit(g, ")); %s ? (%s){ .tag = 1, .val = ", p.name, c_type(g, opt_ty));
                if (is_droppable(g, elem)) emit(g, "%s(*(%s *)%s)", clone_fn(g, elem), c_type(g, elem), p.name);
                else emit(g, "*(%s *)%s", c_type(g, elem), p.name);
                emit(g, " } : (%s){ .tag = 0 }; })", c_type(g, opt_ty));
            } else {
                Temp p = new_temp(g, "void *", false);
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
            emit(g, "hg_string_clone("); gen_expr(g, obj, NULL); emit(g, ")");
            return;
        }
        if (strcmp(method, "push") == 0) {
            HgNode *arg = hg_node_kid(n, 1);
            ArgPlan p = make_plan(g, arg, arg->ty, 2);
            emit(g, "({ %s = ", p.temp.name);
            gen_owned(g, arg, arg->ty);
            emit(g, "; ");
            temp_activate(g, p.temp);
            mark_moved(g, arg);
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
            emit_call_plans(g, n, "hg_string_push_str", plans, 2, "()");
            return;
        }
        if (strcmp(method, "push_char") == 0) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, obj, recv_ty, 1);
            plans[1] = make_plan(g, hg_node_kid(n, 1), "char", 0);
            emit_call_plans(g, n, "hg_string_push_char", plans, 2, "()");
            return;
        }
        if (strcmp(method, "sort") == 0) {
            char elem[256] = "?";
            ty_arg(recv_ty, 0, elem, sizeof elem);
            const char *fn = NULL;
            if (strcmp(elem, "i64") == 0 || strcmp(elem, "isize") == 0) fn = "hg_list_sort_i64";
            else if (strcmp(elem, "f64") == 0) fn = "hg_list_sort_f64";
            else if (strcmp(elem, "String") == 0) fn = "hg_list_sort_string";
            if (!fn) {
                unsupported(g, n, "List.sort 非标量元素（trait 字典 S4）");
                emit(g, "0");
                return;
            }
            emit(g, "%s(", fn);
            gen_place_ptr(g, obj);
            emit(g, ")");
            return;
        }
        if (strcmp(method, "cmp") == 0) {
            Temp a = new_temp(g, recv_ty, false), b = new_temp(g, recv_ty, false);
            emit(g, "({ %s = ", a.name); gen_expr(g, obj, NULL);
            emit(g, "; %s = ", b.name); gen_expr(g, hg_node_kid(n, 1), NULL);
            if (strcmp(base, "String") == 0)
                emit(g, "; int __c = strcmp(%s.data, %s.data); __c < 0 ? 0 : (__c > 0 ? 2 : 1); })",
                     a.name, b.name);
            else
                emit(g, "; %s < %s ? 0 : (%s > %s ? 2 : 1); })", a.name, b.name, a.name, b.name);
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
                emit_call_plans(g, n, rt[i].fn, plans, np, n->ty);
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
                gen_owned(g, a, a->ty);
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
            emit(g, "(%s){ .tag = %d, .u.%s = {", root, tag, last + 1);
            for (size_t i = 1; i < n->kids.len; i++) {
                HgNode *a = hg_node_kid(n, i);
                if (i > 1) emit(g, ", ");
                emit(g, ".v%zu = ", i - 1);
                gen_owned(g, a, a->ty);
            }
            emit(g, "} }");
            return;
        }
        HgNode *fn = hg_decl_lookup(path);
        if (fn && fn->kind == ND_FN) {
            if (fn->kids.len && hg_node_kid(fn, 0)->kind == ND_GENERIC) {
                unsupported(g, n, "泛型函数调用（擦除+字典，S4）");
                emit(g, "0");
                return;
            }
            emit_decl_call(g, n, arena_printf(g, "hg_%s", path), fn, NULL, NULL);
            return;
        }
        Binding *b = lookup(g, path);
        if (b) {
            unsupported(g, n, "闭包调用（S5）");
            emit(g, "0");
            return;
        }
        unsupported(g, n, "未知函数调用");
        emit(g, "0");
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
            if (b->mut_param) emit(g, "(*%s)", b->cname);
            else emit(g, "%s", b->cname);
            break;
        }
        const char *last = strrchr(n->name, '.');
        if (last) {
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - n->name), n->name);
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
        emit(g, "%s", n->name); /* const/static or unresolved (checker reports) */
        break;
    }
    case ND_CALL: gen_call(g, n, expected); break;
    case ND_FIELD_ACCESS: {
        HgNode *obj = hg_node_kid(n, 0);
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg(obj->ty, 0, inner, sizeof inner);
            emit(g, "((%s *)hg_shared_data(", c_type(g, inner));
            gen_expr(g, obj, NULL);
            emit(g, "))->%s", n->name);
        } else if (!is_place(obj) && is_droppable(g, obj->ty)) {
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
            if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
                emit(g, "hg_span_slice(hg_string_span(");
                gen_expr(g, obj, NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(idx, 0), NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(idx, 1), NULL);
                if (strcmp(idx->name, "..=") == 0) emit(g, ") + 1");
                emit(g, "), \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
            } else if (strcmp(base, "List") == 0) {
                emit(g, "hg_span_slice(hg_list_span(");
                gen_expr(g, obj, NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(idx, 0), NULL);
                emit(g, "), (size_t)("); gen_expr(g, hg_node_kid(idx, 1), NULL);
                if (strcmp(idx->name, "..=") == 0) emit(g, ") + 1");
                emit(g, "), \"%s\", %d, %d)", n->span.file, n->span.line, n->span.col);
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
            emit_call_plans(g, n, "hg_string_eq", plans, 2, "bool");
            break;
        }
        if (strcmp(op, "+") == 0 && l->ty &&
            (strcmp(l->ty, "String") == 0 || strcmp(l->ty, "Bytes") == 0)) {
            ArgPlan plans[2];
            plans[0] = make_plan(g, l, l->ty, 0);
            plans[1] = make_plan(g, r, r->ty, 0);
            emit_call_plans(g, n, "hg_string_concat", plans, 2, "String");
            break;
        }
        if (is_int_ty(l->ty) && (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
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
            emit(g, "(%s){ .tag = %d, .u.%s = {", root, tag, vname);
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (i) emit(g, ", ");
                emit(g, ".%s = ", fi->name);
                gen_owned(g, hg_node_kid(fi, 0), hg_node_kid(fi, 0)->ty);
            }
            emit(g, "} }");
        } else {
            emit(g, "(%s){", root);
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (i) emit(g, ", ");
                emit(g, ".%s = ", fi->name);
                gen_owned(g, hg_node_kid(fi, 0), hg_node_kid(fi, 0)->ty);
            }
            emit(g, "}");
        }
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
            gen_owned(g, v, elem);
            emit(g, "; hg_list_push_copy(&%s, &__e, sizeof __e); } ", list.name);
        } else {
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *e = hg_node_kid(n, i);
                Temp et = new_temp(g, elem, true);
                emit(g, "%s = ", et.name);
                gen_owned(g, e, elem);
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
    case ND_TUPLE_LIT:
        if (n->kids.len == 0) emit(g, "0");
        else { unsupported(g, n, "元组值（S4）"); emit(g, "0"); }
        break;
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
    case ND_CLOSURE: unsupported(g, n, "闭包（S5）"); emit(g, "0"); break;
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
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            HgNode *pat = hg_node_kid(arm, 0);
            HgNode *body = NULL, *guard = NULL;
            for (size_t j = 1; j < arm->kids.len; j++) {
                HgNode *k = hg_node_kid(arm, j);
                if (k->aux && strcmp(k->aux, "guard") == 0) guard = k; else body = k;
            }
            emit(g, "%s", i == 1 ? "if (" : "else if (");
            const char *aux = pat->aux ? pat->aux : "";
            if (strcmp(aux, "wildcard") == 0 || strcmp(aux, "binding") == 0) {
                emit(g, "1");
            } else if (strcmp(aux, "literal") == 0) {
                if (pat->name && pat->name[0] && (unsigned char)pat->name[0] >= 0x80)
                    emit(g, "%s == %d", st.name, utf8_first_cp(pat->name));
                else if (pat->name && strlen(pat->name) == 1 && !isdigit((unsigned char)pat->name[0]))
                    emit(g, "%s == %d", st.name, (unsigned char)pat->name[0]);
                else emit(g, "%s == %s", st.name, pat->name);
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
            }
            emit(g, ") {\n");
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
                    if (is_droppable(g, bty)) emit(g, "%s(%s)", clone_fn(g, bty), access);
                    else emit(g, "%s", access);
                    emit(g, ";\n");
                    if (b->guard) emit(g, "%s = 1;\n", b->guard);
                }
            }
            if (guard) { emit(g, "if ("); gen_expr(g, guard, NULL); emit(g, ") {\n"); }
            if (target) {
                if (body->kind == ND_BLOCK) gen_block(g, body, target, target_ty);
                else {
                    emit(g, "%s = ", target);
                    gen_owned(g, body, target_ty);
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
        gen_owned(g, n, target_ty);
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
    if (is_droppable(g, e->ty) && !is_place(e)) {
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
        bool is_string = strcmp(base, "String") == 0 || strcmp(base, "Chars") == 0;
        bool is_span = strcmp(base, "Span") == 0;
        /* snapshot: clone the container so iteration sees a stable COW view */
        Temp it = new_temp(g, iter->ty, true);
        emit(g, "%s = ", it.name);
        gen_owned(g, iter, iter->ty);
        emit(g, ";\n");
        temp_activate(g, it);
        li->break_start = g->cleanups.len - (it.guard ? 1 : 0);
        Temp idx = new_temp(g, "usize", false);
        emit(g, "for (%s = 0; %s < %s; %s++) {\n", idx.name, idx.name,
             is_string ? arena_printf(g, "%s.len", it.name) :
             is_span ? arena_printf(g, "%s.len", it.name) :
                       arena_printf(g, "hg_list_len(%s)", it.name),
             idx.name);
        scope_push(g);
        li->continue_start = g->cleanups.len;
        Binding *b = register_binding(g, pat->name, elem_ty, false, true, true);
        if (is_string) {
            Temp adv = new_temp(g, "usize", false);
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
        if (strcmp(pat->aux, "binding") != 0) {
            unsupported(g, n, "解构绑定（S4）");
            return;
        }
        Binding *b = register_binding(g, pat->name, ty, false, true, true);
        if (init && (init->kind == ND_MATCH || init->kind == ND_IF ||
                     init->kind == ND_BLOCK || init->kind == ND_UNSAFE)) {
            gen_assign_expr(g, b->cname, ty, init, ty);
        } else if (init) {
            emit(g, "%s = ", b->cname);
            gen_owned(g, init, ty);
            emit(g, ";\n");
            if (init->kind == ND_QUESTION) { /* payload transferred */ }
        }
        if (b->guard) emit(g, "%s = 1;\n", b->guard);
        break;
    }
    case ND_ASSIGN: {
        HgNode *place = hg_node_kid(n, 0);
        HgNode *rhs = hg_node_kid(n, 1);
        const char *ty = place->ty ? place->ty : rhs->ty;
        if (strcmp(n->name, "=") == 0) {
            Temp t = new_temp(g, ty, true);
            emit(g, "%s = ", t.name);
            gen_owned(g, rhs, ty);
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
                if (is_place(rhs)) gen_expr(g, rhs, NULL);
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
            if (e->kind == ND_MATCH || e->kind == ND_IF || e->kind == ND_BLOCK ||
                e->kind == ND_UNSAFE)
                gen_assign_expr(g, tail_target, tail_ty, e, tail_ty);
            else {
                emit(g, "%s = ", tail_target);
                gen_owned(g, e, tail_ty);
                emit(g, ";\n");
            }
        } else {
            gen_stmt(g, s);
        }
    }
    scope_pop(g);
}

/* ---- clone/drop helper generation ---- */
static void collect_type(Gen *g, HgHash *seen, HgVec *out, const char *ty) {
    if (!ty || strstr(ty, "?")) return;
    if (!is_droppable(g, ty)) return;
    if (hg_hash_get(seen, ty)) return;
    hg_hash_put(seen, hg_arena_strdup(g->arena, ty), (void *)1);
    hg_vec_push(out, hg_arena_strdup(g->arena, ty));
    char a[256];
    for (int i = 0; i < 2; i++)
        if (ty_arg(ty, i, a, sizeof a)) collect_type(g, seen, out, a);
    char base[128]; hg_type_base(ty, base, sizeof base);
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM)) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *k = hg_node_kid(decl, i);
            if (k->kind == ND_FIELD)
                collect_type(g, seen, out, hg_type_string(g->arena, hg_node_kid(k, 0)));
            if (k->kind == ND_VARIANT)
                for (size_t j = 0; j < k->kids.len; j++) {
                    HgNode *f = hg_node_kid(k, j);
                    if (f->kind == ND_FIELD)
                        collect_type(g, seen, out, hg_type_string(g->arena, hg_node_kid(f, 0)));
                }
        }
    }
}
static void collect_from_node(Gen *g, HgHash *seen, HgVec *out, HgNode *n) {
    if (!n) return;
    collect_type(g, seen, out, n->ty);
    if (n->kind == ND_TYPE) collect_type(g, seen, out, hg_type_string(g->arena, n));
    for (size_t i = 0; i < n->kids.len; i++)
        collect_from_node(g, seen, out, hg_node_kid(n, i));
}
static void gen_clone_drop_helpers(Gen *g, HgVec *types) {
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        emit(g, "static __attribute__((unused)) %s %s(%s v);\n", c_type(g, ty), clone_fn(g, ty), c_type(g, ty));
        emit(g, "static __attribute__((unused)) void %s(%s v);\n", drop_fn(g, ty), c_type(g, ty));
        emit(g, "static __attribute__((unused)) void %s(void *p);\n", arena_printf(g, "hg_clone_elem_%s", mangle(g, ty)));
        emit(g, "static __attribute__((unused)) void %s(void *p);\n", arena_printf(g, "hg_drop_elem_%s", mangle(g, ty)));
    }
    for (size_t i = 0; i < types->len; i++) {
        const char *ty = types->items[i];
        char base[128]; hg_type_base(ty, base, sizeof base);
        emit(g, "static __attribute__((unused)) %s %s(%s v) {\n", c_type(g, ty), clone_fn(g, ty), c_type(g, ty));
        if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
            emit(g, "  return hg_string_clone(v);\n");
        } else if (strcmp(base, "List") == 0) {
            emit(g, "  return hg_list_clone(v);\n");
        } else if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            emit(g, "  return hg_shared_clone(v);\n");
        } else if (strcmp(base, "Option") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            emit(g, "  if (v.tag == 1) v.val = %s(v.val);\n  return v;\n", clone_fn(g, a));
        } else if (strcmp(base, "Result") == 0) {
            char a[256] = "?", b[256] = "?";
            ty_arg(ty, 0, a, sizeof a); ty_arg(ty, 1, b, sizeof b);
            if (is_droppable(g, a)) emit(g, "  if (v.tag == 1) v.ok = %s(v.ok);\n", clone_fn(g, a));
            if (is_droppable(g, b)) emit(g, "  if (v.tag == 0) v.err = %s(v.err);\n", clone_fn(g, b));
            emit(g, "  return v;\n");
        } else {
            HgNode *decl = hg_decl_lookup(base);
            if (decl && decl->kind == ND_STRUCT) {
                if (strcmp(base, "File") == 0)
                    emit(g, "  v.handle = hg_rt_file_clone(v.handle);\n");
                for (size_t j = 0; j < decl->kids.len; j++) {
                    HgNode *f = hg_node_kid(decl, j);
                    if (f->kind != ND_FIELD) continue;
                    const char *fty = hg_type_string(g->arena, hg_node_kid(f, 0));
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
                        const char *fty = hg_type_string(g->arena, hg_node_kid(f, 0));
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
        emit(g, "static __attribute__((unused)) void %s(%s v) {\n", drop_fn(g, ty), c_type(g, ty));
        if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
            emit(g, "  hg_string_drop(v);\n");
        } else if (strcmp(base, "List") == 0) {
            emit(g, "  hg_list_drop(v);\n");
        } else if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            emit(g, "  hg_shared_drop(v);\n");
        } else if (strcmp(base, "Option") == 0) {
            char a[256] = "?"; ty_arg(ty, 0, a, sizeof a);
            emit(g, "  if (v.tag == 1) %s(v.val);\n", drop_fn(g, a));
        } else if (strcmp(base, "Result") == 0) {
            char a[256] = "?", b[256] = "?";
            ty_arg(ty, 0, a, sizeof a); ty_arg(ty, 1, b, sizeof b);
            if (is_droppable(g, a)) emit(g, "  if (v.tag == 1) %s(v.ok);\n", drop_fn(g, a));
            if (is_droppable(g, b)) emit(g, "  if (v.tag == 0) %s(v.err);\n", drop_fn(g, b));
        } else {
            HgNode *decl = hg_decl_lookup(base);
            if (decl && decl->kind == ND_STRUCT) {
                if (decl_has_deinit(base))
                    emit(g, "  hg_%s_deinit(v);\n", base);
                for (size_t j = decl->kids.len; j-- > 0;) {
                    HgNode *f = hg_node_kid(decl, j);
                    if (f->kind != ND_FIELD) continue;
                    const char *fty = hg_type_string(g->arena, hg_node_kid(f, 0));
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
                        const char *fty = hg_type_string(g->arena, hg_node_kid(f, 0));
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
             arena_printf(g, "hg_clone_elem_%s", mangle(g, ty)),
             c_type(g, ty), clone_fn(g, ty), c_type(g, ty));
        emit(g, "static __attribute__((unused)) void %s(void *p) { %s(*(%s *)p); }\n",
             arena_printf(g, "hg_drop_elem_%s", mangle(g, ty)),
             drop_fn(g, ty), c_type(g, ty));
    }
}

/* ---- function generation ---- */
static void gen_fn_signature(Gen *g, HgNode *fn, const char *self_ty, bool proto) {
    const char *ret = fn_ret_ty(g, fn);
    if (self_ty) emit(g, "%s hg_%s_%s(", c_type(g, ret), self_ty, fn->name);
    else emit(g, "%s hg_%s(", c_type(g, ret), fn->name);
    bool first = true;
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
            emit(g, "%s%s v_%s", c_type(g, pty), (k->flags & HG_FLAG_MUT) ? " *" : "", k->name);
        }
    }
    if (first) emit(g, "void");
    emit(g, ")%s", proto ? ";\n" : " {\n");
}
static void gen_fn_definition(Gen *g, HgNode *fn, const char *self_ty) {
    g->ret_ty = fn_ret_ty(g, fn);
    g->self_ty = self_ty;
    g->scopes = (HgVec){0};
    g->cleanups = (HgVec){0};
    g->decls = (HgVec){0};
    g->loops = (HgVec){0};

    char *save_buf = g->buf; size_t save_len = g->len, save_cap = g->cap;
    g->buf = NULL; g->len = 0; g->cap = 0;

    scope_push(g); /* parameter scope */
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

    gen_fn_signature(g, fn, self_ty, false);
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

char *hg_codegen_c(HgArena *arena, HgNode *mod, HgDiags *diags) {
    Gen g = { .arena = arena, .diags = diags, .mod = mod };
    HgMirModule *mir = hg_lower(arena, mod);
    if (getenv("HENG_EMIT_MIR")) hg_mir_dump(mir, stderr);

    emit(&g, "/* generated by heng stage0 (transpile C) */\n");
    emit(&g, "#include \"heng_rt.h\"\n#include <string.h>\n#include <stdlib.h>\n\n");

    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if ((item->kind == ND_STRUCT || item->kind == ND_ENUM) &&
            !(item->kids.len && hg_node_kid(item, 0)->kind == ND_GENERIC))
            emit(&g, "typedef struct %s %s;\n", item->name, item->name);
    }
    /* Option/Result instantiations */
    HgHash *seen = hg_hash_new(); HgVec insts = {0};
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
                if ((strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) &&
                    !hg_hash_get(seen, ty)) {
                    hg_hash_put(seen, hg_arena_strdup(arena, ty), (void *)1);
                    hg_vec_push(&insts, hg_arena_strdup(arena, ty));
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
                if (item->kids.len && hg_node_kid(item, 0)->kind == ND_GENERIC) continue;
                if (item->kind == ND_STRUCT) {
                    emit(&g, "struct %s {\n", item->name);
                    bool any = false;
                    for (size_t j = 0; j < item->kids.len; j++) {
                        HgNode *f = hg_node_kid(item, j);
                        if (f->kind != ND_FIELD) continue;
                        any = true;
                        const char *fty = hg_type_string(arena, hg_node_kid(f, 0));
                        if (item->aux && strcmp(item->aux, "tuple") == 0)
                            emit(&g, "  %s v%s;\n", c_type(&g, fty), f->name);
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
                            const char *fty = hg_type_string(arena, hg_node_kid(fld, 0));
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
            bool simple = (hg_is_primitive(b0) || strcmp(b0, "String") == 0 ||
                           strcmp(b0, "Bytes") == 0 || strcmp(b0, "Shared") == 0 ||
                           strcmp(b0, "SyncShared") == 0 || strcmp(b0, "List") == 0 ||
                           strcmp(a0, "()") == 0) &&
                          (hg_is_primitive(b1) || strcmp(b1, "String") == 0 ||
                           strcmp(b1, "Bytes") == 0 || strcmp(b1, "Shared") == 0 ||
                           strcmp(b1, "SyncShared") == 0 || strcmp(b1, "List") == 0 ||
                           strcmp(a1, "()") == 0 || strcmp(a1, "int64_t") == 0);
            if ((pass == 0) != simple) continue;
            if (strcmp(base, "Option") == 0)
                emit(&g, "typedef struct { int tag; %s val; } %s;\n",
                     strcmp(a0, "()") == 0 ? "int" : c_type(&g, a0), c_type(&g, ty));
            else
                emit(&g, "typedef struct { int tag; %s ok; %s err; } %s;\n",
                     strcmp(a0, "()") == 0 ? "int" : c_type(&g, a0),
                     strcmp(a1, "()") == 0 ? "int" : c_type(&g, a1), c_type(&g, ty));
        }
    }
    hg_hash_free(seen); hg_vec_free(&insts);

    /* deinit prototypes (clone/drop helpers call them) */
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        if (mf->self_ty && strcmp(mf->fn->name, "deinit") == 0)
            gen_fn_signature(&g, mf->fn, mf->self_ty, true);
    }
    /* clone/drop helpers */
    {
        HgHash *seen2 = hg_hash_new(); HgVec types = {0};
        collect_from_node(&g, seen2, &types, mod);
        /* std types always available */
        collect_type(&g, seen2, &types, "String");
        collect_type(&g, seen2, &types, "List[String]");
        gen_clone_drop_helpers(&g, &types);
        hg_hash_free(seen2); hg_vec_free(&types);
    }
    /* prototypes */
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        if (mf->fn->kids.len && hg_node_kid(mf->fn, 0)->kind == ND_GENERIC) continue;
        gen_fn_signature(&g, mf->fn, mf->self_ty, true);
    }
    emit(&g, "\n");
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        if (mf->fn->kids.len && hg_node_kid(mf->fn, 0)->kind == ND_GENERIC) continue;
        gen_fn_definition(&g, mf->fn, mf->self_ty);
    }

    HgNode *main_fn = hg_decl_lookup("main");
    if (!main_fn) {
        hg_diag_add(diags, "E0302", mod->span, "缺少 main 函数");
        free(g.buf);
        return NULL;
    }
    const char *mret = fn_ret_ty(&g, main_fn);
    emit(&g, "int main(void) {\n");
    if (strcmp(mret, "()") == 0) {
        emit(&g, "  hg_main();\n  return 0;\n");
    } else {
        char ebase[128];
        char err_ty[256] = "?";
        ty_arg(mret, 1, err_ty, sizeof err_ty);
        hg_type_base(err_ty, ebase, sizeof ebase);
        emit(&g, "  %s __r = hg_main();\n", c_type(&g, mret));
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

int hg_build_native(const char *heng_file, const char *c_src, const char *out, bool run) {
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
    char tmpl[] = "/tmp/heng-gen-XXXXXX.c";
    int fd = mkstemps(tmpl, 2);
    if (fd < 0) { perror("mkstemps"); return 2; }
    FILE *f = fdopen(fd, "w");
    fputs(c_src, f);
    fclose(f);

    char exe_tmpl[] = "/tmp/heng-exe-XXXXXX";
    const char *exe = out;
    if (run || !out) {
        int efd = mkstemp(exe_tmpl);
        if (efd < 0) { perror("mkstemp"); return 2; }
        close(efd);
        exe = exe_tmpl;
    }
    const char *cc = getenv("CC");
    if (!cc) cc = "cc";
    const char *extra = getenv("HENG_CFLAGS");
    if (!extra) extra = "";
    char cmd[8192];
    snprintf(cmd, sizeof cmd, "%s -std=c11 -O2 -Wall -I%s %s %s %s -lm -o %s",
             cc, rt_h_dir, extra, tmpl, rt_c, exe);
    int rc = system(cmd);
    unlink(tmpl);
    if (rc != 0) {
        fprintf(stderr, "heng: C compiler failed\n");
        if (run || !out) unlink(exe_tmpl);
        return 1;
    }
    if (!run) return 0;
    rc = system(exe);
    unlink(exe_tmpl);
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    return 1;
}
