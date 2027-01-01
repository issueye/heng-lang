#include "ssa_emit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* aarch64 emitter (AAPCS64). Same development-backend strategy as
   x86-64: temps/slots in the frame, scratch x9/x10/x11/x12 + d0/d1.
   Reloc kinds: 0 = BL26 (call), 1 = ABS64, 2 = ADRP page,
   3 = ADD lo12 (addr_sym pair). Cross-link verified only on this
   machine (no qemu); see docs/FAST-BACKEND.md. */

typedef struct {
    EmitBlob *b;
    SsaFn *fn;
    size_t *block_off;
    int *block_id;
    int maxid;
    size_t *patch_off; int *patch_id; size_t npatch, patch_cap;
} E;

static void insn(E *e, uint32_t w) { emit_blob_u32(e->b, w); }
static int temp_word(E *e, int t) { return e->fn->nslots + t; }

/* mov Rd, imm64 (movz/movk) */
static void mov_imm(E *e, int rd, uint64_t v) {
    if (v == 0) { insn(e, 0xD2800000u | (uint32_t)rd); return; }
    int first = 1;
    for (int hw = 0; hw < 4; hw++) {
        uint32_t chunk = (uint32_t)(v >> (hw * 16)) & 0xffff;
        if (!chunk) continue;
        uint32_t base = first ? 0xD2800000u : 0xF2800000u;
        insn(e, base | ((uint32_t)hw << 21) | (chunk << 5) | (uint32_t)rd);
        first = 0;
    }
}
/* add/sub Rd, Rn, #imm */
static void add_imm(E *e, int rd, int rn, int64_t imm) {
    if (imm >= 0) {
        if (imm <= 0xfff) {
            insn(e, 0x91000000u | ((uint32_t)imm << 10) |
                 ((uint32_t)rn << 5) | (uint32_t)rd);
        } else if (imm <= 0xffffff && (imm & 0xfff) == 0) {
            insn(e, 0x91400000u | ((uint32_t)(imm >> 12) << 10) |
                 ((uint32_t)rn << 5) | (uint32_t)rd);
        } else {
            mov_imm(e, 12, (uint64_t)imm);
            insn(e, 0x8B000000u | (12u << 16) | ((uint32_t)rn << 5) |
                 (uint32_t)rd);
        }
    } else {
        int64_t m = -imm;
        if (m <= 0xfff) {
            insn(e, 0xD1000000u | ((uint32_t)m << 10) |
                 ((uint32_t)rn << 5) | (uint32_t)rd);
        } else if (m <= 0xffffff && (m & 0xfff) == 0) {
            insn(e, 0xD1400000u | ((uint32_t)(m >> 12) << 10) |
                 ((uint32_t)rn << 5) | (uint32_t)rd);
        } else {
            mov_imm(e, 12, (uint64_t)m);
            insn(e, 0xCB000000u | (12u << 16) | ((uint32_t)rn << 5) |
                 (uint32_t)rd);
        }
    }
}
/* frame word w at [x29 - 8*(w+1)] */
static void slot_addr(E *e, int rd, int w) {
    add_imm(e, rd, 29, -8LL * (w + 1));
}
static void load_word(E *e, int rd, int w) {
    int64_t off = -8LL * (w + 1);
    if (off >= -256 && off <= 255) {
        insn(e, 0xF8400000u | (((uint32_t)off & 0x1ff) << 12) |
             (29u << 5) | (uint32_t)rd); /* ldur */
    } else {
        slot_addr(e, 12, w);
        insn(e, 0xF9400000u | (12u << 5) | (uint32_t)rd); /* ldr [x12] */
    }
}
static void store_word(E *e, int w, int rs) {
    int64_t off = -8LL * (w + 1);
    if (off >= -256 && off <= 255) {
        insn(e, 0xF8000000u | (((uint32_t)off & 0x1ff) << 12) |
             (29u << 5) | (uint32_t)rs); /* stur */
    } else {
        slot_addr(e, 12, w);
        insn(e, 0xF9000000u | (12u << 5) | (uint32_t)rs); /* str [x12] */
    }
}
static void load_temp(E *e, int rd, int t) { load_word(e, rd, temp_word(e, t)); }
static void store_temp(E *e, int t, int rs) {
    if (t >= 0) store_word(e, temp_word(e, t), rs);
}
static void mov_reg(E *e, int rd, int rs) {
    insn(e, 0xAA0003E0u | ((uint32_t)rs << 16) | (uint32_t)rd);
}
static void patch_branch(E *e, int block_id) {
    if (e->npatch == e->patch_cap) {
        e->patch_cap = e->patch_cap ? e->patch_cap * 2 : 32;
        e->patch_off = realloc(e->patch_off, e->patch_cap * sizeof(size_t));
        e->patch_id = realloc(e->patch_id, e->patch_cap * sizeof(int));
    }
    e->patch_off[e->npatch] = e->b->len;
    e->patch_id[e->npatch] = block_id;
    e->npatch++;
}

