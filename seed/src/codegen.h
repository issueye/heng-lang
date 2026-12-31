#ifndef HG_CODEGEN_H
#define HG_CODEGEN_H
#include "ast.h"
char *hg_codegen_c(HgArena *arena, HgNode *mod, HgDiags *diags);
int hg_build_native(const char *heng_file, const char *c_src, const char *out, bool run);
#endif
