#ifndef HG_OWN_H
#define HG_OWN_H
#include "ast.h"

/* Ownership analysis + autofix (SPEC §6/§7, docs/AUTOFIX-REPORT.md).
   S6 adds closure capture inference (A5), recursive boxing (A6),
   cross-task Shared/SyncShared + lock-wrap upgrades (A8) and strict
   tier-2 rejection; closure nodes carry their capture plan in aux for
   codegen.
   Function-local flow analysis over the checked AST: variable state
   (owned/moved/partial), borrow intervals by last use, parameter
   conventions, field-level split. Tier-1 fixes are recorded as autofix
   diagnostics and annotated on AST argument nodes (HG_FLAG_AUTOFIX_CLONE)
   for codegen; tier-2 fixes warn (W05xx) and become errors under strict
   mode (tier-1 fixes still apply, SPEC §7.1); tier-3 (resource
   double-consume, same-place mut alias, resource closure capture,
   non-Send spawn) errors with a fix suggestion. Only items from
   main_file report diagnostics; std items are still annotated so
   codegen sees closure capture plans. */
void hg_analyze_ownership(HgArena *arena, HgNode *mod, HgDiags *diags,
                          const char *main_file, bool strict, int autofix_budget);

#endif
