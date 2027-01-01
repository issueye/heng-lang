#ifndef HG_SSA_H
#define HG_SSA_H
#include "ast.h"

/* QBE-style SSA IR for the M3-b fast backend (docs/FAST-BACKEND.md).
   One value = one 64-bit word; variables live in explicit frame slots,
   instruction results are unique temps (%tN), control-flow joins pass
   through slots so the IR needs no phi. Both machine backends
   (x86-64 / aarch64) consume this IR plus the object model below. */

typedef enum {
    SSA_CONST,      /* dst = imm */
    SSA_ADDR_SYM,   /* dst = &sym (function or data) */
    SSA_ADDR_SLOT,  /* dst = &slot[imm] */
    SSA_LOAD,       /* dst = [a + imm] (word) */
    SSA_STORE,      /* [a + imm] = b (no dst) */
    SSA_LOAD1, SSA_LOAD2, SSA_LOAD4,    /* zero-extending narrow loads */
    SSA_LOADS1, SSA_LOADS2, SSA_LOADS4, /* sign-extending narrow loads */
    SSA_STORE1, SSA_STORE2, SSA_STORE4, /* narrow stores (low bytes) */
    SSA_ADD, SSA_SUB, SSA_MUL, SSA_DIV, SSA_MOD, SSA_UDIV, SSA_UMOD,
    SSA_NEG, SSA_AND, SSA_OR, SSA_XOR, SSA_SHL, SSA_SHR, SSA_SAR,
    SSA_EQ, SSA_NE, SSA_SLT, SSA_SLE, SSA_SGT, SSA_SGE,
    SSA_ULT, SSA_ULE, SSA_UGT, SSA_UGE,
    SSA_FADD, SSA_FSUB, SSA_FMUL, SSA_FDIV, SSA_FNEG,
    SSA_FEQ, SSA_FNE, SSA_FLT, SSA_FLE, SSA_FGT, SSA_FGE,
    SSA_ITOF, SSA_UTOF, SSA_FTOI, SSA_FTOU, SSA_F32TOF64, SSA_F64TOF32,
    SSA_CALL,       /* dst = call sym(args) or call a(args) if sym NULL;
                       imm = float-arg bitmask | (float return << 16) */
    SSA_JMP,        /* terminator: jmp label */
    SSA_JZ,         /* terminator: if a == 0 jmp label */
    SSA_JNZ,        /* terminator: if a != 0 jmp label */
    SSA_RET         /* terminator: ret a */
} SsaOp;

typedef struct {
    SsaOp op;
    int dst;            /* temp id, -1 = none */
    int a, b;           /* operand temp ids, -1 = none */
    int64_t imm;        /* const value / load-store byte offset / slot idx */
    const char *sym;    /* SSA_ADDR_SYM / direct SSA_CALL target */
    int *args;          /* SSA_CALL argument temps (arena) */
    int nargs;
    int label;          /* branch target block id */
    int label2;         /* jz/jnz fallthrough block id */
} SsaInstr;

typedef struct {
    int id;
    HgVec instrs;       /* SsaInstr* */
} SsaBlock;

typedef struct {
    const char *name;   /* link symbol */
    int nparams;        /* word params (registers then stack) */
    int nslots;         /* frame slots beyond params area */
    int ntemps;
    HgVec blocks;       /* SsaBlock* */
    uint64_t hash;      /* content hash for incremental cache */
} SsaFn;

/* Module-level data: byte blob plus word relocations into it. */
typedef struct {
    int offset;         /* byte offset of the word to relocate */
    const char *sym;
    int64_t addend;
} SsaDataReloc;

typedef struct {
    const char *name;   /* link symbol */
    const uint8_t *bytes;
    size_t len;         /* initialized bytes; bss tail = size - len */
    size_t size;
    bool writable;
    HgVec relocs;       /* SsaDataReloc* */
} SsaData;

typedef struct {
    HgVec fns;          /* SsaFn* */
    HgVec data;         /* SsaData* */
} SsaModule;

typedef struct {
    bool require_main;
    bool test_mode;
    const char *test_filter;
    const char *main_file; /* for panic locations */
} SsaLowerOpts;

/* Lower a checked + ownership-analyzed module to SSA. Unsupported
   constructs add E0902 diagnostics and return NULL. */
SsaModule *hg_ssa_lower(HgArena *arena, HgNode *mod, HgDiags *diags,
                        const SsaLowerOpts *opts);
void hg_ssa_dump(SsaModule *m, FILE *out);

/* Machine backends + linker (ssa_emit_*.c / ssa_link.c).
   target: 0 = x86_64, 1 = aarch64. Writes an ELF executable to out.
   Returns 0 on success; on failure prints to stderr and returns 2. */
int hg_ssa_link_executable(HgArena *arena, SsaModule *m, int target,
                           const char *out);

#endif
