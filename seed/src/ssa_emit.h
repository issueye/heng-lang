#ifndef HG_SSA_EMIT_H
#define HG_SSA_EMIT_H
#include "ssa.h"

/* Machine-code blob for one SSA function plus symbol relocations.
   kind: 0 = PC32/BL26 (call/lea), 1 = ABS64, 2 = aarch64 ADRP page,
   3 = aarch64 ADD lo12. */
typedef struct {
    size_t offset;
    int kind;
    const char *sym;
    int64_t addend;
} EmitReloc;

typedef struct {
    uint8_t *bytes;
    size_t len, cap;
    EmitReloc *relocs;
    size_t nrelocs, reloc_cap;
} EmitBlob;

void emit_blob_init(EmitBlob *b);
void emit_blob_free(EmitBlob *b);
void emit_blob_put(EmitBlob *b, const void *p, size_t n);
void emit_blob_u8(EmitBlob *b, uint8_t v);
void emit_blob_u32(EmitBlob *b, uint32_t v);
void emit_blob_u64(EmitBlob *b, uint64_t v);
void emit_blob_reloc(EmitBlob *b, size_t off, int kind, const char *sym,
                     int64_t addend);

typedef struct {
    uint64_t offset;
    uint64_t info;
    int64_t addend;
} EmitDynReloc;

/* aarch64 helpers used by the linker (ssa_emit_arm64.c) */
void hg_arm64_start_blobs(EmitBlob *start, EmitBlob *wrap);
void hg_arm64_plt_stub(uint8_t *stub, uint64_t plt_addr, uint64_t got_addr);
int hg_arm64_apply_reloc(uint32_t type, uint8_t *loc, uint64_t P, uint64_t S,
                         int64_t A, int is_dyn, uint64_t plt_addr,
                         uint64_t got_addr, int dyn_index,
                         EmitDynReloc *dynrels, size_t *ndynrel,
                         uint64_t tls_off, uint64_t tls_memsz,
                         const char *sym_name);

/* Emit one function; returns 0 on success. */
int hg_ssa_emit_x64(SsaFn *fn, EmitBlob *out);
int hg_ssa_emit_arm64(SsaFn *fn, EmitBlob *out);

/* Content hash of an SSA function (incremental cache key input). */
uint64_t hg_ssa_fn_hash(SsaFn *fn, int target);

#endif
