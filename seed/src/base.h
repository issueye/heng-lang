#ifndef HG_BASE_H
#define HG_BASE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* ---- arena: bump allocator, whole-arena free (M1-PLAN §1) ---- */
/* Layout exposed for the inline fast paths (millions of calls/module). */
typedef struct HgBlock { struct HgBlock *next; size_t cap, used; char data[]; } HgBlock;
typedef struct HgArena { HgBlock *head; size_t next_cap; } HgArena;
HgArena *hg_arena_new(void);
void hg_arena_free(HgArena *a);
void *hg_arena_alloc_slow(HgArena *a, size_t n);     /* new-block path */
static inline void *hg_arena_alloc_raw(HgArena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    HgBlock *b = a->head;
    if (b && b->used + n <= b->cap) {
        void *p = b->data + b->used;
        b->used += n;
        return p;
    }
    return hg_arena_alloc_slow(a, n);
}
static inline void *hg_arena_alloc(HgArena *a, size_t n) { /* zeroed */
    void *p = hg_arena_alloc_raw(a, n);
    memset(p, 0, (n + 15) & ~(size_t)15);
    return p;
}
char *hg_arena_strndup(HgArena *a, const char *s, size_t n);
char *hg_arena_strdup(HgArena *a, const char *s);

/* ---- vec: type-erased dynamic array of pointers ---- */
typedef struct { void **items; size_t len, cap; } HgVec;
void hg_vec_push_slow(HgVec *v, void *item);         /* growth path */
static inline void hg_vec_push(HgVec *v, void *item) {
    if (v->len < v->cap) { v->items[v->len++] = item; return; }
    hg_vec_push_slow(v, item);
}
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