static void emit_call(E *e, SsaInstr *in) {
    int float_mask = (int)(in->imm & 0xffff);
    int float_ret = (int)((in->imm >> 16) & 1);
    int nint = 0, nfloat = 0, nstack = 0;
    int where[64]; /* 0..7 x reg, 16+i d reg, 32+i stack idx */
    for (int i = 0; i < in->nargs && i < 64; i++) {
        if (float_mask & (1 << i)) {
            if (nfloat < 8) where[i] = 16 + nfloat++;
            else where[i] = 32 + nstack++;
        } else {
            if (nint < 8) where[i] = nint++;
            else where[i] = 32 + nstack++;
        }
    }
    int stack_bytes = ((nstack * 8) + 15) & ~15;
    if (stack_bytes) add_imm(e, 31, 31, -stack_bytes); /* sub sp */
    for (int i = 0; i < in->nargs && i < 64; i++) {
        if (where[i] >= 32) {
            load_temp(e, 9, in->args[i]);
            int off = (where[i] - 32) * 8;
            insn(e, 0xF9000000u | ((uint32_t)(off / 8) << 10) |
                 (31u << 5) | 9u); /* str x9, [sp, #off] */
        }
    }
    if (!in->sym && in->a >= 0) load_temp(e, 11, in->a);
    for (int i = 0; i < in->nargs && i < 64; i++) {
        if (where[i] < 8) {
            load_temp(e, where[i], in->args[i]);
        } else if (where[i] >= 16 && where[i] < 32) {
            int d = where[i] - 16;
            load_temp(e, 9, in->args[i]);
            insn(e, 0x9E670000u | (9u << 5) | (uint32_t)d); /* fmov d,x9 */
        }
    }
    if (in->sym) {
        emit_blob_reloc(e->b, e->b->len, 0, in->sym, 0);
        insn(e, 0x94000000u); /* bl */
    } else {
        insn(e, 0xD63F0160u); /* blr x11 */
    }
    if (stack_bytes) add_imm(e, 31, 31, stack_bytes);
    if (float_ret)
        insn(e, 0x9E660009u); /* fmov x9, d0 */
    else
        mov_reg(e, 9, 0);
    store_temp(e, in->dst, 9);
}

