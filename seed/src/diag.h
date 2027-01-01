#ifndef HG_DIAG_H
#define HG_DIAG_H
#include "base.h"
#include <stdio.h>

typedef struct { const char *file; int line, col, end_line, end_col; } HgSpan;

/* SPEC §12.4: secondary spans and machine-applicable fixes. */
typedef struct { HgSpan span; char *text; } HgDiagLabel;
typedef struct { HgSpan span; char *replacement; } HgDiagEdit;
typedef struct { char *title; HgVec edits; /* HgDiagEdit* */ } HgDiagFix;

typedef struct {
    char code[8];        /* E0200 / W0507 ... */
    int severity;        /* 0 error, 1 warning, 2 autofix */
    HgSpan span;
    char *message;
    char *fix;           /* one-click fix suggestion text, may be NULL */
    char *autofix_kind;  /* clone|box|shared|snapshot|borrow-shrink|lock-wrap */
    int autofix_tier;
    char autofix_rule[4]; /* SPEC §7.2 scenario A1..A10, autofix only */
    HgVec labels;        /* HgDiagLabel* */
    HgVec fixes;         /* HgDiagFix* (edits may be empty = prose only) */
} HgDiag;

typedef struct {
    HgVec diags;         /* HgDiag* */
    HgArena *arena;
    const char *source;  /* for snippet rendering */
    const char *main_file; /* spans in other files get no snippet */
    int error_count;
    const char **line_starts; /* lazy snippet index into source, or NULL */
    size_t n_line_starts;
} HgDiags;

void hg_diags_init(HgDiags *d, HgArena *arena, const char *source);
void hg_diag_add(HgDiags *d, const char *code, HgSpan span, const char *fmt, ...);
void hg_diag_add_fix(HgDiags *d, const char *code, HgSpan span, const char *fix, const char *fmt, ...);
/* Attach to the most recently added diagnostic (S8 §12.4 completion). */
void hg_diag_label_last(HgDiags *d, HgSpan span, const char *fmt, ...);
void hg_diag_fix_last(HgDiags *d, const char *title, HgSpan span, const char *replacement);
void hg_diag_autofix(HgDiags *d, const char *kind, int tier, HgSpan span, const char *fmt, ...);
/* S5: autofix record with SPEC §7.2 rule id (docs/AUTOFIX-REPORT.md). */
void hg_diag_autofix_rule(HgDiags *d, const char *rule, const char *kind, int tier,
                          HgSpan span, const char *fmt, ...);
bool hg_diags_has_errors(HgDiags *d);
const char *hg_diags_first_error_code(HgDiags *d);
void hg_diags_print_human(HgDiags *d, FILE *out);
void hg_diags_print_json(HgDiags *d, FILE *out); /* JSON Lines, SPEC §12.4 */
/* Print diags[from..] only; autofix records included iff report_autofix. */
void hg_diags_print_range(HgDiags *d, size_t from, bool json, bool report_autofix, FILE *out);
int hg_diags_autofix_count(HgDiags *d, int tier); /* tier 0 = all */

#endif
