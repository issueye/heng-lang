#include "codegen.h"
/* S2: replaced by MIR lowering + C codegen in following commits. */
char *hg_codegen_c(HgArena *arena, HgNode *mod, HgDiags *diags) {
    (void)arena;
    hg_diag_add(diags, "E0901", mod->span, "代码生成尚未实现（M1 S2 后续批次）");
    return NULL;
}
int hg_build_native(const char *heng_file, const char *c_src, const char *out, bool run) {
    (void)heng_file; (void)c_src; (void)out; (void)run;
    return 1;
}