static void emit_instr(E *e, SsaInstr *in) {
    switch (in->op) {
    case SSA_CONST:
        mov_imm(e, 9, (uint64_t)in->imm);
        store_temp(e, in->dst, 9);
        break;
    case SSA_ADDR_SYM:
        emit_blob_reloc(e->b, e->b->len, 2, in->sym, 0);
        insn(e, 0x90000009u); /* adrp x9 */
        emit_blob_reloc(e->b, e->b->len, 3, in->sym, 0);
        insn(e, 0x91000129u); /* add x9, x9, #lo12 */
        store_temp(e, in->dst, 9);
        break;
    case SSA_ADDR_SLOT:
        slot_addr(e, 9, (int)in->imm);
        store_temp(e, in->dst, 9);
        break;
    case SSA_LOAD: case SSA_LOAD1: case SSA_LOAD2: case SSA_LOAD4:
    case SSA_LOADS1: case SSA_LOADS2: case SSA_LOADS4: {
        load_temp(e, 10, in->a);
        int64_t off = in->imm;
        int sz = in->op == SSA_LOAD ? 8
               : (in->op == SSA_LOAD1 || in->op == SSA_LOADS1) ? 1
               : (in->op == SSA_LOAD2 || in->op == SSA_LOADS2) ? 2 : 4;
        bool sign = in->op >= SSA_LOADS1 && in->op <= SSA_LOADS4;
        uint32_t scaled = in->op == SSA_LOAD ? 0xF9400000u
            : sign ? (sz == 1 ? 0x39800000u : sz == 2 ? 0x79800000u
                                                  : 0xB9800000u)
                   : (sz == 1 ? 0x39400000u : sz == 2 ? 0x79400000u
                                                  : 0xB9400000u);
        uint32_t unscaled = in->op == SSA_LOAD ? 0xF8400000u
            : sign ? (sz == 1 ? 0x38800000u : sz == 2 ? 0x78800000u
                                                  : 0xB8800000u)
                   : (sz == 1 ? 0x38400000u : sz == 2 ? 0x78400000u
                                                  : 0xB8400000u);
        if (off >= 0 && off % sz == 0 && off / sz <= 0xfff) {
            insn(e, scaled | ((uint32_t)(off / sz) << 10) | (10u << 5) | 9u);
        } else if (off >= -256 && off <= 255) {
            insn(e, unscaled | (((uint32_t)off & 0x1ff) << 12) |
                 (10u << 5) | 9u);
        } else {
            add_imm(e, 12, 10, off);
            insn(e, scaled | (12u << 5) | 9u);
        }
        store_temp(e, in->dst, 9);
        break;
    }
    case SSA_STORE: case SSA_STORE1: case SSA_STORE2: case SSA_STORE4: {
        load_temp(e, 9, in->b);
        load_temp(e, 10, in->a);
        int64_t off = in->imm;
        int sz = in->op == SSA_STORE ? 8 : in->op == SSA_STORE1 ? 1
               : in->op == SSA_STORE2 ? 2 : 4;
        uint32_t scaled = sz == 8 ? 0xF9000000u : sz == 1 ? 0x39000000u
                        : sz == 2 ? 0x79000000u : 0xB9000000u;
        uint32_t unscaled = sz == 8 ? 0xF8000000u : sz == 1 ? 0x38000000u
                          : sz == 2 ? 0x78000000u : 0xB8000000u;
        if (off >= 0 && off % sz == 0 && off / sz <= 0xfff) {
            insn(e, scaled | ((uint32_t)(off / sz) << 10) | (10u << 5) | 9u);
        } else if (off >= -256 && off <= 255) {
            insn(e, unscaled | (((uint32_t)off & 0x1ff) << 12) |
                 (10u << 5) | 9u);
        } else {
            add_imm(e, 12, 10, off);
            insn(e, scaled | (12u << 5) | 9u);
        }
        break;
    }
    case SSA_ADD: case SSA_SUB: case SSA_AND: case SSA_OR: case SSA_XOR:
    case SSA_MUL: case SSA_SHL: case SSA_SHR: case SSA_SAR: {
        load_temp(e, 9, in->a);
        load_temp(e, 10, in->b);
        uint32_t base = in->op == SSA_ADD ? 0x8B000000u
            : in->op == SSA_SUB ? 0xCB000000u
            : in->op == SSA_AND ? 0x8A000000u
            : in->op == SSA_OR ? 0xAA000000u
            : in->op == SSA_XOR ? 0xCA000000u
            : in->op == SSA_MUL ? 0x9B007C00u
            : in->op == SSA_SHL ? 0x9AC02000u
            : in->op == SSA_SHR ? 0x9AC02400u : 0x9AC02800u;
        insn(e, base | (10u << 16) | (9u << 5) | 9u);
        store_temp(e, in->dst, 9);
        break;
    }
    case SSA_DIV: case SSA_MOD: case SSA_UDIV: case SSA_UMOD: {
        load_temp(e, 9, in->a);
        load_temp(e, 10, in->b);
        uint32_t base = (in->op == SSA_DIV || in->op == SSA_MOD)
                      ? 0x9AC00C00u : 0x9AC00800u;
        if (in->op == SSA_DIV || in->op == SSA_UDIV) {
            insn(e, base | (10u << 16) | (9u << 5) | 9u);
        } else {
            insn(e, base | (10u << 16) | (9u << 5) | 11u); /* q */
            insn(e, 0x9B008000u | (10u << 16) | (9u << 10) | (11u << 5) | 9u);
        }
        store_temp(e, in->dst, 9);
        break;
    }
    case SSA_NEG:
        load_temp(e, 9, in->a);
        insn(e, 0xCB0903E9u); /* neg x9, x9 */
        store_temp(e, in->dst, 9);
        break;
    case SSA_EQ: case SSA_NE: case SSA_SLT: case SSA_SLE: case SSA_SGT:
    case SSA_SGE: case SSA_ULT: case SSA_ULE: case SSA_UGT: case SSA_UGE: {
        load_temp(e, 9, in->a);
        load_temp(e, 10, in->b);
        insn(e, 0xEB00001Fu | (10u << 16) | (9u << 5)); /* cmp x9, x10 */
        uint32_t cond = in->op == SSA_EQ ? 0 : in->op == SSA_NE ? 1
            : in->op == SSA_SLT ? 11 : in->op == SSA_SLE ? 13
            : in->op == SSA_SGT ? 12 : in->op == SSA_SGE ? 10
            : in->op == SSA_ULT ? 3 : in->op == SSA_ULE ? 9
            : in->op == SSA_UGT ? 8 : 2;
        insn(e, 0x9A9F07E0u | ((cond ^ 1) << 12) | 9u); /* cset x9 */
        store_temp(e, in->dst, 9);
        break;
    }
    case SSA_FADD: case SSA_FSUB: case SSA_FMUL: case SSA_FDIV:
    case SSA_FEQ: case SSA_FNE: case SSA_FLT: case SSA_FLE:
    case SSA_FGT: case SSA_FGE: {
        load_temp(e, 9, in->a);
        load_temp(e, 10, in->b);
        insn(e, 0x9E670120u); /* fmov d0, x9 */
        insn(e, 0x9E670140u); /* fmov d1, x10 */
        if (in->op <= SSA_FDIV) {
            uint32_t base = in->op == SSA_FADD ? 0x1E602800u
                : in->op == SSA_FSUB ? 0x1E603800u
                : in->op == SSA_FMUL ? 0x1E600800u : 0x1E601800u;
            insn(e, base | (1u << 16)); /* d0 op d1 -> d0 */
            insn(e, 0x9E660009u);       /* fmov x9, d0 */
        } else {
            insn(e, 0x1E612000u); /* fcmp d0, d1 */
            /* fcmp flags: eq Z, lt N, gt C&~Z, unordered C&V */
            uint32_t cond = in->op == SSA_FEQ ? 0 : in->op == SSA_FNE ? 1
                : in->op == SSA_FLT ? 4 : in->op == SSA_FLE ? 9
                : in->op == SSA_FGT ? 12 : 2;
            insn(e, 0x9A9F07E0u | ((cond ^ 1) << 12) | 9u);
            if (in->op == SSA_FGT || in->op == SSA_FGE) {
                insn(e, 0x9A9F07E0u | ((6u ^ 1) << 12) | 10u); /* cset x10, vc */
                insn(e, 0x8A000000u | (10u << 16) | (9u << 5) | 9u);
            }
        }
        store_temp(e, in->dst, 9);
        break;
    }
    case SSA_FNEG:
        load_temp(e, 9, in->a);
        mov_imm(e, 10, 0x8000000000000000ULL);
        insn(e, 0xCA000000u | (10u << 16) | (9u << 5) | 9u);
        store_temp(e, in->dst, 9);
        break;
    case SSA_ITOF: case SSA_UTOF:
        load_temp(e, 9, in->a);
        insn(e, in->op == SSA_ITOF ? 0x9E620120u : 0x9E630120u);
        insn(e, 0x9E660009u);
        store_temp(e, in->dst, 9);
        break;
    case SSA_FTOI: case SSA_FTOU:
        load_temp(e, 9, in->a);
        insn(e, 0x9E670120u);
        insn(e, in->op == SSA_FTOI ? 0x9E780009u : 0x9E790009u);
        store_temp(e, in->dst, 9);
        break;
    case SSA_F32TOF64:
        load_temp(e, 9, in->a);
        insn(e, 0x1E270120u); /* fmov s0, w9 */
        insn(e, 0x1E22C000u); /* fcvt d0, s0 */
        insn(e, 0x9E660009u);
        store_temp(e, in->dst, 9);
        break;
    case SSA_F64TOF32:
        load_temp(e, 9, in->a);
        insn(e, 0x9E670120u);
        insn(e, 0x1E624000u); /* fcvt s0, d0 */
        insn(e, 0x1E260009u); /* fmov w9, s0 */
        store_temp(e, in->dst, 9);
        break;
    case SSA_CALL:
        emit_call(e, in);
        break;
    case SSA_JMP:
        patch_branch(e, in->label);
        insn(e, 0x14000000u); /* b */
        break;
    case SSA_JZ: case SSA_JNZ:
        load_temp(e, 9, in->a);
        patch_branch(e, in->label);
        insn(e, (in->op == SSA_JZ ? 0xB4000000u : 0xB5000000u) | 9u);
        if (in->label2 >= 0) {
            patch_branch(e, in->label2);
            insn(e, 0x14000000u);
        }
        break;
    case SSA_RET:
        if (in->a >= 0) load_temp(e, 0, in->a);
        else mov_imm(e, 0, 0);
        mov_reg(e, 31, 29);                    /* mov sp, x29 */
        insn(e, 0xA8C17BFDu);                  /* ldp x29,x30,[sp],#16 */
        insn(e, 0xD65F03C0u);                  /* ret */
        break;
    }
}

