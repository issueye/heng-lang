/* AST -> SSA lowering for the M3-b fast backend (docs/FAST-BACKEND.md).
   Input is the checked + ownership-analyzed AST, same annotations as
   codegen_c consumes. Unsupported constructs report E0902. */
#include "ssa.h"
#include "check.h"
#include <ctype.h>
#include <stdio.h>

/* ---------------- type-string utilities ---------------- */

static void ty_base(const char *ty, char *buf, size_t cap) {
    hg_type_base(ty ? ty : "?", buf, cap);
}
static bool ty_is(const char *ty, const char *base) {
    char b[128]; ty_base(ty, b, sizeof b);
    return strcmp(b, base) == 0;
}
/* i-th type argument of Base<A,B>; false when absent */
static bool ty_arg(const char *ty, int idx, char *buf, size_t cap) {
    if (!ty) return false;
    const char *p = strchr(ty, '<');
    if (!p) return false;
    p++;
    int depth = 0, cur = 0;
    const char *start = p;
    for (;; p++) {
        char c = *p;
        if (c == '<' || c == '(' || c == '[') depth++;
        else if (c == '>' && depth == 0) {
            if (cur == idx) {
                snprintf(buf, cap, "%.*s", (int)(p - start), start);
                return true;
            }
            return false;
        } else if (c == '>' || c == ')' || c == ']') depth--;
        else if (c == ',' && depth == 0) {
            if (cur == idx) {
                snprintf(buf, cap, "%.*s", (int)(p - start), start);
                return true;
            }
            cur++; start = p + 1;
        } else if (!c) return false;
    }
}
static int ty_arg_count(const char *ty) {
    char buf[512]; int n = 0;
    while (ty_arg(ty, n, buf, sizeof buf)) n++;
    return n;
}
/* tuple element types of (A,B); returns count */
static int ty_tuple_elems(const char *ty, char elems[][256], int max) {
    if (!ty || ty[0] != '(' || strcmp(ty, "()") == 0) return 0;
    int depth = 0, n = 0;
    const char *start = ty + 1;
    for (const char *p = ty + 1;; p++) {
        char c = *p;
        if (c == '<' || c == '(' || c == '[') depth++;
        else if (c == ')' && depth == 0) {
            if (n < max && p > start)
                snprintf(elems[n++], 256, "%.*s", (int)(p - start), start);
            return n;
        } else if (c == '>' || c == ')' || c == ']') depth--;
        else if (c == ',' && depth == 0) {
            if (n < max)
                snprintf(elems[n++], 256, "%.*s", (int)(p - start), start);
            start = p + 1;
        } else if (!c) return n;
    }
}
/* parse fn(A,mut B,take C)->R ; returns param count or -1 */
static int ty_fn_parse(const char *ty, char params[][256], int *convs,
                       int max, char *ret, size_t ret_cap) {
    if (!ty || strncmp(ty, "fn(", 3) != 0) return -1;
    int depth = 0, n = 0;
    const char *start = ty + 3, *close = NULL;
    for (const char *p = ty + 3;; p++) {
        char c = *p;
        if (c == '<' || c == '(' || c == '[') depth++;
        else if (c == ')' && depth == 0) { close = p; break; }
        else if (c == '>' || c == ')' || c == ']') depth--;
        else if (c == ',' && depth == 0) {
            if (n < max) {
                char raw[280];
                snprintf(raw, sizeof raw, "%.*s", (int)(p - start), start);
                const char *v = raw; convs[n] = 0;
                if (strncmp(v, "mut ", 4) == 0) { convs[n] = 1; v += 4; }
                else if (strncmp(v, "take ", 5) == 0) { convs[n] = 2; v += 5; }
                snprintf(params[n], 256, "%.255s", v);
            }
            n++; start = p + 1;
        } else if (!c) return -1;
    }
    if (close > start) {
        if (n < max) {
            char raw[280];
            snprintf(raw, sizeof raw, "%.*s", (int)(close - start), start);
            const char *v = raw; convs[n] = 0;
            if (strncmp(v, "mut ", 4) == 0) { convs[n] = 1; v += 4; }
            else if (strncmp(v, "take ", 5) == 0) { convs[n] = 2; v += 5; }
            snprintf(params[n], 256, "%.255s", v);
        }
        n++;
    }
    if (strncmp(close + 1, "->", 2) == 0)
        snprintf(ret, ret_cap, "%s", close + 3);
    else
        snprintf(ret, ret_cap, "()");
    /* strip trailing effects from return type */
    for (;;) {
        char *bang = strrchr(ret, '!');
        if (!bang || bang == ret) break;
        bool eff = bang[1] != 0;
        for (const char *q = bang + 1; *q; q++)
            if (!isalnum((unsigned char)*q) && *q != '_') eff = false;
        if (!eff) break;
        *bang = 0;
    }
    return n;
}

static bool is_int_ty(const char *ty) {
    static const char *names[] = {"i8","i16","i32","i64","isize",
        "u8","u16","u32","u64","usize", NULL};
    for (int i = 0; names[i]; i++) if (strcmp(ty, names[i]) == 0) return true;
    return false;
}
static bool is_signed_ty(const char *ty) {
    return ty[0] == 'i';
}
static int int_bits(const char *ty) {
    if (strcmp(ty, "i8") == 0 || strcmp(ty, "u8") == 0) return 8;
    if (strcmp(ty, "i16") == 0 || strcmp(ty, "u16") == 0) return 16;
    if (strcmp(ty, "i32") == 0 || strcmp(ty, "u32") == 0) return 32;
    return 64;
}
static bool is_float_ty(const char *ty) {
    return strcmp(ty, "f64") == 0 || strcmp(ty, "f32") == 0;
}
static bool is_scalar_ty(const char *ty) {
    if (!ty) return true;
    if (is_int_ty(ty) || is_float_ty(ty)) return true;
    if (strcmp(ty, "bool") == 0 || strcmp(ty, "char") == 0 ||
        strcmp(ty, "()") == 0 || strcmp(ty, "!") == 0 ||
        strcmp(ty, "Ordering") == 0) return true;
    if (ty[0] == '*') return true;
    return false;
}
static bool is_string_ty(const char *ty) {
    return ty_is(ty, "String") || ty_is(ty, "Bytes") ||
           ty_is(ty, "CString") || ty_is(ty, "CStr") ||
           ty_is(ty, "PanicError");
}
static bool is_list_ty(const char *ty) {
    return ty_is(ty, "List") || ty_is(ty, "Map") || ty_is(ty, "Set") ||
           ty_is(ty, "Deque");
}
/* does a value of this type own resources (clone/drop non-trivial)? */
static bool needs_drop(const char *ty) {
    if (!ty || strcmp(ty, "?") == 0) return false;
    if (is_scalar_ty(ty)) return false;
    return true; /* aggregates, handles, closures, generic vars (via dict) */
}
static bool is_generic_var(const char *ty) {
    if (!ty || !ty[0] || ty[1]) return false;
    if (!isupper((unsigned char)ty[0])) return false;
    return !hg_decl_lookup(ty) && !hg_is_prelude_type(ty);
}
/* substitute generic vars in a type string; names/vals parallel arrays */
static const char *subst_ty(HgArena *a, const char *ty,
                            const char **names, const char **vals, int n) {
    if (!ty || n == 0) return ty;
    char buf[1024]; size_t j = 0;
    for (size_t i = 0; ty[i] && j + 1 < sizeof buf;) {
        if (isalpha((unsigned char)ty[i]) || ty[i] == '_') {
            char ident[128]; size_t k = 0;
            while (isalnum((unsigned char)ty[i]) || ty[i] == '_') {
                if (k + 1 < sizeof ident) ident[k++] = ty[i];
                i++;
            }
            ident[k] = 0;
            const char *use = ident;
            for (int w = 0; w < n; w++)
                if (strcmp(names[w], ident) == 0) use = vals[w];
            size_t nn = strlen(use);
            if (j + nn >= sizeof buf) break;
            memcpy(buf + j, use, nn); j += nn;
        } else buf[j++] = ty[i++];
    }
    buf[j] = 0;
    return hg_arena_strdup(a, buf);
}
/* mangle a type string into a symbol-safe suffix */
static void mangle(const char *ty, char *buf, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; ty && ty[i] && j + 2 < cap; i++) {
        char c = ty[i];
        if (isalnum((unsigned char)c) || c == '_') buf[j++] = c;
        else if (c == '<') buf[j++] = 'L';
        else if (c == '>') buf[j++] = 'R';
        else if (c == ',') buf[j++] = '_';
        else if (c == '(') buf[j++] = 'P';
        else if (c == ')') buf[j++] = 'Q';
        else if (c == '*') buf[j++] = 'S';
        else if (c == ' ') { /* skip */ }
        else buf[j++] = '_';
    }
    buf[j] = 0;
}

/* ---------------- lowering state ---------------- */

typedef struct Lower Lower;
typedef struct FnCtx FnCtx;

typedef struct {
    int reg;
    const char *ty;
    bool owned;         /* caller must consume or drop */
} Val;

typedef struct Binding {
    char *name;
    const char *ty;
    int slot;           /* value slot (or address slot for MUTPTR/CELL) */
    int live_slot;      /* owned live flag slot, -1 = none */
    int kind;           /* 0 owned, 1 borrow value, 2 mut ptr, 3 cell */
    bool is_var;
    int depth;
    struct Binding *next;
} Binding;

typedef struct {
    int kind;           /* 0 binding drop, 1 defer */
    int depth;
    Binding *binding;
    HgNode *defer_block;
    Binding **snapshot; /* bindings visible at defer registration */
    int nsnapshot;
} Cleanup;

typedef struct {
    int continue_label, break_label;
    int depth;          /* binding depth outside loop body */
    Val result;         /* loop value slot reg (addr) or -1 */
    int result_slot;
    const char *result_ty;
} LoopCtx;

struct FnCtx {
    Lower *lo;
    SsaFn *fn;
    SsaBlock *cur;
    bool terminated;
    int next_temp, next_label, next_slot;
    Binding *bindings;
    int depth;
    Cleanup *cleanups; int nclean, capclean;
    LoopCtx loops[24]; int nloops;
    const char *ret_ty;
    int ret_slot;
    /* generic params + dict slots (parallel) */
    const char *gen_names[16];
    int gen_dict_slots[16];
    int ngen;
    /* closure cell unlock list: env capture offsets with mutex */
    SsaInstr *pending_fallthrough;
    int unlock_env_offsets[16];
    int nunlock;
    int env_slot;       /* closure env param slot or -1 */
    const char *self_ty;
    HgNode *decl;
};

struct Lower {
    HgArena *arena;
    HgNode *mod;
    HgDiags *diags;
    SsaModule *out;
    const SsaLowerOpts *opts;
    int errors;
    int closure_counter, data_counter, str_counter;
    HgHash *synth_done;     /* "clone:<ty>" -> symbol */
    HgVec synth_queue;      /* char* "kind\tty" pending */
    HgHash *dict_done;      /* "type:<ty>" / "trait:<trait>:<ty>" -> symbol */
    HgHash *fn_syms;        /* decl node ptr key -> symbol (via name keys) */
    HgVec pending_fns;      /* FnJob* */
};

typedef struct {
    HgNode *decl;           /* ND_FN */
    const char *self_ty;    /* impl target type string or NULL */
    HgNode *impl;
    const char *sym;
    /* closure jobs */
    HgNode *closure_node;
    const char *closure_ty;
    /* synthetic jobs: kind + type */
    const char *synth_kind;
    const char *synth_ty;
} FnJob;

static void unsupported(Lower *lo, HgNode *n, const char *what) {
    lo->errors++;
    hg_diag_add(lo->diags, "E0902", n ? n->span : (HgSpan){0},
                "快速后端未覆盖：%s（改用默认 C 后端）", what);
}

/* ---------------- SSA builder ---------------- */

static SsaBlock *new_block(FnCtx *c) {
    SsaBlock *b = hg_arena_alloc(c->lo->arena, sizeof *b);
    b->id = c->next_label++;
    hg_vec_push(&c->fn->blocks, b);
    return b;
}
static void switch_block(FnCtx *c, SsaBlock *b) {
    c->cur = b;
    c->terminated = false;
}
static SsaInstr *emit(FnCtx *c, SsaOp op) {
    SsaInstr *in = hg_arena_alloc(c->lo->arena, sizeof *in);
    in->op = op; in->dst = -1; in->a = -1; in->b = -1; in->label = -1;
    in->label2 = -1;
    if (!c->terminated) hg_vec_push(&c->cur->instrs, in);
    return in;
}
static int emit_dst(FnCtx *c, SsaOp op, int a, int b, int64_t imm) {
    SsaInstr *in = emit(c, op);
    in->dst = c->next_temp++;
    in->a = a; in->b = b; in->imm = imm;
    return in->dst;
}
static int k_const(FnCtx *c, int64_t v) { return emit_dst(c, SSA_CONST, -1, -1, v); }
static int k_addr_sym(FnCtx *c, const char *sym) {
    SsaInstr *in = emit(c, SSA_ADDR_SYM);
    in->dst = c->next_temp++; in->sym = sym;
    return in->dst;
}
static int k_addr_slot(FnCtx *c, int slot) {
    return emit_dst(c, SSA_ADDR_SLOT, -1, -1, slot);
}
static int k_load(FnCtx *c, int ptr, int64_t off) {
    return emit_dst(c, SSA_LOAD, ptr, -1, off);
}
static void k_store(FnCtx *c, int ptr, int64_t off, int val) {
    SsaInstr *in = emit(c, SSA_STORE);
    in->a = ptr; in->b = val; in->imm = off;
}
static int k_bin(FnCtx *c, SsaOp op, int a, int b) {
    return emit_dst(c, op, a, b, 0);
}
static int k_call(FnCtx *c, const char *sym, int fnreg, int *args, int nargs) {
    SsaInstr *in = emit(c, SSA_CALL);
    in->dst = c->next_temp++;
    in->sym = sym; in->a = fnreg;
    in->nargs = nargs;
    if (nargs) {
        in->args = hg_arena_alloc(c->lo->arena, sizeof(int) * nargs);
        memcpy(in->args, args, sizeof(int) * nargs);
    }
    return in->dst;
}
static void k_jmp(FnCtx *c, int label) {
    SsaInstr *in = emit(c, SSA_JMP);
    in->label = label;
    c->terminated = true;
}
static void k_jz(FnCtx *c, int val, int label) {
    SsaInstr *in = emit(c, SSA_JZ);
    in->a = val; in->label = label;
    c->terminated = true;
    c->pending_fallthrough = in;
}
static void k_jnz(FnCtx *c, int val, int label) {
    SsaInstr *in = emit(c, SSA_JNZ);
    in->a = val; in->label = label;
    c->terminated = true;
    c->pending_fallthrough = in;
}
static int alloc_slot(FnCtx *c) { return c->next_slot++; }
static int load_slot(FnCtx *c, int slot) {
    int addr = k_addr_slot(c, slot);
    return k_load(c, addr, 0);
}
static void store_slot(FnCtx *c, int slot, int val) {
    int addr = k_addr_slot(c, slot);
    k_store(c, addr, 0, val);
}

/* ---------------- module data objects ---------------- */

static const char *add_data(Lower *lo, const char *name, const uint8_t *bytes,
                            size_t len, size_t size, bool writable) {
    SsaData *d = hg_arena_alloc(lo->arena, sizeof *d);
    d->name = name; d->len = len; d->size = size; d->writable = writable;
    if (len) {
        uint8_t *copy = hg_arena_alloc(lo->arena, len);
        memcpy(copy, bytes, len);
        d->bytes = copy;
    }
    hg_vec_push(&lo->out->data, d);
    return name;
}
static void data_reloc(Lower *lo, const char *data_name, int offset,
                       const char *sym) {
    for (size_t i = 0; i < lo->out->data.len; i++) {
        SsaData *d = lo->out->data.items[i];
        if (strcmp(d->name, data_name) != 0) continue;
        SsaDataReloc *r = hg_arena_alloc(lo->arena, sizeof *r);
        r->offset = offset; r->sym = sym; r->addend = 0;
        hg_vec_push(&d->relocs, r);
        return;
    }
}
/* intern a NUL-terminated string literal as rodata, return symbol */
static const char *str_data(Lower *lo, const char *s, size_t len) {
    char name[64];
    snprintf(name, sizeof name, "hg_str_%d", lo->str_counter++);
    const char *sym = hg_arena_strdup(lo->arena, name);
    uint8_t *buf = hg_arena_alloc(lo->arena, len + 1);
    memcpy(buf, s, len);
    buf[len] = 0;
    return add_data(lo, sym, buf, len + 1, len + 1, false);
}
static const char *cstr_data(Lower *lo, const char *s) {
    return str_data(lo, s, strlen(s));
}

/* ---------------- synthetic helpers + dictionaries ---------------- */

static const char *synth_sym(Lower *lo, const char *kind, const char *ty) {
    char key[600], mang[512], name[600];
    snprintf(key, sizeof key, "%s:%s", kind, ty);
    const char *hit = hg_hash_get(lo->synth_done, key);
    if (hit) return hit;
    mangle(ty, mang, sizeof mang);
    snprintf(name, sizeof name, "hg_s_%s_%s", kind, mang);
    const char *sym = hg_arena_strdup(lo->arena, name);
    hg_hash_put(lo->synth_done, hg_arena_strdup(lo->arena, key), (void *)sym);
    char *job = hg_arena_alloc(lo->arena, strlen(kind) + strlen(ty) + 2);
    snprintf(job, strlen(kind) + strlen(ty) + 2, "%s\t%s", kind, ty);
    hg_vec_push(&lo->synth_queue, job);
    return sym;
}
/* generic vars occurring in ty, first-appearance order */
static int vars_in_ty(const char *ty, const char **names, int max) {
    int n = 0;
    for (size_t i = 0; ty && ty[i];) {
        if (isalpha((unsigned char)ty[i]) || ty[i] == '_') {
            char ident[128]; size_t k = 0;
            while (isalnum((unsigned char)ty[i]) || ty[i] == '_') {
                if (k + 1 < sizeof ident) ident[k++] = ty[i];
                i++;
            }
            ident[k] = 0;
            if (is_generic_var(ident)) {
                bool dup = false;
                for (int w = 0; w < n; w++)
                    if (strcmp(names[w], ident) == 0) dup = true;
                if (!dup && n < max) names[n++] = strdup(ident);
            }
        } else i++;
    }
    return n;
}
static int dict_slot_for(FnCtx *c, const char *var) {
    for (int i = 0; i < c->ngen; i++)
        if (strcmp(c->gen_names[i], var) == 0) return c->gen_dict_slots[i];
    return -1;
}
static const char *dict_sym(Lower *lo, const char *trait, const char *ty);
/* ctx word for a synthetic helper of ty (dicts of its generic vars) */
static int helper_ctx(FnCtx *c, const char *ty) {
    const char *vars[8];
    int n = vars_in_ty(ty, vars, 8);
    /* only vars bound in this fn need runtime dicts */
    const char *bound[8]; int nb = 0;
    for (int i = 0; i < n; i++)
        if (dict_slot_for(c, vars[i]) >= 0) bound[nb++] = vars[i];
    if (nb == 0) return k_const(c, 0);
    if (nb == 1) return load_slot(c, dict_slot_for(c, bound[0]));
    int arr = k_call(c, "hg_fast_alloc", -1,
                     (int[]){k_const(c, nb)}, 1);
    for (int i = 0; i < nb; i++)
        k_store(c, arr, i * 8, load_slot(c, dict_slot_for(c, bound[i])));
    return arr;
}

static const char *handle_clone_fn(const char *base) {
    if (!strcmp(base, "Shared") || !strcmp(base, "SyncShared")) return "hg_shared_clone";
    if (!strcmp(base, "Weak")) return "hg_weak_clone";
    if (!strcmp(base, "Mutex")) return "hg_mutex_clone";
    if (!strcmp(base, "RwLock")) return "hg_rwlock_clone";
    if (!strcmp(base, "MutexGuard") || !strcmp(base, "RwReadGuard") ||
        !strcmp(base, "RwWriteGuard")) return "hg_guard_clone";
    if (!strncmp(base, "Atomic", 6)) return "hg_atomic_clone";
    if (!strcmp(base, "Sender")) return "hg_sender_clone";
    if (!strcmp(base, "Receiver")) return "hg_receiver_clone";
    if (!strcmp(base, "JoinHandle")) return "hg_join_clone";
    if (!strcmp(base, "Scope")) return "hg_scope_clone";
    if (!strcmp(base, "CBox")) return "hg_cbox_clone";
    return NULL;
}
static const char *handle_drop_fn(const char *base) {
    if (!strcmp(base, "Shared") || !strcmp(base, "SyncShared")) return "hg_shared_drop";
    if (!strcmp(base, "Weak")) return "hg_weak_drop";
    if (!strcmp(base, "Mutex")) return "hg_mutex_drop";
    if (!strcmp(base, "RwLock")) return "hg_rwlock_drop";
    if (!strcmp(base, "MutexGuard") || !strcmp(base, "RwReadGuard") ||
        !strcmp(base, "RwWriteGuard")) return "hg_guard_drop";
    if (!strncmp(base, "Atomic", 6)) return "hg_atomic_drop";
    if (!strcmp(base, "Sender")) return "hg_sender_drop";
    if (!strcmp(base, "Receiver")) return "hg_receiver_drop";
    if (!strcmp(base, "JoinHandle")) return "hg_join_drop";
    if (!strcmp(base, "Scope")) return "hg_scope_drop";
    if (!strcmp(base, "CBox")) return "hg_cbox_drop";
    return NULL;
}

/* clone a word of type ty; returns new owned word */
static int clone_value(FnCtx *c, const char *ty, int reg) {
    Lower *lo = c->lo;
    if (!ty || is_scalar_ty(ty)) return reg;
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot < 0) return reg;
        int dict = load_slot(c, slot);
        int fn = k_load(c, dict, 0);          /* clone */
        int ctx = k_load(c, dict, 10 * 8);    /* ctx */
        return k_call(c, NULL, fn, (int[]){ctx, reg}, 2);
    }
    if (is_string_ty(ty) || ty_is(ty, "Formatter"))
        return k_call(c, "hg_fast_string_clone", -1, (int[]){reg}, 1);
    if (is_list_ty(ty))
        return k_call(c, "hg_fast_list_clone", -1, (int[]){reg}, 1);
    if (ty_is(ty, "Chars"))
        return k_call(c, "hg_fast_chars_clone", -1, (int[]){reg}, 1);
    if (ty_is(ty, "Span"))
        return k_call(c, "hg_fast_span_clone", -1, (int[]){reg}, 1);
    if (strncmp(ty, "fn(", 3) == 0)
        return k_call(c, "hg_fast_closure_retain", -1, (int[]){reg}, 1);
    char base[128]; ty_base(ty, base, sizeof base);
    const char *hf = handle_clone_fn(base);
    if (hf) return k_call(c, hf, -1, (int[]){reg}, 1);
    if (strcmp(base, "SendError") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        return clone_value(c, hg_arena_strdup(lo->arena, inner), reg);
    }
    const char *sym = synth_sym(lo, "clone", ty);
    int ctx = helper_ctx(c, ty);
    return k_call(c, sym, -1, (int[]){ctx, reg}, 2);
}
static void drop_value(FnCtx *c, const char *ty, int reg) {
    Lower *lo = c->lo;
    if (!ty || is_scalar_ty(ty)) return;
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot < 0) return;
        int dict = load_slot(c, slot);
        int fn = k_load(c, dict, 8);          /* drop */
        int ctx = k_load(c, dict, 10 * 8);
        k_call(c, NULL, fn, (int[]){ctx, reg}, 2);
        return;
    }
    if (is_string_ty(ty) || ty_is(ty, "Formatter")) {
        k_call(c, "hg_fast_string_drop", -1, (int[]){reg}, 1); return;
    }
    if (is_list_ty(ty)) {
        k_call(c, "hg_fast_list_drop", -1, (int[]){reg}, 1); return;
    }
    if (ty_is(ty, "Chars")) {
        k_call(c, "hg_fast_chars_drop", -1, (int[]){reg}, 1); return;
    }
    if (ty_is(ty, "Span")) {
        k_call(c, "hg_fast_span_drop", -1, (int[]){reg}, 1); return;
    }
    if (strncmp(ty, "fn(", 3) == 0) {
        k_call(c, "hg_fast_closure_release", -1, (int[]){reg}, 1); return;
    }
    char base[128]; ty_base(ty, base, sizeof base);
    const char *hf = handle_drop_fn(base);
    if (hf) { k_call(c, hf, -1, (int[]){reg}, 1); return; }
    if (strcmp(base, "SendError") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        drop_value(c, hg_arena_strdup(lo->arena, inner), reg);
        return;
    }
    const char *sym = synth_sym(lo, "drop", ty);
    int ctx = helper_ctx(c, ty);
    k_call(c, sym, -1, (int[]){ctx, reg}, 2);
}
/* cmp: -1/0/1 ; eq: 0/1 ; hash: u64 ; display: String box */
static int cmp_value(FnCtx *c, const char *ty, int a, int b);
static int eq_value(FnCtx *c, const char *ty, int a, int b) {
    if (is_scalar_ty(ty)) {
        if (is_float_ty(ty)) return k_bin(c, SSA_FEQ, a, b);
        return k_bin(c, SSA_EQ, a, b);
    }
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot < 0) return k_bin(c, SSA_EQ, a, b);
        int dict = load_slot(c, slot);
        int fn = k_load(c, dict, 3 * 8);      /* eq */
        int ctx = k_load(c, dict, 10 * 8);
        /* eq may be NULL: fall back to cmp == 0 via runtime helper */
        return k_call(c, "hg_fast_dict_eq", -1, (int[]){dict, a, b}, 3);
        (void)fn; (void)ctx;
    }
    if (is_string_ty(ty))
        return k_call(c, "hg_fast_string_eq", -1, (int[]){a, b}, 2);
    const char *sym = synth_sym(c->lo, "eq", ty);
    int ctx = helper_ctx(c, ty);
    return k_call(c, sym, -1, (int[]){ctx, a, b}, 3);
}
static int cmp_value(FnCtx *c, const char *ty, int a, int b) {
    if (is_int_ty(ty) || strcmp(ty, "char") == 0 ||
        strcmp(ty, "bool") == 0 || strcmp(ty, "Ordering") == 0) {
        bool sgn = is_signed_ty(ty) || strcmp(ty, "char") == 0;
        int lt = k_bin(c, sgn ? SSA_SLT : SSA_ULT, a, b);
        int gt = k_bin(c, sgn ? SSA_SGT : SSA_UGT, a, b);
        return k_bin(c, SSA_SUB, gt, lt);
    }
    if (is_float_ty(ty)) {
        int lt = k_bin(c, SSA_FLT, a, b);
        int gt = k_bin(c, SSA_FGT, a, b);
        return k_bin(c, SSA_SUB, gt, lt);
    }
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot < 0) return k_const(c, 0);
        int dict = load_slot(c, slot);
        return k_call(c, "hg_fast_dict_cmp", -1, (int[]){dict, a, b}, 3);
    }
    if (is_string_ty(ty))
        return k_call(c, "hg_fast_string_cmp", -1, (int[]){a, b}, 2);
    const char *sym = synth_sym(c->lo, "cmp", ty);
    int ctx = helper_ctx(c, ty);
    return k_call(c, sym, -1, (int[]){ctx, a, b}, 3);
}
static int hash_value(FnCtx *c, const char *ty, int reg) {
    if (is_scalar_ty(ty))
        return k_call(c, "hg_hash_u64", -1, (int[]){reg}, 1);
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot < 0) return k_call(c, "hg_hash_u64", -1, (int[]){reg}, 1);
        int dict = load_slot(c, slot);
        return k_call(c, "hg_fast_dict_hash", -1, (int[]){dict, reg}, 2);
    }
    if (is_string_ty(ty))
        return k_call(c, "hg_fast_string_hash", -1, (int[]){reg}, 1);
    const char *sym = synth_sym(c->lo, "hash", ty);
    int ctx = helper_ctx(c, ty);
    return k_call(c, sym, -1, (int[]){ctx, reg}, 2);
}
static int display_value(FnCtx *c, const char *ty, int reg, bool debug) {
    Lower *lo = c->lo;
    if (!ty) ty = "i64";
    if (is_int_ty(ty)) {
        const char *fn = is_signed_ty(ty) ? "hg_fast_string_from_i64"
                                          : "hg_fast_string_from_u64";
        int fmt = k_addr_sym(c, cstr_data(lo, ""));
        return k_call(c, fn, -1, (int[]){reg, fmt}, 2);
    }
    if (is_float_ty(ty)) {
        int v = reg;
        if (strcmp(ty, "f32") == 0) v = emit_dst(c, SSA_F32TOF64, reg, -1, 0);
        int fmt = k_addr_sym(c, cstr_data(lo, ""));
        return k_call(c, "hg_fast_string_from_f64", -1, (int[]){v, fmt}, 2);
    }
    if (strcmp(ty, "bool") == 0)
        return k_call(c, "hg_fast_string_from_bool", -1, (int[]){reg}, 1);
    if (strcmp(ty, "char") == 0) {
        if (debug)
            return k_call(c, "hg_fast_string_debug_char", -1, (int[]){reg}, 1);
        return k_call(c, "hg_fast_string_from_char", -1, (int[]){reg}, 1);
    }
    if (is_string_ty(ty)) {
        if (debug)
            return k_call(c, "hg_fast_string_debug", -1, (int[]){reg}, 1);
        return k_call(c, "hg_fast_string_clone", -1, (int[]){reg}, 1);
    }
    if (strcmp(ty, "()") == 0) {
        int s = k_addr_sym(c, cstr_data(lo, "()"));
        return k_call(c, "hg_fast_string_from_cstr", -1, (int[]){s}, 1);
    }
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot < 0) {
            int s = k_addr_sym(c, cstr_data(lo, "<value>"));
            return k_call(c, "hg_fast_string_from_cstr", -1, (int[]){s}, 1);
        }
        int dict = load_slot(c, slot);
        return k_call(c, "hg_fast_dict_display", -1, (int[]){dict, reg}, 2);
    }
    const char *sym = synth_sym(lo, debug ? "debug" : "display", ty);
    int ctx = helper_ctx(c, ty);
    return k_call(c, sym, -1, (int[]){ctx, reg}, 2);
}

/* ---------------- declarations & signatures ---------------- */

typedef struct {
    const char *name;
    const char *ty;
    int conv;           /* 0 borrow, 1 mut, 2 take */
    HgNode *node;
} ParamInfo;

typedef struct {
    ParamInfo params[24]; int nparams;
    const char *gen_names[8]; int ngen;
    const char *ret_ty;
    bool has_self; int self_conv;
} SigInfo;

static const char *node_type_str(Lower *lo, HgNode *type_node) {
    return hg_type_string(lo->arena, type_node);
}
static void fn_sig(Lower *lo, HgNode *fn, SigInfo *sig) {
    memset(sig, 0, sizeof *sig);
    sig->ret_ty = "()";
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_GENERIC && sig->ngen < 8)
            sig->gen_names[sig->ngen++] = k->name;
        else if (k->kind == ND_PARAM && sig->nparams < 24) {
            ParamInfo *p = &sig->params[sig->nparams++];
            p->name = k->name; p->node = k;
            p->ty = k->kids.len ? node_type_str(lo, hg_node_kid(k, 0)) : "?";
            p->conv = (k->flags & HG_FLAG_MUT) ? 1
                    : (k->flags & HG_FLAG_TAKE) ? 2 : 0;
            if (k->name && strcmp(k->name, "self") == 0) {
                sig->has_self = true; sig->self_conv = p->conv;
            }
        } else if (k->kind == ND_TYPE && k->aux &&
                   strcmp(k->aux, "return") == 0)
            sig->ret_ty = node_type_str(lo, k);
    }
}
static HgNode *fn_body(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_BLOCK) return hg_node_kid(fn, i);
    return NULL;
}
static int decl_generics(HgNode *decl, const char **names, int max) {
    int n = 0;
    if (!decl) return 0;
    for (size_t i = 0; i < decl->kids.len && n < max; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind == ND_GENERIC) names[n++] = k->name;
    }
    return n;
}
/* field list of a struct type (substituted); returns count */
static int struct_fields(Lower *lo, const char *ty,
                         const char **names, const char **tys, int max) {
    char base[128]; ty_base(ty, base, sizeof base);
    HgNode *decl = hg_decl_lookup(base);
    if (!decl || decl->kind != ND_STRUCT) return -1;
    const char *gn[8]; int ng = decl_generics(decl, gn, 8);
    const char *gv[8];
    for (int i = 0; i < ng; i++) {
        char arg[256];
        gv[i] = ty_arg(ty, i, arg, sizeof arg)
              ? hg_arena_strdup(lo->arena, arg) : gn[i];
    }
    int n = 0;
    for (size_t i = 0; i < decl->kids.len && n < max; i++) {
        HgNode *f = hg_node_kid(decl, i);
        if (f->kind != ND_FIELD) continue;
        names[n] = f->name;
        const char *ft = f->kids.len
            ? node_type_str(lo, hg_node_kid(f, 0)) : "?";
        tys[n] = subst_ty(lo->arena, ft, gn, gv, ng);
        n++;
    }
    return n;
}
static int struct_field_index(Lower *lo, const char *ty, const char *field,
                              const char **out_ty) {
    const char *names[32], *tys[32];
    int n = struct_fields(lo, ty, names, tys, 32);
    for (int i = 0; i < n; i++)
        if (names[i] && strcmp(names[i], field) == 0) {
            if (out_ty) *out_ty = tys[i];
            return i;
        }
    return -1;
}
/* enum variants: names + payload field types per variant */
typedef struct {
    const char *name;
    const char *field_names[16];
    const char *field_tys[16];
    int nfields;
} VariantInfo;
static int enum_variants(Lower *lo, const char *ty, VariantInfo *vars, int max) {
    char base[128]; ty_base(ty, base, sizeof base);
    if (strcmp(base, "Option") == 0) {
        char inner[256] = "?"; ty_arg(ty, 0, inner, sizeof inner);
        vars[0] = (VariantInfo){ .name = "None", .nfields = 0 };
        vars[1] = (VariantInfo){ .name = "Some", .nfields = 1 };
        vars[1].field_tys[0] = hg_arena_strdup(lo->arena, inner);
        return 2;
    }
    if (strcmp(base, "Result") == 0) {
        char ok[256] = "()", err[256] = "?";
        ty_arg(ty, 0, ok, sizeof ok); ty_arg(ty, 1, err, sizeof err);
        vars[0] = (VariantInfo){ .name = "Err", .nfields = 1 };
        vars[0].field_tys[0] = hg_arena_strdup(lo->arena, err);
        vars[1] = (VariantInfo){ .name = "Ok", .nfields = 1 };
        vars[1].field_tys[0] = hg_arena_strdup(lo->arena, ok);
        return 2;
    }
    HgNode *decl = hg_decl_lookup(base);
    if (!decl || decl->kind != ND_ENUM) return -1;
    const char *gn[8]; int ng = decl_generics(decl, gn, 8);
    const char *gv[8];
    for (int i = 0; i < ng; i++) {
        char arg[256];
        gv[i] = ty_arg(ty, i, arg, sizeof arg)
              ? hg_arena_strdup(lo->arena, arg) : gn[i];
    }
    int n = 0;
    for (size_t i = 0; i < decl->kids.len && n < max; i++) {
        HgNode *v = hg_node_kid(decl, i);
        if (v->kind != ND_VARIANT) continue;
        VariantInfo *vi = &vars[n++];
        memset(vi, 0, sizeof *vi);
        vi->name = v->name;
        for (size_t j = 0; j < v->kids.len && vi->nfields < 16; j++) {
            HgNode *f = hg_node_kid(v, j);
            if (f->kind != ND_FIELD) continue;
            vi->field_names[vi->nfields] = f->name;
            const char *ft = f->kids.len
                ? node_type_str(lo, hg_node_kid(f, 0)) : "?";
            vi->field_tys[vi->nfields] = subst_ty(lo->arena, ft, gn, gv, ng);
            vi->nfields++;
        }
    }
    return n;
}
static int enum_box_words(Lower *lo, const char *ty) {
    VariantInfo vars[32];
    int n = enum_variants(lo, ty, vars, 32);
    int mx = 0;
    for (int i = 0; i < n; i++) if (vars[i].nfields > mx) mx = vars[i].nfields;
    return 1 + mx;
}
static bool is_enum_ty(Lower *lo, const char *ty) {
    (void)lo;
    char base[128]; ty_base(ty, base, sizeof base);
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) return true;
    HgNode *d = hg_decl_lookup(base);
    return d && d->kind == ND_ENUM;
}
static bool is_struct_ty(Lower *lo, const char *ty) {
    (void)lo;
    char base[128]; ty_base(ty, base, sizeof base);
    HgNode *d = hg_decl_lookup(base);
    return d && d->kind == ND_STRUCT;
}

