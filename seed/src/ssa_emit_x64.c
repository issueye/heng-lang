#include "ssa_emit.h"
#include <stdlib.h>
#include <string.h>

/* x86-64 emitter (SysV). Development-backend strategy: every SSA temp
   and frame slot lives in the stack frame; instructions use scratch
   registers rax/rcx/rdx/r10/r11 + xmm0/xmm1. Correctness and compile
   speed over code quality (docs/FAST-BACKEND.md §3/§6). */

void emit_blob_init(EmitBlob *b) { memset(b, 0, sizeof *b); }
void emit_blob_free(EmitBlob *b) {
    free(b->bytes); free(b->relocs); memset(b, 0, sizeof *b);
}
void emit_blob_put(EmitBlob *b, const void *p, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + n) nc *= 2;
        b->bytes = realloc(b->bytes, nc);
        b->cap = nc;
    }
    memcpy(b->bytes + b->len, p, n);
    b->len += n;
}
void emit_blob_u8(EmitBlob *b, uint8_t v) { emit_blob_put(b, &v, 1); }
void emit_blob_u32(EmitBlob *b, uint32_t v) { emit_blob_put(b, &v, 4); }
void emit_blob_u64(EmitBlob *b, uint64_t v) { emit_blob_put(b, &v, 8); }
void emit_blob_reloc(EmitBlob *b, size_t off, int kind, const char *sym,
                     int64_t addend) {
    if (b->nrelocs == b->reloc_cap) {
        b->reloc_cap = b->reloc_cap ? b->reloc_cap * 2 : 16;
        b->relocs = realloc(b->relocs, b->reloc_cap * sizeof *b->relocs);
    }
    b->relocs[b->nrelocs++] = (EmitReloc){ off, kind, sym, addend };
}

uint64_t hg_ssa_fn_hash(SsaFn *fn, int target) {
    /* FNV-1a over the canonical SSA shape; symbol names included so a
       renamed callee invalidates. Backend version bump: change seed. */
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)(target + 1) * 1099511628211ULL;
    h ^= 0x4d3362ULL; /* M3-b emitter v1 */
    h *= 1099511628211ULL;
#define MIX(v) do { h ^= (uint64_t)(v); h *= 1099511628211ULL; } while (0)
#define MIXS(s) do { const char *_s = (s); if (_s) while (*_s) MIX((uint8_t)*_s++); MIX(0xff); } while (0)
    MIXS(fn->name); MIX(fn->nparams); MIX(fn->nslots); MIX(fn->ntemps);
    for (size_t i = 0; i < fn->blocks.len; i++) {
        SsaBlock *blk = fn->blocks.items[i];
        MIX(blk->id);
        for (size_t j = 0; j < blk->instrs.len; j++) {
            SsaInstr *in = blk->instrs.items[j];
            MIX(in->op); MIX(in->dst + 2); MIX(in->a + 2); MIX(in->b + 2);
            MIX((uint64_t)in->imm); MIXS(in->sym);
            MIX(in->nargs);
            for (int a = 0; a < in->nargs; a++) MIX(in->args[a] + 2);
            MIX(in->label + 2); MIX(in->label2 + 2);
        }
    }
#undef MIX
#undef MIXS
    return h;
}

/* register numbers */
enum { RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7,
       R8=8, R9=9, R10=10, R11=11 };

typedef struct {
    EmitBlob *b;
    SsaFn *fn;
    int frame_words;     /* slots + temps */
    size_t *block_off;   /* by block index in fn->blocks */
    int *block_id;       /* id -> index, size maxid+1 */
    int maxid;
    /* pending branch patches: offset of rel32, target block id */
    size_t *patch_off; int *patch_id; size_t npatch, patch_cap;
} E;

static void u8(E *e, uint8_t v) { emit_blob_u8(e->b, v); }
static void bytes(E *e, const uint8_t *p, size_t n) { emit_blob_put(e->b, p, n); }
static void u32(E *e, uint32_t v) { emit_blob_u32(e->b, v); }

/* frame offset of slot/temp word index w: [rbp - 8*(w+1)] */
static int32_t word_disp(int w) { return -8 * (w + 1); }
static int temp_word(E *e, int t) { return e->fn->nslots + t; }

