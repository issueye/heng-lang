#include "ssa.h"
#include <stdio.h>
/* Machine backends + linker land in M3-b batch 2 (x86-64) and
   batch 4 (aarch64); see docs/FAST-BACKEND.md. */
int hg_ssa_link_executable(HgArena *arena, SsaModule *m, int target,
                           const char *out) {
    (void)arena; (void)m; (void)target; (void)out;
    fprintf(stderr, "heng: 快速后端机器码/链接尚未落地（M3-b 批2）\n");
    return 2;
}