int hg_ssa_emit_arm64(SsaFn *fn, EmitBlob *out) {
    E e = {0};
    e.b = out; e.fn = fn;
    int maxid = -1;
    for (size_t i = 0; i < fn->blocks.len; i++) {
        SsaBlock *blk = fn->blocks.items[i];
        if (blk->id > maxid) maxid = blk->id;
    }
    e.maxid = maxid;
    e.block_off = calloc((size_t)(maxid + 1), sizeof(size_t));
    e.block_id = calloc((size_t)(maxid + 1), sizeof(int));
    for (int i = 0; i <= maxid; i++) e.block_id[i] = -1;
    for (size_t i = 0; i < fn->blocks.len; i++) {
        SsaBlock *blk = fn->blocks.items[i];
        e.block_id[blk->id] = (int)i;
    }
    insn(&e, 0xA9BF7BFDu); /* stp x29, x30, [sp, #-16]! */
    insn(&e, 0x910003FDu); /* mov x29, sp */
    int frame_bytes = (((fn->nslots + fn->ntemps) * 8) + 15) & ~15;
    if (frame_bytes) add_imm(&e, 31, 31, -frame_bytes);
    for (int i = 0; i < fn->nparams; i++) {
        if (i < 8) {
            store_word(&e, i, i);
        } else {
            int off = 16 + (i - 8) * 8;
            if (off / 8 <= 0xfff)
                insn(&e, 0xF9400000u | ((uint32_t)(off / 8) << 10) |
                     (29u << 5) | 9u); /* ldr x9, [x29, #off] */
            else {
                add_imm(&e, 12, 29, off);
                insn(&e, 0xF9400000u | (12u << 5) | 9u);
            }
            store_word(&e, i, 9);
        }
    }
    for (size_t i = 0; i < fn->blocks.len; i++) {
        SsaBlock *blk = fn->blocks.items[i];
        e.block_off[blk->id] = out->len;
        for (size_t j = 0; j < blk->instrs.len; j++)
            emit_instr(&e, blk->instrs.items[j]);
    }
    for (size_t i = 0; i < e.npatch; i++) {
        int id = e.patch_id[i];
        size_t target = (id >= 0 && id <= maxid && e.block_id[id] >= 0)
                      ? e.block_off[id] : out->len;
        int64_t rel = (int64_t)target - (int64_t)e.patch_off[i];
        uint32_t w;
        memcpy(&w, out->bytes + e.patch_off[i], 4);
        if ((w & 0x7E000000u) == 0x34000000u) {
            w = (w & 0xFF00001Fu) |
                (((uint32_t)(rel >> 2) & 0x7ffff) << 5); /* cbz/cbnz */
        } else {
            w = (w & 0xFC000000u) | ((uint32_t)(rel >> 2) & 0x3ffffff);
        }
        memcpy(out->bytes + e.patch_off[i], &w, 4);
    }
    free(e.block_off); free(e.block_id);
    free(e.patch_off); free(e.patch_id);
    return 0;
}

