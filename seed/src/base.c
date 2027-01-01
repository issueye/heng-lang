#include "base.h"
#include <stdio.h>

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "heng: out of memory\n"); exit(1); }
    return p;
}
static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "heng: out of memory\n"); exit(1); }
    return q;
}

/* arena */
struct HgBlock { struct HgBlock *next; size_t cap, used; char data[]; };
struct HgArena { struct HgBlock *head; size_t next_cap; };
HgArena *hg_arena_new(void) { HgArena *a = xmalloc(sizeof *a); a->head = NULL; return a; }
void hg_arena_free(HgArena *a) {
    if (!a) return;
    struct HgBlock *b = a->head;
    while (b) { struct HgBlock *n = b->next; free(b); b = n; }
    free(a);
}
void *hg_arena_alloc_raw(HgArena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->used + n > a->head->cap) {
        /* geometric block growth (64KiB -> 4MiB cap): fewer mallocs and
           less tail waste on large modules than fixed 64KiB blocks */
        size_t cap = a->next_cap ? a->next_cap : 65536;
        if (cap < n) cap = n;
        struct HgBlock *b = xmalloc(sizeof *b + cap);
        b->next = a->head; b->cap = cap; b->used = 0; a->head = b;
        a->next_cap = cap * 2 > (size_t)4 * 1024 * 1024
                          ? (size_t)4 * 1024 * 1024 : cap * 2;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}
void *hg_arena_alloc(HgArena *a, size_t n) {
    void *p = hg_arena_alloc_raw(a, n);
    memset(p, 0, (n + 15) & ~(size_t)15);
    return p;
}
char *hg_arena_strndup(HgArena *a, const char *s, size_t n) {
    char *p = hg_arena_alloc_raw(a, n + 1); memcpy(p, s, n); p[n] = 0; return p;
}
char *hg_arena_strdup(HgArena *a, const char *s) { return hg_arena_strndup(a, s, strlen(s)); }

/* vec: storage from a process-lifetime arena (compiler is short-lived;
   AST/token vecs are never individually freed, M1-PLAN arena discipline) */
static HgArena *vec_arena;
void hg_vec_push(HgVec *v, void *item) {
    if (v->len == v->cap) {
        if (!vec_arena) vec_arena = hg_arena_new();
        size_t ncap = v->cap ? v->cap * 2 : 8;
        void **nitems = hg_arena_alloc_raw(vec_arena, ncap * sizeof(void *));
        if (v->items) memcpy(nitems, v->items, v->len * sizeof(void *));
        v->items = nitems;
        v->cap = ncap;
    }
    v->items[v->len++] = item;
}
void hg_vec_free(HgVec *v) { v->items = NULL; v->len = v->cap = 0; }

/* hash */
uint64_t hg_hash_bytes(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}
typedef struct { const char *key; void *val; } HgEntry;
struct HgHash { HgEntry *entries; size_t cap, len; };
HgHash *hg_hash_new(void) {
    HgHash *h = xmalloc(sizeof *h); h->cap = 16; h->len = 0; /* scopes are small+many; big tables grow */
    h->entries = xmalloc(h->cap * sizeof(HgEntry));
    memset(h->entries, 0, h->cap * sizeof(HgEntry));
    return h;
}
void hg_hash_free(HgHash *h) { if (h) { free(h->entries); free(h); } }
static HgEntry *hash_slot(HgHash *h, const char *key) {
    size_t mask = h->cap - 1;
    size_t i = (size_t)hg_hash_bytes(key, strlen(key)) & mask;
    while (h->entries[i].key && strcmp(h->entries[i].key, key) != 0) i = (i + 1) & mask;
    return &h->entries[i];
}
void *hg_hash_get(HgHash *h, const char *key) { return hash_slot(h, key)->val; }
void hg_hash_put(HgHash *h, const char *key, void *val) {
    if ((h->len + 1) * 10 >= h->cap * 7) {
        HgEntry *old = h->entries; size_t ocap = h->cap;
        h->cap *= 2; h->entries = xmalloc(h->cap * sizeof(HgEntry));
        memset(h->entries, 0, h->cap * sizeof(HgEntry));
        for (size_t i = 0; i < ocap; i++) if (old[i].key) *hash_slot(h, old[i].key) = old[i];
        free(old);
    }
    HgEntry *e = hash_slot(h, key);
    if (!e->key) { e->key = key; h->len++; }
    e->val = val;
}
size_t hg_hash_len(HgHash *h) { return h->len; }

/* intern */
struct HgIntern { HgHash *map; HgVec strs; HgArena *arena; };
HgIntern *hg_intern_new(void) {
    HgIntern *in = xmalloc(sizeof *in);
    in->map = hg_hash_new(); in->strs = (HgVec){0}; in->arena = hg_arena_new();
    hg_vec_push(&in->strs, (void *)""); /* id 0 = empty */
    return in;
}
void hg_intern_free(HgIntern *in) {
    if (!in) return;
    hg_hash_free(in->map); hg_vec_free(&in->strs); hg_arena_free(in->arena); free(in);
}
uint32_t hg_intern_id(HgIntern *in, const char *s, size_t n) {
    char *tmp = hg_arena_strndup(in->arena, s, n);
    void *found = hg_hash_get(in->map, tmp);
    if (found) return (uint32_t)(uintptr_t)found;
    uint32_t id = (uint32_t)in->strs.len;
    hg_vec_push(&in->strs, tmp);
    hg_hash_put(in->map, tmp, (void *)(uintptr_t)id);
    return id;
}
const char *hg_intern_str(HgIntern *in, uint32_t id) {
    return id < in->strs.len ? (const char *)in->strs.items[id] : "";
}

char *hg_read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, len = 0;
    char *buf = xmalloc(cap);
    for (;;) {
        if (len + 4096 + 1 > cap) { cap *= 2; buf = xrealloc(buf, cap); }
        size_t r = fread(buf + len, 1, 4096, f);
        len += r;
        if (r < 4096) break;
    }
    fclose(f);
    buf[len] = 0;
    if (out_len) *out_len = len;
    return buf;
}
