#ifndef HG_OWN_H
#define HG_OWN_H
#include "ast.h"

/* S5 ownership analysis + autofix tier-1 (SPEC §6/§7, docs/AUTOFIX-REPORT.md).
   Function-local flow analysis over the checked AST: variable state
   (owned/moved/partial), borrow intervals by last use, parameter
   conventions, field-level split. Tier-1 fixes are recorded as autofix
   diagnostics and annotated on AST argument nodes (HG_FLAG_AUTOFIX_CLONE)
   for codegen; tier-2 deep-clone fixes warn (W05xx) and become errors
   under strict mode; tier-3 (resource double-consume, same-place mut
   alias) errors E05xx with a fix suggestion. Only items from main_file
   are analyzed (std source layer is exempt). */
void hg_analyze_ownership(HgArena *arena, HgNode *mod, HgDiags *diags,
                          const char *main_file, bool strict, int autofix_budget);

#endif