/* mov reg, [rbp+disp] */
static void load_word(E *e, int reg, int w) {
    u8(e, 0x48 | (((reg >> 3) & 1) << 2)); /* REX.W+R */
    u8(e, 0x8B);
    u8(e, 0x85 | ((reg & 7) << 3));
    u32(e, (uint32_t)word_disp(w));
}
/* mov [rbp+disp], reg */
static void store_word(E *e, int w, int reg) {
    u8(e, 0x48 | (((reg >> 3) & 1) << 2)); /* REX.W+R */
    u8(e, 0x89);
    u8(e, 0x85 | ((reg & 7) << 3));
    u32(e, (uint32_t)word_disp(w));
}
static void load_temp(E *e, int reg, int t) { load_word(e, reg, temp_word(e, t)); }
static void store_temp(E *e, int t, int reg) {
    if (t >= 0) store_word(e, temp_word(e, t), reg);
}
/* mov reg, imm64 */
static void mov_imm(E *e, int reg, int64_t v) {
    if (v >= 0 && v <= 0x7fffffffLL) {
        if (reg >= 8) u8(e, 0x41);
        u8(e, 0xB8 | (reg & 7));
        u32(e, (uint32_t)v);
    } else if (v >= -0x80000000LL && v < 0) {
        u8(e, 0x48 | ((reg >> 3) & 1));
        u8(e, 0xC7);
        u8(e, 0xC0 | (reg & 7));
        u32(e, (uint32_t)(int32_t)v);
    } else {
        u8(e, 0x48 | ((reg >> 3) & 1));
        u8(e, 0xB8 | (reg & 7));
        emit_blob_u64(e->b, (uint64_t)v);
    }
}
/* ALU reg,reg : op is /r opcode (01 add, 29 sub, 21 and, 09 or, 31 xor,
   39 cmp, 85 test) computing dst OP src */
static void alu_rr(E *e, uint8_t op, int dst, int src) {
    u8(e, 0x48 | (((src >> 3) & 1) << 2) | ((dst >> 3) & 1));
    u8(e, op);
    u8(e, 0xC0 | ((src & 7) << 3) | (dst & 7));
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
    u32(e, 0);
}
static void jmp_block(E *e, int id) { u8(e, 0xE9); patch_branch(e, id); }
static void jcc_block(E *e, uint8_t cc, int id) {
    u8(e, 0x0F); u8(e, 0x80 | cc); patch_branch(e, id);
}

/* local forward-jump helpers (rel32 patched by caller) */
static size_t jcc_fwd(E *e, uint8_t cc) {
    u8(e, 0x0F); u8(e, 0x80 | cc);
    size_t off = e->b->len; u32(e, 0); return off;
}
static size_t jmp_fwd(E *e) { u8(e, 0xE9); size_t off = e->b->len; u32(e, 0); return off; }
static void patch_fwd(E *e, size_t off) {
    int32_t rel = (int32_t)(e->b->len - (off + 4));
    memcpy(e->b->bytes + off, &rel, 4);
}

static const int arg_regs[6] = { RDI, RSI, RDX, RCX, R8, R9 };