/* ---------------- fn context lifecycle ---------------- */

static FnCtx *begin_fn(Lower *lo, const char *sym, int nparams) {
    FnCtx *c = hg_arena_alloc(lo->arena, sizeof *c);
    c->lo = lo;
    c->fn = hg_arena_alloc(lo->arena, sizeof(SsaFn));
    c->fn->name = sym;
    c->fn->nparams = nparams;
    c->next_slot = nparams;
    c->env_slot = -1;
    c->ret_ty = "()";
    SsaBlock *entry = new_block(c);
    switch_block(c, entry);
    c->ret_slot = alloc_slot(c);
    store_slot(c, c->ret_slot, k_const(c, 0));
    hg_vec_push(&lo->out->fns, c->fn);
    return c;
}
static void start_block(FnCtx *c, SsaBlock *b) {
    if (c->pending_fallthrough) {
        c->pending_fallthrough->label2 = b->id;
        c->pending_fallthrough = NULL;
    }
    if (!c->terminated && c->cur != b) k_jmp(c, b->id);
    switch_block(c, b);
}
static void end_fn(FnCtx *c) {
    SsaBlock *exitb = new_block(c);
    start_block(c, exitb);
    /* terminate any block left without a terminator (unreachable
       continuations) by jumping to the exit block */
    for (size_t i = 0; i < c->fn->blocks.len; i++) {
        SsaBlock *b = c->fn->blocks.items[i];
        if (b == exitb) continue;
        bool term = false;
        if (b->instrs.len) {
            SsaInstr *last = b->instrs.items[b->instrs.len - 1];
            term = last->op == SSA_JMP || last->op == SSA_JZ ||
                   last->op == SSA_JNZ || last->op == SSA_RET;
            if ((last->op == SSA_JZ || last->op == SSA_JNZ) &&
                last->label2 < 0)
                last->label2 = exitb->id;
        }
        if (!term) {
            SsaInstr *in = hg_arena_alloc(c->lo->arena, sizeof *in);
            in->op = SSA_JMP; in->dst = -1; in->a = -1; in->b = -1;
            in->label = exitb->id; in->label2 = -1;
            hg_vec_push(&b->instrs, in);
        }
    }
    if (c->nunlock && c->env_slot >= 0) {
        int env = load_slot(c, c->env_slot);
        for (int i = 0; i < c->nunlock; i++) {
            int cell = k_load(c, env, c->unlock_env_offsets[i]);
            k_call(c, "hg_cell_unlock", -1, (int[]){cell}, 1);
        }
    }
    int r = load_slot(c, c->ret_slot);
    SsaInstr *in = emit(c, SSA_RET);
    in->a = r;
    c->terminated = true;
    c->fn->nslots = c->next_slot;
    c->fn->ntemps = c->next_temp;
}

/* ---------------- dictionaries ---------------- */

/* trait method names in declaration order; returns count */
static int trait_method_names(Lower *lo, const char *trait,
                              const char **names, int max) {
    (void)lo;
    int core = hg_core_trait_method_count(trait);
    if (core > 0) {
        int n = 0;
        for (int i = 0; i < core && n < max; i++)
            names[n++] = hg_core_trait_method(trait, i, NULL, NULL, NULL, NULL);
        return n;
    }
    HgNode *decl = hg_decl_lookup(trait);
    if (!decl || decl->kind != ND_TRAIT) return 0;
    int n = 0;
    for (size_t i = 0; i < decl->kids.len && n < max; i++) {
        HgNode *k = hg_node_kid(decl, i);
        if (k->kind == ND_FN) names[n++] = k->name;
    }
    return n;
}
static const char *thunk_sym(Lower *lo, const char *trait,
                             const char *method, const char *ty) {
    char kind[256];
    snprintf(kind, sizeof kind, "thunk_%s_%s", trait, method);
    return synth_sym(lo, kind, ty);
}
/* static dictionary data object for a concrete type (+ optional trait) */
static const char *dict_sym(Lower *lo, const char *trait, const char *ty) {
    char key[700];
    snprintf(key, sizeof key, "%s:%s", trait ? trait : "", ty);
    const char *hit = hg_hash_get(lo->dict_done, key);
    if (hit) return hit;
    char mang[512], name[700];
    mangle(ty, mang, sizeof mang);
    if (trait) snprintf(name, sizeof name, "hg_dict_%s_%s", trait, mang);
    else snprintf(name, sizeof name, "hg_dict_%s", mang);
    const char *sym = hg_arena_strdup(lo->arena, name);
    hg_hash_put(lo->dict_done, hg_arena_strdup(lo->arena, key), (void *)sym);
    uint8_t zeros[11 * 8] = {0};
    add_data(lo, sym, zeros, sizeof zeros, sizeof zeros, false);
    data_reloc(lo, sym, 0 * 8, synth_sym(lo, "clone", ty));
    data_reloc(lo, sym, 1 * 8, synth_sym(lo, "drop", ty));
    data_reloc(lo, sym, 2 * 8, synth_sym(lo, "cmp", ty));
    data_reloc(lo, sym, 3 * 8, synth_sym(lo, "eq", ty));
    data_reloc(lo, sym, 4 * 8, synth_sym(lo, "hash", ty));
    data_reloc(lo, sym, 5 * 8, synth_sym(lo, "display", ty));
    if (trait) {
        const char *names[32];
        int n = trait_method_names(lo, trait, names, 32);
        char mname[700];
        snprintf(mname, sizeof mname, "%s_methods", sym);
        const char *msym = hg_arena_strdup(lo->arena, mname);
        uint8_t *mz = hg_arena_alloc(lo->arena, (n ? n : 1) * 8);
        add_data(lo, msym, mz, (n ? n : 1) * 8, (n ? n : 1) * 8, false);
        for (int i = 0; i < n; i++)
            data_reloc(lo, msym, i * 8, thunk_sym(lo, trait, names[i], ty));
        data_reloc(lo, sym, 6 * 8, msym);
        /* method_count word: patch bytes */
        for (size_t i = 0; i < lo->out->data.len; i++) {
            SsaData *d = lo->out->data.items[i];
            if (strcmp(d->name, sym) == 0)
                ((int64_t *)(void *)d->bytes)[7] = n;
        }
    }
    data_reloc(lo, sym, 8 * 8, cstr_data(lo, ty));
    if (trait) data_reloc(lo, sym, 9 * 8, cstr_data(lo, trait));
    return sym;
}
/* dictionary register for ty (trait may be NULL); constructs a runtime
   dictionary when ty mentions generic vars bound in this fn */
static int dict_reg(FnCtx *c, const char *trait, const char *ty) {
    Lower *lo = c->lo;
    const char *vars[8];
    int n = vars_in_ty(ty, vars, 8);
    bool bound = false;
    for (int i = 0; i < n; i++)
        if (dict_slot_for(c, vars[i]) >= 0) bound = true;
    if (!bound && !is_generic_var(ty))
        return k_addr_sym(c, dict_sym(lo, trait, ty));
    if (is_generic_var(ty)) {
        int slot = dict_slot_for(c, ty);
        if (slot >= 0 && !trait) return load_slot(c, slot);
        /* trait view of a generic var: dict already carries methods of
           the bound trait only when caller passed that trait's dict;
           generic call sites pass trait dicts for bounded params, so
           forwarding is exact. */
        if (slot >= 0) return load_slot(c, slot);
        return k_addr_sym(c, dict_sym(lo, trait, "i64"));
    }
    int dict = k_call(c, "hg_fast_alloc", -1, (int[]){k_const(c, 11)}, 1);
    static const char *kinds[6] = {"clone","drop","cmp","eq","hash","display"};
    for (int i = 0; i < 6; i++) {
        int fn = k_addr_sym(c, synth_sym(lo, kinds[i], ty));
        k_store(c, dict, i * 8, fn);
    }
    if (trait) {
        const char *names[32];
        int nm = trait_method_names(lo, trait, names, 32);
        int arr = k_call(c, "hg_fast_alloc", -1,
                         (int[]){k_const(c, nm ? nm : 1)}, 1);
        for (int i = 0; i < nm; i++) {
            int fn = k_addr_sym(c, thunk_sym(lo, trait, names[i], ty));
            k_store(c, arr, i * 8, fn);
        }
        k_store(c, dict, 6 * 8, arr);
        k_store(c, dict, 7 * 8, k_const(c, nm));
        int tn = k_addr_sym(c, cstr_data(lo, trait));
        k_store(c, dict, 9 * 8, tn);
    }
    int tyn = k_addr_sym(c, cstr_data(lo, ty));
    k_store(c, dict, 8 * 8, tyn);
    int ctx = helper_ctx(c, ty);
    k_store(c, dict, 10 * 8, ctx);
    return dict;
}

/* ---------------- synthetic helper generation ---------------- */

static const char *method_sym(Lower *lo, const char *base, const char *method) {
    char name[512];
    snprintf(name, sizeof name, "hg_m_%s_%s", base, method);
    return hg_arena_strdup(lo->arena, name);
}
static const char *fn_sym(Lower *lo, const char *name) {
    char buf[512];
    snprintf(buf, sizeof buf, "hg_f_%s", name);
    return hg_arena_strdup(lo->arena, buf);
}
/* call a user method fn directly; appends dict args for impl/fn generics.
   self_reg is word (borrow/take) or place address (mut). */
static int call_method_direct(FnCtx *c, const char *recv_ty,
                              const char *method, int self_reg,
                              int *args, int nargs) {
    Lower *lo = c->lo;
    char base[128]; ty_base(recv_ty, base, sizeof base);
    HgNode *m = hg_method_lookup(base, method);
    HgNode *impl = hg_method_impl_lookup(base, method);
    int all[40]; int na = 0;
    all[na++] = self_reg;
    for (int i = 0; i < nargs && na < 32; i++) all[na++] = args[i];
    /* impl generic dicts from receiver type args */
    if (impl) {
        const char *gn[8]; int ng = decl_generics(impl, gn, 8);
        /* impl target type may reorder vars; map via target string */
        const char *target = NULL;
        for (size_t i = 0; i < impl->kids.len; i++) {
            HgNode *k = hg_node_kid(impl, i);
            if (k->kind == ND_TYPE && k->aux &&
                strcmp(k->aux, "target") == 0)
                target = node_type_str(lo, k);
        }
        for (int i = 0; i < ng && na < 40; i++) {
            const char *concrete = "i64";
            if (target) {
                /* find gn[i] position among target args */
                int tc = ty_arg_count(target);
                for (int j = 0; j < tc; j++) {
                    char a[256];
                    if (ty_arg(target, j, a, sizeof a) &&
                        strcmp(a, gn[i]) == 0) {
                        char b[256];
                        if (ty_arg(recv_ty, j, b, sizeof b))
                            concrete = hg_arena_strdup(lo->arena, b);
                    }
                }
            }
            all[na++] = dict_reg(c, NULL, concrete);
        }
    }
    if (m) {
        SigInfo sig; fn_sig(lo, m, &sig);
        for (int i = 0; i < sig.ngen && na < 40; i++)
            all[na++] = dict_reg(c, NULL, "i64");
    }
    return k_call(c, method_sym(lo, base, method), -1, all, na);
}
static int str_lit_box(FnCtx *c, const char *s) {
    int p = k_addr_sym(c, cstr_data(c->lo, s));
    return k_call(c, "hg_fast_string_from_cstr", -1, (int[]){p}, 1);
}
/* acc (owned) + piece (owned) -> new owned; drops both inputs */
static int str_append(FnCtx *c, int acc, int piece) {
    int r = k_call(c, "hg_fast_string_concat", -1, (int[]){acc, piece}, 2);
    k_call(c, "hg_fast_string_drop", -1, (int[]){acc}, 1);
    k_call(c, "hg_fast_string_drop", -1, (int[]){piece}, 1);
    return r;
}
static int str_append_lit(FnCtx *c, int acc, const char *s) {
    return str_append(c, acc, str_lit_box(c, s));
}

/* set up generic-var dict slots in a synthetic fn whose ctx param is
   slot 0 and whose type mentions vars */
static void synth_gen_setup(FnCtx *c, const char *ty) {
    const char *vars[8];
    int n = vars_in_ty(ty, vars, 8);
    c->ngen = 0;
    for (int i = 0; i < n && c->ngen < 16; i++) {
        c->gen_names[c->ngen] = vars[i];
        if (n == 1) {
            c->gen_dict_slots[c->ngen] = 0; /* ctx is the dict */
        } else {
            int slot = alloc_slot(c);
            int ctx = load_slot(c, 0);
            store_slot(c, slot, k_load(c, ctx, i * 8));
            c->gen_dict_slots[c->ngen] = slot;
        }
        c->ngen++;
    }
}

static void gen_synth_clone_drop(FnCtx *c, const char *kind, const char *ty) {
    Lower *lo = c->lo;
    bool is_clone = strcmp(kind, "clone") == 0;
    int v = load_slot(c, 1);
    char base[128]; ty_base(ty, base, sizeof base);
    int result = v;
    if (is_scalar_ty(ty)) {
        result = v;
    } else if (is_generic_var(ty)) {
        result = is_clone ? clone_value(c, ty, v) : v;
        if (!is_clone) drop_value(c, ty, v);
    } else if (is_string_ty(ty) || ty_is(ty, "Formatter")) {
        if (is_clone) result = k_call(c, "hg_fast_string_clone", -1, (int[]){v}, 1);
        else k_call(c, "hg_fast_string_drop", -1, (int[]){v}, 1);
    } else if (is_list_ty(ty)) {
        if (is_clone) result = k_call(c, "hg_fast_list_clone", -1, (int[]){v}, 1);
        else k_call(c, "hg_fast_list_drop", -1, (int[]){v}, 1);
    } else if (ty_is(ty, "Chars")) {
        if (is_clone) result = k_call(c, "hg_fast_chars_clone", -1, (int[]){v}, 1);
        else k_call(c, "hg_fast_chars_drop", -1, (int[]){v}, 1);
    } else if (ty_is(ty, "Span")) {
        if (is_clone) result = k_call(c, "hg_fast_span_clone", -1, (int[]){v}, 1);
        else k_call(c, "hg_fast_span_drop", -1, (int[]){v}, 1);
    } else if (strncmp(ty, "fn(", 3) == 0) {
        if (is_clone) result = k_call(c, "hg_fast_closure_retain", -1, (int[]){v}, 1);
        else k_call(c, "hg_fast_closure_release", -1, (int[]){v}, 1);
    } else if (handle_clone_fn(base)) {
        if (is_clone) result = k_call(c, handle_clone_fn(base), -1, (int[]){v}, 1);
        else k_call(c, handle_drop_fn(base), -1, (int[]){v}, 1);
    } else if (strcmp(base, "SendError") == 0 || strcmp(base, "Boxed") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        const char *it = hg_arena_strdup(lo->arena, inner);
        if (is_clone) result = clone_value(c, it, v);
        else drop_value(c, it, v);
    } else if (strncmp(ty, "dyn ", 4) == 0) {
        if (is_clone) {
            int dict = k_load(c, v, 8);
            int inner = k_load(c, v, 0);
            int fn = k_load(c, dict, 0);
            int ctx = k_load(c, dict, 10 * 8);
            int cloned = k_call(c, NULL, fn, (int[]){ctx, inner}, 2);
            result = k_call(c, "hg_fast_alloc", -1, (int[]){k_const(c, 2)}, 1);
            k_store(c, result, 0, cloned);
            k_store(c, result, 8, dict);
        } else {
            int dict = k_load(c, v, 8);
            int inner = k_load(c, v, 0);
            int fn = k_load(c, dict, 8);
            int ctx = k_load(c, dict, 10 * 8);
            k_call(c, NULL, fn, (int[]){ctx, inner}, 2);
            k_call(c, "hg_fast_free", -1, (int[]){v}, 1);
        }
    } else if (ty[0] == '(') {
        char elems[16][256];
        int n = ty_tuple_elems(ty, elems, 16);
        if (is_clone) {
            result = k_call(c, "hg_fast_alloc", -1,
                            (int[]){k_const(c, n ? n : 1)}, 1);
            for (int i = 0; i < n; i++) {
                int f = k_load(c, v, i * 8);
                int cf = clone_value(c, hg_arena_strdup(lo->arena, elems[i]), f);
                k_store(c, result, i * 8, cf);
            }
        } else {
            for (int i = n - 1; i >= 0; i--) {
                int f = k_load(c, v, i * 8);
                drop_value(c, hg_arena_strdup(lo->arena, elems[i]), f);
            }
            k_call(c, "hg_fast_free", -1, (int[]){v}, 1);
        }
    } else if (is_struct_ty(lo, ty)) {
        const char *names[32], *tys[32];
        int n = struct_fields(lo, ty, names, tys, 32);
        if (is_clone) {
            result = k_call(c, "hg_fast_alloc", -1,
                            (int[]){k_const(c, n ? n : 1)}, 1);
            for (int i = 0; i < n; i++) {
                int f = k_load(c, v, i * 8);
                int cf;
                if (strcmp(base, "File") == 0 && i == 0)
                    cf = k_call(c, "hg_rt_file_clone", -1, (int[]){f}, 1);
                else
                    cf = clone_value(c, tys[i], f);
                k_store(c, result, i * 8, cf);
            }
        } else {
            if (hg_method_lookup(base, "deinit"))
                call_method_direct(c, ty, "deinit", v, NULL, 0);
            for (int i = n - 1; i >= 0; i--) {
                int f = k_load(c, v, i * 8);
                drop_value(c, tys[i], f);
            }
            k_call(c, "hg_fast_free", -1, (int[]){v}, 1);
        }
    } else if (is_enum_ty(lo, ty)) {
        VariantInfo vars[32];
        int nv = enum_variants(lo, ty, vars, 32);
        int words = enum_box_words(lo, ty);
        int tag = k_load(c, v, 0);
        int tag_slot = alloc_slot(c);
        store_slot(c, tag_slot, tag);
        int res_slot = alloc_slot(c);
        if (is_clone) {
            int box = k_call(c, "hg_fast_alloc", -1,
                             (int[]){k_const(c, words)}, 1);
            store_slot(c, res_slot, box);
            k_store(c, box, 0, tag);
        } else {
            store_slot(c, res_slot, v);
        }
        SsaBlock *join = new_block(c);
        for (int i = 0; i < nv; i++) {
            SsaBlock *body = new_block(c);
            SsaBlock *next = new_block(c);
            int t = load_slot(c, tag_slot);
            int is = k_bin(c, SSA_EQ, t, k_const(c, i));
            k_jnz(c, is, body->id);
            start_block(c, next);
            if (i == nv - 1) k_jmp(c, join->id);
            switch_block(c, body);
            int src = load_slot(c, is_clone ? 1 : res_slot);
            if (is_clone) {
                int box = load_slot(c, res_slot);
                for (int f = 0; f < vars[i].nfields; f++) {
                    int fv = k_load(c, src, (f + 1) * 8);
                    int cf = clone_value(c, vars[i].field_tys[f], fv);
                    k_store(c, box, (f + 1) * 8, cf);
                }
            } else {
                for (int f = vars[i].nfields - 1; f >= 0; f--) {
                    int fv = k_load(c, src, (f + 1) * 8);
                    drop_value(c, vars[i].field_tys[f], fv);
                }
            }
            k_jmp(c, join->id);
            if (i < nv - 1) switch_block(c, next);
        }
        start_block(c, join);
        if (is_clone) result = load_slot(c, res_slot);
        else k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, res_slot)}, 1);
    } else {
        /* unknown aggregate: identity clone / no-op drop */
        result = v;
    }
    store_slot(c, c->ret_slot, is_clone ? result : k_const(c, 0));
}

static void gen_synth_cmp_eq(FnCtx *c, const char *kind, const char *ty) {
    Lower *lo = c->lo;
    bool is_cmp = strcmp(kind, "cmp") == 0;
    int a = load_slot(c, 1), b = load_slot(c, 2);
    char base[128]; ty_base(ty, base, sizeof base);
    int result;
    HgNode *impl = hg_impl_lookup(is_cmp ? "Ord" : "Eq", base);
    if (impl && hg_method_lookup(base, is_cmp ? "cmp" : "eq")) {
        int r = call_method_direct(c, ty, is_cmp ? "cmp" : "eq", a,
                                   (int[]){b}, 1);
        result = is_cmp ? k_bin(c, SSA_SUB, r, k_const(c, 1)) : r;
        store_slot(c, c->ret_slot, result);
        return;
    }
    if (is_scalar_ty(ty) || is_generic_var(ty) || is_string_ty(ty)) {
        result = is_cmp ? cmp_value(c, ty, a, b) : eq_value(c, ty, a, b);
        store_slot(c, c->ret_slot, result);
        return;
    }
    if (is_list_ty(ty)) {
        char elem[256] = "i64";
        if (strcmp(base, "Map") == 0) {
            char k[256] = "?", v[256] = "?";
            ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, v, sizeof v);
            snprintf(elem, sizeof elem, "(%s,%s)", k, v);
        } else ty_arg(ty, 0, elem, sizeof elem);
        const char *et = hg_arena_strdup(lo->arena, elem);
        const char *sym = synth_sym(lo, kind, et);
        int fn = k_addr_sym(c, sym);
        int ctx = helper_ctx(c, et);
        result = k_call(c, is_cmp ? "hg_fast_list_cmp" : "hg_fast_list_eq",
                        -1, (int[]){a, b, fn, ctx}, 4);
        store_slot(c, c->ret_slot, result);
        return;
    }
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        const char *it = hg_arena_strdup(lo->arena, inner);
        const char *data_fn = strcmp(base, "Mutex") == 0 ? "hg_mutex_data"
            : strcmp(base, "RwLock") == 0 ? "hg_rwlock_data" : "hg_shared_data";
        int da = k_call(c, data_fn, -1, (int[]){a}, 1);
        int db = k_call(c, data_fn, -1, (int[]){b}, 1);
        int va = k_load(c, da, 0), vb = k_load(c, db, 0);
        result = is_cmp ? cmp_value(c, it, va, vb) : eq_value(c, it, va, vb);
        store_slot(c, c->ret_slot, result);
        return;
    }
    /* structural: struct / tuple / enum / Option / Result */
    int acc_slot = alloc_slot(c);
    store_slot(c, acc_slot, k_const(c, is_cmp ? 0 : 1));
    SsaBlock *done = new_block(c);
    if (ty[0] == '(' || is_struct_ty(lo, ty)) {
        const char *names[32], *tys[32];
        char elems[16][256];
        int n;
        if (ty[0] == '(') {
            n = ty_tuple_elems(ty, elems, 16);
            for (int i = 0; i < n; i++) tys[i] = elems[i];
        } else n = struct_fields(lo, ty, names, tys, 32);
        for (int i = 0; i < n; i++) {
            int fa = k_load(c, a, i * 8), fb = k_load(c, b, i * 8);
            int r = is_cmp ? cmp_value(c, tys[i], fa, fb)
                           : eq_value(c, tys[i], fa, fb);
            if (is_cmp) {
                SsaBlock *cont = new_block(c);
                store_slot(c, acc_slot, r);
                k_jnz(c, r, done->id);
                start_block(c, cont);
            } else {
                int acc = load_slot(c, acc_slot);
                store_slot(c, acc_slot, k_bin(c, SSA_AND, acc, r));
            }
            a = load_slot(c, 1); b = load_slot(c, 2);
        }
    } else if (is_enum_ty(lo, ty)) {
        VariantInfo vars[32];
        int nv = enum_variants(lo, ty, vars, 32);
        int ta = k_load(c, a, 0), tb = k_load(c, b, 0);
        if (is_cmp) {
            int r = k_bin(c, SSA_SUB,
                          k_bin(c, SSA_SGT, ta, tb),
                          k_bin(c, SSA_SLT, ta, tb));
            store_slot(c, acc_slot, r);
            SsaBlock *cont = new_block(c);
            k_jnz(c, r, done->id);
            start_block(c, cont);
        } else {
            store_slot(c, acc_slot, k_bin(c, SSA_EQ, ta, tb));
        }
        int tag_slot = alloc_slot(c);
        store_slot(c, tag_slot, load_slot(c, 1));
        /* reload tag */
        int av = load_slot(c, 1);
        store_slot(c, tag_slot, k_load(c, av, 0));
        for (int i = 0; i < nv; i++) {
            SsaBlock *body = new_block(c);
            SsaBlock *next = new_block(c);
            int t = load_slot(c, tag_slot);
            int is = k_bin(c, SSA_EQ, t, k_const(c, i));
            k_jnz(c, is, body->id);
            start_block(c, next);
            if (i == nv - 1) k_jmp(c, done->id);
            switch_block(c, body);
            for (int f = 0; f < vars[i].nfields; f++) {
                int aa = load_slot(c, 1), bb = load_slot(c, 2);
                int fa = k_load(c, aa, (f + 1) * 8);
                int fb = k_load(c, bb, (f + 1) * 8);
                int r = is_cmp ? cmp_value(c, vars[i].field_tys[f], fa, fb)
                               : eq_value(c, vars[i].field_tys[f], fa, fb);
                if (is_cmp) {
                    SsaBlock *cont = new_block(c);
                    store_slot(c, acc_slot, r);
                    k_jnz(c, r, done->id);
                    start_block(c, cont);
                } else {
                    int acc = load_slot(c, acc_slot);
                    store_slot(c, acc_slot, k_bin(c, SSA_AND, acc, r));
                }
            }
            k_jmp(c, done->id);
            if (i < nv - 1) switch_block(c, next);
        }
    } else if (strcmp(base, "SendError") == 0 || strcmp(base, "Boxed") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        const char *it = hg_arena_strdup(lo->arena, inner);
        result = is_cmp ? cmp_value(c, it, a, b) : eq_value(c, it, a, b);
        store_slot(c, acc_slot, result);
    }
    start_block(c, done);
    store_slot(c, c->ret_slot, load_slot(c, acc_slot));
}

static void gen_synth_hash(FnCtx *c, const char *ty) {
    Lower *lo = c->lo;
    int v = load_slot(c, 1);
    char base[128]; ty_base(ty, base, sizeof base);
    HgNode *impl = hg_impl_lookup("Hash", base);
    if (impl && hg_method_lookup(base, "hash")) {
        int r = call_method_direct(c, ty, "hash", v, NULL, 0);
        store_slot(c, c->ret_slot, r);
        return;
    }
    if (is_scalar_ty(ty) || is_generic_var(ty) || is_string_ty(ty)) {
        if (strcmp(ty, "bool") == 0) {
            int t = k_const(c, 1231), f = k_const(c, 1237);
            /* select via arithmetic: f + v*(t-f) */
            int d = k_bin(c, SSA_SUB, t, f);
            int r = k_bin(c, SSA_ADD, f, k_bin(c, SSA_MUL, v, d));
            store_slot(c, c->ret_slot, r);
            return;
        }
        store_slot(c, c->ret_slot, hash_value(c, ty, v));
        return;
    }
    if (is_list_ty(ty)) {
        char elem[256] = "i64";
        if (strcmp(base, "Map") == 0) {
            char k[256] = "?", vv[256] = "?";
            ty_arg(ty, 0, k, sizeof k); ty_arg(ty, 1, vv, sizeof vv);
            snprintf(elem, sizeof elem, "(%s,%s)", k, vv);
        } else ty_arg(ty, 0, elem, sizeof elem);
        const char *et = hg_arena_strdup(lo->arena, elem);
        int fn = k_addr_sym(c, synth_sym(lo, "hash", et));
        int ctx = helper_ctx(c, et);
        int r = k_call(c, "hg_fast_list_hash", -1, (int[]){v, fn, ctx}, 3);
        store_slot(c, c->ret_slot, r);
        return;
    }
    int acc = k_const(c, 1469598103934665603LL);
    int acc_slot = alloc_slot(c);
    store_slot(c, acc_slot, acc);
    if (ty[0] == '(' || is_struct_ty(lo, ty)) {
        const char *names[32], *tys[32];
        char elems[16][256];
        int n;
        if (ty[0] == '(') {
            n = ty_tuple_elems(ty, elems, 16);
            for (int i = 0; i < n; i++) tys[i] = elems[i];
        } else n = struct_fields(lo, ty, names, tys, 32);
        for (int i = 0; i < n; i++) {
            int vv = load_slot(c, 1);
            int f = k_load(c, vv, i * 8);
            int h = hash_value(c, tys[i], f);
            int cur = load_slot(c, acc_slot);
            store_slot(c, acc_slot,
                       k_call(c, "hg_hash_mix", -1, (int[]){cur, h}, 2));
        }
    } else if (is_enum_ty(lo, ty)) {
        VariantInfo vars[32];
        int nv = enum_variants(lo, ty, vars, 32);
        int tag = k_load(c, v, 0);
        int cur = load_slot(c, acc_slot);
        store_slot(c, acc_slot, k_call(c, "hg_hash_mix", -1,
                                       (int[]){cur, tag}, 2));
        int tag_slot = alloc_slot(c);
        store_slot(c, tag_slot, tag);
        SsaBlock *done = new_block(c);
        for (int i = 0; i < nv; i++) {
            SsaBlock *body = new_block(c);
            SsaBlock *next = new_block(c);
            int t = load_slot(c, tag_slot);
            k_jnz(c, k_bin(c, SSA_EQ, t, k_const(c, i)), body->id);
            start_block(c, next);
            if (i == nv - 1) k_jmp(c, done->id);
            switch_block(c, body);
            for (int f = 0; f < vars[i].nfields; f++) {
                int vv = load_slot(c, 1);
                int fv = k_load(c, vv, (f + 1) * 8);
                int h = hash_value(c, vars[i].field_tys[f], fv);
                int cur2 = load_slot(c, acc_slot);
                store_slot(c, acc_slot, k_call(c, "hg_hash_mix", -1,
                                               (int[]){cur2, h}, 2));
            }
            k_jmp(c, done->id);
            if (i < nv - 1) switch_block(c, next);
        }
        start_block(c, done);
    } else if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        int d = k_call(c, "hg_shared_data", -1, (int[]){v}, 1);
        int iv = k_load(c, d, 0);
        store_slot(c, acc_slot,
                   hash_value(c, hg_arena_strdup(lo->arena, inner), iv));
    }
    store_slot(c, c->ret_slot, load_slot(c, acc_slot));
}

