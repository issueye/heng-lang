#ifndef HG_BASE_H
#define HG_BASE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* ---- arena: bump allocator, whole-arena free (M1-PLAN §1) ---- */
typedef struct HgArena HgArena;
HgArena *hg_arena_new(void);
void hg_arena_free(HgArena *a);
void *hg_arena_alloc(HgArena *a, size_t n);          /* zeroed, 16-aligned */
void *hg_arena_alloc_raw(HgArena *a, size_t n);      /* uninitialized, 16-aligned */
char *hg_arena_strndup(HgArena *a, const char *s, size_t n);
char *hg_arena_strdup(HgArena *a, const char *s);

/* ---- vec: type-erased dynamic array of pointers / values via macro ---- */
typedef struct { void **items; size_t len, cap; } HgVec;
void hg_vec_push(HgVec *v, void *item);
void hg_vec_free(HgVec *v);

/* ---- hash: open addressing, string keys (FNV-1a, fixed seed: deterministic) ---- */
typedef struct HgHash HgHash;
HgHash *hg_hash_new(void);
void hg_hash_free(HgHash *h);
void *hg_hash_get(HgHash *h, const char *key);       /* NULL if absent */
void hg_hash_put(HgHash *h, const char *key, void *val);
size_t hg_hash_len(HgHash *h);

/* ---- intern: string -> u32 id, id -> string ---- */
typedef struct HgIntern HgIntern;
HgIntern *hg_intern_new(void);
void hg_intern_free(HgIntern *in);
uint32_t hg_intern_id(HgIntern *in, const char *s, size_t n);
const char *hg_intern_str(HgIntern *in, uint32_t id);

uint64_t hg_hash_bytes(const char *s, size_t n);
char *hg_read_file(const char *path, size_t *out_len); /* malloc'd, NULL on error */

#endif
