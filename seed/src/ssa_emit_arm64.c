#include "ssa_emit.h"
#include <stdio.h>
/* aarch64 emitter lands in M3-b batch 4. */
int hg_ssa_emit_arm64(SsaFn *fn, EmitBlob *out) {
    (void)fn; (void)out;
    fprintf(stderr, "heng: aarch64 发射器尚未落地（M3-b 批4）\n");
    return 2;
}
void hg_arm64_start_blobs(EmitBlob *start, EmitBlob *wrap) {
    (void)start; (void)wrap;
}
void hg_arm64_plt_stub(uint8_t *stub, uint64_t plt_addr, uint64_t got_addr) {
    (void)stub; (void)plt_addr; (void)got_addr;
}
int hg_arm64_apply_reloc(uint32_t type, uint8_t *loc, uint64_t P, uint64_t S,
                         int64_t A, int is_dyn, uint64_t plt_addr,
                         uint64_t got_addr, int dyn_index,
                         EmitDynReloc *dynrels, size_t *ndynrel,
                         uint64_t tls_off, uint64_t tls_memsz,
                         const char *sym_name) {
    (void)type; (void)loc; (void)P; (void)S; (void)A; (void)is_dyn;
    (void)plt_addr; (void)got_addr; (void)dyn_index; (void)dynrels;
    (void)ndynrel; (void)tls_off; (void)tls_memsz; (void)sym_name;
    return 1;
}