static void gen_synth_display(FnCtx *c, const char *kind, const char *ty) {
    Lower *lo = c->lo;
    bool debug = strcmp(kind, "debug") == 0;
    int v = load_slot(c, 1);
    char base[128]; ty_base(ty, base, sizeof base);
    /* user impl fmt */
    const char *trait = debug ? "Debug" : "Display";
    if (hg_impl_lookup(trait, base) && hg_method_lookup(base, "fmt")) {
        int fmt_box = str_lit_box(c, "");
        int fmt_slot = alloc_slot(c);
        store_slot(c, fmt_slot, fmt_box);
        int fmt_addr = k_addr_slot(c, fmt_slot);
        call_method_direct(c, ty, "fmt", v, (int[]){fmt_addr}, 1);
        store_slot(c, c->ret_slot, load_slot(c, fmt_slot));
        return;
    }
    if (is_scalar_ty(ty) || is_generic_var(ty) || is_string_ty(ty)) {
        if (strcmp(ty, "Ordering") == 0) {
            /* select name by tag via branches */
            int res_slot = alloc_slot(c);
            SsaBlock *done = new_block(c);
            const char *names[3] = {"Less", "Equal", "Greater"};
            for (int i = 0; i < 3; i++) {
                SsaBlock *body = new_block(c);
                SsaBlock *next = new_block(c);
                int vv = load_slot(c, 1);
                k_jnz(c, k_bin(c, SSA_EQ, vv, k_const(c, i)), body->id);
                start_block(c, next);
                if (i == 2) {
                    store_slot(c, res_slot, str_lit_box(c, "Equal"));
                    k_jmp(c, done->id);
                }
                switch_block(c, body);
                store_slot(c, res_slot, str_lit_box(c, names[i]));
                k_jmp(c, done->id);
                if (i < 2) switch_block(c, next);
            }
            start_block(c, done);
            store_slot(c, c->ret_slot, load_slot(c, res_slot));
            return;
        }
        store_slot(c, c->ret_slot, display_value(c, ty, v, debug));
        return;
    }
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        const char *it = hg_arena_strdup(lo->arena, inner);
        const char *lock_fn = strcmp(base, "Mutex") == 0 ? "hg_mutex_lock"
            : strcmp(base, "RwLock") == 0 ? "hg_rwlock_rdlock"
            : "hg_shared_lock";
        const char *data_fn = strcmp(base, "Mutex") == 0 ? "hg_mutex_data"
            : strcmp(base, "RwLock") == 0 ? "hg_rwlock_data" : "hg_shared_data";
        k_call(c, lock_fn, -1, (int[]){v}, 1);
        int d = k_call(c, data_fn, -1, (int[]){v}, 1);
        int iv = k_load(c, d, 0);
        int r = display_value(c, it, iv, debug);
        int r_slot = alloc_slot(c);
        store_slot(c, r_slot, r);
        int vv = load_slot(c, 1);
        if (strcmp(base, "RwLock") == 0)
            k_call(c, "hg_rwlock_unlock", -1, (int[]){vv, k_const(c, 0)}, 2);
        else if (strcmp(base, "Mutex") == 0)
            k_call(c, "hg_mutex_unlock", -1, (int[]){vv}, 1);
        else
            k_call(c, "hg_shared_unlock", -1, (int[]){vv}, 1);
        store_slot(c, c->ret_slot, load_slot(c, r_slot));
        return;
    }
    if (strcmp(base, "Weak") == 0) {
        store_slot(c, c->ret_slot, str_lit_box(c, "Weak"));
        return;
    }
    if (is_list_ty(ty)) {
        bool is_map = strcmp(base, "Map") == 0;
        char elem[256] = "i64", kty[256] = "?", vty[256] = "?";
        if (is_map) {
            ty_arg(ty, 0, kty, sizeof kty); ty_arg(ty, 1, vty, sizeof vty);
        } else ty_arg(ty, 0, elem, sizeof elem);
        int acc_slot = alloc_slot(c);
        store_slot(c, acc_slot, str_lit_box(c, is_map ? "{" : "["));
        int i_slot = alloc_slot(c);
        store_slot(c, i_slot, k_const(c, 0));
        SsaBlock *head = new_block(c), *body = new_block(c),
                 *done = new_block(c);
        start_block(c, head);
        int i = load_slot(c, i_slot);
        int len = k_call(c, "hg_fast_list_len", -1,
                         (int[]){load_slot(c, 1)}, 1);
        k_jnz(c, k_bin(c, SSA_ULT, i, len), body->id);
        start_block(c, done);
        /* done filled after body; placeholder jump patched by order:
           emit closing in a fresh block chained from body end */
        SsaBlock *closeb = new_block(c);
        start_block(c, body);
        {
            int ii = load_slot(c, i_slot);
            SsaBlock *sep = new_block(c), *nosep = new_block(c);
            k_jnz(c, k_bin(c, SSA_NE, ii, k_const(c, 0)), sep->id);
            start_block(c, nosep);
            k_jmp(c, closeb->id);
            start_block(c, sep);
            int acc = load_slot(c, acc_slot);
            store_slot(c, acc_slot, str_append_lit(c, acc, ", "));
            k_jmp(c, closeb->id);
            start_block(c, closeb);
            int lst = load_slot(c, 1);
            int idx = load_slot(c, i_slot);
            int file = k_addr_sym(c, cstr_data(lo, "<debug>"));
            int ep = k_call(c, "hg_fast_list_elem_ptr", -1,
                            (int[]){lst, idx, file, k_const(c, 0),
                                    k_const(c, 0)}, 5);
            int ev = k_load(c, ep, 0);
            int acc2 = load_slot(c, acc_slot);
            if (is_map) {
                int kv = k_load(c, ev, 0), vv = k_load(c, ev, 8);
                int ks = display_value(c, hg_arena_strdup(lo->arena, kty),
                                       kv, true);
                acc2 = str_append(c, acc2, ks);
                acc2 = str_append_lit(c, acc2, ": ");
                int vs = display_value(c, hg_arena_strdup(lo->arena, vty),
                                       vv, true);
                acc2 = str_append(c, acc2, vs);
            } else {
                int es = display_value(c, hg_arena_strdup(lo->arena, elem),
                                       ev, true);
                acc2 = str_append(c, acc2, es);
            }
            store_slot(c, acc_slot, acc2);
            int ni = k_bin(c, SSA_ADD, load_slot(c, i_slot), k_const(c, 1));
            store_slot(c, i_slot, ni);
            k_jmp(c, head->id);
        }
        start_block(c, done);
        int acc = load_slot(c, acc_slot);
        acc = str_append_lit(c, acc, is_map ? "}" : "]");
        store_slot(c, c->ret_slot, acc);
        return;
    }
    if (ty[0] == '(' || is_struct_ty(lo, ty)) {
        const char *names[32], *tys[32];
        char elems[16][256];
        int n; bool tuple = ty[0] == '(';
        if (tuple) {
            n = ty_tuple_elems(ty, elems, 16);
            for (int i = 0; i < n; i++) tys[i] = elems[i];
        } else n = struct_fields(lo, ty, names, tys, 32);
        char open[160];
        if (tuple) snprintf(open, sizeof open, "(");
        else snprintf(open, sizeof open, "%s {", base);
        int acc = str_lit_box(c, open);
        int acc_slot = alloc_slot(c);
        store_slot(c, acc_slot, acc);
        for (int i = 0; i < n; i++) {
            int cur = load_slot(c, acc_slot);
            if (i) cur = str_append_lit(c, cur, ", ");
            if (!tuple && names[i]) {
                char lbl[160];
                snprintf(lbl, sizeof lbl, "%s: ", names[i]);
                cur = str_append_lit(c, cur, lbl);
            }
            int vv = load_slot(c, 1);
            int fv = k_load(c, vv, i * 8);
            int fs = display_value(c, tys[i], fv, true);
            cur = str_append(c, cur, fs);
            store_slot(c, acc_slot, cur);
        }
        int cur = load_slot(c, acc_slot);
        cur = str_append_lit(c, cur, tuple ? ")" : " }");
        store_slot(c, c->ret_slot, cur);
        return;
    }
    if (is_enum_ty(lo, ty)) {
        VariantInfo vars[32];
        int nv = enum_variants(lo, ty, vars, 32);
        bool is_option = ty_is(ty, "Option");
        bool is_result = ty_is(ty, "Result");
        int tag_slot = alloc_slot(c);
        store_slot(c, tag_slot, k_load(c, v, 0));
        int res_slot = alloc_slot(c);
        SsaBlock *done = new_block(c);
        for (int i = 0; i < nv; i++) {
            SsaBlock *body = new_block(c);
            SsaBlock *next = new_block(c);
            int t = load_slot(c, tag_slot);
            k_jnz(c, k_bin(c, SSA_EQ, t, k_const(c, i)), body->id);
            start_block(c, next);
            if (i == nv - 1) {
                store_slot(c, res_slot, str_lit_box(c, base));
                k_jmp(c, done->id);
            }
            switch_block(c, body);
            if (vars[i].nfields == 0) {
                store_slot(c, res_slot, str_lit_box(c, vars[i].name));
            } else {
                char open[160];
                if (is_option || is_result || !vars[i].field_names[0])
                    snprintf(open, sizeof open, "%s(", vars[i].name);
                else
                    snprintf(open, sizeof open, "%s(", vars[i].name);
                int acc = str_lit_box(c, open);
                int acc_slot = alloc_slot(c);
                store_slot(c, acc_slot, acc);
                for (int f = 0; f < vars[i].nfields; f++) {
                    int cur = load_slot(c, acc_slot);
                    if (f) cur = str_append_lit(c, cur, ", ");
                    int vv = load_slot(c, 1);
                    int fv = k_load(c, vv, (f + 1) * 8);
                    int fs = display_value(c, vars[i].field_tys[f], fv, true);
                    cur = str_append(c, cur, fs);
                    store_slot(c, acc_slot, cur);
                }
                int cur = load_slot(c, acc_slot);
                cur = str_append_lit(c, cur, ")");
                store_slot(c, res_slot, cur);
            }
            k_jmp(c, done->id);
            if (i < nv - 1) switch_block(c, next);
        }
        start_block(c, done);
        store_slot(c, c->ret_slot, load_slot(c, res_slot));
        return;
    }
    if (strcmp(base, "SendError") == 0 || strcmp(base, "Boxed") == 0) {
        char inner[256] = "i64"; ty_arg(ty, 0, inner, sizeof inner);
        store_slot(c, c->ret_slot,
                   display_value(c, hg_arena_strdup(lo->arena, inner), v, debug));
        return;
    }
    store_slot(c, c->ret_slot, str_lit_box(c, base));
}

/* C-ABI dictionary (HgDict layout) for hg_box bridging */
static const char *cdict_sym(Lower *lo, const char *ty) {
    char key[700];
    snprintf(key, sizeof key, "cdict:%s", ty);
    const char *hit = hg_hash_get(lo->dict_done, key);
    if (hit) return hit;
    char mang[512], name[700];
    mangle(ty, mang, sizeof mang);
    snprintf(name, sizeof name, "hg_cdict_%s", mang);
    const char *sym = hg_arena_strdup(lo->arena, name);
    hg_hash_put(lo->dict_done, hg_arena_strdup(lo->arena, key), (void *)sym);
    uint8_t zeros[12 * 8] = {0};
    ((int64_t *)(void *)zeros)[0] = 8; /* size */
    add_data(lo, sym, zeros, sizeof zeros, sizeof zeros, false);
    data_reloc(lo, sym, 1 * 8, synth_sym(lo, "aclone", ty));
    data_reloc(lo, sym, 2 * 8, synth_sym(lo, "adrop", ty));
    data_reloc(lo, sym, 3 * 8, synth_sym(lo, "acmp", ty));
    data_reloc(lo, sym, 4 * 8, synth_sym(lo, "aeq", ty));
    data_reloc(lo, sym, 5 * 8, synth_sym(lo, "ahash", ty));
    data_reloc(lo, sym, 9 * 8, cstr_data(lo, ty));
    return sym;
}

static void gen_synth(Lower *lo, const char *kind, const char *ty) {
    char mang[512], name[700];
    mangle(ty, mang, sizeof mang);
    snprintf(name, sizeof name, "hg_s_%s_%s", kind, mang);
    const char *sym = hg_arena_strdup(lo->arena, name);
    if (strncmp(kind, "thunk_", 6) == 0) {
        /* thunk_<trait>_<method>: params self + method params */
        char trait[128], method[128];
        const char *p = kind + 6;
        const char *us = strrchr(p, '_');
        snprintf(trait, sizeof trait, "%.*s", (int)(us - p), p);
        snprintf(method, sizeof method, "%s", us + 1);
        char base[128]; ty_base(ty, base, sizeof base);
        HgNode *m = hg_method_lookup(base, method);
        int nparams = 1;
        SigInfo sig; memset(&sig, 0, sizeof sig);
        if (m) {
            fn_sig(lo, m, &sig);
            nparams = sig.nparams;
        } else {
            /* core trait auto method arity */
            const char *names[32];
            int n = trait_method_names(lo, trait, names, 32);
            for (int i = 0; i < n; i++)
                if (strcmp(names[i], method) == 0) {
                    const char *ret, *params[3]; int np, conv;
                    hg_core_trait_method(trait, i, &ret, params, &np, &conv);
                    nparams = 1 + np;
                }
        }
        FnCtx *c = begin_fn(lo, sym, nparams);
        synth_gen_setup(c, ty);
        int args[24]; int na = 0;
        for (int i = 1; i < nparams; i++) args[na++] = load_slot(c, i);
        int self = load_slot(c, 0);
        int r;
        if (m) {
            r = call_method_direct(c, ty, method, self, args, na);
        } else if (strcmp(method, "cmp") == 0) {
            int cr = cmp_value(c, ty, self, args[0]);
            r = k_bin(c, SSA_ADD, cr, k_const(c, 1));
        } else if (strcmp(method, "eq") == 0) {
            r = eq_value(c, ty, self, args[0]);
        } else if (strcmp(method, "hash") == 0) {
            r = hash_value(c, ty, self);
        } else if (strcmp(method, "clone") == 0 ||
                   strcmp(method, "copy") == 0) {
            r = clone_value(c, ty, self);
        } else if (strcmp(method, "fmt") == 0) {
            /* Formatter is a string box place; append display/debug */
            int s = display_value(c, ty, self,
                                  strcmp(trait, "Debug") == 0);
            int place = args[0];
            int cur = k_load(c, place, 0);
            int joined = str_append(c, cur, s);
            k_store(c, place, 0, joined);
            /* Result<(),FmtError> Ok */
            r = k_call(c, "hg_fast_alloc", -1, (int[]){k_const(c, 2)}, 1);
            k_store(c, r, 0, k_const(c, 1));
        } else if (strcmp(method, "next") == 0) {
            r = k_const(c, 0); /* iterator thunks: unsupported shape */
            unsupported(lo, NULL, "Iterator::next 字典 thunk");
        } else {
            r = k_const(c, 0);
            unsupported(lo, NULL, "trait 方法 thunk");
        }
        store_slot(c, c->ret_slot, r);
        end_fn(c);
        return;
    }
    if (strcmp(kind, "spawnwrap") == 0) {
        /* fn(env) -> hg_box of result word; ty = result type */
        FnCtx *c = begin_fn(lo, sym, 1);
        synth_gen_setup(c, ty);
        int env = load_slot(c, 0);
        int fn = k_load(c, env, 0);
        int r = k_call(c, NULL, fn, (int[]){env}, 1);
        int slot = alloc_slot(c);
        store_slot(c, slot, r);
        int addr = k_addr_slot(c, slot);
        int dict = k_addr_sym(c, cdict_sym(lo, ty));
        int box = k_call(c, "hg_box_new_move", -1, (int[]){dict, addr}, 2);
        store_slot(c, c->ret_slot, box);
        end_fn(c);
        return;
    }
    if (strcmp(kind, "adrop") == 0 || strcmp(kind, "aclone") == 0) {
        FnCtx *c = begin_fn(lo, sym, 1);
        synth_gen_setup(c, ty);
        int p = load_slot(c, 0);
        int v = k_load(c, p, 0);
        if (strcmp(kind, "adrop") == 0) {
            drop_value(c, ty, v);
        } else {
            int cv = clone_value(c, ty, v);
            int pp = load_slot(c, 0);
            k_store(c, pp, 0, cv);
        }
        end_fn(c);
        return;
    }
    if (strcmp(kind, "acmp") == 0 || strcmp(kind, "aeq") == 0) {
        FnCtx *c = begin_fn(lo, sym, 2);
        synth_gen_setup(c, ty);
        int a = k_load(c, load_slot(c, 0), 0);
        int b = k_load(c, load_slot(c, 1), 0);
        int r = strcmp(kind, "acmp") == 0 ? cmp_value(c, ty, a, b)
                                          : eq_value(c, ty, a, b);
        store_slot(c, c->ret_slot, r);
        end_fn(c);
        return;
    }
    if (strcmp(kind, "ahash") == 0) {
        FnCtx *c = begin_fn(lo, sym, 1);
        synth_gen_setup(c, ty);
        int v = k_load(c, load_slot(c, 0), 0);
        store_slot(c, c->ret_slot, hash_value(c, ty, v));
        end_fn(c);
        return;
    }
    /* word-style helpers: clone/drop/hash/display/debug (ctx, v),
       cmp/eq (ctx, a, b) */
    int nparams = (strcmp(kind, "cmp") == 0 || strcmp(kind, "eq") == 0) ? 3 : 2;
    FnCtx *c = begin_fn(lo, sym, nparams);
    synth_gen_setup(c, ty);
    if (strcmp(kind, "clone") == 0 || strcmp(kind, "drop") == 0)
        gen_synth_clone_drop(c, kind, ty);
    else if (strcmp(kind, "cmp") == 0 || strcmp(kind, "eq") == 0)
        gen_synth_cmp_eq(c, kind, ty);
    else if (strcmp(kind, "hash") == 0)
        gen_synth_hash(c, ty);
    else if (strcmp(kind, "display") == 0 || strcmp(kind, "debug") == 0)
        gen_synth_display(c, kind, ty);
    else
        unsupported(lo, NULL, "合成辅助函数种类");
    end_fn(c);
}

/* ---------------- bindings, cleanups, places ---------------- */

static Val lower_expr(FnCtx *c, HgNode *n, const char *expected);
static Val lower_block(FnCtx *c, HgNode *n, const char *expected);
static void lower_stmt(FnCtx *c, HgNode *n);
static void exec_cleanups(FnCtx *c, int min_depth, bool pop);

static Binding *lookup_binding(FnCtx *c, const char *name) {
    for (Binding *b = c->bindings; b; b = b->next)
        if (strcmp(b->name, name) == 0) return b;
    return NULL;
}
static void push_cleanup(FnCtx *c, Cleanup e) {
    if (c->nclean == c->capclean) {
        c->capclean = c->capclean ? c->capclean * 2 : 32;
        c->cleanups = realloc(c->cleanups, sizeof(Cleanup) * c->capclean);
    }
    c->cleanups[c->nclean++] = e;
}
static Binding *push_binding(FnCtx *c, const char *name, const char *ty,
                             int kind, bool is_var) {
    Binding *b = hg_arena_alloc(c->lo->arena, sizeof *b);
    b->name = hg_arena_strdup(c->lo->arena, name);
    b->ty = ty; b->kind = kind; b->is_var = is_var; b->depth = c->depth;
    b->slot = alloc_slot(c);
    b->live_slot = kind == 0 ? alloc_slot(c) : -1;
    if (b->live_slot >= 0) store_slot(c, b->live_slot, k_const(c, 0));
    b->next = c->bindings;
    c->bindings = b;
    if (kind == 0) {
        Cleanup e = { .kind = 0, .depth = c->depth, .binding = b };
        push_cleanup(c, e);
    }
    return b;
}
static void drop_binding_now(FnCtx *c, Binding *b) {
    if (b->kind != 0 || b->live_slot < 0 || !needs_drop(b->ty)) return;
    SsaBlock *body = new_block(c), *done = new_block(c);
    int live = load_slot(c, b->live_slot);
    k_jnz(c, live, body->id);
    start_block(c, done);
    /* done is fallthrough; body chained after */
    SsaBlock *after = new_block(c);
    k_jmp(c, after->id);
    start_block(c, body);
    store_slot(c, b->live_slot, k_const(c, 0));
    drop_value(c, b->ty, load_slot(c, b->slot));
    k_jmp(c, after->id);
    start_block(c, after);
    (void)done;
}
static void exec_cleanups(FnCtx *c, int min_depth, bool pop) {
    int i = c->nclean - 1;
    for (; i >= 0; i--) {
        Cleanup *e = &c->cleanups[i];
        if (e->depth <= min_depth) break;
        if (e->kind == 0) {
            drop_binding_now(c, e->binding);
        } else if (e->kind == 2) {
            int cell = load_slot(c, e->binding->slot);
            k_call(c, "hg_cell_release", -1, (int[]){cell}, 1);
        } else {
            /* defer: restore bindings visible at registration */
            Binding *saved = c->bindings;
            int saved_depth = c->depth;
            /* rebuild chain from snapshot (innermost first) */
            Binding *chain = NULL;
            for (int j = e->nsnapshot - 1; j >= 0; j--) {
                /* snapshot stored outermost..innermost; relink copies */
                Binding *copy = hg_arena_alloc(c->lo->arena, sizeof *copy);
                *copy = *e->snapshot[j];
                copy->next = chain;
                chain = copy;
            }
            c->bindings = chain;
            c->depth = e->depth;
            /* defer operand is an expression; only a block operand
               lowers as a block (defer { ... }), other forms
               (defer f(x)) lower as a discarded expression. */
            Val v = e->defer_block->kind == ND_BLOCK
                ? lower_block(c, e->defer_block, "()")
                : lower_expr(c, e->defer_block, NULL);
            if (v.owned && needs_drop(v.ty)) drop_value(c, v.ty, v.reg);
            c->bindings = saved;
            c->depth = saved_depth;
        }
    }
    if (pop) c->nclean = i + 1;
}

typedef struct {
    int addr;           /* reg holding address of the word */
    const char *ty;
    Binding *root;
    bool owned_place;   /* assignment drops old value */
    bool ok;
} Place;

static Place binding_place(FnCtx *c, Binding *b) {
    Place p = { .ty = b->ty, .root = b, .ok = true,
                .owned_place = b->kind != 1 };
    if (b->kind == 2) {
        p.addr = load_slot(c, b->slot);
    } else if (b->kind == 3) {
        int cell = load_slot(c, b->slot);
        p.addr = k_call(c, "hg_cell_data", -1, (int[]){cell}, 1);
    } else {
        p.addr = k_addr_slot(c, b->slot);
    }
    return p;
}
static Place place_of(FnCtx *c, HgNode *n);

/* owned version of a Val: clone if borrowed */
static Val own_val(FnCtx *c, Val v) {
    if (v.owned) return v;
    v.reg = clone_value(c, v.ty, v.reg);
    v.owned = true;
    return v;
}
static void discard_val(FnCtx *c, Val v) {
    if (v.owned && needs_drop(v.ty)) drop_value(c, v.ty, v.reg);
}

/* ---------------- patterns ---------------- */

/* bind pattern from an owned/borrowed value word in a slot */
static void bind_pattern(FnCtx *c, HgNode *pat, int src_slot,
                         const char *ty, bool src_owned, bool is_var) {
    Lower *lo = c->lo;
    if (!pat) return;
    const char *aux = pat->aux ? pat->aux : "";
    if (strcmp(aux, "binding") == 0) {
        if (strcmp(pat->name, "_") == 0) {
            if (src_owned) drop_value(c, ty, load_slot(c, src_slot));
            return;
        }
        Binding *b = push_binding(c, pat->name, ty, 0, is_var);
        int v = load_slot(c, src_slot);
        if (!src_owned) v = clone_value(c, ty, v);
        store_slot(c, b->slot, v);
        store_slot(c, b->live_slot, k_const(c, 1));
        return;
    }
    if (strcmp(aux, "wildcard") == 0 || strcmp(aux, "literal") == 0 ||
        strcmp(aux, "..") == 0 || strcmp(aux, "..=") == 0) {
        if (src_owned && strcmp(aux, "wildcard") == 0)
            drop_value(c, ty, load_slot(c, src_slot));
        return;
    }
    if (strcmp(aux, "tuple") == 0) {
        char elems[16][256];
        int n = ty_tuple_elems(ty, elems, 16);
        for (size_t i = 0; i < pat->kids.len && (int)i < n; i++) {
            int box = load_slot(c, src_slot);
            int ev = k_load(c, box, (int)i * 8);
            int eslot = alloc_slot(c);
            store_slot(c, eslot, ev);
            bind_pattern(c, hg_node_kid(pat, i), eslot,
                         hg_arena_strdup(lo->arena, elems[i]),
                         src_owned, is_var);
        }
        if (src_owned) {
            int box = load_slot(c, src_slot);
            k_call(c, "hg_fast_free", -1, (int[]){box}, 1);
        }
        return;
    }
    if (strcmp(aux, "variant") == 0) {
        VariantInfo vars[32];
        int nv = enum_variants(lo, ty, vars, 32);
        const char *vname = strrchr(pat->name, '.');
        vname = vname ? vname + 1 : pat->name;
        for (int i = 0; i < nv; i++) {
            if (strcmp(vars[i].name, vname) != 0) continue;
            for (size_t j = 0; j < pat->kids.len &&
                            (int)j < vars[i].nfields; j++) {
                int box = load_slot(c, src_slot);
                int fv = k_load(c, box, ((int)j + 1) * 8);
                int fslot = alloc_slot(c);
                store_slot(c, fslot, fv);
                bind_pattern(c, hg_node_kid(pat, j), fslot,
                             vars[i].field_tys[j], src_owned, is_var);
            }
            break;
        }
        if (src_owned) {
            int box = load_slot(c, src_slot);
            k_call(c, "hg_fast_free", -1, (int[]){box}, 1);
        }
        return;
    }
    if (strcmp(aux, "struct") == 0) {
        /* enum struct variant or plain struct */
        const char *dot = strrchr(pat->name, '.');
        if (dot && is_enum_ty(lo, ty)) {
            VariantInfo vars[32];
            int nv = enum_variants(lo, ty, vars, 32);
            for (int i = 0; i < nv; i++) {
                if (strcmp(vars[i].name, dot + 1) != 0) continue;
                for (size_t j = 0; j < pat->kids.len; j++) {
                    HgNode *fp = hg_node_kid(pat, j);
                    if (!fp->aux || strcmp(fp->aux, "field") != 0) continue;
                    for (int f = 0; f < vars[i].nfields; f++) {
                        if (!vars[i].field_names[f] ||
                            strcmp(vars[i].field_names[f], fp->name) != 0)
                            continue;
                        int box = load_slot(c, src_slot);
                        int fv = k_load(c, box, (f + 1) * 8);
                        int fslot = alloc_slot(c);
                        store_slot(c, fslot, fv);
                        if (fp->kids.len)
                            bind_pattern(c, hg_node_kid(fp, 0), fslot,
                                         vars[i].field_tys[f],
                                         src_owned, is_var);
                        else {
                            Binding *b = push_binding(c, fp->name,
                                                      vars[i].field_tys[f],
                                                      0, is_var);
                            int v = load_slot(c, fslot);
                            if (!src_owned)
                                v = clone_value(c, vars[i].field_tys[f], v);
                            store_slot(c, b->slot, v);
                            store_slot(c, b->live_slot, k_const(c, 1));
                        }
                    }
                }
                break;
            }
            if (src_owned) {
                int box = load_slot(c, src_slot);
                k_call(c, "hg_fast_free", -1, (int[]){box}, 1);
            }
            return;
        }
        for (size_t j = 0; j < pat->kids.len; j++) {
            HgNode *fp = hg_node_kid(pat, j);
            if (!fp->aux || strcmp(fp->aux, "field") != 0) continue;
            const char *fty = "?";
            int idx = struct_field_index(lo, ty, fp->name, &fty);
            if (idx < 0) continue;
            int box = load_slot(c, src_slot);
            int fv = k_load(c, box, idx * 8);
            int fslot = alloc_slot(c);
            store_slot(c, fslot, fv);
            if (fp->kids.len)
                bind_pattern(c, hg_node_kid(fp, 0), fslot, fty,
                             src_owned, is_var);
            else {
                Binding *b = push_binding(c, fp->name, fty, 0, is_var);
                int v = load_slot(c, fslot);
                if (!src_owned) v = clone_value(c, fty, v);
                store_slot(c, b->slot, v);
                store_slot(c, b->live_slot, k_const(c, 1));
            }
        }
        if (src_owned) {
            int box = load_slot(c, src_slot);
            k_call(c, "hg_fast_free", -1, (int[]){box}, 1);
        }
        return;
    }
    unsupported(lo, pat, "模式形态");
}

/* emit test: jump to fail block when pattern does not match.
   src value word is in src_slot. Does not bind. */
static int32_t utf8_first_cp(const char *s) {
    const uint8_t *p = (const uint8_t *)s;
    if (!p[0]) return -1;
    if (p[0] < 0x80) return p[0];
    if ((p[0] & 0xE0) == 0xC0 && p[1])
        return ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2])
        return ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    if ((p[0] & 0xF8) == 0xF0 && p[1] && p[2] && p[3])
        return ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) |
               ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    return -1;
}
static void test_pattern(FnCtx *c, HgNode *pat, int src_slot,
                         const char *ty, SsaBlock *fail) {
    Lower *lo = c->lo;
    if (!pat) return;
    const char *aux = pat->aux ? pat->aux : "";
    if (strcmp(aux, "binding") == 0 || strcmp(aux, "wildcard") == 0)
        return;
    if (strcmp(aux, "literal") == 0 || strcmp(aux, "..") == 0 ||
        strcmp(aux, "..=") == 0) {
        int v = load_slot(c, src_slot);
        if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
            /* token text is the decoded string content */
            const char *txt = pat->name;
            size_t len = strlen(txt);
            int lit = k_call(c, "hg_fast_string_from_parts", -1,
                             (int[]){k_addr_sym(c, str_data(lo, txt, len)),
                                     k_const(c, (int64_t)len)}, 2);
            int eq = k_call(c, "hg_fast_string_eq", -1, (int[]){v, lit}, 2);
            k_call(c, "hg_fast_string_drop", -1, (int[]){lit}, 1);
            SsaBlock *ok = new_block(c);
            k_jz(c, eq, fail->id);
            start_block(c, ok);
            return;
        }
        int64_t lit = strtoll(pat->name, NULL, 0);
        if (strcmp(pat->name, "true") == 0) lit = 1;
        if (strcmp(pat->name, "false") == 0) lit = 0;
        if (strcmp(ty, "char") == 0) {
            /* token text is the decoded char (UTF-8) */
            int32_t cp = utf8_first_cp(pat->name);
            lit = cp < 0 ? 0 : cp;
        }
        if (strcmp(aux, "literal") == 0) {
            int64_t fbits = 0;
            if (is_float_ty(ty)) {
                double d = strtod(pat->name, NULL);
                if (strcmp(ty, "f32") == 0) {
                    float f = (float)d;
                    uint32_t u; memcpy(&u, &f, 4); fbits = u;
                } else memcpy(&fbits, &d, 8);
            }
            int eq = is_float_ty(ty)
                ? k_bin(c, SSA_FEQ, v, k_const(c, fbits))
                : k_bin(c, SSA_EQ, v, k_const(c, lit));
            SsaBlock *ok = new_block(c);
            k_jz(c, eq, fail->id);
            start_block(c, ok);
            return;
        }
        /* range pattern lo..hi / lo..=hi */
        HgNode *hi_node = pat->kids.len ? hg_node_kid(pat, 0) : NULL;
        int64_t hi = hi_node ? strtoll(hi_node->name, NULL, 0) : 0;
        bool incl = strcmp(aux, "..=") == 0;
        int ge = k_bin(c, SSA_SGE, v, k_const(c, lit));
        SsaBlock *ok1 = new_block(c);
        k_jz(c, ge, fail->id);
        start_block(c, ok1);
        int v2 = load_slot(c, src_slot);
        int le = k_bin(c, incl ? SSA_SLE : SSA_SLT, v2, k_const(c, hi));
        SsaBlock *ok2 = new_block(c);
        k_jz(c, le, fail->id);
        start_block(c, ok2);
        return;
    }
    if (strcmp(aux, "variant") == 0 || strcmp(aux, "struct") == 0) {
        if (is_enum_ty(lo, ty)) {
            VariantInfo vars[32];
            int nv = enum_variants(lo, ty, vars, 32);
            const char *vname = strrchr(pat->name, '.');
            vname = vname ? vname + 1 : pat->name;
            for (int i = 0; i < nv; i++) {
                if (strcmp(vars[i].name, vname) != 0) continue;
                int box = load_slot(c, src_slot);
                int tag = k_load(c, box, 0);
                int eq = k_bin(c, SSA_EQ, tag, k_const(c, i));
                SsaBlock *ok = new_block(c);
                k_jz(c, eq, fail->id);
                start_block(c, ok);
                if (strcmp(aux, "variant") == 0) {
                    for (size_t j = 0; j < pat->kids.len &&
                                        (int)j < vars[i].nfields; j++) {
                        int b2 = load_slot(c, src_slot);
                        int fv = k_load(c, b2, ((int)j + 1) * 8);
                        int fslot = alloc_slot(c);
                        store_slot(c, fslot, fv);
                        test_pattern(c, hg_node_kid(pat, j), fslot,
                                     vars[i].field_tys[j], fail);
                    }
                } else {
                    for (size_t j = 0; j < pat->kids.len; j++) {
                        HgNode *fp = hg_node_kid(pat, j);
                        if (!fp->aux || strcmp(fp->aux, "field") != 0 ||
                            !fp->kids.len) continue;
                        for (int f = 0; f < vars[i].nfields; f++) {
                            if (!vars[i].field_names[f] ||
                                strcmp(vars[i].field_names[f], fp->name) != 0)
                                continue;
                            int b2 = load_slot(c, src_slot);
                            int fv = k_load(c, b2, (f + 1) * 8);
                            int fslot = alloc_slot(c);
                            store_slot(c, fslot, fv);
                            test_pattern(c, hg_node_kid(fp, 0), fslot,
                                         vars[i].field_tys[f], fail);
                        }
                    }
                }
                return;
            }
            /* variant not found (e.g. Ordering handled as scalar) */
            return;
        }
        if (strcmp(aux, "struct") == 0) {
            for (size_t j = 0; j < pat->kids.len; j++) {
                HgNode *fp = hg_node_kid(pat, j);
                if (!fp->aux || strcmp(fp->aux, "field") != 0 ||
                    !fp->kids.len) continue;
                const char *fty = "?";
                int idx = struct_field_index(lo, ty, fp->name, &fty);
                if (idx < 0) continue;
                int box = load_slot(c, src_slot);
                int fv = k_load(c, box, idx * 8);
                int fslot = alloc_slot(c);
                store_slot(c, fslot, fv);
                test_pattern(c, hg_node_kid(fp, 0), fslot, fty, fail);
            }
            return;
        }
        return;
    }
    if (strcmp(aux, "tuple") == 0) {
        char elems[16][256];
        int n = ty_tuple_elems(ty, elems, 16);
        for (size_t i = 0; i < pat->kids.len && (int)i < n; i++) {
            int box = load_slot(c, src_slot);
            int ev = k_load(c, box, (int)i * 8);
            int eslot = alloc_slot(c);
            store_slot(c, eslot, ev);
            test_pattern(c, hg_node_kid(pat, i), eslot,
                         hg_arena_strdup(lo->arena, elems[i]), fail);
        }
        return;
    }
}

/* ---------------- places ---------------- */

static Val lower_call(FnCtx *c, HgNode *n, const char *expected);
static Val lower_rt_call(FnCtx *c, HgNode *n, const char *path,
                         const char *rty);
static int normalize_scalar(FnCtx *c, const char *ty, int reg) {
    if (!ty) return reg;
    int bits = is_int_ty(ty) ? int_bits(ty) : 64;
    if (strcmp(ty, "bool") == 0)
        return k_bin(c, SSA_AND, reg, k_const(c, 1));
    if (bits >= 64) return reg;
    int sh = 64 - bits;
    int r = k_bin(c, SSA_SHL, reg, k_const(c, sh));
    return k_bin(c, is_signed_ty(ty) ? SSA_SAR : SSA_SHR, r, k_const(c, sh));
}
/* C layout for repr(C) structs / pointee sizes */
static int c_size_align(Lower *lo, const char *ty, int *align) {
    if (is_int_ty(ty)) { int b = int_bits(ty) / 8; *align = b; return b; }
    if (strcmp(ty, "f32") == 0 || strcmp(ty, "char") == 0) {
        *align = 4; return 4;
    }
    if (strcmp(ty, "f64") == 0 || ty[0] == '*') { *align = 8; return 8; }
    if (strcmp(ty, "bool") == 0) { *align = 1; return 1; }
    if (is_struct_ty(lo, ty)) {
        const char *names[32], *tys[32];
        int n = struct_fields(lo, ty, names, tys, 32);
        int off = 0, maxa = 1;
        for (int i = 0; i < n; i++) {
            int a; int sz = c_size_align(lo, tys[i], &a);
            if (a > maxa) maxa = a;
            off = (off + a - 1) / a * a + sz;
        }
        *align = maxa;
        return (off + maxa - 1) / maxa * maxa;
    }
    *align = 8;
    return 8; /* word-sized fallback */
}
static int c_field_offset(Lower *lo, const char *ty, const char *field,
                          const char **out_ty) {
    const char *names[32], *tys[32];
    int n = struct_fields(lo, ty, names, tys, 32);
    int off = 0;
    for (int i = 0; i < n; i++) {
        int a; int sz = c_size_align(lo, tys[i], &a);
        off = (off + a - 1) / a * a;
        if (names[i] && strcmp(names[i], field) == 0) {
            if (out_ty) *out_ty = tys[i];
            return off;
        }
        off += sz;
    }
    return -1;
}

