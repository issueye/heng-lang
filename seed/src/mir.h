#ifndef HG_MIR_H
#define HG_MIR_H
#include "ast.h"

/* Minimal MIR: functions with basic blocks of statement-level instructions.
   Ownership/autofix explicit operations land here in S5/S6 (M1-PLAN §2). */
typedef struct {
    const char *op;      /* let/assign/call/branch/return/drop/... */
    HgNode *node;        /* originating AST node */
} HgMirInstr;

typedef struct {
    HgVec instrs;        /* HgMirInstr* */
} HgMirBlock;

typedef struct {
    HgNode *fn;          /* ND_FN */
    const char *self_ty; /* impl target full type or NULL */
    HgNode *impl;        /* ND_IMPL or NULL (generics/trait context) */
    HgVec blocks;        /* HgMirBlock* */
} HgMirFn;

typedef struct {
    HgNode *mod;
    HgVec fns;           /* HgMirFn* */
} HgMirModule;

HgMirModule *hg_lower(HgArena *arena, HgNode *mod);
void hg_mir_dump(HgMirModule *mir, FILE *out);

#endif