static void emit_call(E *e, SsaInstr *in) {
    int float_mask = (int)(in->imm & 0xffff);
    int float_ret = (int)((in->imm >> 16) & 1);
    /* classify args */
    int nint = 0, nfloat = 0, nstack = 0;
    int where[64]; /* 0..5 int reg idx, 16+i xmm, 32+i stack idx */
    for (int i = 0; i < in->nargs && i < 64; i++) {
        if (float_mask & (1 << i)) {
            if (nfloat < 8) where[i] = 16 + nfloat++;
            else where[i] = 32 + nstack++;
        } else {
            if (nint < 6) where[i] = nint++;
            else where[i] = 32 + nstack++;
        }
    }
    int stack_bytes = ((nstack * 8) + 15) & ~15;
    if (stack_bytes) {
        /* sub rsp, stack_bytes */
        u8(e, 0x48); u8(e, 0x81); u8(e, 0xEC); u32(e, (uint32_t)stack_bytes);
    }
    /* stack args first (sources are frame temps) */
    for (int i = 0; i < in->nargs && i < 64; i++) {
        if (where[i] >= 32) {
            load_temp(e, RAX, in->args[i]);
            /* mov [rsp + off], rax */
            int off = (where[i] - 32) * 8;
            u8(e, 0x48); u8(e, 0x89); u8(e, 0x84); u8(e, 0x24);
            u32(e, (uint32_t)off);
        }
    }
    if (!in->sym && in->a >= 0) load_temp(e, R10, in->a);
    for (int i = 0; i < in->nargs && i < 64; i++) {
        if (where[i] < 6) {
            load_temp(e, arg_regs[where[i]], in->args[i]);
        } else if (where[i] >= 16 && where[i] < 32) {
            /* movsd xmmN, [rbp+disp] */
            int xmm = where[i] - 16;
            u8(e, 0xF2);
            if (xmm >= 8) u8(e, 0x44);
            u8(e, 0x0F); u8(e, 0x10);
            u8(e, 0x85 | ((xmm & 7) << 3));
            u32(e, (uint32_t)word_disp(temp_word(e, in->args[i])));
        }
    }
    /* al = vector reg count (variadic-safe) */
    u8(e, 0xB0); u8(e, (uint8_t)nfloat);
    if (in->sym) {
        u8(e, 0xE8);
        emit_blob_reloc(e->b, e->b->len, 0, in->sym, -4);
        u32(e, 0);
    } else {
        /* call r10 */
        u8(e, 0x41); u8(e, 0xFF); u8(e, 0xD2);
    }
    if (stack_bytes) {
        u8(e, 0x48); u8(e, 0x81); u8(e, 0xC4); u32(e, (uint32_t)stack_bytes);
    }
    if (float_ret) {
        /* movq rax, xmm0 */
        static const uint8_t seq[] = {0x66,0x48,0x0F,0x7E,0xC0};
        bytes(e, seq, sizeof seq);
    }
    store_temp(e, in->dst, RAX);
}