static Place place_of(FnCtx *c, HgNode *n) {
    Lower *lo = c->lo;
    Place p = { .addr = -1, .ty = n && n->ty ? n->ty : "?", .ok = false };
    if (!n) return p;
    if (n->kind == ND_PATH) {
        Binding *b = lookup_binding(c, n->name);
        if (b) return binding_place(c, b);
        return p;
    }
    if (n->kind == ND_UNARY && strcmp(n->name, "*") == 0) {
        Val v = lower_expr(c, hg_node_kid(n, 0), NULL);
        p.addr = v.reg;
        p.ty = n->ty ? n->ty : "?";
        p.ok = true;
        p.owned_place = false;
        return p;
    }
    if (n->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(n, 0);
        const char *field = n->name;
        const char *obj_ty = obj->ty ? obj->ty : "?";
        if (strcmp(obj_ty, "Self") == 0 && c->self_ty) obj_ty = c->self_ty;
        /* tuple field .0 */
        if (field[0] >= '0' && field[0] <= '9') {
            Place op = place_of(c, obj);
            int idx = atoi(field);
            char elems[16][256];
            int ne = ty_tuple_elems(obj_ty, elems, 16);
            const char *ety = idx < ne
                ? hg_arena_strdup(lo->arena, elems[idx]) : "?";
            if (op.ok) {
                int box = k_load(c, op.addr, 0);
                p.addr = k_bin(c, SSA_ADD, box, k_const(c, idx * 8));
                p.ty = ety; p.root = op.root;
                p.owned_place = op.owned_place; p.ok = true;
                return p;
            }
            Val v = lower_expr(c, obj, NULL);
            p.addr = k_bin(c, SSA_ADD, v.reg, k_const(c, idx * 8));
            p.ty = ety; p.ok = true; p.owned_place = v.owned;
            return p;
        }
        /* pointer to repr(C) struct: p.x */
        if (obj_ty[0] == '*') {
            Val v = lower_expr(c, obj, NULL);
            const char *fty = "?";
            int off = c_field_offset(lo, obj_ty + 1, field, &fty);
            if (off < 0) return p;
            p.addr = k_bin(c, SSA_ADD, v.reg, k_const(c, off));
            p.ty = fty; p.ok = true; p.owned_place = false;
            return p;
        }
        char base[128]; ty_base(obj_ty, base, sizeof base);
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?"; ty_arg(obj_ty, 0, inner, sizeof inner);
            const char *ity = hg_arena_strdup(lo->arena, inner);
            const char *fty = "?";
            int idx = struct_field_index(lo, ity, field, &fty);
            if (idx < 0) return p;
            Val v = lower_expr(c, obj, NULL);
            int data = k_call(c, "hg_shared_data", -1, (int[]){v.reg}, 1);
            int box = k_load(c, data, 0); /* data holds the inner word */
            p.addr = k_bin(c, SSA_ADD, box, k_const(c, idx * 8));
            p.ty = fty; p.ok = true; p.owned_place = true;
            return p;
        }
        if (strcmp(base, "MutexGuard") == 0 ||
            strcmp(base, "RwReadGuard") == 0 ||
            strcmp(base, "RwWriteGuard") == 0) {
            char inner[256] = "?"; ty_arg(obj_ty, 0, inner, sizeof inner);
            const char *ity = hg_arena_strdup(lo->arena, inner);
            const char *fty = "?";
            int idx = struct_field_index(lo, ity, field, &fty);
            if (idx < 0) return p;
            Val v = lower_expr(c, obj, NULL);
            int data = k_call(c, "hg_guard_data", -1, (int[]){v.reg}, 1);
            int box = k_load(c, data, 0);
            p.addr = k_bin(c, SSA_ADD, box, k_const(c, idx * 8));
            p.ty = fty; p.ok = true; p.owned_place = true;
            return p;
        }
        /* (*p).field on a repr(C) pointee: C layout, no box load */
        if (obj->kind == ND_UNARY && strcmp(obj->name, "*") == 0) {
            HgNode *inner = hg_node_kid(obj, 0);
            const char *ity = inner->ty ? inner->ty : "?";
            if (ity[0] == '*') {
                const char *fty = "?";
                int off = c_field_offset(lo, ity + 1, field, &fty);
                if (off >= 0) {
                    Place op = place_of(c, obj);
                    p.addr = k_bin(c, SSA_ADD, op.addr, k_const(c, off));
                    p.ty = fty; p.ok = true; p.owned_place = false;
                    return p;
                }
            }
        }
        /* plain struct field */
        {
            const char *fty = "?";
            int idx = struct_field_index(lo, obj_ty, field, &fty);
            if (idx >= 0) {
                Place op = place_of(c, obj);
                int base_addr;
                bool owned_place;
                Binding *root = NULL;
                if (op.ok) {
                    base_addr = k_load(c, op.addr, 0);
                    owned_place = op.owned_place;
                    root = op.root;
                } else {
                    Val v = lower_expr(c, obj, NULL);
                    base_addr = v.reg;
                    owned_place = v.owned;
                }
                p.addr = k_bin(c, SSA_ADD, base_addr, k_const(c, idx * 8));
                p.ty = fty; p.root = root;
                p.owned_place = owned_place; p.ok = true;
                return p;
            }
        }
        return p;
    }
    if (n->kind == ND_INDEX) {
        HgNode *obj = hg_node_kid(n, 0);
        HgNode *idx_node = hg_node_kid(n, 1);
        const char *obj_ty = obj->ty ? obj->ty : "?";
        if (strcmp(obj_ty, "Self") == 0 && c->self_ty) obj_ty = c->self_ty;
        char base[128]; ty_base(obj_ty, base, sizeof base);
        Val idx = lower_expr(c, idx_node, "usize");
        if (strcmp(base, "List") == 0 || strcmp(base, "Deque") == 0) {
            Val v = lower_expr(c, obj, NULL);
            char elem[256] = "?"; ty_arg(obj_ty, 0, elem, sizeof elem);
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int ep = k_call(c, "hg_fast_list_elem_ptr", -1,
                            (int[]){v.reg, idx.reg, file,
                                    k_const(c, n->span.line),
                                    k_const(c, n->span.col)}, 5);
            p.addr = ep;
            p.ty = hg_arena_strdup(lo->arena, elem);
            p.ok = true; p.owned_place = true;
            return p;
        }
        if (strcmp(base, "Span") == 0) {
            Val v = lower_expr(c, obj, NULL);
            char elem[256] = "?"; ty_arg(obj_ty, 0, elem, sizeof elem);
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int ep = k_call(c, "hg_fast_span_elem_ptr", -1,
                            (int[]){v.reg, idx.reg, file,
                                    k_const(c, n->span.line),
                                    k_const(c, n->span.col)}, 5);
            p.addr = ep;
            p.ty = hg_arena_strdup(lo->arena, elem);
            p.ok = true; p.owned_place = true;
            return p;
        }
        if (obj_ty[0] == '*') {
            Val v = lower_expr(c, obj, NULL);
            int align; int sz = c_size_align(lo, obj_ty + 1, &align);
            int off = k_bin(c, SSA_MUL, idx.reg, k_const(c, sz));
            p.addr = k_bin(c, SSA_ADD, v.reg, off);
            p.ty = obj_ty + 1; p.ok = true; p.owned_place = false;
            return p;
        }
        return p;
    }
    return p;
}
/* narrow load/store for repr(C) scalar places */
static int load_place_typed(FnCtx *c, Place p) {
    const char *ty = p.ty;
    if (is_int_ty(ty) && int_bits(ty) < 64) {
        int bits = int_bits(ty);
        SsaOp op = is_signed_ty(ty)
            ? (bits == 8 ? SSA_LOADS1 : bits == 16 ? SSA_LOADS2 : SSA_LOADS4)
            : (bits == 8 ? SSA_LOAD1 : bits == 16 ? SSA_LOAD2 : SSA_LOAD4);
        return emit_dst(c, op, p.addr, -1, 0);
    }
    if (strcmp(ty, "bool") == 0)
        return emit_dst(c, SSA_LOAD1, p.addr, -1, 0);
    if (strcmp(ty, "f32") == 0 || strcmp(ty, "char") == 0)
        return emit_dst(c, SSA_LOAD4, p.addr, -1, 0);
    return k_load(c, p.addr, 0);
}
static void store_place_typed(FnCtx *c, Place p, int val) {
    const char *ty = p.ty;
    SsaOp op = SSA_STORE;
    if (is_int_ty(ty) && int_bits(ty) < 64) {
        int bits = int_bits(ty);
        op = bits == 8 ? SSA_STORE1 : bits == 16 ? SSA_STORE2 : SSA_STORE4;
    } else if (strcmp(ty, "bool") == 0) op = SSA_STORE1;
    else if (strcmp(ty, "f32") == 0 || strcmp(ty, "char") == 0) op = SSA_STORE4;
    SsaInstr *in = emit(c, op);
    in->a = p.addr; in->b = val; in->imm = 0;
}

/* ---------------- literals ---------------- */

static int64_t parse_int_literal(const char *text) {
    char buf[128]; size_t j = 0;
    for (size_t i = 0; text[i] && j + 1 < sizeof buf; i++)
        if (text[i] != '_') buf[j++] = text[i];
    buf[j] = 0;
    /* strip suffix */
    char *end;
    unsigned long long v = strtoull(buf, &end, 0);
    (void)end;
    return (int64_t)v;
}
static int64_t parse_char_literal(const char *text) {
    /* text is the literal content or quoted form */
    const char *p = text;
    if (*p == '\'') p++;
    if (*p == '\\') {
        p++;
        switch (*p) {
        case 'n': return '\n'; case 't': return '\t'; case 'r': return '\r';
        case '0': return 0; case '\\': return '\\'; case '\'': return '\'';
        case '"': return '"';
        case 'x': return strtoll(p + 1, NULL, 16);
        case 'u': {
            if (p[1] == '{') return strtoll(p + 2, NULL, 16);
            return strtoll(p + 1, NULL, 16);
        }
        default: return (unsigned char)*p;
        }
    }
    /* UTF-8 decode first codepoint */
    const unsigned char *u = (const unsigned char *)p;
    if (u[0] < 0x80) return u[0];
    if ((u[0] & 0xE0) == 0xC0) return ((u[0] & 0x1F) << 6) | (u[1] & 0x3F);
    if ((u[0] & 0xF0) == 0xE0)
        return ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);
    return ((u[0] & 0x07) << 18) | ((u[1] & 0x3F) << 12) |
           ((u[2] & 0x3F) << 6) | (u[3] & 0x3F);
}

/* ---------------- expression lowering ---------------- */

static Val val_of(int reg, const char *ty, bool owned) {
    Val v = { .reg = reg, .ty = ty ? ty : "?", .owned = owned };
    return v;
}
static void panic_at(FnCtx *c, HgNode *n, const char *msg) {
    int file = k_addr_sym(c, cstr_data(c->lo, n->span.file));
    int m = k_addr_sym(c, cstr_data(c->lo, msg));
    k_call(c, "hg_panic_at", -1,
           (int[]){file, k_const(c, n->span.line),
                   k_const(c, n->span.col), m}, 4);
}
static void emit_return(FnCtx *c, Val v) {
    Val owned = own_val(c, v);
    int slot = alloc_slot(c);
    store_slot(c, slot, owned.reg);
    exec_cleanups(c, -1, false);
    store_slot(c, c->ret_slot, load_slot(c, slot));
    SsaBlock *exitb = new_block(c);
    /* exit block must be the fn's final block: end_fn appends its own;
       jump there via a trampoline recorded in ret trampoline list.
       Simpler: ret directly here (unlock cells first). */
    if (c->nunlock && c->env_slot >= 0) {
        int env = load_slot(c, c->env_slot);
        for (int i = 0; i < c->nunlock; i++) {
            int cell = k_load(c, env, c->unlock_env_offsets[i]);
            k_call(c, "hg_cell_unlock", -1, (int[]){cell}, 1);
        }
    }
    int rv = load_slot(c, c->ret_slot);
    SsaInstr *in = emit(c, SSA_RET);
    in->a = rv;
    c->terminated = true;
    (void)exitb;
}

static Val lower_expr(FnCtx *c, HgNode *n, const char *expected) {
    Lower *lo = c->lo;
    if (expected && strcmp(expected, "Self") == 0 && c->self_ty)
        expected = c->self_ty;
    if (!n) return val_of(k_const(c, 0), "()", false);
    const char *ty = n->ty && strcmp(n->ty, "?") != 0 ? n->ty
                   : expected ? expected : "?";
    if (strcmp(ty, "Self") == 0 && c->self_ty) ty = c->self_ty;
    switch (n->kind) {
    case ND_INT: {
        int64_t v = parse_int_literal(n->name);
        return val_of(k_const(c, v), ty, false);
    }
    case ND_FLOAT: {
        double d = strtod(n->name, NULL);
        int64_t bits;
        if (strcmp(ty, "f32") == 0) {
            float f = (float)d;
            uint32_t u; memcpy(&u, &f, 4); bits = u;
        } else memcpy(&bits, &d, 8);
        return val_of(k_const(c, bits), ty, false);
    }
    case ND_BOOL:
        return val_of(k_const(c, strcmp(n->name, "true") == 0 ? 1 : 0),
                      "bool", false);
    case ND_CHAR:
        return val_of(k_const(c, parse_char_literal(n->name)), "char", false);
    case ND_STRING: {
        /* parts: literal text in name, interp expr kid + fmt aux */
        int acc = -1;
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *part = hg_node_kid(n, i);
            int piece;
            if (part->kids.len == 0) {
                const char *txt = part->name ? part->name : "";
                int p = k_addr_sym(c, str_data(lo, txt, strlen(txt)));
                piece = k_call(c, "hg_fast_string_from_parts", -1,
                               (int[]){p, k_const(c, (int64_t)strlen(txt))}, 2);
            } else {
                HgNode *e = hg_node_kid(part, 0);
                Val v = lower_expr(c, e, NULL);
                const char *fmt = part->aux ? part->aux : "";
                bool debug = strstr(fmt, "?") != NULL;
                if (fmt[0] && !debug &&
                    (is_int_ty(v.ty) || is_float_ty(v.ty))) {
                    int fp = k_addr_sym(c, cstr_data(lo, fmt));
                    if (is_float_ty(v.ty)) {
                        int fv = v.reg;
                        if (strcmp(v.ty, "f32") == 0)
                            fv = emit_dst(c, SSA_F32TOF64, fv, -1, 0);
                        piece = k_call(c, "hg_fast_string_from_f64", -1,
                                       (int[]){fv, fp}, 2);
                    } else if (is_signed_ty(v.ty)) {
                        piece = k_call(c, "hg_fast_string_from_i64", -1,
                                       (int[]){v.reg, fp}, 2);
                    } else {
                        piece = k_call(c, "hg_fast_string_from_u64", -1,
                                       (int[]){v.reg, fp}, 2);
                    }
                } else {
                    piece = display_value(c, v.ty, v.reg, debug);
                    if (fmt[0] && !debug) {
                        int fp = k_addr_sym(c, cstr_data(lo, fmt));
                        piece = k_call(c, "hg_fast_string_pad", -1,
                                       (int[]){piece, fp}, 2);
                    }
                }
                discard_val(c, v);
            }
            acc = acc < 0 ? piece : str_append(c, acc, piece);
        }
        if (acc < 0) acc = str_lit_box(c, "");
        return val_of(acc, "String", true);
    }
    case ND_BYTES: {
        const char *txt = n->name ? n->name : "";
        int p = k_addr_sym(c, str_data(lo, txt, strlen(txt)));
        int r = k_call(c, "hg_fast_string_from_parts", -1,
                       (int[]){p, k_const(c, (int64_t)strlen(txt))}, 2);
        return val_of(r, "Bytes", true);
    }
    case ND_PATH: {
        Binding *b = lookup_binding(c, n->name);
        if (b) {
            Place p = binding_place(c, b);
            return val_of(load_place_typed(c, p), b->ty, false);
        }
        const char *last = strrchr(n->name, '.');
        if (last) {
            char root[128];
            snprintf(root, sizeof root, "%.*s", (int)(last - n->name), n->name);
            if (strcmp(root, "Ordering") == 0) {
                int tag = strcmp(last + 1, "Less") == 0 ? 0
                        : strcmp(last + 1, "Greater") == 0 ? 2 : 1;
                return val_of(k_const(c, tag), "Ordering", false);
            }
            HgNode *decl = hg_decl_lookup(root);
            if (decl && decl->kind == ND_ENUM) {
                VariantInfo vars[32];
                int nv = enum_variants(lo, ty, vars, 32);
                for (int i = 0; i < nv; i++) {
                    if (strcmp(vars[i].name, last + 1) != 0) continue;
                    int box = k_call(c, "hg_fast_alloc", -1,
                                     (int[]){k_const(c, enum_box_words(lo, ty))}, 1);
                    k_store(c, box, 0, k_const(c, i));
                    return val_of(box, ty, true);
                }
            }
            unsupported(lo, n, "路径值");
            return val_of(k_const(c, 0), ty, false);
        }
        if (strcmp(n->name, "None") == 0) {
            int box = k_call(c, "hg_fast_alloc", -1,
                             (int[]){k_const(c, 2)}, 1);
            k_store(c, box, 0, k_const(c, 0));
            return val_of(box, ty, true);
        }
        HgNode *decl = hg_decl_lookup(n->name);
        if (decl && decl->kind == ND_CONST && decl->kids.len > 1) {
            return lower_expr(c, hg_node_kid(decl, decl->kids.len - 1), ty);
        }
        if (decl && decl->kind == ND_STATIC) {
            char sname[256];
            snprintf(sname, sizeof sname, "hg_static_%s", n->name);
            const char *ssym = hg_arena_strdup(lo->arena, sname);
            /* init fn symbol */
            char iname[256];
            snprintf(iname, sizeof iname, "hg_static_init_%s", n->name);
            const char *isym = hg_arena_strdup(lo->arena, iname);
            int slot_addr = k_addr_sym(c, ssym);
            int init_addr = k_addr_sym(c, isym);
            int r = k_call(c, "hg_static_get", -1,
                           (int[]){slot_addr, init_addr}, 2);
            return val_of(r, ty, false);
        }
        if (decl && decl->kind == ND_FN) {
            /* fn as closure value via wrapper */
            const char *wrap = synth_sym(lo, "fnwrap", n->name);
            int env = k_call(c, "hg_fast_alloc", -1,
                             (int[]){k_const(c, 3)}, 1);
            k_store(c, env, 0, k_addr_sym(c, wrap));
            k_store(c, env, 8, k_const(c, 1));
            k_store(c, env, 16, k_addr_sym(c, "hg_fast_closure_drop_env"));
            return val_of(env, ty, true);
        }
        unsupported(lo, n, "未解析路径");
        return val_of(k_const(c, 0), ty, false);
    }
    case ND_FIELD_ACCESS: {
        HgNode *obj = hg_node_kid(n, 0);
        const char *obj_ty = obj->ty ? obj->ty : "?";
        if (strcmp(obj_ty, "Self") == 0 && c->self_ty) obj_ty = c->self_ty;
        char base[128]; ty_base(obj_ty, base, sizeof base);
        if ((strcmp(base, "Shared") == 0 ||
             strcmp(base, "SyncShared") == 0) &&
            is_struct_ty(lo, ty) == false) {
            char inner[256] = "?"; ty_arg(obj_ty, 0, inner, sizeof inner);
            const char *ity = hg_arena_strdup(lo->arena, inner);
            const char *fty = "?";
            int idx = struct_field_index(lo, ity, n->name, &fty);
            if (idx >= 0) {
                Val v = lower_expr(c, obj, NULL);
                int vslot = alloc_slot(c);
                store_slot(c, vslot, v.reg);
                k_call(c, "hg_shared_lock", -1,
                       (int[]){load_slot(c, vslot)}, 1);
                int data = k_call(c, "hg_shared_data", -1,
                                  (int[]){load_slot(c, vslot)}, 1);
                int box = k_load(c, data, 0);
                int fv = k_load(c, box, idx * 8);
                int cloned = clone_value(c, fty, fv);
                int cslot = alloc_slot(c);
                store_slot(c, cslot, cloned);
                k_call(c, "hg_shared_unlock", -1,
                       (int[]){load_slot(c, vslot)}, 1);
                discard_val(c, v);
                return val_of(load_slot(c, cslot), fty, true);
            }
        }
        Place p = place_of(c, n);
        if (p.ok) return val_of(load_place_typed(c, p), p.ty, false);
        unsupported(lo, n, "字段访问");
        return val_of(k_const(c, 0), ty, false);
    }
    case ND_INDEX: {
        HgNode *obj = hg_node_kid(n, 0);
        const char *obj_ty = obj->ty ? obj->ty : "?";
        if (strcmp(obj_ty, "Self") == 0 && c->self_ty) obj_ty = c->self_ty;
        if (is_string_ty(obj_ty)) {
            Val v = lower_expr(c, obj, NULL);
            Val idx = lower_expr(c, hg_node_kid(n, 1), "usize");
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int r = k_call(c, "hg_fast_string_index", -1,
                           (int[]){v.reg, idx.reg, file,
                                   k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 5);
            discard_val(c, v);
            return val_of(r, "u8", false);
        }
        Place p = place_of(c, n);
        if (p.ok) return val_of(load_place_typed(c, p), p.ty, false);
        unsupported(lo, n, "索引");
        return val_of(k_const(c, 0), ty, false);
    }
    case ND_CALL:
        return lower_call(c, n, expected);
    case ND_STRUCT_LIT: {
        /* struct or enum struct-variant */
        const char *dot = strrchr(n->name, '.');
        if (dot) {
            char root[128];
            snprintf(root, sizeof root, "%.*s", (int)(dot - n->name), n->name);
            HgNode *decl = hg_decl_lookup(root);
            if (decl && decl->kind == ND_ENUM) {
                VariantInfo vars[32];
                int nv = enum_variants(lo, ty, vars, 32);
                for (int i = 0; i < nv; i++) {
                    if (strcmp(vars[i].name, dot + 1) != 0) continue;
                    int box = k_call(c, "hg_fast_alloc", -1,
                                     (int[]){k_const(c, enum_box_words(lo, ty))}, 1);
                    int bslot = alloc_slot(c);
                    store_slot(c, bslot, box);
                    k_store(c, box, 0, k_const(c, i));
                    for (size_t j = 0; j < n->kids.len; j++) {
                        HgNode *fi = hg_node_kid(n, j);
                        for (int f = 0; f < vars[i].nfields; f++) {
                            if (!vars[i].field_names[f] ||
                                strcmp(vars[i].field_names[f], fi->name) != 0)
                                continue;
                            Val v = own_val(c, lower_expr(
                                c, hg_node_kid(fi, 0), vars[i].field_tys[f]));
                            int b2 = load_slot(c, bslot);
                            k_store(c, b2, (f + 1) * 8, v.reg);
                        }
                    }
                    return val_of(load_slot(c, bslot), ty, true);
                }
            }
        }
        const char *names[32], *tys[32];
        int nf = struct_fields(lo, ty, names, tys, 32);
        if (nf < 0) {
            unsupported(lo, n, "结构体字面量类型");
            return val_of(k_const(c, 0), ty, false);
        }
        int box = k_call(c, "hg_fast_alloc", -1,
                         (int[]){k_const(c, nf ? nf : 1)}, 1);
        int bslot = alloc_slot(c);
        store_slot(c, bslot, box);
        for (size_t j = 0; j < n->kids.len; j++) {
            HgNode *fi = hg_node_kid(n, j);
            if (fi->kind != ND_FIELD_INIT) continue;
            for (int f = 0; f < nf; f++) {
                if (!names[f] || strcmp(names[f], fi->name) != 0) continue;
                Val v = own_val(c, lower_expr(c, hg_node_kid(fi, 0), tys[f]));
                int b2 = load_slot(c, bslot);
                k_store(c, b2, f * 8, v.reg);
            }
        }
        return val_of(load_slot(c, bslot), ty, true);
    }
    case ND_TUPLE_LIT: {
        char elems[16][256];
        int ne = ty_tuple_elems(ty, elems, 16);
        int box = k_call(c, "hg_fast_alloc", -1,
                         (int[]){k_const(c, n->kids.len ? (int)n->kids.len : 1)}, 1);
        int bslot = alloc_slot(c);
        store_slot(c, bslot, box);
        for (size_t i = 0; i < n->kids.len; i++) {
            const char *ety = (int)i < ne ? elems[i] : NULL;
            Val v = own_val(c, lower_expr(c, hg_node_kid(n, i), ety));
            int b2 = load_slot(c, bslot);
            k_store(c, b2, (int)i * 8, v.reg);
        }
        return val_of(load_slot(c, bslot), ty, true);
    }
    case ND_LIST_LIT: {
        char elem[256] = "i64";
        ty_arg(ty, 0, elem, sizeof elem);
        const char *ety = hg_arena_strdup(lo->arena, elem);
        int clone_fn, drop_fn, ctx;
        if (is_generic_var(ety)) {
            int dict = dict_reg(c, NULL, ety);
            clone_fn = k_load(c, dict, 0);
            drop_fn = k_load(c, dict, 8);
            ctx = k_load(c, dict, 10 * 8);
        } else if (needs_drop(ety)) {
            clone_fn = k_addr_sym(c, synth_sym(lo, "clone", ety));
            drop_fn = k_addr_sym(c, synth_sym(lo, "drop", ety));
            ctx = helper_ctx(c, ety);
        } else {
            clone_fn = k_const(c, 0); drop_fn = k_const(c, 0);
            ctx = k_const(c, 0);
        }
        int lst = k_call(c, "hg_fast_list_new", -1,
                         (int[]){clone_fn, drop_fn, ctx}, 3);
        int lslot = alloc_slot(c);
        store_slot(c, lslot, lst);
        for (size_t i = 0; i < n->kids.len; i++) {
            Val v = own_val(c, lower_expr(c, hg_node_kid(n, i), ety));
            int addr = k_addr_slot(c, lslot);
            k_call(c, "hg_fast_list_push", -1, (int[]){addr, v.reg}, 2);
        }
        return val_of(load_slot(c, lslot), ty, true);
    }
    case ND_UNARY: {
        HgNode *operand = hg_node_kid(n, 0);
        if (strcmp(n->name, "*") == 0) {
            Place p = place_of(c, n);
            if (p.ok) return val_of(load_place_typed(c, p), p.ty, false);
            unsupported(lo, n, "解引用");
            return val_of(k_const(c, 0), ty, false);
        }
        Val v = lower_expr(c, operand, NULL);
        if (strcmp(n->name, "-") == 0) {
            if (is_float_ty(v.ty)) {
                int r = strcmp(v.ty, "f32") == 0
                    ? k_bin(c, SSA_XOR, v.reg, k_const(c, 0x80000000LL))
                    : emit_dst(c, SSA_FNEG, v.reg, -1, 0);
                discard_val(c, v);
                return val_of(r, v.ty, false);
            }
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int r = k_call(c, "hg_fast_checked_neg", -1,
                           (int[]){v.reg, k_const(c, int_bits(v.ty)),
                                   k_const(c, is_signed_ty(v.ty) ? 1 : 0),
                                   file, k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 6);
            discard_val(c, v);
            return val_of(normalize_scalar(c, v.ty, r), v.ty, false);
        }
        if (strcmp(n->name, "!") == 0) {
            int r = k_bin(c, SSA_EQ, v.reg, k_const(c, 0));
            discard_val(c, v);
            return val_of(r, "bool", false);
        }
        if (strcmp(n->name, "~") == 0) {
            int r = k_bin(c, SSA_XOR, v.reg, k_const(c, -1));
            discard_val(c, v);
            return val_of(normalize_scalar(c, v.ty, r), v.ty, false);
        }
        unsupported(lo, n, "一元运算");
        discard_val(c, v);
        return val_of(k_const(c, 0), ty, false);
    }
    case ND_BINARY: {
        const char *op = n->name;
        if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
            bool is_and = strcmp(op, "&&") == 0;
            int rslot = alloc_slot(c);
            Val a = lower_expr(c, hg_node_kid(n, 0), "bool");
            store_slot(c, rslot, a.reg);
            discard_val(c, a);
            SsaBlock *rhs = new_block(c), *done = new_block(c);
            int av = load_slot(c, rslot);
            if (is_and) k_jnz(c, av, rhs->id);
            else k_jz(c, av, rhs->id);
            start_block(c, done);
            SsaBlock *after = new_block(c);
            k_jmp(c, after->id);
            start_block(c, rhs);
            Val b = lower_expr(c, hg_node_kid(n, 1), "bool");
            store_slot(c, rslot, b.reg);
            discard_val(c, b);
            k_jmp(c, after->id);
            start_block(c, after);
            return val_of(load_slot(c, rslot), "bool", false);
        }
        Val a = lower_expr(c, hg_node_kid(n, 0), NULL);
        Val b = lower_expr(c, hg_node_kid(n, 1), NULL);
        int r = -1;
        const char *rty = ty;
        if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) {
            r = eq_value(c, a.ty, a.reg, b.reg);
            if (strcmp(op, "!=") == 0)
                r = k_bin(c, SSA_EQ, r, k_const(c, 0));
            rty = "bool";
        } else if (strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
                   strcmp(op, ">") == 0 || strcmp(op, ">=") == 0) {
            int cmp = cmp_value(c, a.ty, a.reg, b.reg);
            SsaOp cop = strcmp(op, "<") == 0 ? SSA_SLT
                      : strcmp(op, "<=") == 0 ? SSA_SLE
                      : strcmp(op, ">") == 0 ? SSA_SGT : SSA_SGE;
            r = k_bin(c, cop, cmp, k_const(c, 0));
            rty = "bool";
        } else if (is_string_ty(a.ty) && strcmp(op, "+") == 0) {
            r = k_call(c, "hg_fast_string_concat", -1,
                       (int[]){a.reg, b.reg}, 2);
            rty = a.ty;
            discard_val(c, a); discard_val(c, b);
            return val_of(r, rty, true);
        } else if (a.ty[0] == '*' && (strcmp(op, "+") == 0 ||
                                      strcmp(op, "-") == 0)) {
            int align; int sz = c_size_align(lo, a.ty + 1, &align);
            if (b.ty[0] == '*') {
                int diff = k_bin(c, SSA_SUB, a.reg, b.reg);
                r = k_bin(c, SSA_DIV, diff, k_const(c, sz));
                rty = "isize";
            } else {
                int off = k_bin(c, SSA_MUL, b.reg, k_const(c, sz));
                r = k_bin(c, strcmp(op, "+") == 0 ? SSA_ADD : SSA_SUB,
                          a.reg, off);
                rty = a.ty;
            }
        } else if (is_float_ty(a.ty)) {
            SsaOp fop = strcmp(op, "+") == 0 ? SSA_FADD
                      : strcmp(op, "-") == 0 ? SSA_FSUB
                      : strcmp(op, "*") == 0 ? SSA_FMUL : SSA_FDIV;
            int av = a.reg, bv = b.reg;
            if (strcmp(a.ty, "f32") == 0) {
                av = emit_dst(c, SSA_F32TOF64, av, -1, 0);
                bv = emit_dst(c, SSA_F32TOF64, bv, -1, 0);
            }
            r = k_bin(c, fop, av, bv);
            if (strcmp(a.ty, "f32") == 0)
                r = emit_dst(c, SSA_F64TOF32, r, -1, 0);
            rty = a.ty;
        } else if (is_int_ty(a.ty) || strcmp(a.ty, "char") == 0 ||
                   is_generic_var(a.ty)) {
            const char *ity = is_generic_var(a.ty) ? "i64" : a.ty;
            if (strcmp(op, "&") == 0) r = k_bin(c, SSA_AND, a.reg, b.reg);
            else if (strcmp(op, "|") == 0) r = k_bin(c, SSA_OR, a.reg, b.reg);
            else if (strcmp(op, "^") == 0) r = k_bin(c, SSA_XOR, a.reg, b.reg);
            else {
                const char *fn = strcmp(op, "+") == 0 ? "hg_fast_checked_add"
                    : strcmp(op, "-") == 0 ? "hg_fast_checked_sub"
                    : strcmp(op, "*") == 0 ? "hg_fast_checked_mul"
                    : strcmp(op, "/") == 0 ? "hg_fast_checked_div"
                    : strcmp(op, "%") == 0 ? "hg_fast_checked_mod"
                    : strcmp(op, "<<") == 0 ? "hg_fast_checked_shl"
                    : "hg_fast_checked_shr";
                int file = k_addr_sym(c, cstr_data(lo, n->span.file));
                r = k_call(c, fn, -1,
                           (int[]){a.reg, b.reg,
                                   k_const(c, int_bits(ity)),
                                   k_const(c, is_signed_ty(ity) ? 1 : 0),
                                   file, k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 7);
            }
            r = normalize_scalar(c, ity, r);
            rty = a.ty;
        } else {
            unsupported(lo, n, "二元运算类型");
            r = k_const(c, 0);
        }
        discard_val(c, a); discard_val(c, b);
        return val_of(r, rty, false);
    }
    case ND_AS: {
        Val v = lower_expr(c, hg_node_kid(n, 0), NULL);
        const char *to = ty;
        int r = v.reg;
        if (is_float_ty(to) && is_int_ty(v.ty)) {
            r = emit_dst(c, is_signed_ty(v.ty) ? SSA_ITOF : SSA_UTOF,
                         v.reg, -1, 0);
            if (strcmp(to, "f32") == 0)
                r = emit_dst(c, SSA_F64TOF32, r, -1, 0);
        } else if (is_int_ty(to) && is_float_ty(v.ty)) {
            int fv = v.reg;
            if (strcmp(v.ty, "f32") == 0)
                fv = emit_dst(c, SSA_F32TOF64, fv, -1, 0);
            r = emit_dst(c, is_signed_ty(to) ? SSA_FTOI : SSA_FTOU,
                         fv, -1, 0);
            r = normalize_scalar(c, to, r);
        } else if (is_float_ty(to) && is_float_ty(v.ty)) {
            if (strcmp(v.ty, "f32") == 0 && strcmp(to, "f64") == 0)
                r = emit_dst(c, SSA_F32TOF64, v.reg, -1, 0);
            else if (strcmp(v.ty, "f64") == 0 && strcmp(to, "f32") == 0)
                r = emit_dst(c, SSA_F64TOF32, v.reg, -1, 0);
        } else if (is_int_ty(to)) {
            r = normalize_scalar(c, to, v.reg);
        }
        /* ptr casts / char / enum tag: word unchanged */
        bool owned = v.owned && strcmp(v.ty, to) == 0;
        if (v.owned && !owned) discard_val(c, v);
        return val_of(r, to, owned);
    }
    case ND_QUESTION: {
        Val v = own_val(c, lower_expr(c, hg_node_kid(n, 0), NULL));
        int vslot = alloc_slot(c);
        store_slot(c, vslot, v.reg);
        int box = load_slot(c, vslot);
        int tag = k_load(c, box, 0);
        SsaBlock *ok = new_block(c), *err = new_block(c),
                 *done = new_block(c);
        k_jnz(c, tag, ok->id);
        start_block(c, err);
        /* early return Err/None with payload moved */
        {
            int b2 = load_slot(c, vslot);
            int payload = k_load(c, b2, 8);
            int pslot = alloc_slot(c);
            store_slot(c, pslot, payload);
            k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, vslot)}, 1);
            int rbox = k_call(c, "hg_fast_alloc", -1,
                              (int[]){k_const(c, 2)}, 1);
            k_store(c, rbox, 0, k_const(c, 0));
            k_store(c, rbox, 8, load_slot(c, pslot));
            emit_return(c, val_of(rbox, c->ret_ty, true));
        }
        start_block(c, ok);
        int b3 = load_slot(c, vslot);
        int payload = k_load(c, b3, 8);
        int pslot = alloc_slot(c);
        store_slot(c, pslot, payload);
        k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, vslot)}, 1);
        k_jmp(c, done->id);
        start_block(c, done);
        return val_of(load_slot(c, pslot), ty, true);
    }
    case ND_IF: {
        Val cond = lower_expr(c, hg_node_kid(n, 0), "bool");
        int rslot = alloc_slot(c);
        store_slot(c, rslot, k_const(c, 0));
        SsaBlock *thenb = new_block(c), *elseb = new_block(c),
                 *done = new_block(c);
        k_jnz(c, cond.reg, thenb->id);
        discard_val(c, cond);
        start_block(c, elseb);
        if (n->kids.len > 2) {
            Val ev = own_val(c, lower_block(c, hg_node_kid(n, 2), ty));
            store_slot(c, rslot, ev.reg);
        }
        k_jmp(c, done->id);
        start_block(c, thenb);
        Val tv = own_val(c, lower_block(c, hg_node_kid(n, 1), ty));
        store_slot(c, rslot, tv.reg);
        k_jmp(c, done->id);
        start_block(c, done);
        return val_of(load_slot(c, rslot), ty, true);
    }
    case ND_MATCH: {
        Val scrut = own_val(c, lower_expr(c, hg_node_kid(n, 0), NULL));
        int sslot = alloc_slot(c);
        store_slot(c, sslot, scrut.reg);
        int rslot = alloc_slot(c);
        store_slot(c, rslot, k_const(c, 0));
        SsaBlock *done = new_block(c);
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            HgNode *pat = hg_node_kid(arm, 0);
            HgNode *guard = NULL, *body = NULL;
            for (size_t j = 1; j < arm->kids.len; j++) {
                HgNode *k = hg_node_kid(arm, j);
                if (k->aux && strcmp(k->aux, "guard") == 0) guard = k;
                else body = k;
            }
            SsaBlock *fail = new_block(c);
            test_pattern(c, pat, sslot, scrut.ty, fail);
            c->depth++;
            int clean_mark = c->nclean;
            bind_pattern(c, pat, sslot, scrut.ty, false, false);
            if (guard) {
                Val g = lower_expr(c, guard, "bool");
                SsaBlock *gok = new_block(c);
                k_jnz(c, g.reg, gok->id);
                discard_val(c, g);
                /* guard fail: drop arm bindings, go to fail */
                SsaBlock *gfail = new_block(c);
                start_block(c, gfail);
                exec_cleanups(c, c->depth - 1, false);
                k_jmp(c, fail->id);
                start_block(c, gok);
            }
            Val bv;
            if (body && body->kind == ND_BLOCK)
                bv = own_val(c, lower_block(c, body, ty));
            else
                bv = own_val(c, lower_expr(c, body, ty));
            int bslot = alloc_slot(c);
            store_slot(c, bslot, bv.reg);
            exec_cleanups(c, c->depth - 1, true);
            (void)clean_mark;
            c->depth--;
            store_slot(c, rslot, load_slot(c, bslot));
            k_jmp(c, done->id);
            start_block(c, fail);
        }
        /* no arm matched: unreachable by exhaustiveness */
        panic_at(c, n, "match 未覆盖（不可达）");
        k_jmp(c, done->id);
        start_block(c, done);
        discard_val(c, scrut);
        return val_of(load_slot(c, rslot), ty, true);
    }
    case ND_WHILE: {
        HgNode *cond_node = hg_node_kid(n, 0);
        HgNode *body = hg_node_kid(n, 1);
        SsaBlock *head = new_block(c), *bodyb = new_block(c),
                 *done = new_block(c);
        LoopCtx *lp = &c->loops[c->nloops++];
        lp->continue_label = head->id;
        lp->break_label = done->id;
        lp->depth = c->depth;
        lp->result_slot = -1;
        start_block(c, head);
        if (cond_node->kind == ND_LET) {
            /* while let PAT = expr */
            HgNode *pat = hg_node_kid(cond_node, 0);
            HgNode *init = hg_node_kid(cond_node, cond_node->kids.len - 1);
            Val v = own_val(c, lower_expr(c, init, NULL));
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            test_pattern(c, pat, vslot, v.ty, done);
            c->depth++;
            bind_pattern(c, pat, vslot, v.ty, false, false);
            k_jmp(c, bodyb->id);
            start_block(c, bodyb);
            Val bv = lower_block(c, body, "()");
            discard_val(c, bv);
            exec_cleanups(c, c->depth - 1, true);
            c->depth--;
            discard_val(c, v);
            k_jmp(c, head->id);
        } else {
            Val cond = lower_expr(c, cond_node, "bool");
            k_jnz(c, cond.reg, bodyb->id);
            discard_val(c, cond);
            start_block(c, done);
            SsaBlock *after = new_block(c);
            k_jmp(c, after->id);
            start_block(c, bodyb);
            Val bv = lower_block(c, body, "()");
            discard_val(c, bv);
            k_jmp(c, head->id);
            start_block(c, after);
            c->nloops--;
            return val_of(k_const(c, 0), "()", false);
        }
        start_block(c, done);
        c->nloops--;
        return val_of(k_const(c, 0), "()", false);
    }
    case ND_LOOP: {
        HgNode *body = hg_node_kid(n, 0);
        int rslot = alloc_slot(c);
        store_slot(c, rslot, k_const(c, 0));
        SsaBlock *head = new_block(c), *done = new_block(c);
        LoopCtx *lp = &c->loops[c->nloops++];
        lp->continue_label = head->id;
        lp->break_label = done->id;
        lp->depth = c->depth;
        lp->result_slot = rslot;
        lp->result_ty = ty;
        start_block(c, head);
        Val bv = lower_block(c, body, "()");
        discard_val(c, bv);
        k_jmp(c, head->id);
        start_block(c, done);
        c->nloops--;
        return val_of(load_slot(c, rslot), ty, true);
    }
    case ND_FOR: {
        HgNode *pat = hg_node_kid(n, 0);
        HgNode *iter = hg_node_kid(n, 1);
        HgNode *body = hg_node_kid(n, 2);
        SsaBlock *head = new_block(c), *bodyb = new_block(c),
                 *done = new_block(c);
        LoopCtx *lp = &c->loops[c->nloops++];
        lp->continue_label = head->id;
        lp->break_label = done->id;
        lp->depth = c->depth;
        lp->result_slot = -1;
        if (iter->kind == ND_RANGE) {
            bool incl = iter->name && strcmp(iter->name, "..=") == 0;
            Val lo_v = lower_expr(c, hg_node_kid(iter, 0), "i64");
            Val hi_v = lower_expr(c, hg_node_kid(iter, 1), "i64");
            int islot = alloc_slot(c), hslot = alloc_slot(c);
            store_slot(c, islot, lo_v.reg);
            store_slot(c, hslot, hi_v.reg);
            discard_val(c, lo_v); discard_val(c, hi_v);
            start_block(c, head);
            int iv = load_slot(c, islot), hv = load_slot(c, hslot);
            int cond = k_bin(c, incl ? SSA_SLE : SSA_SLT, iv, hv);
            k_jnz(c, cond, bodyb->id);
            start_block(c, done);
            SsaBlock *after = new_block(c);
            k_jmp(c, after->id);
            start_block(c, bodyb);
            c->depth++;
            bind_pattern(c, pat, islot, "i64", false, false);
            Val bv = lower_block(c, body, "()");
            discard_val(c, bv);
            exec_cleanups(c, c->depth - 1, true);
            c->depth--;
            int ni = k_bin(c, SSA_ADD, load_slot(c, islot), k_const(c, 1));
            store_slot(c, islot, ni);
            k_jmp(c, head->id);
            start_block(c, after);
            c->nloops--;
            return val_of(k_const(c, 0), "()", false);
        }
        /* iterable value: List/Span/Map/Set/String(chars)/Chars */
        Val it = own_val(c, lower_expr(c, iter, NULL));
        const char *ity = it.ty;
        char base[128]; ty_base(ity, base, sizeof base);
        int islot = alloc_slot(c);
        store_slot(c, islot, it.reg);
        if (strcmp(base, "List") == 0 || strcmp(base, "Map") == 0 ||
            strcmp(base, "Set") == 0 || strcmp(base, "Span") == 0 ||
            strcmp(base, "Deque") == 0) {
            /* snapshot: clone header so mutation during iteration
               does not affect the iterated buffer (A7) */
            int snap = strcmp(base, "Span") == 0
                ? k_call(c, "hg_fast_span_clone", -1,
                         (int[]){load_slot(c, islot)}, 1)
                : k_call(c, "hg_fast_list_clone", -1,
                         (int[]){load_slot(c, islot)}, 1);
            int sslot = alloc_slot(c);
            store_slot(c, sslot, snap);
            char elem[256] = "i64";
            if (strcmp(base, "Map") == 0) {
                char k[256] = "?", v[256] = "?";
                ty_arg(ity, 0, k, sizeof k); ty_arg(ity, 1, v, sizeof v);
                snprintf(elem, sizeof elem, "(%s,%s)", k, v);
            } else ty_arg(ity, 0, elem, sizeof elem);
            const char *ety = hg_arena_strdup(lo->arena, elem);
            int idx_slot = alloc_slot(c);
            store_slot(c, idx_slot, k_const(c, 0));
            start_block(c, head);
            int idx = load_slot(c, idx_slot);
            int len = k_call(c, strcmp(base, "Span") == 0
                                 ? "hg_fast_span_len" : "hg_fast_list_len",
                             -1, (int[]){load_slot(c, sslot)}, 1);
            int cond = k_bin(c, SSA_ULT, idx, len);
            k_jnz(c, cond, bodyb->id);
            start_block(c, done);
            SsaBlock *after = new_block(c);
            k_jmp(c, after->id);
            start_block(c, bodyb);
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int ep = k_call(c, strcmp(base, "Span") == 0
                                ? "hg_fast_span_elem_ptr"
                                : "hg_fast_list_elem_ptr",
                            -1, (int[]){load_slot(c, sslot),
                                        load_slot(c, idx_slot), file,
                                        k_const(c, n->span.line),
                                        k_const(c, n->span.col)}, 5);
            int ev = k_load(c, ep, 0);
            int eslot = alloc_slot(c);
            store_slot(c, eslot, ev);
            c->depth++;
            bind_pattern(c, pat, eslot, ety, false, false);
            Val bv = lower_block(c, body, "()");
            discard_val(c, bv);
            exec_cleanups(c, c->depth - 1, true);
            c->depth--;
            int ni = k_bin(c, SSA_ADD, load_slot(c, idx_slot), k_const(c, 1));
            store_slot(c, idx_slot, ni);
            k_jmp(c, head->id);
            start_block(c, after);
            if (strcmp(base, "Span") == 0)
                k_call(c, "hg_fast_span_drop", -1,
                       (int[]){load_slot(c, sslot)}, 1);
            else
                k_call(c, "hg_fast_list_drop", -1,
                       (int[]){load_slot(c, sslot)}, 1);
            discard_val(c, it);
            c->nloops--;
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(base, "Chars") == 0 || strcmp(base, "String") == 0) {
            int ch_slot = alloc_slot(c);
            if (strcmp(base, "String") == 0) {
                int cloned = clone_value(c, ity, load_slot(c, islot));
                int ch = k_call(c, "hg_fast_chars_new", -1,
                                (int[]){cloned}, 1);
                store_slot(c, ch_slot, ch);
            } else {
                store_slot(c, ch_slot, clone_value(c, ity, load_slot(c, islot)));
            }
            start_block(c, head);
            int out_slot = alloc_slot(c);
            int addr = k_addr_slot(c, ch_slot);
            int oaddr = k_addr_slot(c, out_slot);
            int has = k_call(c, "hg_fast_chars_next", -1,
                             (int[]){addr, oaddr}, 2);
            k_jnz(c, has, bodyb->id);
            start_block(c, done);
            SsaBlock *after = new_block(c);
            k_jmp(c, after->id);
            start_block(c, bodyb);
            c->depth++;
            bind_pattern(c, pat, out_slot, "char", false, false);
            Val bv = lower_block(c, body, "()");
            discard_val(c, bv);
            exec_cleanups(c, c->depth - 1, true);
            c->depth--;
            k_jmp(c, head->id);
            start_block(c, after);
            k_call(c, "hg_fast_chars_drop", -1,
                   (int[]){load_slot(c, ch_slot)}, 1);
            discard_val(c, it);
            c->nloops--;
            return val_of(k_const(c, 0), "()", false);
        }
        unsupported(lo, n, "for 迭代类型");
        discard_val(c, it);
        c->nloops--;
        return val_of(k_const(c, 0), "()", false);
    }
    case ND_CLOSURE: {
        /* handled in call chunk via lower_closure */
        extern Val lower_closure(FnCtx *c, HgNode *n, const char *expected);
        return lower_closure(c, n, expected);
    }
    case ND_RETURN: {
        Val v = n->kids.len ? lower_expr(c, hg_node_kid(n, 0), c->ret_ty)
                            : val_of(k_const(c, 0), "()", false);
        emit_return(c, v);
        /* unreachable continuation block */
        SsaBlock *cont = new_block(c);
        start_block(c, cont);
        return val_of(k_const(c, 0), "!", false);
    }
    case ND_BREAK: {
        LoopCtx *lp = &c->loops[c->nloops - 1];
        if (n->kids.len && lp->result_slot >= 0) {
            Val v = own_val(c, lower_expr(c, hg_node_kid(n, 0),
                                          lp->result_ty));
            store_slot(c, lp->result_slot, v.reg);
        }
        exec_cleanups(c, lp->depth, false);
        k_jmp(c, lp->break_label);
        SsaBlock *cont = new_block(c);
        start_block(c, cont);
        return val_of(k_const(c, 0), "!", false);
    }
    case ND_CONTINUE: {
        LoopCtx *lp = &c->loops[c->nloops - 1];
        exec_cleanups(c, lp->depth, false);
        k_jmp(c, lp->continue_label);
        SsaBlock *cont = new_block(c);
        start_block(c, cont);
        return val_of(k_const(c, 0), "!", false);
    }
    case ND_UNSAFE: {
        if (n->kids.len && hg_node_kid(n, 0)->kind == ND_BLOCK)
            return lower_block(c, hg_node_kid(n, 0), expected);
        return lower_expr(c, hg_node_kid(n, 0), expected);
    }
    case ND_BLOCK:
        return lower_block(c, n, expected);
    default:
        unsupported(lo, n, "表达式形态");
        return val_of(k_const(c, 0), ty, false);
    }
}

