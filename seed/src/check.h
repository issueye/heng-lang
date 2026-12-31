#ifndef HG_CHECK_H
#define HG_CHECK_H
#include "ast.h"
void hg_resolve(HgArena *arena, HgNode *mod, HgDiags *diags);
void hg_check(HgArena *arena, HgNode *mod, HgDiags *diags);
#endif
