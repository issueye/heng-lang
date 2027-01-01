#ifndef HG_DRIVER_H
#define HG_DRIVER_H
#include "ast.h"

/* Shared driver options + pipeline (M3-c: tools.c subcommands reuse the
   same front-end and build/run/test execution as the plain commands). */
typedef struct {
    const char *cmd;
    const char *file;
    bool json;
    bool report_autofix;
    bool strict_ownership;
    int autofix_budget;    /* -1 = unlimited; tier2 count cap (E0508) */
    bool dump_ast;
    bool emit_c;
    const char *out;
    const char *emit_header;
    bool lib;
    const char *filter;
    bool backend_fast;
    bool emit_ssa;
    int target;            /* 0 x86_64, 1 aarch64 */
    /* M3-c extensions */
    const char *src_override; /* LSP buffer text instead of reading file */
    HgNode *mod_override;     /* pkg: pre-merged module AST (tools.c) */
    bool watch;               /* check --watch */
    int watch_max;            /* 0 = forever; testability cap */
    int watch_interval_ms;
} HgOpts;

/* Parse (+std merge) -> resolve -> check -> ownership. Returns module
   or NULL on IO error. *src_out receives the main source (malloc'd,
   caller frees) unless src_override was used (then NULL). */
HgNode *hg_compile_front(HgArena *arena, HgOpts *o, HgDiags *diags,
                         char **src_out);
/* Print diags[from..]; returns new from. */
size_t hg_print_diags(HgOpts *o, HgDiags *d, size_t from);
/* Full check/build/run/test execution for o->cmd. */
int hg_driver_execute(HgOpts *o);
int hg_driver_main(int argc, char **argv);

#endif