/* ---------------- statements & blocks ---------------- */

static void lower_stmt(FnCtx *c, HgNode *n) {
    Lower *lo = c->lo;
    switch (n->kind) {
    case ND_LET: {
        HgNode *pat = hg_node_kid(n, 0);
        HgNode *init = NULL;
        const char *annot = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE) annot = node_type_str(lo, k);
            else init = k;
        }
        bool is_var = (n->flags & HG_FLAG_VAR) != 0;
        if (!init) {
            /* declaration without initializer: zero value */
            Binding *b = push_binding(c, pat->name, annot ? annot : "i64",
                                      0, is_var);
            store_slot(c, b->slot, k_const(c, 0));
            store_slot(c, b->live_slot, k_const(c, 1));
            return;
        }
        Val v = own_val(c, lower_expr(c, init, annot));
        const char *ty = annot ? annot : v.ty;
        /* cell capture: storage becomes a shared cell */
        if (pat->kind == ND_PATTERN && pat->aux &&
            strcmp(pat->aux, "binding") == 0 &&
            (pat->flags & HG_FLAG_CELL_CAPTURE)) {
            Binding *b = push_binding(c, pat->name, ty, 3, true);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            int addr = k_addr_slot(c, vslot);
            int drop_fn = needs_drop(ty)
                ? k_addr_sym(c, synth_sym(lo, "adrop", ty)) : k_const(c, 0);
            int cell = k_call(c, "hg_cell_new_typed", -1,
                              (int[]){addr, k_const(c, 8), drop_fn,
                                      k_const(c, 0),
                                      k_const(c, (pat->flags &
                                                  HG_FLAG_CELL_MUTEX) ? 1 : 0)},
                              5);
            store_slot(c, b->slot, cell);
            /* cell released at scope exit via cleanup binding kind 3:
               register manually */
            Cleanup e = { .kind = 2, .depth = c->depth, .binding = b };
            push_cleanup(c, e);
            return;
        }
        int vslot = alloc_slot(c);
        store_slot(c, vslot, v.reg);
        bind_pattern(c, pat, vslot, ty, true, is_var);
        return;
    }
    case ND_ASSIGN: {
        HgNode *lhs = hg_node_kid(n, 0);
        HgNode *rhs = hg_node_kid(n, 1);
        Place p = place_of(c, lhs);
        if (!p.ok) {
            unsupported(lo, n, "赋值目标");
            Val v = lower_expr(c, rhs, NULL);
            discard_val(c, v);
            return;
        }
        if (strcmp(n->name, "=") == 0) {
            Val v = own_val(c, lower_expr(c, rhs, p.ty));
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            if (p.owned_place && needs_drop(p.ty)) {
                int old = load_place_typed(c, p);
                /* skip drop when root binding is dead (moved) */
                if (p.root && p.root->kind == 0 && p.root->live_slot >= 0 &&
                    lhs->kind == ND_PATH) {
                    SsaBlock *body = new_block(c), *done = new_block(c);
                    int live = load_slot(c, p.root->live_slot);
                    k_jnz(c, live, body->id);
                    start_block(c, done);
                    SsaBlock *after = new_block(c);
                    k_jmp(c, after->id);
                    start_block(c, body);
                    drop_value(c, p.ty, old);
                    k_jmp(c, after->id);
                    start_block(c, after);
                } else {
                    drop_value(c, p.ty, old);
                }
            }
            store_place_typed(c, p, load_slot(c, vslot));
            if (p.root && p.root->kind == 0 && p.root->live_slot >= 0 &&
                lhs->kind == ND_PATH)
                store_slot(c, p.root->live_slot, k_const(c, 1));
            return;
        }
        /* compound assignment */
        const char *op = n->name;
        char bop[4] = {0};
        snprintf(bop, sizeof bop, "%.*s", (int)strlen(op) - 1, op);
        if (is_string_ty(p.ty) && strcmp(bop, "+") == 0) {
            Val v = lower_expr(c, rhs, p.ty);
            k_call(c, "hg_fast_string_push_str", -1,
                   (int[]){p.addr, v.reg}, 2);
            discard_val(c, v);
            return;
        }
        Val cur = val_of(load_place_typed(c, p), p.ty, false);
        Val v = lower_expr(c, rhs, p.ty);
        int r;
        if (is_float_ty(p.ty)) {
            SsaOp fop = strcmp(bop, "+") == 0 ? SSA_FADD
                      : strcmp(bop, "-") == 0 ? SSA_FSUB
                      : strcmp(bop, "*") == 0 ? SSA_FMUL : SSA_FDIV;
            int av = cur.reg, bv = v.reg;
            if (strcmp(p.ty, "f32") == 0) {
                av = emit_dst(c, SSA_F32TOF64, av, -1, 0);
                bv = emit_dst(c, SSA_F32TOF64, bv, -1, 0);
            }
            r = k_bin(c, fop, av, bv);
            if (strcmp(p.ty, "f32") == 0)
                r = emit_dst(c, SSA_F64TOF32, r, -1, 0);
        } else if (strcmp(bop, "&") == 0) r = k_bin(c, SSA_AND, cur.reg, v.reg);
        else if (strcmp(bop, "|") == 0) r = k_bin(c, SSA_OR, cur.reg, v.reg);
        else if (strcmp(bop, "^") == 0) r = k_bin(c, SSA_XOR, cur.reg, v.reg);
        else {
            const char *fn = strcmp(bop, "+") == 0 ? "hg_fast_checked_add"
                : strcmp(bop, "-") == 0 ? "hg_fast_checked_sub"
                : strcmp(bop, "*") == 0 ? "hg_fast_checked_mul"
                : strcmp(bop, "/") == 0 ? "hg_fast_checked_div"
                : strcmp(bop, "%") == 0 ? "hg_fast_checked_mod"
                : strcmp(bop, "<<") == 0 ? "hg_fast_checked_shl"
                : "hg_fast_checked_shr";
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            r = k_call(c, fn, -1,
                       (int[]){cur.reg, v.reg,
                               k_const(c, int_bits(p.ty)),
                               k_const(c, is_signed_ty(p.ty) ? 1 : 0),
                               file, k_const(c, n->span.line),
                               k_const(c, n->span.col)}, 7);
        }
        r = normalize_scalar(c, p.ty, r);
        store_place_typed(c, p, r);
        discard_val(c, v);
        return;
    }
    case ND_DEFER: {
        Cleanup e = { .kind = 1, .depth = c->depth,
                      .defer_block = hg_node_kid(n, 0) };
        /* snapshot visible bindings outermost..innermost */
        int count = 0;
        for (Binding *b = c->bindings; b; b = b->next) count++;
        e.snapshot = hg_arena_alloc(lo->arena, sizeof(Binding *) * (count ? count : 1));
        e.nsnapshot = count;
        int i = count - 1;
        for (Binding *b = c->bindings; b; b = b->next)
            e.snapshot[i--] = b;
        push_cleanup(c, e);
        return;
    }
    case ND_EXPR_STMT: {
        HgNode *e = hg_node_kid(n, 0);
        Val v = lower_expr(c, e, NULL);
        discard_val(c, v);
        return;
    }
    default: {
        Val v = lower_expr(c, n, NULL);
        discard_val(c, v);
        return;
    }
    }
}

static Val lower_block(FnCtx *c, HgNode *n, const char *expected) {
    c->depth++;
    Val result = val_of(k_const(c, 0), expected ? expected : "()", false);
    int rslot = alloc_slot(c);
    store_slot(c, rslot, k_const(c, 0));
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *s = hg_node_kid(n, i);
        bool tail = (s->flags & HG_FLAG_TAIL) != 0 ||
                    (i + 1 == n->kids.len && s->kind == ND_EXPR_STMT &&
                     expected && strcmp(expected, "()") != 0);
        if (tail && s->kind == ND_EXPR_STMT) {
            Val v = own_val(c, lower_expr(c, hg_node_kid(s, 0), expected));
            store_slot(c, rslot, v.reg);
            result = val_of(load_slot(c, rslot), v.ty, true);
        } else {
            lower_stmt(c, s);
        }
        if (c->terminated) {
            /* return/break: remaining stmts unreachable */
            SsaBlock *cont = new_block(c);
            start_block(c, cont);
        }
    }
    exec_cleanups(c, c->depth - 1, true);
    c->depth--;
    if (result.owned)
        return val_of(load_slot(c, rslot), result.ty, true);
    return result;
}

/* ---------------- call lowering ---------------- */

typedef struct {
    int reg;
    const char *ty;
    int conv;
    int drop_slot;      /* temp slot to drop after call, -1 none */
    const char *drop_ty;
} ArgPlan;

static ArgPlan plan_arg(FnCtx *c, HgNode *node, const char *ty, int conv) {
    ArgPlan p = { .ty = ty, .conv = conv, .drop_slot = -1 };
    if (conv == 1) { /* mut: place address */
        Place pl = place_of(c, node);
        if (pl.ok) { p.reg = pl.addr; return p; }
        Val v = own_val(c, lower_expr(c, node, ty));
        int slot = alloc_slot(c);
        store_slot(c, slot, v.reg);
        p.reg = k_addr_slot(c, slot);
        p.drop_slot = slot; p.drop_ty = ty;
        return p;
    }
    if (conv == 2) { /* take */
        if (node->kind == ND_PATH &&
            !(node->flags & HG_FLAG_AUTOFIX_CLONE)) {
            Binding *b = lookup_binding(c, node->name);
            if (b && b->kind == 0) {
                p.reg = load_slot(c, b->slot);
                if (b->live_slot >= 0)
                    store_slot(c, b->live_slot, k_const(c, 0));
                return p;
            }
        }
        Val v = own_val(c, lower_expr(c, node, ty));
        p.reg = v.reg;
        return p;
    }
    /* borrow */
    Val v = lower_expr(c, node, ty);
    p.reg = v.reg;
    if ((node->flags & HG_FLAG_AUTOFIX_CLONE) && needs_drop(ty)) {
        /* A2 snapshot: read side must not observe the mut borrow's
           writes, so clone before the call and drop after (the C
           backend materializes the same clone via make_plan). */
        int cloned = clone_value(c, ty, v.reg);
        if (v.owned) drop_value(c, v.ty, v.reg);
        int slot = alloc_slot(c);
        store_slot(c, slot, cloned);
        p.drop_slot = slot; p.drop_ty = ty;
        p.reg = load_slot(c, slot);
        return p;
    }
    if (v.owned && needs_drop(v.ty)) {
        int slot = alloc_slot(c);
        store_slot(c, slot, v.reg);
        p.drop_slot = slot; p.drop_ty = v.ty;
        p.reg = load_slot(c, slot);
    }
    return p;
}
static void finish_args(FnCtx *c, ArgPlan *plans, int n) {
    for (int i = n - 1; i >= 0; i--)
        if (plans[i].drop_slot >= 0)
            drop_value(c, plans[i].drop_ty, load_slot(c, plans[i].drop_slot));
}
/* parse "T=i64;U=String" subst from call aux */
static int parse_subst_aux(const char *aux, const char **names,
                           const char **vals, int max) {
    if (!aux || strncmp(aux, "bound=", 6) == 0) return 0;
    int n = 0;
    const char *p = aux;
    while (*p && n < max) {
        const char *eq = strchr(p, '=');
        if (!eq) break;
        names[n] = strndup(p, eq - p);
        const char *semi = strchr(eq + 1, ';');
        vals[n] = semi ? strndup(eq + 1, semi - (eq + 1))
                       : strdup(eq + 1);
        n++;
        if (!semi) break;
        p = semi + 1;
    }
    return n;
}
static const char *subst_lookup(const char **names, const char **vals,
                                int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], name) == 0) return vals[i];
    return NULL;
}
/* unify pattern type (may mention generics) with actual type */
static void unify_simple(const char *pat, const char *actual,
                         const char **names, const char **vals, int *n,
                         int max) {
    if (!pat || !actual) return;
    if (is_generic_var(pat)) {
        if (!subst_lookup(names, vals, *n, pat) && *n < max) {
            names[*n] = pat;
            vals[*n] = actual;
            (*n)++;
        }
        return;
    }
    char pb[128], ab[128];
    ty_base(pat, pb, sizeof pb); ty_base(actual, ab, sizeof ab);
    if (strcmp(pb, ab) != 0) return;
    int pc = ty_arg_count(pat);
    for (int i = 0; i < pc; i++) {
        char pa[256], aa[256];
        if (ty_arg(pat, i, pa, sizeof pa) && ty_arg(actual, i, aa, sizeof aa))
            unify_simple(strdup(pa), strdup(aa), names, vals, n, max);
    }
    if (pat[0] == '(' && actual[0] == '(') {
        char pe[16][256], ae[16][256];
        int pn = ty_tuple_elems(pat, pe, 16);
        int an = ty_tuple_elems(actual, ae, 16);
        for (int i = 0; i < pn && i < an; i++)
            unify_simple(strdup(pe[i]), strdup(ae[i]), names, vals, n, max);
    }
}
/* dict arg for a generic param: trait = first bound or NULL */
static int generic_dict_arg(FnCtx *c, HgNode *decl, const char *gen_name,
                            const char *concrete) {
    const char *trait = NULL;
    if (decl) {
        for (size_t i = 0; i < decl->kids.len; i++) {
            HgNode *g = hg_node_kid(decl, i);
            if (g->kind != ND_GENERIC || strcmp(g->name, gen_name) != 0)
                continue;
            if (g->kids.len) {
                HgNode *b = hg_node_kid(g, 0);
                trait = b->name;
            }
        }
    }
    return dict_reg(c, trait, concrete);
}

static Val make_option(FnCtx *c, const char *ty, int tag, int payload,
                       bool has_payload) {
    int box = k_call(c, "hg_fast_alloc", -1, (int[]){k_const(c, 2)}, 1);
    int slot = alloc_slot(c);
    store_slot(c, slot, box);
    k_store(c, box, 0, k_const(c, tag));
    if (has_payload) {
        int b2 = load_slot(c, slot);
        k_store(c, b2, 8, payload);
    }
    return val_of(load_slot(c, slot), ty, true);
}
static Val make_result(FnCtx *c, const char *ty, int tag, int payload) {
    return make_option(c, ty, tag, payload, true);
}

/* list creation helper (clone/drop/ctx for elem type) */
static int list_new_for(FnCtx *c, const char *elem_ty) {
    Lower *lo = c->lo;
    int clone_fn, drop_fn, ctx;
    if (is_generic_var(elem_ty)) {
        int dict = dict_reg(c, NULL, elem_ty);
        clone_fn = k_load(c, dict, 0);
        drop_fn = k_load(c, dict, 8);
        ctx = k_load(c, dict, 10 * 8);
    } else if (needs_drop(elem_ty)) {
        clone_fn = k_addr_sym(c, synth_sym(lo, "clone", elem_ty));
        drop_fn = k_addr_sym(c, synth_sym(lo, "drop", elem_ty));
        ctx = helper_ctx(c, elem_ty);
    } else {
        clone_fn = k_const(c, 0); drop_fn = k_const(c, 0);
        ctx = k_const(c, 0);
    }
    return k_call(c, "hg_fast_list_new", -1,
                  (int[]){clone_fn, drop_fn, ctx}, 3);
}
static void eq_fn_ctx(FnCtx *c, const char *ty, int *fn, int *ctx) {
    /* synth eq works for generic vars too (dict dispatch inside) */
    (void)0;
    *fn = k_addr_sym(c, synth_sym(c->lo, "eq", ty));
    *ctx = helper_ctx(c, ty);
}

typedef struct {
    int reg;            /* word (borrow/take) or place addr (mut) */
    int drop_slot;
    const char *drop_ty;
} RecvPlan;
static RecvPlan plan_recv(FnCtx *c, HgNode *obj, const char *ty, int conv) {
    ArgPlan p = plan_arg(c, obj, ty, conv);
    RecvPlan r = { .reg = p.reg, .drop_slot = p.drop_slot,
                   .drop_ty = p.drop_ty };
    return r;
}
static void finish_recv(FnCtx *c, RecvPlan r) {
    if (r.drop_slot >= 0)
        drop_value(c, r.drop_ty, load_slot(c, r.drop_slot));
}