static void emit_instr(E *e, SsaInstr *in) {
    switch (in->op) {
    case SSA_CONST:
        mov_imm(e, RAX, in->imm);
        store_temp(e, in->dst, RAX);
        break;
    case SSA_ADDR_SYM:
        /* lea rax, [rip+disp32] */
        u8(e, 0x48); u8(e, 0x8D); u8(e, 0x05);
        emit_blob_reloc(e->b, e->b->len, 0, in->sym, -4);
        u32(e, 0);
        store_temp(e, in->dst, RAX);
        break;
    case SSA_ADDR_SLOT:
        /* lea rax, [rbp+disp] */
        u8(e, 0x48); u8(e, 0x8D); u8(e, 0x85);
        u32(e, (uint32_t)word_disp((int)in->imm));
        store_temp(e, in->dst, RAX);
        break;
    case SSA_LOAD: case SSA_LOAD1: case SSA_LOAD2: case SSA_LOAD4:
    case SSA_LOADS1: case SSA_LOADS2: case SSA_LOADS4: {
        load_temp(e, RCX, in->a);
        int32_t off = (int32_t)in->imm;
        if (in->op == SSA_LOAD) {
            u8(e, 0x48); u8(e, 0x8B); u8(e, 0x81); u32(e, (uint32_t)off);
        } else {
            int sz = in->op == SSA_LOAD1 || in->op == SSA_LOADS1 ? 1
                   : in->op == SSA_LOAD2 || in->op == SSA_LOADS2 ? 2 : 4;
            bool sign = in->op >= SSA_LOADS1;
            if (sz == 1) {
                u8(e, 0x48); u8(e, 0x0F); u8(e, sign ? 0xBE : 0xB6);
            } else if (sz == 2) {
                u8(e, 0x48); u8(e, 0x0F); u8(e, sign ? 0xBF : 0xB7);
            } else if (sign) {
                u8(e, 0x48); u8(e, 0x63);
            } else {
                u8(e, 0x8B); /* mov eax, [rcx+off] zero-extends */
            }
            u8(e, 0x81); u32(e, (uint32_t)off);
        }
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_STORE: case SSA_STORE1: case SSA_STORE2: case SSA_STORE4: {
        load_temp(e, RCX, in->a);
        load_temp(e, RAX, in->b);
        int32_t off = (int32_t)in->imm;
        if (in->op == SSA_STORE) {
            u8(e, 0x48); u8(e, 0x89); u8(e, 0x81);
        } else if (in->op == SSA_STORE1) {
            u8(e, 0x88); u8(e, 0x81);
        } else if (in->op == SSA_STORE2) {
            u8(e, 0x66); u8(e, 0x89); u8(e, 0x81);
        } else {
            u8(e, 0x89); u8(e, 0x81);
        }
        u32(e, (uint32_t)off);
        break;
    }
    case SSA_ADD: case SSA_SUB: case SSA_AND: case SSA_OR: case SSA_XOR: {
        load_temp(e, RAX, in->a);
        load_temp(e, RCX, in->b);
        uint8_t op = in->op == SSA_ADD ? 0x01 : in->op == SSA_SUB ? 0x29
                   : in->op == SSA_AND ? 0x21 : in->op == SSA_OR ? 0x09 : 0x31;
        alu_rr(e, op, RAX, RCX);
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_MUL:
        load_temp(e, RAX, in->a);
        load_temp(e, RCX, in->b);
        u8(e, 0x48); u8(e, 0x0F); u8(e, 0xAF); u8(e, 0xC1); /* imul rax,rcx */
        store_temp(e, in->dst, RAX);
        break;
    case SSA_DIV: case SSA_MOD: case SSA_UDIV: case SSA_UMOD: {
        load_temp(e, RAX, in->a);
        load_temp(e, RCX, in->b);
        if (in->op == SSA_DIV || in->op == SSA_MOD) {
            u8(e, 0x48); u8(e, 0x99);              /* cqo */
            u8(e, 0x48); u8(e, 0xF7); u8(e, 0xF9); /* idiv rcx */
        } else {
            u8(e, 0x31); u8(e, 0xD2);              /* xor edx,edx */
            u8(e, 0x48); u8(e, 0xF7); u8(e, 0xF1); /* div rcx */
        }
        if (in->op == SSA_MOD || in->op == SSA_UMOD)
            alu_rr(e, 0x89, RAX, RDX); /* mov rax,rdx (89 /r: dst=rax src=rdx) */
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_NEG:
        load_temp(e, RAX, in->a);
        u8(e, 0x48); u8(e, 0xF7); u8(e, 0xD8); /* neg rax */
        store_temp(e, in->dst, RAX);
        break;
    case SSA_SHL: case SSA_SHR: case SSA_SAR:
        load_temp(e, RAX, in->a);
        load_temp(e, RCX, in->b);
        u8(e, 0x48); u8(e, 0xD3);
        u8(e, in->op == SSA_SHL ? 0xE0 : in->op == SSA_SHR ? 0xE8 : 0xF8);
        store_temp(e, in->dst, RAX);
        break;
    case SSA_EQ: case SSA_NE: case SSA_SLT: case SSA_SLE: case SSA_SGT:
    case SSA_SGE: case SSA_ULT: case SSA_ULE: case SSA_UGT: case SSA_UGE: {
        load_temp(e, RAX, in->a);
        load_temp(e, RCX, in->b);
        alu_rr(e, 0x39, RAX, RCX); /* cmp rax,rcx */
        uint8_t cc = in->op == SSA_EQ ? 0x4 : in->op == SSA_NE ? 0x5
            : in->op == SSA_SLT ? 0xC : in->op == SSA_SLE ? 0xE
            : in->op == SSA_SGT ? 0xF : in->op == SSA_SGE ? 0xD
            : in->op == SSA_ULT ? 0x2 : in->op == SSA_ULE ? 0x6
            : in->op == SSA_UGT ? 0x7 : 0x3;
        u8(e, 0x0F); u8(e, 0x90 | cc); u8(e, 0xC0); /* setcc al */
        u8(e, 0x0F); u8(e, 0xB6); u8(e, 0xC0);     /* movzx eax,al */
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_FADD: case SSA_FSUB: case SSA_FMUL: case SSA_FDIV:
    case SSA_FEQ: case SSA_FNE: case SSA_FLT: case SSA_FLE:
    case SSA_FGT: case SSA_FGE: {
        load_temp(e, RAX, in->a);
        load_temp(e, RCX, in->b);
        static const uint8_t mx0[] = {0x66,0x48,0x0F,0x6E,0xC0}; /* movq xmm0,rax */
        static const uint8_t mx1[] = {0x66,0x48,0x0F,0x6E,0xC9}; /* movq xmm1,rcx */
        bytes(e, mx0, sizeof mx0);
        bytes(e, mx1, sizeof mx1);
        if (in->op <= SSA_FDIV) {
            u8(e, 0xF2); u8(e, 0x0F);
            u8(e, in->op == SSA_FADD ? 0x58 : in->op == SSA_FSUB ? 0x5C
                : in->op == SSA_FMUL ? 0x59 : 0x5E);
            u8(e, 0xC1); /* xmm0 op xmm1 */
            static const uint8_t mr[] = {0x66,0x48,0x0F,0x7E,0xC0};
            bytes(e, mr, sizeof mr);
        } else {
            u8(e, 0x66); u8(e, 0x0F); u8(e, 0x2E); u8(e, 0xC1); /* ucomisd xmm0,xmm1 */
            /* primary setcc into al, parity into cl where NaN matters */
            uint8_t cc = in->op == SSA_FEQ ? 0x4 : in->op == SSA_FNE ? 0x5
                : in->op == SSA_FLT ? 0x2 : in->op == SSA_FLE ? 0x6
                : in->op == SSA_FGT ? 0x7 : 0x3;
            u8(e, 0x0F); u8(e, 0x90 | cc); u8(e, 0xC0); /* setcc al */
            if (in->op == SSA_FEQ || in->op == SSA_FLT || in->op == SSA_FLE) {
                u8(e, 0x0F); u8(e, 0x9B); u8(e, 0xC1); /* setnp cl */
                u8(e, 0x20); u8(e, 0xC8);              /* and al,cl */
            } else if (in->op == SSA_FNE) {
                u8(e, 0x0F); u8(e, 0x9A); u8(e, 0xC1); /* setp cl */
                u8(e, 0x08); u8(e, 0xC8);              /* or al,cl */
            }
            u8(e, 0x0F); u8(e, 0xB6); u8(e, 0xC0);
        }
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_FNEG:
        load_temp(e, RAX, in->a);
        mov_imm(e, RCX, (int64_t)0x8000000000000000ULL);
        alu_rr(e, 0x31, RAX, RCX);
        store_temp(e, in->dst, RAX);
        break;
    case SSA_ITOF:
        load_temp(e, RAX, in->a);
        /* cvtsi2sd xmm0, rax */
        static const uint8_t itof[] = {0xF2,0x48,0x0F,0x2A,0xC0};
        bytes(e, itof, sizeof itof);
        static const uint8_t mr[] = {0x66,0x48,0x0F,0x7E,0xC0};
        bytes(e, mr, sizeof mr);
        store_temp(e, in->dst, RAX);
        break;
    case SSA_UTOF: {
        load_temp(e, RAX, in->a);
        u8(e, 0x48); u8(e, 0x85); u8(e, 0xC0); /* test rax,rax */
        size_t jns = jcc_fwd(e, 0x9);           /* jns small */
        /* rcx = rax>>1; rax = (rax&1)|rcx; cvt; addsd xmm0,xmm0 */
        alu_rr(e, 0x89, RCX, RAX);
        u8(e, 0x48); u8(e, 0xD1); u8(e, 0xE9); /* shr rcx,1 */
        u8(e, 0x48); u8(e, 0x83); u8(e, 0xE0); u8(e, 0x01); /* and rax,1 */
        alu_rr(e, 0x09, RAX, RCX);
        static const uint8_t itof[] = {0xF2,0x48,0x0F,0x2A,0xC0};
        bytes(e, itof, sizeof itof);
        static const uint8_t dbl[] = {0xF2,0x0F,0x58,0xC0}; /* addsd xmm0,xmm0 */
        bytes(e, dbl, sizeof dbl);
        size_t done = jmp_fwd(e);
        patch_fwd(e, jns);
        bytes(e, itof, sizeof itof);
        patch_fwd(e, done);
        static const uint8_t mr[] = {0x66,0x48,0x0F,0x7E,0xC0};
        bytes(e, mr, sizeof mr);
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_FTOI: {
        load_temp(e, RAX, in->a);
        static const uint8_t mx0[] = {0x66,0x48,0x0F,0x6E,0xC0};
        bytes(e, mx0, sizeof mx0);
        static const uint8_t cvt[] = {0xF2,0x48,0x0F,0x2C,0xC0}; /* cvttsd2si rax,xmm0 */
        bytes(e, cvt, sizeof cvt);
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_FTOU: {
        load_temp(e, RAX, in->a);
        static const uint8_t mx0[] = {0x66,0x48,0x0F,0x6E,0xC0};
        bytes(e, mx0, sizeof mx0);
        mov_imm(e, RCX, 0x43E0000000000000LL); /* 2^63 */
        static const uint8_t mx1[] = {0x66,0x48,0x0F,0x6E,0xC9};
        bytes(e, mx1, sizeof mx1);
        u8(e, 0x66); u8(e, 0x0F); u8(e, 0x2E); u8(e, 0xC1); /* ucomisd xmm0,xmm1 */
        size_t jb = jcc_fwd(e, 0x2); /* jb small (also NaN: CF=1) */
        static const uint8_t sub[] = {0xF2,0x0F,0x5C,0xC1}; /* subsd xmm0,xmm1 */
        bytes(e, sub, sizeof sub);
        static const uint8_t cvt[] = {0xF2,0x48,0x0F,0x2C,0xC0};
        bytes(e, cvt, sizeof cvt);
        mov_imm(e, RCX, (int64_t)0x8000000000000000ULL);
        alu_rr(e, 0x09, RAX, RCX);
        size_t done = jmp_fwd(e);
        patch_fwd(e, jb);
        bytes(e, cvt, sizeof cvt);
        patch_fwd(e, done);
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_F32TOF64: {
        load_temp(e, RAX, in->a);
        static const uint8_t seq[] = {
            0x66,0x0F,0x6E,0xC0,       /* movd xmm0,eax */
            0xF3,0x0F,0x5A,0xC0,       /* cvtss2sd xmm0,xmm0 */
            0x66,0x48,0x0F,0x7E,0xC0,  /* movq rax,xmm0 */
        };
        bytes(e, seq, sizeof seq);
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_F64TOF32: {
        load_temp(e, RAX, in->a);
        static const uint8_t seq[] = {
            0x66,0x48,0x0F,0x6E,0xC0,  /* movq xmm0,rax */
            0xF2,0x0F,0x5A,0xC0,       /* cvtsd2ss xmm0,xmm0 */
            0x66,0x0F,0x7E,0xC0,       /* movd eax,xmm0 */
        };
        bytes(e, seq, sizeof seq);
        store_temp(e, in->dst, RAX);
        break;
    }
    case SSA_CALL:
        emit_call(e, in);
        break;
    case SSA_JMP:
        jmp_block(e, in->label);
        break;
    case SSA_JZ: case SSA_JNZ: {
        load_temp(e, RAX, in->a);
        u8(e, 0x48); u8(e, 0x85); u8(e, 0xC0); /* test rax,rax */
        jcc_block(e, in->op == SSA_JZ ? 0x4 : 0x5, in->label);
        if (in->label2 >= 0) jmp_block(e, in->label2);
        break;
    }
    case SSA_RET:
        if (in->a >= 0) load_temp(e, RAX, in->a);
        else { u8(e, 0x31); u8(e, 0xC0); }
        u8(e, 0x48); u8(e, 0x89); u8(e, 0xEC); /* mov rsp,rbp */
        u8(e, 0x5D);                            /* pop rbp */
        u8(e, 0xC3);                            /* ret */
        break;
    }
}

int hg_ssa_emit_x64(SsaFn *fn, EmitBlob *out) {
    E e = {0};
    e.b = out; e.fn = fn;
    e.frame_words = fn->nslots + fn->ntemps;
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
    /* prologue */
    u8(&e, 0x55);                            /* push rbp */
    u8(&e, 0x48); u8(&e, 0x89); u8(&e, 0xE5); /* mov rbp,rsp */
    int frame_bytes = ((e.frame_words * 8) + 15) & ~15;
    if (frame_bytes) {
        u8(&e, 0x48); u8(&e, 0x81); u8(&e, 0xEC); u32(&e, (uint32_t)frame_bytes);
    }
    /* spill params to slots 0..nparams-1 */
    for (int i = 0; i < fn->nparams; i++) {
        if (i < 6) {
            store_word(&e, i, arg_regs[i]);
        } else {
            /* mov rax, [rbp + 16 + (i-6)*8]; store slot */
            u8(&e, 0x48); u8(&e, 0x8B); u8(&e, 0x85);
            u32(&e, (uint32_t)(16 + (i - 6) * 8));
            store_word(&e, i, RAX);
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
        int32_t rel = (int32_t)((int64_t)target - (int64_t)(e.patch_off[i] + 4));
        memcpy(out->bytes + e.patch_off[i], &rel, 4);
    }
    free(e.block_off); free(e.block_id);
    free(e.patch_off); free(e.patch_id);
    return 0;
}