/* ---- linker helpers ---- */

static void put32(uint8_t *p, uint32_t w) { memcpy(p, &w, 4); }
static uint32_t get32(const uint8_t *p) {
    uint32_t w; memcpy(&w, p, 4); return w;
}

void hg_arm64_start_blobs(EmitBlob *start, EmitBlob *wrap) {
    /* _start: x0 = rtld_fini, sp -> argc, argv... */
    static const uint32_t start_code[] = {
        0xAA0003E5u, /* mov x5, x0        (rtld_fini) */
        0xF94003E1u, /* ldr x1, [sp]      (argc) */
        0x910023E2u, /* add x2, sp, #8    (argv) */
        0xAA1F03E3u, /* mov x3, xzr       (init) */
        0xAA1F03E4u, /* mov x4, xzr       (fini) */
        0x910003E6u, /* mov x6, sp        (stack_end) */
        0xD280001Du, /* mov x29, #0 */
        0xD280001Eu, /* mov x30, #0 */
        0x910003E9u, /* mov x9, sp */
        0x927CED29u, /* and x9, x9, #-16 */
        0x9100013Fu, /* mov sp, x9 */
    };
    for (size_t i = 0; i < sizeof start_code / 4; i++)
        emit_blob_u32(start, start_code[i]);
    emit_blob_reloc(start, start->len, 2, "__heng_main_wrap", 0);
    emit_blob_u32(start, 0x90000000u); /* adrp x0, wrap */
    emit_blob_reloc(start, start->len, 3, "__heng_main_wrap", 0);
    emit_blob_u32(start, 0x91000000u); /* add x0, x0, #lo12 */
    emit_blob_reloc(start, start->len, 0, "__libc_start_main", 0);
    emit_blob_u32(start, 0x94000000u); /* bl __libc_start_main */
    emit_blob_u32(start, 0xD4200000u); /* brk #0 */

    /* wrap(argc, argv): run init_array, then hg_fast_entry */
    static const uint32_t wrap_head[] = {
        0xA9BD7BFDu, /* stp x29, x30, [sp, #-48]! */
        0x910003FDu, /* mov x29, sp */
        0xA90153F3u, /* stp x19, x20, [sp, #16] */
        0xA9025BF5u, /* stp x21, x22, [sp, #32] */
        0xAA0003F3u, /* mov x19, x0 */
        0xAA0103F4u, /* mov x20, x1 */
    };
    for (size_t i = 0; i < sizeof wrap_head / 4; i++)
        emit_blob_u32(wrap, wrap_head[i]);
    emit_blob_reloc(wrap, wrap->len, 2, "__init_array_start", 0);
    emit_blob_u32(wrap, 0x90000015u); /* adrp x21 */
    emit_blob_reloc(wrap, wrap->len, 3, "__init_array_start", 0);
    emit_blob_u32(wrap, 0x910002B5u); /* add x21, x21, #lo12 */
    emit_blob_reloc(wrap, wrap->len, 2, "__init_array_end", 0);
    emit_blob_u32(wrap, 0x90000016u); /* adrp x22 */
    emit_blob_reloc(wrap, wrap->len, 3, "__init_array_end", 0);
    emit_blob_u32(wrap, 0x910002D6u); /* add x22, x22, #lo12 */
    size_t loop = wrap->len;
    emit_blob_u32(wrap, 0xEB1602BFu); /* cmp x21, x22 */
    size_t bhs_off = wrap->len;
    emit_blob_u32(wrap, 0x54000002u); /* b.hs done (patched) */
    emit_blob_u32(wrap, 0xF84086A8u); /* ldr x8, [x21], #8 */
    emit_blob_u32(wrap, 0xD63F0100u); /* blr x8 */
    {
        int64_t rel = (int64_t)loop - (int64_t)wrap->len;
        emit_blob_u32(wrap, 0x14000000u |
                      ((uint32_t)(rel >> 2) & 0x3ffffff));
    }
    {
        int64_t rel = (int64_t)wrap->len - (int64_t)bhs_off;
        uint32_t w = 0x54000002u |
                     (((uint32_t)(rel >> 2) & 0x7ffff) << 5);
        memcpy(wrap->bytes + bhs_off, &w, 4);
    }
    static const uint32_t wrap_tail[] = {
        0xAA1303E0u, /* mov x0, x19 */
        0xAA1403E1u, /* mov x1, x20 */
    };
    for (size_t i = 0; i < sizeof wrap_tail / 4; i++)
        emit_blob_u32(wrap, wrap_tail[i]);
    emit_blob_reloc(wrap, wrap->len, 0, "hg_fast_entry", 0);
    emit_blob_u32(wrap, 0x94000000u); /* bl hg_fast_entry */
    static const uint32_t wrap_end[] = {
        0xA9425BF5u, /* ldp x21, x22, [sp, #32] */
        0xA94153F3u, /* ldp x19, x20, [sp, #16] */
        0xA8C37BFDu, /* ldp x29, x30, [sp], #48 */
        0xD65F03C0u, /* ret */
    };
    for (size_t i = 0; i < sizeof wrap_end / 4; i++)
        emit_blob_u32(wrap, wrap_end[i]);
}