/* builtin method dispatch; sets *handled */
static Val builtin_method(FnCtx *c, HgNode *n, HgNode *obj,
                          const char *recv_ty, const char *method,
                          bool *handled) {
    Lower *lo = c->lo;
    *handled = true;
    char base[128]; ty_base(recv_ty, base, sizeof base);
    int nargs = (int)n->kids.len - 1;
    HgNode *arg0 = nargs > 0 ? hg_node_kid(n, 1) : NULL;
    HgNode *arg1 = nargs > 1 ? hg_node_kid(n, 2) : NULL;
    const char *rty = n->ty ? n->ty : "?";

    /* generic clone/copy/cmp/eq/hash on any receiver */
    if (strcmp(method, "clone") == 0 || strcmp(method, "copy") == 0) {
        Val v = lower_expr(c, obj, NULL);
        int r = clone_value(c, recv_ty, v.reg);
        discard_val(c, v);
        return val_of(r, recv_ty, true);
    }
    if (strcmp(method, "cmp") == 0 && arg0) {
        Val a = lower_expr(c, obj, NULL);
        Val b = lower_expr(c, arg0, recv_ty);
        int cmp = cmp_value(c, recv_ty, a.reg, b.reg);
        int r = k_bin(c, SSA_ADD, cmp, k_const(c, 1));
        discard_val(c, a); discard_val(c, b);
        return val_of(r, "Ordering", false);
    }
    if (strcmp(method, "eq") == 0 && arg0) {
        Val a = lower_expr(c, obj, NULL);
        Val b = lower_expr(c, arg0, recv_ty);
        int r = eq_value(c, recv_ty, a.reg, b.reg);
        discard_val(c, a); discard_val(c, b);
        return val_of(r, "bool", false);
    }
    if (strcmp(method, "hash") == 0) {
        Val a = lower_expr(c, obj, NULL);
        int r = hash_value(c, recv_ty, a.reg);
        discard_val(c, a);
        return val_of(r, "u64", false);
    }
    if (strcmp(method, "to_string") == 0) {
        Val a = lower_expr(c, obj, NULL);
        int r;
        if (is_string_ty(recv_ty))
            r = clone_value(c, recv_ty, a.reg);
        else
            r = display_value(c, recv_ty, a.reg, false);
        discard_val(c, a);
        return val_of(r, "String", true);
    }

    /* Option / Result */
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
        bool is_result = strcmp(base, "Result") == 0;
        char inner[256] = "?", err[256] = "?";
        ty_arg(recv_ty, 0, inner, sizeof inner);
        ty_arg(recv_ty, 1, err, sizeof err);
        if (strcmp(method, "unwrap") == 0 || strcmp(method, "expect") == 0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 2);
            int slot = alloc_slot(c);
            store_slot(c, slot, rp.reg);
            int tag = k_load(c, load_slot(c, slot), 0);
            SsaBlock *ok = new_block(c), *bad = new_block(c),
                     *done = new_block(c);
            k_jnz(c, tag, ok->id);
            start_block(c, bad);
            if (strcmp(method, "expect") == 0 && arg0) {
                Val msg = own_val(c, lower_expr(c, arg0, "String"));
                int file = k_addr_sym(c, cstr_data(lo, n->span.file));
                k_call(c, "hg_fast_panic_string_box", -1,
                       (int[]){msg.reg, file, k_const(c, n->span.line),
                               k_const(c, n->span.col)}, 4);
            } else {
                panic_at(c, n, is_result ? "unwrap on Err" : "unwrap on None");
            }
            k_jmp(c, done->id);
            start_block(c, ok);
            int payload = k_load(c, load_slot(c, slot), 8);
            int pslot = alloc_slot(c);
            store_slot(c, pslot, payload);
            k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, slot)}, 1);
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, pslot),
                          hg_arena_strdup(lo->arena, inner), true);
        }
        if (strcmp(method, "is_some") == 0 || strcmp(method, "is_ok") == 0 ||
            strcmp(method, "is_none") == 0 || strcmp(method, "is_err") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int tag = k_load(c, v.reg, 0);
            bool want = strcmp(method, "is_some") == 0 ||
                        strcmp(method, "is_ok") == 0;
            int r = want ? k_bin(c, SSA_NE, tag, k_const(c, 0))
                         : k_bin(c, SSA_EQ, tag, k_const(c, 0));
            discard_val(c, v);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "unwrap_or") == 0 && arg0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 2);
            int slot = alloc_slot(c);
            store_slot(c, slot, rp.reg);
            int rslot = alloc_slot(c);
            int tag = k_load(c, load_slot(c, slot), 0);
            SsaBlock *ok = new_block(c), *bad = new_block(c),
                     *done = new_block(c);
            k_jnz(c, tag, ok->id);
            start_block(c, bad);
            {
                int payload = k_load(c, load_slot(c, slot), 8);
                if (is_result) drop_value(c, hg_arena_strdup(lo->arena, err),
                                          payload);
                k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, slot)}, 1);
                Val dflt = own_val(c, lower_expr(c, arg0, inner));
                store_slot(c, rslot, dflt.reg);
            }
            k_jmp(c, done->id);
            start_block(c, ok);
            store_slot(c, rslot, k_load(c, load_slot(c, slot), 8));
            k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, slot)}, 1);
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, rslot),
                          hg_arena_strdup(lo->arena, inner), true);
        }
        if (strcmp(method, "map") == 0 && arg0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 2);
            int slot = alloc_slot(c);
            store_slot(c, slot, rp.reg);
            int rslot = alloc_slot(c);
            int tag = k_load(c, load_slot(c, slot), 0);
            SsaBlock *ok = new_block(c), *bad = new_block(c),
                     *done = new_block(c);
            k_jnz(c, tag, ok->id);
            start_block(c, bad);
            {
                int payload = k_load(c, load_slot(c, slot), 8);
                int pslot = alloc_slot(c);
                store_slot(c, pslot, payload);
                k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, slot)}, 1);
                Val r = make_option(c, rty, 0, load_slot(c, pslot),
                                    is_result);
                store_slot(c, rslot, r.reg);
            }
            k_jmp(c, done->id);
            start_block(c, ok);
            {
                int payload = k_load(c, load_slot(c, slot), 8);
                int pslot = alloc_slot(c);
                store_slot(c, pslot, payload);
                k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, slot)}, 1);
                /* call closure with payload (take) */
                Val cl = own_val(c, lower_expr(c, arg0, NULL));
                int env = cl.reg;
                int fn = k_load(c, env, 0);
                int mapped = k_call(c, NULL, fn,
                                    (int[]){env, load_slot(c, pslot)}, 2);
                discard_val(c, cl);
                Val r = make_option(c, rty, 1, mapped, true);
                store_slot(c, rslot, r.reg);
            }
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, rslot), rty, true);
        }
        *handled = false;
        return val_of(0, rty, false);
    }

    /* String / Bytes */
    if (is_string_ty(recv_ty)) {
        if (strcmp(method, "len") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_string_len", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "usize", false);
        }
        if (strcmp(method, "is_empty") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_string_is_empty", -1,
                           (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "contains") == 0 && arg0) {
            Val v = lower_expr(c, obj, NULL);
            Val a = lower_expr(c, arg0, "String");
            int r = k_call(c, "hg_fast_string_contains", -1,
                           (int[]){v.reg, a.reg}, 2);
            discard_val(c, v); discard_val(c, a);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "starts_with") == 0 && arg0) {
            Val v = lower_expr(c, obj, NULL);
            Val a = lower_expr(c, arg0, "String");
            int r = k_call(c, "hg_fast_string_starts_with", -1,
                           (int[]){v.reg, a.reg}, 2);
            discard_val(c, v); discard_val(c, a);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "ends_with") == 0 && arg0) {
            Val v = lower_expr(c, obj, NULL);
            Val a = lower_expr(c, arg0, "String");
            int r = k_call(c, "hg_fast_string_ends_with", -1,
                           (int[]){v.reg, a.reg}, 2);
            discard_val(c, v); discard_val(c, a);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "trim") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_string_trim", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, recv_ty, true);
        }
        if (strcmp(method, "push_str") == 0 && arg0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val a = lower_expr(c, arg0, "String");
            k_call(c, "hg_fast_string_push_str", -1,
                   (int[]){rp.reg, a.reg}, 2);
            discard_val(c, a);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "push_char") == 0 && arg0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val a = lower_expr(c, arg0, "char");
            k_call(c, "hg_fast_string_push_char", -1,
                   (int[]){rp.reg, a.reg}, 2);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "push") == 0 && arg0) {
            /* Bytes.push(u8) */
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val a = lower_expr(c, arg0, "u8");
            k_call(c, "hg_fast_string_push_char", -1,
                   (int[]){rp.reg, a.reg}, 2);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "clear") == 0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            k_call(c, "hg_fast_string_clear", -1, (int[]){rp.reg}, 1);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "slice") == 0 && arg0 && arg1) {
            Val v = lower_expr(c, obj, NULL);
            Val s = lower_expr(c, arg0, "usize");
            Val e = lower_expr(c, arg1, "usize");
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int r = k_call(c, "hg_fast_string_slice", -1,
                           (int[]){v.reg, s.reg, e.reg, file,
                                   k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 6);
            discard_val(c, v);
            return val_of(r, recv_ty, true);
        }
        if (strcmp(method, "parse_f64") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int out_slot = alloc_slot(c);
            int addr = k_addr_slot(c, out_slot);
            int ok = k_call(c, "hg_fast_string_parse_f64", -1,
                            (int[]){v.reg, addr}, 2);
            discard_val(c, v);
            int rslot = alloc_slot(c);
            SsaBlock *okb = new_block(c), *badb = new_block(c),
                     *done = new_block(c);
            k_jnz(c, ok, okb->id);
            start_block(c, badb);
            store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
            k_jmp(c, done->id);
            start_block(c, okb);
            store_slot(c, rslot,
                       make_option(c, rty, 1, load_slot(c, out_slot), true).reg);
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, rslot), rty, true);
        }
        if (strcmp(method, "chars") == 0) {
            Val v = own_val(c, lower_expr(c, obj, NULL));
            /* chars() borrows in checker but iterator owns a clone */
            int cloned = clone_value(c, recv_ty, v.reg);
            discard_val(c, v);
            int r = k_call(c, "hg_fast_chars_new", -1, (int[]){cloned}, 1);
            return val_of(r, "Chars", true);
        }
        if (strcmp(method, "as_bytes") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_bytes_from_string", -1,
                           (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "Bytes", true);
        }
        if (strcmp(method, "as_string") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_string_from_bytes", -1,
                           (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "String", true);
        }
        if (strcmp(method, "span") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_string_span", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "Span<u8>", true);
        }
        if (strcmp(method, "as_ptr") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_string_as_ptr", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "*u8", false);
        }
        *handled = false;
        return val_of(0, rty, false);
    }

    /* char */
    if (strcmp(recv_ty, "char") == 0) {
        Val v = lower_expr(c, obj, NULL);
        if (strcmp(method, "is_digit") == 0)
            return val_of(k_call(c, "hg_char_is_digit", -1, (int[]){v.reg}, 1),
                          "bool", false);
        if (strcmp(method, "is_alphabetic") == 0)
            return val_of(k_call(c, "hg_char_is_alphabetic", -1,
                                 (int[]){v.reg}, 1), "bool", false);
        if (strcmp(method, "to_digit") == 0) {
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int r = k_call(c, "hg_char_to_digit_at", -1,
                           (int[]){v.reg, file, k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 4);
            return val_of(r, "i64", false);
        }
        *handled = false;
        return val_of(0, rty, false);
    }

    /* List / Map / Set / Span */
    if (is_list_ty(recv_ty) || strcmp(base, "Span") == 0) {
        bool is_span = strcmp(base, "Span") == 0;
        bool is_map = strcmp(base, "Map") == 0;
        bool is_set = strcmp(base, "Set") == 0;
        char elem[256] = "i64", kty[256] = "?", vty[256] = "?";
        if (is_map) {
            ty_arg(recv_ty, 0, kty, sizeof kty);
            ty_arg(recv_ty, 1, vty, sizeof vty);
            snprintf(elem, sizeof elem, "(%s,%s)", kty, vty);
        } else ty_arg(recv_ty, 0, elem, sizeof elem);
        const char *ety = hg_arena_strdup(lo->arena, elem);
        const char *len_fn = is_span ? "hg_fast_span_len" : "hg_fast_list_len";
        if (strcmp(method, "len") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, len_fn, -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "usize", false);
        }
        if (strcmp(method, "is_empty") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, is_span ? "hg_fast_span_len"
                                      : "hg_fast_list_is_empty",
                           -1, (int[]){v.reg}, 1);
            if (is_span) r = k_bin(c, SSA_EQ, r, k_const(c, 0));
            discard_val(c, v);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "push") == 0 && arg0 && !is_span) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val a = own_val(c, lower_expr(c, arg0, ety));
            k_call(c, "hg_fast_list_push", -1, (int[]){rp.reg, a.reg}, 2);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "get") == 0 && arg0 && !is_map) {
            Val v = lower_expr(c, obj, NULL);
            Val idx = lower_expr(c, arg0, "usize");
            int out_slot = alloc_slot(c);
            int addr = k_addr_slot(c, out_slot);
            int ok = k_call(c, is_span ? "hg_fast_span_get_opt"
                                       : "hg_fast_list_get_opt",
                            -1, (int[]){v.reg, idx.reg, addr}, 3);
            discard_val(c, v);
            int rslot = alloc_slot(c);
            SsaBlock *okb = new_block(c), *badb = new_block(c),
                     *done = new_block(c);
            k_jnz(c, ok, okb->id);
            start_block(c, badb);
            store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
            k_jmp(c, done->id);
            start_block(c, okb);
            int ev = load_slot(c, out_slot);
            int cloned = clone_value(c, ety, ev);
            store_slot(c, rslot, make_option(c, rty, 1, cloned, true).reg);
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, rslot), rty, true);
        }
        if (strcmp(method, "get_unchecked") == 0 && arg0) {
            Val v = lower_expr(c, obj, NULL);
            Val idx = lower_expr(c, arg0, "usize");
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int ep = k_call(c, is_span ? "hg_fast_span_elem_ptr"
                                       : "hg_fast_list_elem_ptr",
                            -1, (int[]){v.reg, idx.reg, file,
                                        k_const(c, n->span.line),
                                        k_const(c, n->span.col)}, 5);
            int ev = k_load(c, ep, 0);
            int cloned = clone_value(c, ety, ev);
            discard_val(c, v);
            return val_of(cloned, ety, true);
        }
        if (strcmp(method, "sort") == 0 && !is_span) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            int fn = k_addr_sym(c, synth_sym(lo, "cmp", ety));
            int ctx = helper_ctx(c, ety);
            k_call(c, "hg_fast_list_sort", -1,
                   (int[]){rp.reg, fn, ctx}, 3);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "span") == 0 && !is_span) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_list_span", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            char buf[300];
            snprintf(buf, sizeof buf, "Span<%s>", ety);
            return val_of(r, hg_arena_strdup(lo->arena, buf), true);
        }
        if (strcmp(method, "slice") == 0 && arg0 && arg1) {
            Val v = lower_expr(c, obj, NULL);
            Val s = lower_expr(c, arg0, "usize");
            Val e = lower_expr(c, arg1, "usize");
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int r;
            if (is_span) {
                r = k_call(c, "hg_fast_span_slice", -1,
                           (int[]){v.reg, s.reg, e.reg, file,
                                   k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 6);
            } else {
                r = k_call(c, "hg_fast_list_slice", -1,
                           (int[]){v.reg, s.reg, e.reg, file,
                                   k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 6);
            }
            discard_val(c, v);
            return val_of(r, recv_ty, true);
        }
        if (strcmp(method, "contains") == 0 && arg0 && !is_map && !is_set) {
            Val v = lower_expr(c, obj, NULL);
            Val a = lower_expr(c, arg0, ety);
            int fn, ctx;
            eq_fn_ctx(c, ety, &fn, &ctx);
            int r = k_call(c, "hg_fast_list_contains", -1,
                           (int[]){v.reg, a.reg, fn, ctx}, 4);
            discard_val(c, v); discard_val(c, a);
            return val_of(r, "bool", false);
        }
        if (strcmp(method, "remove") == 0 && arg0 && !is_map && !is_set &&
            !is_span) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val idx = lower_expr(c, arg0, "usize");
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int r = k_call(c, "hg_fast_list_remove_at", -1,
                           (int[]){rp.reg, idx.reg, file,
                                   k_const(c, n->span.line),
                                   k_const(c, n->span.col)}, 5);
            finish_recv(c, rp);
            return val_of(r, ety, true);
        }
        if (strcmp(method, "pop") == 0 && !is_span && !is_map && !is_set) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            int lst = k_load(c, rp.reg, 0);
            int len = k_call(c, "hg_fast_list_len", -1, (int[]){lst}, 1);
            int rslot = alloc_slot(c);
            SsaBlock *okb = new_block(c), *badb = new_block(c),
                     *done = new_block(c);
            k_jnz(c, len, okb->id);
            start_block(c, badb);
            store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
            k_jmp(c, done->id);
            start_block(c, okb);
            int lst2 = k_load(c, rp.reg, 0);
            int len2 = k_call(c, "hg_fast_list_len", -1, (int[]){lst2}, 1);
            int last = k_bin(c, SSA_SUB, len2, k_const(c, 1));
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            int ev = k_call(c, "hg_fast_list_remove_at", -1,
                            (int[]){rp.reg, last, file,
                                    k_const(c, n->span.line),
                                    k_const(c, n->span.col)}, 5);
            store_slot(c, rslot, make_option(c, rty, 1, ev, true).reg);
            k_jmp(c, done->id);
            start_block(c, done);
            finish_recv(c, rp);
            return val_of(load_slot(c, rslot), rty, true);
        }
        if (strcmp(method, "clear") == 0 && !is_span) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            k_call(c, "hg_fast_list_clear", -1, (int[]){rp.reg}, 1);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strcmp(method, "reverse") == 0 && !is_span) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            k_call(c, "hg_fast_list_reverse", -1, (int[]){rp.reg}, 1);
            finish_recv(c, rp);
            return val_of(k_const(c, 0), "()", false);
        }
        if (is_map) {
            const char *kt = hg_arena_strdup(lo->arena, kty);
            const char *vt = hg_arena_strdup(lo->arena, vty);
            if (strcmp(method, "get") == 0 && arg0) {
                Val v = lower_expr(c, obj, NULL);
                Val k = lower_expr(c, arg0, kt);
                int fn, ctx;
                eq_fn_ctx(c, kt, &fn, &ctx);
                int clone_fn = needs_drop(vt)
                    ? k_addr_sym(c, synth_sym(lo, "clone", vt))
                    : k_const(c, 0);
                int cctx = helper_ctx(c, vt);
                int out_slot = alloc_slot(c);
                int addr = k_addr_slot(c, out_slot);
                int ok = k_call(c, "hg_fast_map_get", -1,
                                (int[]){v.reg, k.reg, fn, ctx,
                                        clone_fn, cctx, addr}, 7);
                discard_val(c, v); discard_val(c, k);
                int rslot = alloc_slot(c);
                SsaBlock *okb = new_block(c), *badb = new_block(c),
                         *done = new_block(c);
                k_jnz(c, ok, okb->id);
                start_block(c, badb);
                store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
                k_jmp(c, done->id);
                start_block(c, okb);
                store_slot(c, rslot,
                           make_option(c, rty, 1, load_slot(c, out_slot),
                                       true).reg);
                k_jmp(c, done->id);
                start_block(c, done);
                return val_of(load_slot(c, rslot), rty, true);
            }
            if (strcmp(method, "insert") == 0 && arg0 && arg1) {
                RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
                Val k = own_val(c, lower_expr(c, arg0, kt));
                Val v = own_val(c, lower_expr(c, arg1, vt));
                int fn, ctx;
                eq_fn_ctx(c, kt, &fn, &ctx);
                int kdrop = needs_drop(kt)
                    ? k_addr_sym(c, synth_sym(lo, "drop", kt))
                    : k_const(c, 0);
                int had_slot = alloc_slot(c);
                int addr = k_addr_slot(c, had_slot);
                int old = k_call(c, "hg_fast_map_insert", -1,
                                 (int[]){rp.reg, k.reg, v.reg, fn, ctx,
                                         kdrop, addr}, 7);
                finish_recv(c, rp);
                int rslot = alloc_slot(c);
                int old_slot = alloc_slot(c);
                store_slot(c, old_slot, old);
                SsaBlock *okb = new_block(c), *badb = new_block(c),
                         *done = new_block(c);
                k_jnz(c, load_slot(c, had_slot), okb->id);
                start_block(c, badb);
                store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
                k_jmp(c, done->id);
                start_block(c, okb);
                store_slot(c, rslot,
                           make_option(c, rty, 1, load_slot(c, old_slot),
                                       true).reg);
                k_jmp(c, done->id);
                start_block(c, done);
                return val_of(load_slot(c, rslot), rty, true);
            }
            if (strcmp(method, "remove") == 0 && arg0) {
                RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
                Val k = lower_expr(c, arg0, kt);
                int fn, ctx;
                eq_fn_ctx(c, kt, &fn, &ctx);
                int out_slot = alloc_slot(c);
                int addr = k_addr_slot(c, out_slot);
                int kdrop = needs_drop(kt)
                    ? k_addr_sym(c, synth_sym(lo, "drop", kt))
                    : k_const(c, 0);
                int ok = k_call(c, "hg_fast_map_remove", -1,
                                (int[]){rp.reg, k.reg, fn, ctx, kdrop,
                                        addr}, 6);
                discard_val(c, k);
                finish_recv(c, rp);
                int rslot = alloc_slot(c);
                SsaBlock *okb = new_block(c), *badb = new_block(c),
                         *done = new_block(c);
                k_jnz(c, ok, okb->id);
                start_block(c, badb);
                store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
                k_jmp(c, done->id);
                start_block(c, okb);
                store_slot(c, rslot,
                           make_option(c, rty, 1, load_slot(c, out_slot),
                                       true).reg);
                k_jmp(c, done->id);
                start_block(c, done);
                return val_of(load_slot(c, rslot), rty, true);
            }
            if (strcmp(method, "contains") == 0 && arg0) {
                Val v = lower_expr(c, obj, NULL);
                Val k = lower_expr(c, arg0, kt);
                int fn, ctx;
                eq_fn_ctx(c, kt, &fn, &ctx);
                int r = k_call(c, "hg_fast_map_contains", -1,
                               (int[]){v.reg, k.reg, fn, ctx}, 4);
                discard_val(c, v); discard_val(c, k);
                return val_of(r, "bool", false);
            }
        }
        if (is_set) {
            if (strcmp(method, "insert") == 0 && arg0) {
                RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
                Val a = own_val(c, lower_expr(c, arg0, ety));
                int fn, ctx;
                eq_fn_ctx(c, ety, &fn, &ctx);
                int drop_fn = needs_drop(ety)
                    ? k_addr_sym(c, synth_sym(lo, "drop", ety))
                    : k_const(c, 0);
                int r = k_call(c, "hg_fast_set_insert", -1,
                               (int[]){rp.reg, a.reg, fn, ctx, drop_fn}, 5);
                finish_recv(c, rp);
                return val_of(r, "bool", false);
            }
            if (strcmp(method, "remove") == 0 && arg0) {
                RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
                Val a = lower_expr(c, arg0, ety);
                int fn, ctx;
                eq_fn_ctx(c, ety, &fn, &ctx);
                int drop_fn = needs_drop(ety)
                    ? k_addr_sym(c, synth_sym(lo, "drop", ety))
                    : k_const(c, 0);
                int r = k_call(c, "hg_fast_set_remove", -1,
                               (int[]){rp.reg, a.reg, fn, ctx, drop_fn}, 5);
                discard_val(c, a);
                finish_recv(c, rp);
                return val_of(r, "bool", false);
            }
            if (strcmp(method, "contains") == 0 && arg0) {
                Val v = lower_expr(c, obj, NULL);
                Val a = lower_expr(c, arg0, ety);
                int fn, ctx;
                eq_fn_ctx(c, ety, &fn, &ctx);
                int r = k_call(c, "hg_fast_set_contains", -1,
                               (int[]){v.reg, a.reg, fn, ctx}, 4);
                discard_val(c, v); discard_val(c, a);
                return val_of(r, "bool", false);
            }
        }
        *handled = false;
        return val_of(0, rty, false);
    }

    /* Chars */
    if (strcmp(base, "Chars") == 0) {
        if (strcmp(method, "next") == 0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            int out_slot = alloc_slot(c);
            int addr = k_addr_slot(c, out_slot);
            int ok = k_call(c, "hg_fast_chars_next", -1,
                            (int[]){rp.reg, addr}, 2);
            finish_recv(c, rp);
            int rslot = alloc_slot(c);
            SsaBlock *okb = new_block(c), *badb = new_block(c),
                     *done = new_block(c);
            k_jnz(c, ok, okb->id);
            start_block(c, badb);
            store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
            k_jmp(c, done->id);
            start_block(c, okb);
            store_slot(c, rslot,
                       make_option(c, rty, 1, load_slot(c, out_slot),
                                   true).reg);
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, rslot), rty, true);
        }
        if (strcmp(method, "collect") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_chars_collect", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "List<char>", true);
        }
        if (strcmp(method, "len") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_fast_chars_len", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, "usize", false);
        }
        *handled = false;
        return val_of(0, rty, false);
    }

    /* Shared / SyncShared / Weak */
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
        char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
        const char *ity = hg_arena_strdup(lo->arena, inner);
        if (strcmp(method, "get") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            k_call(c, "hg_shared_lock", -1,
                   (int[]){load_slot(c, vslot)}, 1);
            int data = k_call(c, "hg_shared_data", -1,
                              (int[]){load_slot(c, vslot)}, 1);
            int iv = k_load(c, data, 0);
            int cloned = clone_value(c, ity, iv);
            int cslot = alloc_slot(c);
            store_slot(c, cslot, cloned);
            k_call(c, "hg_shared_unlock", -1,
                   (int[]){load_slot(c, vslot)}, 1);
            discard_val(c, v);
            return val_of(load_slot(c, cslot), ity, true);
        }
        if (strcmp(method, "downgrade") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_weak_new", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            char buf[300];
            snprintf(buf, sizeof buf, "Weak<%s>", ity);
            return val_of(r, hg_arena_strdup(lo->arena, buf), true);
        }
        if (strcmp(method, "with_lock") == 0 && arg0) {
            Val v = lower_expr(c, obj, NULL);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            k_call(c, "hg_shared_lock", -1,
                   (int[]){load_slot(c, vslot)}, 1);
            int data = k_call(c, "hg_shared_data", -1,
                              (int[]){load_slot(c, vslot)}, 1);
            Val cl = own_val(c, lower_expr(c, arg0, NULL));
            int fn = k_load(c, cl.reg, 0);
            /* closure param conv: mut -> data addr, borrow -> load */
            char params[8][256], ret[256]; int convs[8];
            int np = ty_fn_parse(cl.ty, params, convs, 8, ret, sizeof ret);
            int carg = (np > 0 && convs[0] == 1) ? data : k_load(c, data, 0);
            int r = k_call(c, NULL, fn, (int[]){cl.reg, carg}, 2);
            int rslot = alloc_slot(c);
            store_slot(c, rslot, r);
            discard_val(c, cl);
            k_call(c, "hg_shared_unlock", -1,
                   (int[]){load_slot(c, vslot)}, 1);
            discard_val(c, v);
            return val_of(load_slot(c, rslot), rty, true);
        }
        *handled = false;
        return val_of(0, rty, false);
    }
    if (strcmp(base, "Weak") == 0 && strcmp(method, "upgrade") == 0) {
        Val v = lower_expr(c, obj, NULL);
        int r = k_call(c, "hg_weak_upgrade", -1, (int[]){v.reg}, 1);
        discard_val(c, v);
        int rslot = alloc_slot(c);
        int slot = alloc_slot(c);
        store_slot(c, slot, r);
        SsaBlock *okb = new_block(c), *badb = new_block(c),
                 *done = new_block(c);
        k_jnz(c, load_slot(c, slot), okb->id);
        start_block(c, badb);
        store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
        k_jmp(c, done->id);
        start_block(c, okb);
        store_slot(c, rslot,
                   make_option(c, rty, 1, load_slot(c, slot), true).reg);
        k_jmp(c, done->id);
        start_block(c, done);
        return val_of(load_slot(c, rslot), rty, true);
    }

    /* Mutex / RwLock / guards / atomics */
    if (strcmp(base, "Mutex") == 0 || strcmp(base, "RwLock") == 0 ||
        strcmp(base, "MutexGuard") == 0 ||
        strcmp(base, "RwReadGuard") == 0 ||
        strcmp(base, "RwWriteGuard") == 0 ||
        strncmp(base, "Atomic", 6) == 0) {
        char inner[256] = "i64"; ty_arg(recv_ty, 0, inner, sizeof inner);
        const char *ity = hg_arena_strdup(lo->arena, inner);
        if (strcmp(method, "lock") == 0 && strcmp(base, "Mutex") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_mutex_lock_guard", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, rty, true);
        }
        if ((strcmp(method, "read") == 0 || strcmp(method, "write") == 0) &&
            strcmp(base, "RwLock") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, strcmp(method, "read") == 0
                                  ? "hg_rwlock_read_guard"
                                  : "hg_rwlock_write_guard",
                           -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, rty, true);
        }
        if ((strcmp(method, "with_lock") == 0 ||
             strcmp(method, "with_read") == 0 ||
             strcmp(method, "with_write") == 0) && arg0) {
            Val v = lower_expr(c, obj, NULL);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            const char *lock_fn = strcmp(method, "with_lock") == 0
                ? "hg_mutex_lock"
                : strcmp(method, "with_read") == 0 ? "hg_rwlock_rdlock"
                : "hg_rwlock_wrlock";
            const char *data_fn = strcmp(base, "Mutex") == 0
                ? "hg_mutex_data" : "hg_rwlock_data";
            k_call(c, lock_fn, -1, (int[]){load_slot(c, vslot)}, 1);
            int data = k_call(c, data_fn, -1,
                              (int[]){load_slot(c, vslot)}, 1);
            Val cl = own_val(c, lower_expr(c, arg0, NULL));
            int fn = k_load(c, cl.reg, 0);
            char params[8][256], ret[256]; int convs[8];
            int np = ty_fn_parse(cl.ty, params, convs, 8, ret, sizeof ret);
            int carg = (np > 0 && convs[0] == 1) ? data : k_load(c, data, 0);
            int r = k_call(c, NULL, fn, (int[]){cl.reg, carg}, 2);
            int rslot = alloc_slot(c);
            store_slot(c, rslot, r);
            discard_val(c, cl);
            if (strcmp(base, "Mutex") == 0)
                k_call(c, "hg_mutex_unlock", -1,
                       (int[]){load_slot(c, vslot)}, 1);
            else
                k_call(c, "hg_rwlock_unlock", -1,
                       (int[]){load_slot(c, vslot),
                               k_const(c, strcmp(method, "with_write") == 0
                                              ? 1 : 0)}, 2);
            discard_val(c, v);
            return val_of(load_slot(c, rslot), rty, true);
        }
        bool is_guard = strstr(base, "Guard") != NULL;
        if (is_guard && strcmp(method, "get") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int data = k_call(c, "hg_guard_data", -1, (int[]){v.reg}, 1);
            int iv = k_load(c, data, 0);
            int cloned = clone_value(c, ity, iv);
            discard_val(c, v);
            return val_of(cloned, ity, true);
        }
        if (is_guard && strcmp(method, "set") == 0 && arg0) {
            Val v = lower_expr(c, obj, NULL);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            Val a = own_val(c, lower_expr(c, arg0, ity));
            int data = k_call(c, "hg_guard_data", -1,
                              (int[]){load_slot(c, vslot)}, 1);
            if (needs_drop(ity)) {
                int old = k_load(c, data, 0);
                drop_value(c, ity, old);
                data = k_call(c, "hg_guard_data", -1,
                              (int[]){load_slot(c, vslot)}, 1);
            }
            k_store(c, data, 0, a.reg);
            discard_val(c, v);
            return val_of(k_const(c, 0), "()", false);
        }
        if (is_guard && strcmp(method, "drop") == 0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 2);
            k_call(c, "hg_guard_drop", -1, (int[]){rp.reg}, 1);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strncmp(base, "Atomic", 6) == 0) {
            const char *sfx = strcmp(base, "AtomicI64") == 0 ? "i64"
                            : strcmp(base, "AtomicU64") == 0 ? "u64" : "bool";
            const char *vt = strcmp(sfx, "i64") == 0 ? "i64"
                           : strcmp(sfx, "u64") == 0 ? "u64" : "bool";
            char fnbuf[128];
            Val v = lower_expr(c, obj, NULL);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            if (strcmp(method, "load") == 0) {
                snprintf(fnbuf, sizeof fnbuf, "hg_atomic_load_%s", sfx);
                int r = k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                               (int[]){load_slot(c, vslot)}, 1);
                discard_val(c, v);
                return val_of(r, vt, false);
            }
            if (strcmp(method, "store") == 0 && arg0) {
                Val a = lower_expr(c, arg0, vt);
                snprintf(fnbuf, sizeof fnbuf, "hg_atomic_store_%s", sfx);
                k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                       (int[]){load_slot(c, vslot), a.reg}, 2);
                discard_val(c, v);
                return val_of(k_const(c, 0), "()", false);
            }
            if (strcmp(method, "swap") == 0 && arg0) {
                Val a = lower_expr(c, arg0, vt);
                snprintf(fnbuf, sizeof fnbuf, "hg_atomic_swap_%s", sfx);
                int r = k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                               (int[]){load_slot(c, vslot), a.reg}, 2);
                discard_val(c, v);
                return val_of(r, vt, false);
            }
            if (strcmp(method, "compare_exchange") == 0 && arg0 && arg1) {
                Val a = lower_expr(c, arg0, vt);
                Val b = lower_expr(c, arg1, vt);
                int prev_slot = alloc_slot(c);
                int addr = k_addr_slot(c, prev_slot);
                snprintf(fnbuf, sizeof fnbuf, "hg_atomic_cas_%s", sfx);
                int ok = k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                                (int[]){load_slot(c, vslot), a.reg, b.reg,
                                        addr}, 4);
                discard_val(c, v);
                int rslot = alloc_slot(c);
                SsaBlock *okb = new_block(c), *badb = new_block(c),
                         *done = new_block(c);
                k_jnz(c, ok, okb->id);
                start_block(c, badb);
                store_slot(c, rslot,
                           make_result(c, rty, 0, load_slot(c, prev_slot)).reg);
                k_jmp(c, done->id);
                start_block(c, okb);
                store_slot(c, rslot,
                           make_result(c, rty, 1, load_slot(c, prev_slot)).reg);
                k_jmp(c, done->id);
                start_block(c, done);
                return val_of(load_slot(c, rslot), rty, true);
            }
            if ((strcmp(method, "fetch_add") == 0 ||
                 strcmp(method, "fetch_sub") == 0) && arg0) {
                Val a = lower_expr(c, arg0, vt);
                snprintf(fnbuf, sizeof fnbuf, "hg_atomic_%s_%s", method, sfx);
                int file = k_addr_sym(c, cstr_data(lo, n->span.file));
                int r = k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                               (int[]){load_slot(c, vslot), a.reg, file,
                                       k_const(c, n->span.line),
                                       k_const(c, n->span.col)}, 5);
                discard_val(c, v);
                return val_of(r, vt, false);
            }
            if (strncmp(method, "fetch_", 6) == 0 && arg0) {
                Val a = lower_expr(c, arg0, vt);
                snprintf(fnbuf, sizeof fnbuf, "hg_atomic_%s_bool", method);
                int r = k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                               (int[]){load_slot(c, vslot), a.reg}, 2);
                discard_val(c, v);
                return val_of(r, vt, false);
            }
        }
        *handled = false;
        return val_of(0, rty, false);
    }

    /* channel / join / scope */
    if (strcmp(base, "Sender") == 0 &&
        (strcmp(method, "send") == 0 || strcmp(method, "try_send") == 0) &&
        arg0) {
        char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
        const char *ity = hg_arena_strdup(lo->arena, inner);
        Val v = lower_expr(c, obj, NULL);
        int vslot = alloc_slot(c);
        store_slot(c, vslot, v.reg);
        Val a = own_val(c, lower_expr(c, arg0, ity));
        if (arg0->flags & HG_FLAG_SYNC_UPGRADE)
            k_call(c, "hg_shared_upgrade_sync", -1, (int[]){a.reg}, 1);
        int aslot = alloc_slot(c);
        store_slot(c, aslot, a.reg);
        int aaddr = k_addr_slot(c, aslot);
        int ok;
        if (strcmp(method, "try_send") == 0) {
            int state_slot = alloc_slot(c);
            int saddr = k_addr_slot(c, state_slot);
            ok = k_call(c, "hg_channel_try_send", -1,
                        (int[]){load_slot(c, vslot), aaddr, saddr}, 3);
        } else {
            ok = k_call(c, "hg_channel_send", -1,
                        (int[]){load_slot(c, vslot), aaddr}, 2);
        }
        discard_val(c, v);
        int rslot = alloc_slot(c);
        SsaBlock *okb = new_block(c), *badb = new_block(c),
                 *done = new_block(c);
        k_jnz(c, ok, okb->id);
        start_block(c, badb);
        store_slot(c, rslot,
                   make_result(c, rty, 0, load_slot(c, aslot)).reg);
        k_jmp(c, done->id);
        start_block(c, okb);
        store_slot(c, rslot, make_result(c, rty, 1, k_const(c, 0)).reg);
        k_jmp(c, done->id);
        start_block(c, done);
        return val_of(load_slot(c, rslot), rty, true);
    }
    if (strcmp(base, "Receiver") == 0 &&
        (strcmp(method, "recv") == 0 || strcmp(method, "try_recv") == 0)) {
        char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
        Val v = lower_expr(c, obj, NULL);
        int vslot = alloc_slot(c);
        store_slot(c, vslot, v.reg);
        int out_slot = alloc_slot(c);
        store_slot(c, out_slot, k_const(c, 0));
        int oaddr = k_addr_slot(c, out_slot);
        if (strcmp(method, "try_recv") == 0) {
            int state_slot = alloc_slot(c);
            int saddr = k_addr_slot(c, state_slot);
            int ok = k_call(c, "hg_channel_try_recv", -1,
                            (int[]){load_slot(c, vslot), oaddr, saddr}, 3);
            discard_val(c, v);
            int rslot = alloc_slot(c);
            SsaBlock *okb = new_block(c), *badb = new_block(c),
                     *done = new_block(c);
            k_jnz(c, ok, okb->id);
            start_block(c, badb);
            {
                /* state 2 = closed -> Ok(None), else Err(()) */
                int st = load_slot(c, state_slot);
                int is_closed = k_bin(c, SSA_EQ, st, k_const(c, 2));
                SsaBlock *closedb = new_block(c), *emptyb = new_block(c),
                         *joinb = new_block(c);
                k_jnz(c, is_closed, closedb->id);
                start_block(c, emptyb);
                store_slot(c, rslot, make_result(c, rty, 0, k_const(c, 0)).reg);
                k_jmp(c, joinb->id);
                start_block(c, closedb);
                {
                    char obuf[300];
                    snprintf(obuf, sizeof obuf, "Option<%s>", inner);
                    Val none = make_option(c, hg_arena_strdup(lo->arena, obuf),
                                           0, 0, false);
                    store_slot(c, rslot, make_result(c, rty, 1, none.reg).reg);
                }
                k_jmp(c, joinb->id);
                start_block(c, joinb);
            }
            k_jmp(c, done->id);
            start_block(c, okb);
            {
                char obuf[300];
                snprintf(obuf, sizeof obuf, "Option<%s>", inner);
                Val some = make_option(c, hg_arena_strdup(lo->arena, obuf),
                                       1, load_slot(c, out_slot), true);
                store_slot(c, rslot, make_result(c, rty, 1, some.reg).reg);
            }
            k_jmp(c, done->id);
            start_block(c, done);
            return val_of(load_slot(c, rslot), rty, true);
        }
        int ok = k_call(c, "hg_channel_recv", -1,
                        (int[]){load_slot(c, vslot), oaddr}, 2);
        discard_val(c, v);
        int rslot = alloc_slot(c);
        SsaBlock *okb = new_block(c), *badb = new_block(c),
                 *done = new_block(c);
        k_jnz(c, ok, okb->id);
        start_block(c, badb);
        store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
        k_jmp(c, done->id);
        start_block(c, okb);
        store_slot(c, rslot,
                   make_option(c, rty, 1, load_slot(c, out_slot), true).reg);
        k_jmp(c, done->id);
        start_block(c, done);
        return val_of(load_slot(c, rslot), rty, true);
    }
    if (strcmp(base, "JoinHandle") == 0 && strcmp(method, "join") == 0) {
        char inner[256] = "()"; ty_arg(recv_ty, 0, inner, sizeof inner);
        const char *ity = hg_arena_strdup(lo->arena, inner);
        RecvPlan rp = plan_recv(c, obj, recv_ty, 2);
        int clone_fn = needs_drop(ity)
            ? k_addr_sym(c, synth_sym(lo, "clone", ity)) : k_const(c, 0);
        int ctx = helper_ctx(c, ity);
        int out_slot = alloc_slot(c);
        int addr = k_addr_slot(c, out_slot);
        int ok = k_call(c, "hg_fast_join", -1,
                        (int[]){rp.reg, clone_fn, ctx, addr}, 4);
        int rslot = alloc_slot(c);
        SsaBlock *okb = new_block(c), *badb = new_block(c),
                 *done = new_block(c);
        k_jnz(c, ok, okb->id);
        start_block(c, badb);
        store_slot(c, rslot,
                   make_result(c, rty, 0, load_slot(c, out_slot)).reg);
        k_jmp(c, done->id);
        start_block(c, okb);
        store_slot(c, rslot,
                   make_result(c, rty, 1, load_slot(c, out_slot)).reg);
        k_jmp(c, done->id);
        start_block(c, done);
        return val_of(load_slot(c, rslot), rty, true);
    }
    if (strcmp(base, "Scope") == 0 && strcmp(method, "spawn") == 0 && arg0) {
        Val scope = lower_expr(c, obj, NULL);
        int sslot = alloc_slot(c);
        store_slot(c, sslot, scope.reg);
        Val cl = own_val(c, lower_expr(c, arg0, NULL));
        char params[8][256], ret[256]; int convs[8];
        ty_fn_parse(cl.ty, params, convs, 8, ret, sizeof ret);
        const char *wrap = synth_sym(lo, "spawnwrap",
                                     hg_arena_strdup(lo->arena, ret));
        int wrap_addr = k_addr_sym(c, wrap);
        int drop_fn = k_load(c, cl.reg, 16);
        int r = k_call(c, "hg_fast_scope_spawn", -1,
                       (int[]){load_slot(c, sslot), wrap_addr, cl.reg,
                               drop_fn}, 4);
        discard_val(c, scope);
        return val_of(r, rty, true);
    }

    /* Formatter */
    if (strcmp(base, "Formatter") == 0) {
        if (strcmp(method, "write_str") == 0 && arg0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val a = lower_expr(c, arg0, "String");
            k_call(c, "hg_fast_string_push_str", -1,
                   (int[]){rp.reg, a.reg}, 2);
            discard_val(c, a);
            finish_recv(c, rp);
            return val_of(make_result(c, rty, 1, k_const(c, 0)).reg,
                          rty, true);
        }
        if (strcmp(method, "write_char") == 0 && arg0) {
            RecvPlan rp = plan_recv(c, obj, recv_ty, 1);
            Val a = lower_expr(c, arg0, "char");
            k_call(c, "hg_fast_string_push_char", -1,
                   (int[]){rp.reg, a.reg}, 2);
            finish_recv(c, rp);
            return val_of(make_result(c, rty, 1, k_const(c, 0)).reg,
                          rty, true);
        }
    }

    /* CBox */
    if (strcmp(base, "CBox") == 0) {
        if (strcmp(method, "as_ptr") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_cbox_as_ptr", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, rty, false);
        }
        if (strcmp(method, "get") == 0) {
            Val v = lower_expr(c, obj, NULL);
            int r = k_call(c, "hg_cbox_as_ptr", -1, (int[]){v.reg}, 1);
            discard_val(c, v);
            return val_of(r, rty, false);
        }
    }

    *handled = false;
    return val_of(0, rty, false);
}

