#ifndef HG_DIAG_H
#define HG_DIAG_H
#include "base.h"
#include <stdio.h>

typedef struct { const char *file; int line, col, end_line, end_col; } HgSpan;

typedef struct {
    char code[8];        /* E0200 / W0507 ... */
    int severity;        /* 0 error, 1 warning, 2 autofix */
    HgSpan span;
    char *message;
    char *fix;           /* one-click fix suggestion text, may be NULL */
    char *autofix_kind;  /* clone|box|shared|snapshot|borrow-shrink|lock-wrap */
    int autofix_tier;
} HgDiag;

typedef struct {
    HgVec diags;         /* HgDiag* */
    HgArena *arena;
    const char *source;  /* for snippet rendering */
    int error_count;
} HgDiags;

void hg_diags_init(HgDiags *d, HgArena *arena, const char *source);
void hg_diag_add(HgDiags *d, const char *code, HgSpan span, const char *fmt, ...);
void hg_diag_add_fix(HgDiags *d, const char *code, HgSpan span, const char *fix, const char *fmt, ...);
void hg_diag_autofix(HgDiags *d, const char *kind, int tier, HgSpan span, const char *fmt, ...);
bool hg_diags_has_errors(HgDiags *d);
const char *hg_diags_first_error_code(HgDiags *d);
void hg_diags_print_human(HgDiags *d, FILE *out);
void hg_diags_print_json(HgDiags *d, FILE *out); /* JSON Lines, SPEC §12.4 */

#endif