void hg_arm64_plt_stub(uint8_t *stub, uint64_t plt_addr, uint64_t got_addr) {
    int64_t page = (int64_t)(got_addr & ~0xfffULL) -
                   (int64_t)(plt_addr & ~0xfffULL);
    uint32_t imm = (uint32_t)(page >> 12) & 0x1fffff;
    uint32_t adrp = 0x90000010u | ((imm & 3) << 29) |
                    (((imm >> 2) & 0x7ffff) << 5); /* adrp x16 */
    uint32_t ldr = 0xF9400000u |
                   ((uint32_t)((got_addr & 0xfff) / 8) << 10) |
                   (16u << 5) | 17u;               /* ldr x17, [x16, #lo] */
    put32(stub, adrp);
    put32(stub + 4, ldr);
    put32(stub + 8, 0xD61F0220u); /* br x17 */
    put32(stub + 12, 0xD503201Fu); /* nop */
}

/* R_AARCH64_* subset from clang -fPIC local-exec runtime objects
   plus our SSA reloc kinds (mapped by the linker). */
int hg_arm64_apply_reloc(uint32_t type, uint8_t *loc, uint64_t P, uint64_t S,
                         int64_t A, int is_dyn, uint64_t plt_addr,
                         uint64_t got_addr, int dyn_index,
                         EmitDynReloc *dynrels, size_t *ndynrel,
                         uint64_t tls_off, uint64_t tls_memsz,
                         const char *sym_name) {
    (void)tls_memsz;
    uint32_t w = get32(loc);
    switch (type) {
    case 0: /* NONE */
        return 0;
    case 0x10000: /* SSA BL26 */
    case 282:     /* JUMP26 */
    case 283: {   /* CALL26 */
        uint64_t T = is_dyn ? plt_addr : S;
        int64_t rel = (int64_t)T + A - (int64_t)P;
        if (rel < -(1LL << 27) || rel >= (1LL << 27)) return 1;
        w = (w & 0xFC000000u) | ((uint32_t)(rel >> 2) & 0x3ffffff);
        put32(loc, w);
        return 0;
    }
    case 0x10002: /* SSA ADRP */
    case 275: {   /* ADR_PREL_PG_HI21 */
        int64_t page = (int64_t)((S + (uint64_t)A) & ~0xfffULL) -
                       (int64_t)(P & ~0xfffULL);
        uint32_t imm = (uint32_t)(page >> 12) & 0x1fffff;
        w = (w & 0x9F00001Fu) | ((imm & 3) << 29) |
            (((imm >> 2) & 0x7ffff) << 5);
        put32(loc, w);
        return 0;
    }
    case 0x10003: /* SSA ADD lo12 */
    case 277: {   /* ADD_ABS_LO12_NC */
        uint32_t lo = (uint32_t)((S + (uint64_t)A) & 0xfff);
        w = (w & 0xFFC003FFu) | (lo << 10);
        put32(loc, w);
        return 0;
    }
    case 278:   /* LDST8_ABS_LO12_NC */
    case 285:   /* LDST32_ABS_LO12_NC */
    case 286:   /* LDST64_ABS_LO12_NC */
    case 299: { /* LDST128_ABS_LO12_NC */
        int scale = type == 278 ? 1 : type == 285 ? 4
                  : type == 286 ? 8 : 16;
        uint32_t lo = (uint32_t)(((S + (uint64_t)A) & 0xfff) / scale);
        w = (w & 0xFFC003FFu) | (lo << 10);
        put32(loc, w);
        return 0;
    }
    case 311: { /* ADR_GOT_PAGE */
        int64_t page = (int64_t)(got_addr & ~0xfffULL) -
                       (int64_t)(P & ~0xfffULL);
        uint32_t imm = (uint32_t)(page >> 12) & 0x1fffff;
        w = (w & 0x9F00001Fu) | ((imm & 3) << 29) |
            (((imm >> 2) & 0x7ffff) << 5);
        put32(loc, w);
        return 0;
    }
    case 312: { /* LD64_GOT_LO12_NC */
        uint32_t lo = (uint32_t)((got_addr & 0xfff) / 8);
        w = (w & 0xFFC003FFu) | (lo << 10);
        put32(loc, w);
        return 0;
    }
    case 0x10001: /* SSA ABS64 */
    case 257: {   /* ABS64 */
        uint64_t v = S + (uint64_t)A;
        if (is_dyn) {
            memcpy(loc, &A, 8);
            dynrels[(*ndynrel)++] = (EmitDynReloc){
                P, ((uint64_t)(uint32_t)dyn_index << 32) | 257, A };
        } else {
            memcpy(loc, &v, 8);
            dynrels[(*ndynrel)++] = (EmitDynReloc){ P, 1027, (int64_t)v };
        }
        return 0;
    }
    case 549:   /* TLSLE_ADD_TPREL_HI12 */
    case 551: { /* TLSLE_ADD_TPREL_LO12_NC */
        /* variant I: TP + 16 (TCB) + segment offset; assumes
           PT_TLS alignment <= 16 (runtime TLS is 8-aligned) */
        int64_t tprel = 16 + (int64_t)(S - tls_off) + A;
        uint32_t imm = type == 549
            ? (uint32_t)((tprel >> 12) & 0xfff)
            : (uint32_t)(tprel & 0xfff);
        w = (w & 0xFFC003FFu) | (imm << 10);
        put32(loc, w);
        return 0;
    }
    default:
        fprintf(stderr, "heng: 未支持的 aarch64 重定位类型 %u（%s）\n",
                type, sym_name);
        return 1;
    }
}