/* call a user fn/method with planned args + dict args.
   decl/impl for generic dict determination; subst from aux/unify. */
static Val call_user(FnCtx *c, HgNode *call_node, HgNode *decl,
                     HgNode *impl, const char *sym, SigInfo *sig,
                     const char *recv_ty, int self_reg, bool has_self,
                     int first_arg_idx, const char *ret_ty) {
    Lower *lo = c->lo;
    int nargs = (int)call_node->kids.len - first_arg_idx;
    /* generic subst: aux, then unify params vs arg types */
    const char *snames[16], *svals[16];
    int nsubst = parse_subst_aux(call_node->aux, snames, svals, 16);
    /* explicit type args on callee */
    HgNode *callee = hg_node_kid(call_node, 0);
    {
        int tai = 0;
        for (size_t i = 0; i < callee->kids.len; i++) {
            HgNode *k = hg_node_kid(callee, i);
            if (k->kind != ND_TYPE) continue;
            if (tai < sig->ngen &&
                !subst_lookup(snames, svals, nsubst, sig->gen_names[tai])) {
                snames[nsubst] = sig->gen_names[tai];
                svals[nsubst] = node_type_str(lo, k);
                nsubst++;
            }
            tai++;
        }
    }
    int param_start = has_self ? 1 : 0;
    for (int i = 0; i < nargs && param_start + i < sig->nparams; i++) {
        HgNode *a = hg_node_kid(call_node, first_arg_idx + i);
        const char *pty = sig->params[param_start + i].ty;
        const char *aty = a->ty ? a->ty : "?";
        unify_simple(pty, aty, snames, svals, &nsubst, 16);
    }
    if (impl && recv_ty) {
        /* impl generics from receiver */
        const char *target = NULL;
        for (size_t i = 0; i < impl->kids.len; i++) {
            HgNode *k = hg_node_kid(impl, i);
            if (k->kind == ND_TYPE && k->aux &&
                strcmp(k->aux, "target") == 0)
                target = node_type_str(lo, k);
        }
        if (target) unify_simple(target, recv_ty, snames, svals, &nsubst, 16);
    }
    ArgPlan plans[24];
    int args[40]; int na = 0;
    if (has_self) args[na++] = self_reg;
    for (int i = 0; i < nargs && param_start + i < sig->nparams; i++) {
        ParamInfo *p = &sig->params[param_start + i];
        const char *pty = subst_ty(lo->arena, p->ty, snames, svals, nsubst);
        plans[i] = plan_arg(c, hg_node_kid(call_node, first_arg_idx + i),
                            pty, p->conv);
        args[na++] = plans[i].reg;
    }
    /* dict args: impl generics then fn generics */
    if (impl) {
        const char *gn[8]; int ng = decl_generics(impl, gn, 8);
        for (int i = 0; i < ng && na < 40; i++) {
            const char *concrete = subst_lookup(snames, svals, nsubst, gn[i]);
            args[na++] = generic_dict_arg(c, impl, gn[i],
                                          concrete ? concrete : "i64");
        }
    }
    for (int i = 0; i < sig->ngen && na < 40; i++) {
        const char *concrete = subst_lookup(snames, svals, nsubst,
                                            sig->gen_names[i]);
        args[na++] = generic_dict_arg(c, decl, sig->gen_names[i],
                                      concrete ? concrete : "i64");
    }
    int r = k_call(c, sym, -1, args, na);
    finish_args(c, plans, nargs < sig->nparams - param_start
                              ? nargs : sig->nparams - param_start);
    const char *rt = subst_ty(lo->arena, ret_ty, snames, svals, nsubst);
    if (strcmp(rt, "Self") == 0 && recv_ty) rt = recv_ty;
    return val_of(r, rt, true);
}

static Val lower_call(FnCtx *c, HgNode *n, const char *expected) {
    Lower *lo = c->lo;
    HgNode *callee = hg_node_kid(n, 0);
    const char *rty = n->ty && strcmp(n->ty, "?") != 0 ? n->ty
                    : expected ? expected : "?";
    int nargs = (int)n->kids.len - 1;
    HgNode *arg0 = nargs > 0 ? hg_node_kid(n, 1) : NULL;

    if (callee->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(callee, 0);
        const char *method = callee->name;
        /* module / type associated calls: obj is a path not a binding */
        if (obj->kind == ND_PATH && !lookup_binding(c, obj->name)) {
            const char *path = obj->name;
            /* std modules */
            if (strcmp(path, "io") == 0) {
                if (strcmp(method, "println") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, "String");
                    k_call(c, "hg_fast_println", -1, (int[]){a.reg}, 1);
                    discard_val(c, a);
                    return val_of(k_const(c, 0), "()", false);
                }
                if (strcmp(method, "print") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, "String");
                    k_call(c, "hg_fast_print", -1, (int[]){a.reg}, 1);
                    discard_val(c, a);
                    return val_of(k_const(c, 0), "()", false);
                }
                if (strcmp(method, "eprintln") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, "String");
                    k_call(c, "hg_fast_eprintln", -1, (int[]){a.reg}, 1);
                    discard_val(c, a);
                    return val_of(k_const(c, 0), "()", false);
                }
                if (strcmp(method, "read_line") == 0) {
                    int r = k_call(c, fn_sym(lo, "io_read_line"), -1,
                                   NULL, 0);
                    return val_of(r, rty, true);
                }
            }
            if (strcmp(path, "fs") == 0) {
                const char *fn = strcmp(method, "read_to_string") == 0
                    ? "fs_read_to_string"
                    : strcmp(method, "write_string") == 0
                    ? "fs_write_string" : "fs_exists";
                HgNode *decl = hg_decl_lookup(fn);
                if (decl) {
                    SigInfo sig; fn_sig(lo, decl, &sig);
                    return call_user(c, n, decl, NULL, fn_sym(lo, fn),
                                     &sig, NULL, -1, false, 1, sig.ret_ty);
                }
            }
            if (strcmp(path, "time") == 0) {
                const char *fn = strcmp(method, "now") == 0 ? "time_now"
                                                            : "time_sleep";
                HgNode *decl = hg_decl_lookup(fn);
                if (decl) {
                    SigInfo sig; fn_sig(lo, decl, &sig);
                    return call_user(c, n, decl, NULL, fn_sym(lo, fn),
                                     &sig, NULL, -1, false, 1, sig.ret_ty);
                }
            }
            if (strcmp(path, "process") == 0) {
                const char *fn = strcmp(method, "args") == 0 ? "process_args"
                    : strcmp(method, "exit") == 0 ? "process_exit"
                    : "process_run";
                HgNode *decl = hg_decl_lookup(fn);
                if (decl) {
                    SigInfo sig; fn_sig(lo, decl, &sig);
                    return call_user(c, n, decl, NULL, fn_sym(lo, fn),
                                     &sig, NULL, -1, false, 1, sig.ret_ty);
                }
            }
            if (strcmp(path, "task") == 0 && arg0) {
                if (strcmp(method, "spawn") == 0) {
                    Val cl = own_val(c, lower_expr(c, arg0, NULL));
                    char params[8][256], ret[256]; int convs[8];
                    ty_fn_parse(cl.ty, params, convs, 8, ret, sizeof ret);
                    const char *wrap = synth_sym(
                        lo, "spawnwrap", hg_arena_strdup(lo->arena, ret));
                    int wrap_addr = k_addr_sym(c, wrap);
                    int drop_fn = k_load(c, cl.reg, 16);
                    int r = k_call(c, "hg_fast_task_spawn", -1,
                                   (int[]){wrap_addr, cl.reg, drop_fn}, 3);
                    return val_of(r, rty, true);
                }
                if (strcmp(method, "scope") == 0) {
                    int scope = k_call(c, "hg_scope_new", -1, NULL, 0);
                    int sslot = alloc_slot(c);
                    store_slot(c, sslot, scope);
                    Val cl = own_val(c, lower_expr(c, arg0, NULL));
                    int fn = k_load(c, cl.reg, 0);
                    int r = k_call(c, NULL, fn,
                                   (int[]){cl.reg, load_slot(c, sslot)}, 2);
                    int rslot = alloc_slot(c);
                    store_slot(c, rslot, r);
                    discard_val(c, cl);
                    int out_slot = alloc_slot(c);
                    int oaddr = k_addr_slot(c, out_slot);
                    int ok = k_call(c, "hg_fast_scope_join_all", -1,
                                    (int[]){load_slot(c, sslot), oaddr}, 2);
                    SsaBlock *okb = new_block(c), *badb = new_block(c),
                             *done = new_block(c);
                    k_jnz(c, ok, okb->id);
                    start_block(c, badb);
                    k_call(c, "hg_scope_drop", -1,
                           (int[]){load_slot(c, sslot)}, 1);
                    {
                        int file = k_addr_sym(c, cstr_data(lo, n->span.file));
                        k_call(c, "hg_fast_panic_string_box", -1,
                               (int[]){load_slot(c, out_slot), file,
                                       k_const(c, n->span.line),
                                       k_const(c, n->span.col)}, 4);
                    }
                    k_jmp(c, done->id);
                    start_block(c, okb);
                    k_call(c, "hg_scope_drop", -1,
                           (int[]){load_slot(c, sslot)}, 1);
                    k_jmp(c, done->id);
                    start_block(c, done);
                    return val_of(load_slot(c, rslot), rty, true);
                }
            }
            if (strcmp(path, "chan") == 0 && strcmp(method, "select") == 0 &&
                arg0) {
                Val lst = own_val(c, lower_expr(c, arg0, NULL));
                int out_slot = alloc_slot(c);
                int oaddr = k_addr_slot(c, out_slot);
                int idx = k_call(c, "hg_fast_chan_select", -1,
                                 (int[]){lst.reg, oaddr}, 2);
                discard_val(c, lst);
                int rslot = alloc_slot(c);
                int idx_slot = alloc_slot(c);
                store_slot(c, idx_slot, idx);
                SsaBlock *okb = new_block(c), *badb = new_block(c),
                         *done = new_block(c);
                int neg = k_bin(c, SSA_SLT, load_slot(c, idx_slot),
                                k_const(c, 0));
                k_jnz(c, neg, badb->id);
                start_block(c, okb);
                {
                    int pair = k_call(c, "hg_fast_alloc", -1,
                                      (int[]){k_const(c, 2)}, 1);
                    int pslot = alloc_slot(c);
                    store_slot(c, pslot, pair);
                    k_store(c, pair, 0, load_slot(c, idx_slot));
                    int p2 = load_slot(c, pslot);
                    k_store(c, p2, 8, load_slot(c, out_slot));
                    Val some = make_option(c, rty, 1, load_slot(c, pslot),
                                           true);
                    store_slot(c, rslot, some.reg);
                }
                k_jmp(c, done->id);
                start_block(c, badb);
                store_slot(c, rslot, make_option(c, rty, 0, 0, false).reg);
                k_jmp(c, done->id);
                start_block(c, done);
                return val_of(load_slot(c, rslot), rty, true);
            }
            if (strcmp(path, "mem") == 0) {
                if (strcmp(method, "alloc") == 0 && arg0) {
                    const char *elem = "i64";
                    for (size_t i = 1; i < callee->kids.len; i++) {
                        HgNode *k = hg_node_kid(callee, i);
                        if (k->kind == ND_TYPE)
                            elem = node_type_str(lo, k);
                    }
                    Val cnt = lower_expr(c, arg0, "usize");
                    int align; int sz = c_size_align(lo, elem, &align);
                    int file = k_addr_sym(c, cstr_data(lo, n->span.file));
                    int r = k_call(c, "hg_mem_alloc", -1,
                                   (int[]){cnt.reg, k_const(c, sz), file,
                                           k_const(c, n->span.line),
                                           k_const(c, n->span.col)}, 5);
                    char buf[300];
                    snprintf(buf, sizeof buf, "*%s", elem);
                    return val_of(r, hg_arena_strdup(lo->arena, buf), false);
                }
                if (strcmp(method, "free") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, NULL);
                    k_call(c, "hg_mem_free", -1, (int[]){a.reg}, 1);
                    return val_of(k_const(c, 0), "()", false);
                }
            }
            /* associated constructors */
            const char *type_name = strrchr(path, '.');
            type_name = type_name ? type_name + 1 : path;
            if (strcmp(method, "new") == 0 || strcmp(method, "bounded") == 0 ||
                strcmp(method, "unbounded") == 0 ||
                strcmp(method, "from_char") == 0 ||
                strcmp(method, "from_string") == 0 ||
                strcmp(method, "from_ptr") == 0) {
                if (strcmp(type_name, "Shared") == 0 ||
                    strcmp(type_name, "SyncShared") == 0) {
                    char inner[256] = "?";
                    ty_arg(rty, 0, inner, sizeof inner);
                    const char *ity = hg_arena_strdup(lo->arena, inner);
                    Val a = own_val(c, lower_expr(c, arg0, ity));
                    int aslot = alloc_slot(c);
                    store_slot(c, aslot, a.reg);
                    int aaddr = k_addr_slot(c, aslot);
                    int drop_fn = needs_drop(ity)
                        ? k_addr_sym(c, synth_sym(lo, "adrop", ity))
                        : k_const(c, 0);
                    int r = k_call(c, "hg_shared_new_traced", -1,
                                   (int[]){aaddr, k_const(c, 8), drop_fn,
                                           k_const(c, 0),
                                           k_const(c, strcmp(type_name,
                                                             "SyncShared") == 0
                                                          ? 1 : 0)}, 5);
                    return val_of(r, rty, true);
                }
                if (strcmp(type_name, "Mutex") == 0 ||
                    strcmp(type_name, "RwLock") == 0) {
                    char inner[256] = "?";
                    ty_arg(rty, 0, inner, sizeof inner);
                    const char *ity = hg_arena_strdup(lo->arena, inner);
                    Val a = own_val(c, lower_expr(c, arg0, ity));
                    int aslot = alloc_slot(c);
                    store_slot(c, aslot, a.reg);
                    int aaddr = k_addr_slot(c, aslot);
                    int drop_fn = needs_drop(ity)
                        ? k_addr_sym(c, synth_sym(lo, "adrop", ity))
                        : k_const(c, 0);
                    int r = k_call(c, strcmp(type_name, "Mutex") == 0
                                          ? "hg_mutex_new_typed"
                                          : "hg_rwlock_new_typed",
                                   -1, (int[]){aaddr, k_const(c, 8), drop_fn,
                                               k_const(c, 0)}, 4);
                    return val_of(r, rty, true);
                }
                if (strncmp(type_name, "Atomic", 6) == 0) {
                    const char *sfx = strcmp(type_name, "AtomicI64") == 0
                        ? "i64" : strcmp(type_name, "AtomicU64") == 0
                        ? "u64" : "bool";
                    char fnbuf[128];
                    snprintf(fnbuf, sizeof fnbuf, "hg_atomic_new_%s", sfx);
                    Val a = lower_expr(c, arg0, sfx);
                    int r = k_call(c, hg_arena_strdup(lo->arena, fnbuf), -1,
                                   (int[]){a.reg}, 1);
                    return val_of(r, rty, true);
                }
                if (strcmp(type_name, "Channel") == 0) {
                    const char *elem = "i64";
                    for (size_t i = 1; i < callee->kids.len; i++) {
                        HgNode *k = hg_node_kid(callee, i);
                        if (k->kind == ND_TYPE) elem = node_type_str(lo, k);
                    }
                    int cap = k_const(c, 0);
                    if (strcmp(method, "bounded") == 0 && arg0) {
                        Val cv = lower_expr(c, arg0, "usize");
                        cap = cv.reg;
                    }
                    int tx_slot = alloc_slot(c), rx_slot = alloc_slot(c);
                    int drop_fn = needs_drop(elem)
                        ? k_addr_sym(c, synth_sym(lo, "adrop", elem))
                        : k_const(c, 0);
                    k_call(c, "hg_channel_new", -1,
                           (int[]){k_const(c, 8), drop_fn, cap,
                                   k_addr_slot(c, tx_slot),
                                   k_addr_slot(c, rx_slot)}, 5);
                    int pair = k_call(c, "hg_fast_alloc", -1,
                                      (int[]){k_const(c, 2)}, 1);
                    int pslot = alloc_slot(c);
                    store_slot(c, pslot, pair);
                    k_store(c, pair, 0, load_slot(c, tx_slot));
                    int p2 = load_slot(c, pslot);
                    k_store(c, p2, 8, load_slot(c, rx_slot));
                    return val_of(load_slot(c, pslot), rty, true);
                }
                if (strcmp(type_name, "List") == 0 ||
                    strcmp(type_name, "Map") == 0 ||
                    strcmp(type_name, "Set") == 0) {
                    char elem[256] = "i64";
                    if (strcmp(type_name, "Map") == 0) {
                        char k[256] = "?", v[256] = "?";
                        ty_arg(rty, 0, k, sizeof k);
                        ty_arg(rty, 1, v, sizeof v);
                        snprintf(elem, sizeof elem, "(%s,%s)", k, v);
                    } else ty_arg(rty, 0, elem, sizeof elem);
                    int r = list_new_for(c, hg_arena_strdup(lo->arena, elem));
                    return val_of(r, rty, true);
                }
                if (strcmp(type_name, "String") == 0) {
                    if (strcmp(method, "from_char") == 0 && arg0) {
                        Val a = lower_expr(c, arg0, "char");
                        int r = k_call(c, "hg_fast_string_from_char", -1,
                                       (int[]){a.reg}, 1);
                        return val_of(r, "String", true);
                    }
                    return val_of(str_lit_box(c, ""), "String", true);
                }
                if (strcmp(type_name, "CString") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, "String");
                    int out_slot = alloc_slot(c);
                    int addr = k_addr_slot(c, out_slot);
                    int ok = k_call(c, "hg_fast_cstring_from_string", -1,
                                    (int[]){a.reg, addr}, 2);
                    discard_val(c, a);
                    int rslot = alloc_slot(c);
                    SsaBlock *okb = new_block(c), *badb = new_block(c),
                             *done = new_block(c);
                    k_jnz(c, ok, okb->id);
                    start_block(c, badb);
                    store_slot(c, rslot,
                               make_option(c, rty, 0, 0, false).reg);
                    k_jmp(c, done->id);
                    start_block(c, okb);
                    store_slot(c, rslot,
                               make_option(c, rty, 1, load_slot(c, out_slot),
                                           true).reg);
                    k_jmp(c, done->id);
                    start_block(c, done);
                    return val_of(load_slot(c, rslot), rty, true);
                }
                if (strcmp(type_name, "CStr") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, "*u8");
                    int r = k_call(c, "hg_fast_cstr_from_ptr", -1,
                                   (int[]){a.reg}, 1);
                    return val_of(r, "CStr", true);
                }
                if (strcmp(type_name, "CBox") == 0 && arg0) {
                    Val a = lower_expr(c, arg0, NULL);
                    HgNode *arg1 = nargs > 1 ? hg_node_kid(n, 2) : NULL;
                    int deleter = k_const(c, 0);
                    if (arg1) {
                        Val d = lower_expr(c, arg1, NULL);
                        deleter = k_load(c, d.reg, 0);
                        discard_val(c, d);
                    }
                    int r = k_call(c, "hg_cbox_new", -1,
                                   (int[]){a.reg, deleter}, 2);
                    return val_of(r, rty, true);
                }
            }
            /* user associated fn Type.method(...) */
            {
                HgNode *m = hg_method_lookup(type_name, method);
                if (m) {
                    SigInfo sig; fn_sig(lo, m, &sig);
                    HgNode *impl = hg_method_impl_lookup(type_name, method);
                    if (sig.has_self) {
                        /* static call of instance method: unsupported */
                        unsupported(lo, n, "静态调用实例方法");
                        return val_of(k_const(c, 0), rty, false);
                    }
                    return call_user(c, n, m, impl,
                                     method_sym(lo, type_name, method),
                                     &sig, rty, -1, false, 1, sig.ret_ty);
                }
            }
            unsupported(lo, n, "关联调用");
            return val_of(k_const(c, 0), rty, false);
        }
        /* method call on a value */
        const char *recv_ty = obj->ty ? obj->ty : "?";
        if (strcmp(recv_ty, "Self") == 0 && c->self_ty) recv_ty = c->self_ty;
        char base[128]; ty_base(recv_ty, base, sizeof base);
        /* generic variable receiver */
        if (is_generic_var(recv_ty)) {
            int slot = dict_slot_for(c, recv_ty);
            if (slot < 0) {
                unsupported(lo, n, "泛型接收方无字典");
                return val_of(k_const(c, 0), rty, false);
            }
            bool handled = false;
            Val bv = builtin_method(c, n, obj, recv_ty, method, &handled);
            if (handled) return bv;
            /* user trait bound method via dict methods table */
            const char *bound = NULL;
            if (n->aux && strncmp(n->aux, "bound=", 6) == 0)
                bound = n->aux + 6;
            if (!bound) {
                unsupported(lo, n, "泛型方法无 bound 注解");
                return val_of(k_const(c, 0), rty, false);
            }
            const char *names[32];
            int nm = trait_method_names(lo, bound, names, 32);
            int idx = -1;
            for (int i = 0; i < nm; i++)
                if (strcmp(names[i], method) == 0) idx = i;
            if (idx < 0) {
                unsupported(lo, n, "bound trait 方法索引");
                return val_of(k_const(c, 0), rty, false);
            }
            /* self conv from trait decl */
            int self_conv = 0;
            HgNode *tdecl = hg_decl_lookup(bound);
            if (tdecl) {
                for (size_t i = 0; i < tdecl->kids.len; i++) {
                    HgNode *k = hg_node_kid(tdecl, i);
                    if (k->kind == ND_FN && strcmp(k->name, method) == 0) {
                        SigInfo ts; fn_sig(lo, k, &ts);
                        self_conv = ts.self_conv;
                    }
                }
            }
            RecvPlan rp = plan_recv(c, obj, recv_ty, self_conv);
            int dict = load_slot(c, slot);
            int methods = k_load(c, dict, 6 * 8);
            int fn = k_load(c, methods, idx * 8);
            int args[24]; int na = 0;
            args[na++] = rp.reg;
            ArgPlan plans[16];
            for (int i = 0; i < nargs && i < 16; i++) {
                HgNode *a = hg_node_kid(n, 1 + i);
                plans[i] = plan_arg(c, a, a->ty ? a->ty : "?", 0);
                args[na++] = plans[i].reg;
            }
            int r = k_call(c, NULL, fn, args, na);
            finish_args(c, plans, nargs < 16 ? nargs : 16);
            finish_recv(c, rp);
            return val_of(r, rty, true);
        }
        /* dyn receiver */
        if (strncmp(recv_ty, "dyn ", 4) == 0) {
            const char *trait = recv_ty + 4;
            const char *names[32];
            int nm = trait_method_names(lo, trait, names, 32);
            int idx = -1;
            for (int i = 0; i < nm; i++)
                if (strcmp(names[i], method) == 0) idx = i;
            if (idx < 0) {
                unsupported(lo, n, "dyn 方法索引");
                return val_of(k_const(c, 0), rty, false);
            }
            int self_conv = 0;
            HgNode *tdecl = hg_decl_lookup(trait);
            if (tdecl) {
                for (size_t i = 0; i < tdecl->kids.len; i++) {
                    HgNode *k = hg_node_kid(tdecl, i);
                    if (k->kind == ND_FN && strcmp(k->name, method) == 0) {
                        SigInfo ts; fn_sig(lo, k, &ts);
                        self_conv = ts.self_conv;
                    }
                }
            }
            Val v = lower_expr(c, obj, NULL);
            int vslot = alloc_slot(c);
            store_slot(c, vslot, v.reg);
            int dict = k_load(c, load_slot(c, vslot), 8);
            int methods = k_load(c, dict, 6 * 8);
            int fn = k_load(c, methods, idx * 8);
            int inner = k_load(c, load_slot(c, vslot), 0);
            int self_reg = inner;
            int self_slot = -1;
            if (self_conv == 1) {
                self_slot = alloc_slot(c);
                store_slot(c, self_slot, inner);
                self_reg = k_addr_slot(c, self_slot);
            }
            int args[24]; int na = 0;
            args[na++] = self_reg;
            ArgPlan plans[16];
            for (int i = 0; i < nargs && i < 16; i++) {
                HgNode *a = hg_node_kid(n, 1 + i);
                plans[i] = plan_arg(c, a, a->ty ? a->ty : "?", 0);
                args[na++] = plans[i].reg;
            }
            int r = k_call(c, NULL, fn, args, na);
            finish_args(c, plans, nargs < 16 ? nargs : 16);
            if (self_conv == 1) {
                /* write back possibly replaced inner value */
                int box = load_slot(c, vslot);
                int new_inner = load_slot(c, self_slot);
                k_store(c, box, 0, new_inner);
            }
            discard_val(c, v);
            return val_of(r, rty, true);
        }
        /* Shared inner method forwarding */
        const char *eff_ty = recv_ty;
        bool shared_wrap = false;
        if ((strcmp(base, "Shared") == 0 ||
             strcmp(base, "SyncShared") == 0) &&
            !hg_method_lookup(base, method)) {
            char inner[256] = "?"; ty_arg(recv_ty, 0, inner, sizeof inner);
            char ibase[128]; ty_base(inner, ibase, sizeof ibase);
            if (hg_method_lookup(ibase, method)) {
                eff_ty = hg_arena_strdup(lo->arena, inner);
                shared_wrap = true;
            }
        }
        char ebase[128]; ty_base(eff_ty, ebase, sizeof ebase);
        HgNode *m = hg_method_lookup(ebase, method);
        if (m && strcmp(method, "deinit") != 0) {
            SigInfo sig; fn_sig(lo, m, &sig);
            HgNode *impl = hg_method_impl_lookup(ebase, method);
            int self_reg;
            RecvPlan rp = { .drop_slot = -1 };
            if (shared_wrap) {
                Val v = lower_expr(c, obj, NULL);
                int vslot = alloc_slot(c);
                store_slot(c, vslot, v.reg);
                k_call(c, "hg_shared_lock", -1,
                       (int[]){load_slot(c, vslot)}, 1);
                int data = k_call(c, "hg_shared_data", -1,
                                  (int[]){load_slot(c, vslot)}, 1);
                if (sig.self_conv == 1) {
                    self_reg = data;
                } else if (sig.self_conv == 2) {
                    int iv = k_load(c, data, 0);
                    self_reg = clone_value(c, eff_ty, iv);
                } else {
                    self_reg = k_load(c, data, 0);
                }
                int sslot = alloc_slot(c);
                store_slot(c, sslot, self_reg);
                Val r = call_user(c, n, m, impl,
                                  method_sym(lo, ebase, method), &sig,
                                  eff_ty, load_slot(c, sslot), true, 1,
                                  sig.ret_ty);
                int rslot = alloc_slot(c);
                store_slot(c, rslot, r.reg);
                k_call(c, "hg_shared_unlock", -1,
                       (int[]){load_slot(c, vslot)}, 1);
                discard_val(c, v);
                return val_of(load_slot(c, rslot), r.ty, true);
            }
            rp = plan_recv(c, obj, recv_ty, sig.self_conv);
            Val r = call_user(c, n, m, impl,
                              method_sym(lo, ebase, method), &sig,
                              recv_ty, rp.reg, true, 1, sig.ret_ty);
            finish_recv(c, rp);
            return r;
        }
        bool handled = false;
        Val bv = builtin_method(c, n, obj, recv_ty, method, &handled);
        if (handled) return bv;
        unsupported(lo, n, "方法调用");
        return val_of(k_const(c, 0), rty, false);
    }

    if (callee->kind == ND_PATH) {
        const char *path = callee->name;
        if (strcmp(path, "Some") == 0 || strcmp(path, "Ok") == 0 ||
            strcmp(path, "Err") == 0) {
            int tag = strcmp(path, "Err") == 0 ? 0 : 1;
            char inner[256] = "()";
            if (strcmp(path, "Err") == 0) ty_arg(rty, 1, inner, sizeof inner);
            else ty_arg(rty, 0, inner, sizeof inner);
            int payload = k_const(c, 0);
            if (arg0) {
                Val a = own_val(c, lower_expr(c, arg0, inner));
                payload = a.reg;
            }
            return make_option(c, rty, tag, payload, true);
        }
        const char *last = strrchr(path, '.');
        if (last) {
            char root[128];
            snprintf(root, sizeof root, "%.*s", (int)(last - path), path);
            HgNode *decl = hg_decl_lookup(root);
            if (decl && decl->kind == ND_ENUM) {
                VariantInfo vars[32];
                int nv = enum_variants(lo, rty, vars, 32);
                for (int i = 0; i < nv; i++) {
                    if (strcmp(vars[i].name, last + 1) != 0) continue;
                    int box = k_call(c, "hg_fast_alloc", -1,
                                     (int[]){k_const(c, enum_box_words(lo, rty))}, 1);
                    int bslot = alloc_slot(c);
                    store_slot(c, bslot, box);
                    k_store(c, box, 0, k_const(c, i));
                    for (int j = 0; j < nargs && j < vars[i].nfields; j++) {
                        Val a = own_val(c, lower_expr(
                            c, hg_node_kid(n, 1 + j), vars[i].field_tys[j]));
                        int b2 = load_slot(c, bslot);
                        k_store(c, b2, (j + 1) * 8, a.reg);
                    }
                    return val_of(load_slot(c, bslot), rty, true);
                }
            }
            unsupported(lo, n, "变体构造");
            return val_of(k_const(c, 0), rty, false);
        }
        if (strcmp(path, "panic") == 0) {
            if (arg0) {
                Val a = own_val(c, lower_expr(c, arg0, "String"));
                int file = k_addr_sym(c, cstr_data(lo, n->span.file));
                k_call(c, "hg_fast_panic_string_box", -1,
                       (int[]){a.reg, file, k_const(c, n->span.line),
                               k_const(c, n->span.col)}, 4);
            } else {
                panic_at(c, n, "explicit panic");
            }
            return val_of(k_const(c, 0), "!", false);
        }
        if (strcmp(path, "unreachable") == 0) {
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            k_call(c, "hg_fast_unreachable", -1,
                   (int[]){file, k_const(c, n->span.line),
                           k_const(c, n->span.col)}, 3);
            return val_of(k_const(c, 0), "!", false);
        }
        if (strcmp(path, "assert") == 0 && arg0) {
            Val a = lower_expr(c, arg0, "bool");
            int file = k_addr_sym(c, cstr_data(lo, n->span.file));
            k_call(c, "hg_fast_assert", -1,
                   (int[]){a.reg, file, k_const(c, n->span.line),
                           k_const(c, n->span.col)}, 4);
            discard_val(c, a);
            return val_of(k_const(c, 0), "()", false);
        }
        if (strncmp(path, "__rt_", 5) == 0) {
            return lower_rt_call(c, n, path, rty);
        }
        Binding *b = lookup_binding(c, path);
        if (b) {
            /* closure variable call */
            Place p = binding_place(c, b);
            int env = load_place_typed(c, p);
            int eslot = alloc_slot(c);
            store_slot(c, eslot, env);
            int fn = k_load(c, load_slot(c, eslot), 0);
            char params[8][256], ret[256]; int convs[8];
            int np = ty_fn_parse(b->ty, params, convs, 8, ret, sizeof ret);
            int args[24]; int na = 0;
            args[na++] = load_slot(c, eslot);
            ArgPlan plans[16];
            for (int i = 0; i < nargs && i < 16; i++) {
                const char *pty = i < np ? params[i] : "?";
                int conv = i < np ? convs[i] : 0;
                plans[i] = plan_arg(c, hg_node_kid(n, 1 + i), pty, conv);
                args[na++] = plans[i].reg;
            }
            int r = k_call(c, NULL, fn, args, na);
            finish_args(c, plans, nargs < 16 ? nargs : 16);
            return val_of(r, rty, true);
        }
        HgNode *decl = hg_decl_lookup(path);
        if (decl && decl->kind == ND_FN) {
            SigInfo sig; fn_sig(lo, decl, &sig);
            bool is_extern = (decl->flags & HG_FLAG_EXTERN) &&
                             !fn_body(decl);
            if (is_extern) {
                int args[24]; int na = 0;
                int float_mask = 0;
                ArgPlan plans[16];
                for (int i = 0; i < nargs && i < sig.nparams; i++) {
                    plans[i] = plan_arg(c, hg_node_kid(n, 1 + i),
                                        sig.params[i].ty, 0);
                    args[na] = plans[i].reg;
                    if (is_float_ty(sig.params[i].ty))
                        float_mask |= 1 << na;
                    na++;
                }
                SsaInstr *in = emit(c, SSA_CALL);
                in->dst = c->next_temp++;
                in->sym = hg_arena_strdup(lo->arena, path);
                in->nargs = na;
                in->imm = float_mask |
                          (is_float_ty(sig.ret_ty) ? (1 << 16) : 0);
                if (na) {
                    in->args = hg_arena_alloc(lo->arena, sizeof(int) * na);
                    memcpy(in->args, args, sizeof(int) * na);
                }
                int r = normalize_scalar(c, sig.ret_ty, in->dst);
                finish_args(c, plans, nargs < sig.nparams
                                          ? nargs : sig.nparams);
                return val_of(r, sig.ret_ty, false);
            }
            return call_user(c, n, decl, NULL, fn_sym(lo, path), &sig,
                             NULL, -1, false, 1, sig.ret_ty);
        }
        unsupported(lo, n, "函数调用");
        return val_of(k_const(c, 0), rty, false);
    }

    /* closure value call: expr(args) */
    {
        Val cl = lower_expr(c, callee, NULL);
        int eslot = alloc_slot(c);
        store_slot(c, eslot, cl.reg);
        int fn = k_load(c, load_slot(c, eslot), 0);
        char params[8][256], ret[256]; int convs[8];
        int np = ty_fn_parse(cl.ty, params, convs, 8, ret, sizeof ret);
        int args[24]; int na = 0;
        args[na++] = load_slot(c, eslot);
        ArgPlan plans[16];
        for (int i = 0; i < nargs && i < 16; i++) {
            const char *pty = i < np ? params[i] : "?";
            int conv = i < np ? convs[i] : 0;
            plans[i] = plan_arg(c, hg_node_kid(n, 1 + i), pty, conv);
            args[na++] = plans[i].reg;
        }
        int r = k_call(c, NULL, fn, args, na);
        finish_args(c, plans, nargs < 16 ? nargs : 16);
        discard_val(c, cl);
        return val_of(r, rty, true);
    }
}

