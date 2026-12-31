#include "base.h"
#include <stdio.h>
#include <assert.h>
#include <string.h>

int main(void) {
    HgArena *a = hg_arena_new();
    int *p = hg_arena_alloc(a, sizeof(int) * 100);
    assert(p[0] == 0 && p[99] == 0);
    char *s = hg_arena_strdup(a, "衡");
    assert(strcmp(s, "衡") == 0);
    hg_arena_free(a);

    HgVec v = {0};
    for (long i = 0; i < 1000; i++) hg_vec_push(&v, (void *)(uintptr_t)i);
    assert(v.len == 1000 && (uintptr_t)v.items[999] == 999);
    hg_vec_free(&v);

    HgHash *h = hg_hash_new();
    char keys[200][16];
    for (int i = 0; i < 200; i++) {
        snprintf(keys[i], sizeof keys[i], "k%d", i);
        hg_hash_put(h, keys[i], (void *)(uintptr_t)(i + 1));
    }
    assert(hg_hash_len(h) == 200);
    for (int i = 0; i < 200; i++) assert((uintptr_t)hg_hash_get(h, keys[i]) == (uintptr_t)(i + 1));
    assert(hg_hash_get(h, "nope") == NULL);
    hg_hash_put(h, keys[3], (void *)(uintptr_t)42);
    assert((uintptr_t)hg_hash_get(h, keys[3]) == 42 && hg_hash_len(h) == 200);
    hg_hash_free(h);

    HgIntern *in = hg_intern_new();
    uint32_t x = hg_intern_id(in, "hello", 5);
    uint32_t y = hg_intern_id(in, "hello", 5);
    uint32_t z = hg_intern_id(in, "world", 5);
    assert(x == y && x != z && x != 0);
    assert(strcmp(hg_intern_str(in, x), "hello") == 0);
    hg_intern_free(in);
    printf("test_base ok\n");
    return 0;
}