/* __rt_* intrinsics from lib/std wrappers */
static Val lower_rt_call(FnCtx *c, HgNode *n, const char *path,
                         const char *rty) {
    Lower *lo = c->lo;
    int nargs = (int)n->kids.len - 1;
    /* mut place args are passed as place addresses */
    int args[8]; int na = 0;
    ArgPlan plans[8];
    for (int i = 0; i < nargs && i < 8; i++) {
        HgNode *a = hg_node_kid(n, 1 + i);
        /* out params are plain path bindings of var type in lib code;
           heuristics: String/i64/usize/bool var bindings are mut */
        int conv = 0;
        if (a->kind == ND_PATH) {
            Binding *b = lookup_binding(c, a->name);
            if (b && b->is_var && b->kind == 0) conv = 1;
        }
        plans[i] = plan_arg(c, a, a->ty ? a->ty : "?", conv);
        args[na++] = plans[i].reg;
    }
    const char *sym = NULL;
    if (strcmp(path, "__rt_print") == 0) sym = "hg_fast_print";
    else if (strcmp(path, "__rt_println") == 0) sym = "hg_fast_println";
    else if (strcmp(path, "__rt_eprintln") == 0) sym = "hg_fast_eprintln";
    else if (strcmp(path, "__rt_read_line") == 0) sym = "hg_fast_rt_read_line";
    else if (strcmp(path, "__rt_file_open") == 0) sym = "hg_fast_rt_file_open";
    else if (strcmp(path, "__rt_file_read_to_string") == 0)
        sym = "hg_fast_rt_file_read_to_string";
    else if (strcmp(path, "__rt_file_write") == 0) sym = "hg_fast_rt_file_write";
    else if (strcmp(path, "__rt_file_sync") == 0) sym = "hg_fast_rt_file_sync";
    else if (strcmp(path, "__rt_file_close") == 0) sym = "hg_fast_rt_file_close";
    else if (strcmp(path, "__rt_file_release") == 0)
        sym = "hg_fast_rt_file_release";
    else if (strcmp(path, "__rt_fs_read_to_string") == 0)
        sym = "hg_fast_rt_fs_read_to_string";
    else if (strcmp(path, "__rt_fs_write_string") == 0)
        sym = "hg_fast_rt_fs_write_string";
    else if (strcmp(path, "__rt_fs_exists") == 0) sym = "hg_rt_fs_exists";
    else if (strcmp(path, "__rt_time_now_ns") == 0) sym = "hg_rt_time_now_ns";
    else if (strcmp(path, "__rt_time_sleep_ns") == 0)
        sym = "hg_rt_time_sleep_ns";
    else if (strcmp(path, "__rt_process_args") == 0)
        sym = "hg_fast_process_args";
    else if (strcmp(path, "__rt_process_exit") == 0)
        sym = "hg_rt_process_exit";
    else if (strcmp(path, "__rt_process_run") == 0)
        sym = "hg_fast_rt_process_run";
    if (!sym) {
        unsupported(lo, n, "__rt_ 内置函数");
        return val_of(k_const(c, 0), rty, false);
    }
    if (strcmp(path, "__rt_fs_exists") == 0) {
        /* hg_rt_fs_exists takes HgString by value: use fast bridge */
        sym = "hg_fast_rt_fs_exists";
    }
    int r = k_call(c, sym, -1, args, na);
    finish_args(c, plans, nargs < 8 ? nargs : 8);
    return val_of(r, rty, true);
}

/* ---------------- closures ---------------- */

typedef struct {
    char name[64];
    char mode[24];
    char ty[256];
} CaptureInfo;
static int parse_capture_plan(const char *aux, CaptureInfo *caps, int max) {
    int n = 0;
    if (!aux) return 0;
    const char *p = aux;
    while (*p && n < max) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[640];
        snprintf(line, sizeof line, "%.*s", (int)len, p);
        char *t1 = strchr(line, '\t');
        if (t1) {
            char *t2 = strchr(t1 + 1, '\t');
            char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
            if (t2 && t3) {
                snprintf(caps[n].name, 64, "%.*s", (int)(t2 - (t1 + 1)),
                         t1 + 1);
                snprintf(caps[n].mode, 24, "%.*s", (int)(t3 - (t2 + 1)),
                         t2 + 1);
                snprintf(caps[n].ty, 256, "%s", t3 + 1);
                n++;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return n;
}

Val lower_closure(FnCtx *c, HgNode *n, const char *expected) {
    Lower *lo = c->lo;
    const char *ty = n->ty && strcmp(n->ty, "?") != 0 ? n->ty
                   : expected ? expected : "fn()->()";
    int id = lo->closure_counter++;
    char sym[64], dsym[64];
    snprintf(sym, sizeof sym, "hg_c_%d", id);
    snprintf(dsym, sizeof dsym, "hg_cdrop_%d", id);
    const char *fn_symbol = hg_arena_strdup(lo->arena, sym);
    const char *drop_symbol = hg_arena_strdup(lo->arena, dsym);
    CaptureInfo caps[32];
    int ncaps = parse_capture_plan(n->aux, caps, 32);
    int env = k_call(c, "hg_fast_alloc", -1,
                     (int[]){k_const(c, 3 + ncaps)}, 1);
    int eslot = alloc_slot(c);
    store_slot(c, eslot, env);
    k_store(c, env, 0, k_addr_sym(c, fn_symbol));
    int e2 = load_slot(c, eslot);
    k_store(c, e2, 8, k_const(c, 1));
    e2 = load_slot(c, eslot);
    k_store(c, e2, 16, k_addr_sym(c, drop_symbol));
    for (int i = 0; i < ncaps; i++) {
        Binding *b = lookup_binding(c, caps[i].name);
        int cap_word;
        if (!b) {
            cap_word = k_const(c, 0);
        } else if (strcmp(caps[i].mode, "borrow") == 0) {
            Place p = binding_place(c, b);
            cap_word = p.addr;
        } else if (strcmp(caps[i].mode, "move") == 0) {
            Place p = binding_place(c, b);
            cap_word = load_place_typed(c, p);
            /* null the source place: a move out of a borrowed capture
               must close the original handle (channel sender timing) */
            k_store(c, p.addr, 0, k_const(c, 0));
            if (b->kind == 0 && b->live_slot >= 0)
                store_slot(c, b->live_slot, k_const(c, 0));
        } else if (strcmp(caps[i].mode, "shared-cell") == 0 ||
                   strcmp(caps[i].mode, "shared-mutex") == 0) {
            int cell = load_slot(c, b->slot);
            cap_word = k_call(c, "hg_cell_retain", -1, (int[]){cell}, 1);
        } else if (strcmp(caps[i].mode, "sync-shared") == 0) {
            Place p = binding_place(c, b);
            int v = load_place_typed(c, p);
            /* upgrade original in place, capture a clone */
            k_call(c, "hg_shared_upgrade_sync", -1, (int[]){v}, 1);
            cap_word = k_call(c, "hg_shared_clone", -1, (int[]){v}, 1);
        } else if (strcmp(caps[i].mode, "clone-sync") == 0) {
            Place p = binding_place(c, b);
            int v = load_place_typed(c, p);
            int cloned = clone_value(c, caps[i].ty, v);
            int cslot = alloc_slot(c);
            store_slot(c, cslot, cloned);
            int addr = k_addr_slot(c, cslot);
            int drop_fn = needs_drop(caps[i].ty)
                ? k_addr_sym(c, synth_sym(lo, "adrop", caps[i].ty))
                : k_const(c, 0);
            cap_word = k_call(c, "hg_shared_new_traced", -1,
                              (int[]){addr, k_const(c, 8), drop_fn,
                                      k_const(c, 0), k_const(c, 1)}, 5);
        } else { /* clone */
            Place p = binding_place(c, b);
            int v = load_place_typed(c, p);
            cap_word = clone_value(c, caps[i].ty, v);
        }
        int e3 = load_slot(c, eslot);
        k_store(c, e3, (3 + i) * 8, cap_word);
    }
    FnJob *job = hg_arena_alloc(lo->arena, sizeof *job);
    job->closure_node = n;
    job->closure_ty = ty;
    job->sym = fn_symbol;
    hg_vec_push(&lo->pending_fns, job);
    return val_of(load_slot(c, eslot), ty, true);
}

static void gen_closure_drop(Lower *lo, HgNode *n, const char *sym) {
    CaptureInfo caps[32];
    int ncaps = parse_capture_plan(n->aux, caps, 32);
    FnCtx *c = begin_fn(lo, sym, 1);
    int env = load_slot(c, 0);
    int eslot = alloc_slot(c);
    store_slot(c, eslot, env);
    for (int i = 0; i < ncaps; i++) {
        int cap = k_load(c, load_slot(c, eslot), (3 + i) * 8);
        if (strcmp(caps[i].mode, "borrow") == 0) {
            /* nothing */
        } else if (strcmp(caps[i].mode, "shared-cell") == 0 ||
                   strcmp(caps[i].mode, "shared-mutex") == 0) {
            k_call(c, "hg_cell_release", -1, (int[]){cap}, 1);
        } else if (strcmp(caps[i].mode, "sync-shared") == 0 ||
                   strcmp(caps[i].mode, "clone-sync") == 0) {
            k_call(c, "hg_shared_drop", -1, (int[]){cap}, 1);
        } else {
            drop_value(c, caps[i].ty, cap);
        }
    }
    k_call(c, "hg_fast_free", -1, (int[]){load_slot(c, eslot)}, 1);
    end_fn(c);
}

static void gen_closure_fn(Lower *lo, FnJob *job) {
    HgNode *n = job->closure_node;
    char params[8][256], ret[256]; int convs[8];
    int np = ty_fn_parse(job->closure_ty, params, convs, 8, ret,
                         sizeof ret);
    if (np < 0) np = 0;
    FnCtx *c = begin_fn(lo, job->sym, 1 + np);
    c->env_slot = 0;
    c->ret_ty = hg_arena_strdup(lo->arena, ret);
    /* params */
    int pi = 0;
    HgNode *body = NULL;
    for (size_t i = 0; i < n->kids.len; i++) {
        HgNode *k = hg_node_kid(n, i);
        if (k->kind == ND_PARAM) {
            const char *pty = k->kids.len
                ? node_type_str(lo, hg_node_kid(k, 0))
                : (pi < np ? params[pi] : "?");
            int conv = (k->flags & HG_FLAG_MUT) ? 1
                     : (k->flags & HG_FLAG_TAKE) ? 2
                     : (pi < np ? convs[pi] : 0);
            if (k->name && strcmp(k->name, "_") != 0) {
                Binding *b = push_binding(c, k->name, pty,
                                          conv == 1 ? 2 : conv == 2 ? 0 : 1,
                                          conv == 1);
                /* param value arrives in slot 1+pi; move to binding */
                int v = load_slot(c, 1 + pi);
                store_slot(c, b->slot, v);
                if (b->live_slot >= 0)
                    store_slot(c, b->live_slot, k_const(c, 1));
            }
            pi++;
        } else {
            body = k;
        }
    }
    /* captures */
    CaptureInfo caps[32];
    int ncaps = parse_capture_plan(n->aux, caps, 32);
    for (int i = 0; i < ncaps; i++) {
        int env = load_slot(c, 0);
        int cap = k_load(c, env, (3 + i) * 8);
        int cap_slot = alloc_slot(c);
        store_slot(c, cap_slot, cap);
        if (strcmp(caps[i].mode, "borrow") == 0) {
            Binding *b = push_binding(c, caps[i].name, caps[i].ty, 2, true);
            store_slot(c, b->slot, load_slot(c, cap_slot));
        } else if (strcmp(caps[i].mode, "shared-cell") == 0 ||
                   strcmp(caps[i].mode, "shared-mutex") == 0) {
            Binding *b = push_binding(c, caps[i].name, caps[i].ty, 3, true);
            store_slot(c, b->slot, load_slot(c, cap_slot));
            if (strcmp(caps[i].mode, "shared-mutex") == 0 &&
                c->nunlock < 16) {
                int cell = load_slot(c, cap_slot);
                k_call(c, "hg_cell_lock", -1, (int[]){cell}, 1);
                c->unlock_env_offsets[c->nunlock++] = (3 + i) * 8;
            }
        } else if (strcmp(caps[i].mode, "sync-shared") == 0) {
            char buf[300];
            char inner[256] = "?";
            ty_arg(caps[i].ty, 0, inner, sizeof inner);
            snprintf(buf, sizeof buf, "SyncShared<%s>", inner);
            Binding *b = push_binding(c, caps[i].name,
                                      hg_arena_strdup(lo->arena, buf), 0,
                                      false);
            int cloned = k_call(c, "hg_shared_clone", -1,
                                (int[]){load_slot(c, cap_slot)}, 1);
            store_slot(c, b->slot, cloned);
            store_slot(c, b->live_slot, k_const(c, 1));
        } else if (strcmp(caps[i].mode, "clone-sync") == 0) {
            Binding *b = push_binding(c, caps[i].name, caps[i].ty, 0, false);
            int handle = load_slot(c, cap_slot);
            k_call(c, "hg_shared_lock", -1, (int[]){handle}, 1);
            int data = k_call(c, "hg_shared_data", -1,
                              (int[]){load_slot(c, cap_slot)}, 1);
            int iv = k_load(c, data, 0);
            int cloned = clone_value(c, caps[i].ty, iv);
            int cslot = alloc_slot(c);
            store_slot(c, cslot, cloned);
            k_call(c, "hg_shared_unlock", -1,
                   (int[]){load_slot(c, cap_slot)}, 1);
            store_slot(c, b->slot, load_slot(c, cslot));
            store_slot(c, b->live_slot, k_const(c, 1));
        } else { /* clone / move: own a per-call clone */
            Binding *b = push_binding(c, caps[i].name, caps[i].ty, 0, false);
            int cloned = clone_value(c, caps[i].ty, load_slot(c, cap_slot));
            store_slot(c, b->slot, cloned);
            store_slot(c, b->live_slot, k_const(c, 1));
        }
    }
    Val result;
    if (body && body->kind == ND_BLOCK)
        result = lower_block(c, body, c->ret_ty);
    else
        result = lower_expr(c, body, c->ret_ty);
    emit_return(c, result);
    end_fn(c);
    /* drop fn symbol derived from fn symbol */
    char dsym[64];
    snprintf(dsym, sizeof dsym, "hg_cdrop_%s", job->sym + 5);
    gen_closure_drop(lo, n, hg_arena_strdup(lo->arena, dsym));
}

/* ---------------- user fn generation ---------------- */

static void gen_user_fn(Lower *lo, FnJob *job) {
    HgNode *decl = job->decl;
    SigInfo sig; fn_sig(lo, decl, &sig);
    /* generic params: impl generics + fn generics (dict params) */
    const char *impl_gens[8]; int n_impl_gen = 0;
    if (job->impl) n_impl_gen = decl_generics(job->impl, impl_gens, 8);
    int nparams = sig.nparams + n_impl_gen + sig.ngen;
    FnCtx *c = begin_fn(lo, job->sym, nparams);
    c->decl = decl;
    c->self_ty = job->self_ty;
    /* return type: Self -> self_ty */
    const char *ret_ty = sig.ret_ty;
    if (strcmp(ret_ty, "Self") == 0 && job->self_ty) ret_ty = job->self_ty;
    c->ret_ty = ret_ty;
    /* dict slots */
    c->ngen = 0;
    for (int i = 0; i < n_impl_gen && c->ngen < 16; i++) {
        c->gen_names[c->ngen] = impl_gens[i];
        c->gen_dict_slots[c->ngen] = sig.nparams + i;
        c->ngen++;
    }
    for (int i = 0; i < sig.ngen && c->ngen < 16; i++) {
        c->gen_names[c->ngen] = sig.gen_names[i];
        c->gen_dict_slots[c->ngen] = sig.nparams + n_impl_gen + i;
        c->ngen++;
    }
    /* params -> bindings */
    for (int i = 0; i < sig.nparams; i++) {
        ParamInfo *p = &sig.params[i];
        const char *pty = p->ty;
        if (strcmp(pty, "Self") == 0 && job->self_ty) pty = job->self_ty;
        else if (p->name && strcmp(p->name, "self") == 0 && job->self_ty &&
                 (strcmp(pty, "?") == 0 || !p->node->kids.len))
            pty = job->self_ty;
        if (!p->name || strcmp(p->name, "_") == 0) continue;
        int kind = p->conv == 1 ? 2 : p->conv == 2 ? 0 : 1;
        Binding *b = push_binding(c, p->name, pty, kind, p->conv == 1);
        store_slot(c, b->slot, load_slot(c, i));
        if (b->live_slot >= 0)
            store_slot(c, b->live_slot, k_const(c, 1));
    }
    HgNode *body = fn_body(decl);
    if (!body) {
        end_fn(c);
        return;
    }
    Val result = lower_block(c, body, ret_ty);
    emit_return(c, result);
    end_fn(c);
}

/* fnwrap synth: env -> call plain fn with args (no env) */
static void gen_fnwrap(Lower *lo, const char *fn_name) {
    HgNode *decl = hg_decl_lookup(fn_name);
    SigInfo sig;
    memset(&sig, 0, sizeof sig);
    if (decl) fn_sig(lo, decl, &sig);
    char mang[512], name[700];
    mangle(fn_name, mang, sizeof mang);
    snprintf(name, sizeof name, "hg_s_fnwrap_%s", mang);
    FnCtx *c = begin_fn(lo, hg_arena_strdup(lo->arena, name),
                        1 + sig.nparams);
    int args[24]; int na = 0;
    for (int i = 0; i < sig.nparams; i++) args[na++] = load_slot(c, 1 + i);
    for (int i = 0; i < sig.ngen; i++)
        args[na++] = dict_reg(c, NULL, "i64");
    int r = k_call(c, fn_sym(lo, fn_name), -1, args, na);
    store_slot(c, c->ret_slot, r);
    end_fn(c);
}

/* ---------------- module assembly ---------------- */

/* Constructs the fast backend does not cover yet must fail with
   E0902, never silently miscompile: dyn Trait dispatch currently
   segfaults on this backend (docs/FAST-BACKEND.md §8). Reject up
   front until implemented. */
static void scan_unsupported(Lower *lo, HgNode *n, bool *dyn_done) {
    if (!n) return;
    if (!*dyn_done && n->ty && strstr(n->ty, "dyn ")) {
        unsupported(lo, n, "dyn Trait（快速后端）");
        *dyn_done = true;
    }
    for (size_t i = 0; i < n->kids.len; i++)
        scan_unsupported(lo, hg_node_kid(n, i), dyn_done);
}

SsaModule *hg_ssa_lower(HgArena *arena, HgNode *mod, HgDiags *diags,
                        const SsaLowerOpts *opts) {
    Lower *lo = hg_arena_alloc(arena, sizeof *lo);
    lo->arena = arena;
    lo->mod = mod;
    lo->diags = diags;
    lo->opts = opts;
    lo->out = hg_arena_alloc(arena, sizeof(SsaModule));
    lo->synth_done = hg_hash_new();
    lo->dict_done = hg_hash_new();
    lo->fn_syms = hg_hash_new();

    {
        bool dyn_done = false;
        scan_unsupported(lo, mod, &dyn_done);
    }
    /* variadic extern / extern variables: C backend only (M3-c) */
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind != ND_EXTERN_BLOCK) continue;
        for (size_t j = 0; j < item->kids.len; j++) {
            HgNode *k = hg_node_kid(item, j);
            if (k->kind == ND_STATIC)
                unsupported(lo, k, "extern 变量（快速后端）");
            if (k->kind == ND_FN)
                for (size_t q = 0; q < k->kids.len; q++) {
                    HgNode *p = hg_node_kid(k, q);
                    if (p->kind == ND_PARAM && p->name &&
                        strcmp(p->name, "...") == 0)
                        unsupported(lo, k, "变参 extern（快速后端）");
                }
        }
    }
    /* collect user fns, statics, tests */
    HgVec tests = {0};
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_FN) {
            if ((item->flags & HG_FLAG_EXTERN) && !fn_body(item))
                continue;
            FnJob *job = hg_arena_alloc(arena, sizeof *job);
            job->decl = item;
            job->sym = fn_sym(lo, item->name);
            hg_vec_push(&lo->pending_fns, job);
        } else if (item->kind == ND_IMPL) {
            const char *target = "?";
            const char *trait = NULL;
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_TYPE && k->aux &&
                    strcmp(k->aux, "target") == 0)
                    target = node_type_str(lo, k);
                else if (k->kind == ND_TYPE && !k->aux)
                    trait = k->name;
            }
            (void)trait;
            char base[128]; ty_base(target, base, sizeof base);
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind != ND_FN || !fn_body(k)) continue;
                FnJob *job = hg_arena_alloc(arena, sizeof *job);
                job->decl = k;
                job->self_ty = target;
                job->impl = item;
                job->sym = method_sym(lo, base, k->name);
                hg_vec_push(&lo->pending_fns, job);
            }
        } else if (item->kind == ND_STATIC) {
            /* bss slot + init fn */
            char sname[256], iname[256];
            snprintf(sname, sizeof sname, "hg_static_%s", item->name);
            snprintf(iname, sizeof iname, "hg_static_init_%s", item->name);
            add_data(lo, hg_arena_strdup(arena, sname), NULL, 0, 8, true);
            FnJob *job = hg_arena_alloc(arena, sizeof *job);
            job->decl = item;
            job->sym = hg_arena_strdup(arena, iname);
            job->synth_kind = "static_init";
            hg_vec_push(&lo->pending_fns, job);
        } else if (item->kind == ND_TEST) {
            hg_vec_push(&tests, item);
        }
    }

    /* entry fn */
    {
        FnCtx *c = begin_fn(lo, "hg_fast_entry", 2);
        /* params: argc, argv */
        int argc = load_slot(c, 0), argv = load_slot(c, 1);
        k_call(c, "hg_rt_set_args", -1, (int[]){argc, argv}, 2);
        if (opts->test_mode) {
            int total = 0, run = 0;
            int fail_slot = alloc_slot(c);
            store_slot(c, fail_slot, k_const(c, 0));
            for (size_t i = 0; i < tests.len; i++) {
                HgNode *t = tests.items[i];
                if (opts->test_filter &&
                    !strstr(t->name, opts->test_filter))
                    continue;
                total++;
                char sym[256];
                snprintf(sym, sizeof sym, "hg_test_%zu", i);
                FnJob *job = hg_arena_alloc(arena, sizeof *job);
                job->decl = t;
                job->sym = hg_arena_strdup(arena, sym);
                job->synth_kind = "test";
                hg_vec_push(&lo->pending_fns, job);
                (void)run;
            }
            /* run each test via runtime guard (panic capture) */
            for (size_t i = 0; i < tests.len; i++) {
                HgNode *t = tests.items[i];
                if (opts->test_filter &&
                    !strstr(t->name, opts->test_filter))
                    continue;
                char sym[256];
                snprintf(sym, sizeof sym, "hg_test_%zu", i);
                int fn = k_addr_sym(c, hg_arena_strdup(arena, sym));
                int name = k_addr_sym(c, cstr_data(lo, t->name));
                int ok = k_call(c, "hg_fast_run_test", -1,
                                (int[]){fn, name}, 2);
                int is_fail = k_bin(c, SSA_EQ, ok, k_const(c, 0));
                int cur = load_slot(c, fail_slot);
                store_slot(c, fail_slot, k_bin(c, SSA_ADD, cur, is_fail));
            }
            int passed = total;
            int fail = load_slot(c, fail_slot);
            int fmt = k_addr_sym(c, cstr_data(
                lo, "%d tests: %d passed, %d failed\n"));
            /* printf via runtime helper with word args */
            int passed_reg = k_bin(c, SSA_SUB, k_const(c, passed), fail);
            k_call(c, "hg_fast_printf3", -1,
                   (int[]){fmt, k_const(c, total), passed_reg,
                           load_slot(c, fail_slot)}, 4);
            int rc = k_bin(c, SSA_NE, load_slot(c, fail_slot),
                           k_const(c, 0));
            store_slot(c, c->ret_slot, rc);
        } else {
            HgNode *main_decl = hg_decl_lookup("main");
            if (!main_decl && opts->require_main) {
                unsupported(lo, mod, "缺少 main 函数");
            } else if (main_decl) {
                SigInfo sig; fn_sig(lo, main_decl, &sig);
                int r = k_call(c, fn_sym(lo, "main"), -1, NULL, 0);
                if (ty_is(sig.ret_ty, "Result")) {
                    int slot = alloc_slot(c);
                    store_slot(c, slot, r);
                    int tag = k_load(c, load_slot(c, slot), 0);
                    SsaBlock *okb = new_block(c), *badb = new_block(c),
                             *done = new_block(c);
                    k_jnz(c, tag, okb->id);
                    start_block(c, badb);
                    {
                        int err = k_load(c, load_slot(c, slot), 8);
                        char err_ty[256] = "?";
                        ty_arg(sig.ret_ty, 1, err_ty, sizeof err_ty);
                        int msg = display_value(
                            c, hg_arena_strdup(arena, err_ty), err, true);
                        int prefix = str_lit_box(c, "Error: ");
                        int joined = str_append(c, prefix, msg);
                        k_call(c, "hg_fast_eprintln", -1,
                               (int[]){joined}, 1);
                        k_call(c, "hg_fast_string_drop", -1,
                               (int[]){joined}, 1);
                        store_slot(c, c->ret_slot, k_const(c, 1));
                    }
                    k_jmp(c, done->id);
                    start_block(c, okb);
                    store_slot(c, c->ret_slot, k_const(c, 0));
                    k_jmp(c, done->id);
                    start_block(c, done);
                } else if (strcmp(sig.ret_ty, "i64") == 0 ||
                           strcmp(sig.ret_ty, "i32") == 0) {
                    store_slot(c, c->ret_slot, r);
                } else {
                    store_slot(c, c->ret_slot, k_const(c, 0));
                }
            }
        }
        end_fn(c);
    }

    /* process fn jobs (closures append more) */
    for (size_t i = 0; i < lo->pending_fns.len; i++) {
        FnJob *job = lo->pending_fns.items[i];
        if (job->closure_node) {
            gen_closure_fn(lo, job);
        } else if (job->synth_kind &&
                   strcmp(job->synth_kind, "static_init") == 0) {
            FnCtx *c = begin_fn(lo, job->sym, 0);
            HgNode *init = hg_node_kid(job->decl, job->decl->kids.len - 1);
            const char *ty = "?";
            for (size_t j = 0; j < job->decl->kids.len; j++) {
                HgNode *k = hg_node_kid(job->decl, j);
                if (k->kind == ND_TYPE) ty = node_type_str(lo, k);
            }
            Val v = own_val(c, lower_expr(c, init, ty));
            store_slot(c, c->ret_slot, v.reg);
            end_fn(c);
        } else if (job->synth_kind &&
                   strcmp(job->synth_kind, "test") == 0) {
            FnCtx *c = begin_fn(lo, job->sym, 0);
            HgNode *body = NULL;
            for (size_t j = 0; j < job->decl->kids.len; j++)
                if (hg_node_kid(job->decl, j)->kind == ND_BLOCK)
                    body = hg_node_kid(job->decl, j);
            if (body) {
                Val v = lower_block(c, body, "()");
                discard_val(c, v);
            }
            end_fn(c);
        } else {
            gen_user_fn(lo, job);
        }
    }
    /* synthetic helpers worklist */
    for (size_t i = 0; i < lo->synth_queue.len; i++) {
        char *job = lo->synth_queue.items[i];
        char *tab = strchr(job, '\t');
        *tab = 0;
        const char *kind = job, *ty = tab + 1;
        if (strcmp(kind, "fnwrap") == 0) gen_fnwrap(lo, ty);
        else gen_synth(lo, kind, ty);
        /* closures created inside synth/display may queue fn jobs */
        for (size_t j = 0; j < lo->pending_fns.len; j++) {
            FnJob *fj = lo->pending_fns.items[j];
            if (fj->closure_node && !fj->synth_kind) {
                fj->synth_kind = "done";
                gen_closure_fn(lo, fj);
            }
        }
    }

    if (lo->errors) return NULL;
    return lo->out;
}

/* ---------------- SSA dump ---------------- */

static const char *op_name(SsaOp op) {
    static const char *names[] = {
        "const","addr_sym","addr_slot","load","store",
        "load1","load2","load4","loads1","loads2","loads4",
        "store1","store2","store4",
        "add","sub","mul","div","mod","udiv","umod","neg","and","or",
        "xor","shl","shr","sar","eq","ne","slt","sle","sgt","sge",
        "ult","ule","ugt","uge","fadd","fsub","fmul","fdiv","fneg",
        "feq","fne","flt","fle","fgt","fge","itof","utof","ftoi",
        "ftou","f32tof64","f64tof32","call","jmp","jz","jnz","ret"
    };
    return names[op];
}
void hg_ssa_dump(SsaModule *m, FILE *out) {
    for (size_t i = 0; i < m->data.len; i++) {
        SsaData *d = m->data.items[i];
        fprintf(out, "data %s size=%zu%s relocs=%zu\n", d->name, d->size,
                d->writable ? " writable" : "", d->relocs.len);
    }
    for (size_t i = 0; i < m->fns.len; i++) {
        SsaFn *fn = m->fns.items[i];
        fprintf(out, "fn %s(params=%d slots=%d temps=%d):\n", fn->name,
                fn->nparams, fn->nslots, fn->ntemps);
        for (size_t b = 0; b < fn->blocks.len; b++) {
            SsaBlock *blk = fn->blocks.items[b];
            fprintf(out, "  bb%d:\n", blk->id);
            for (size_t j = 0; j < blk->instrs.len; j++) {
                SsaInstr *in = blk->instrs.items[j];
                fprintf(out, "    ");
                if (in->dst >= 0) fprintf(out, "%%t%d = ", in->dst);
                fprintf(out, "%s", op_name(in->op));
                if (in->sym) fprintf(out, " %s", in->sym);
                if (in->a >= 0) fprintf(out, " %%t%d", in->a);
                if (in->b >= 0) fprintf(out, " %%t%d", in->b);
                if (in->op == SSA_CONST || in->op == SSA_ADDR_SLOT ||
                    in->op == SSA_LOAD || in->op == SSA_STORE)
                    fprintf(out, " %lld", (long long)in->imm);
                for (int a = 0; a < in->nargs; a++)
                    fprintf(out, " %%t%d", in->args[a]);
                if (in->label >= 0) fprintf(out, " bb%d", in->label);
                if (in->label2 >= 0) fprintf(out, " else bb%d", in->label2);
                fprintf(out, "\n");
            }
        }
    }
}
