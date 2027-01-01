/* Fast-backend runtime (M3-b): word-ABI boxes over heng_rt.
   See heng_fast_rt.h and docs/FAST-BACKEND.md §2/§5. Compiled into
   build/fast-rt/<target>/ and statically linked into fast-backend
   executables by the SSA linker; never linked into the compiler. */
#include "heng_fast_rt.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) hg_panic("fast runtime: out of memory");
    return p;
}
static void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz);
    if (!p) hg_panic("fast runtime: out of memory");
    return p;
}

/* ---- generic boxes ---- */
hg_word hg_fast_alloc(hg_word nwords) {
    return (hg_word)xcalloc((size_t)(nwords > 0 ? nwords : 1), 8);
}
void hg_fast_free(hg_word p) { free((void *)p); }
hg_word hg_fast_clone_via(hg_word fn, hg_word ctx, hg_word v) {
    if (!fn) return v;
    return ((HgFastCloneFn)fn)(ctx, v);
}
void hg_fast_drop_via(hg_word fn, hg_word ctx, hg_word v) {
    if (fn) ((HgFastDropFn)fn)(ctx, v);
}

/* ---- String boxes ---- */
static hg_word string_box(HgString s) {
    HgString *b = xmalloc(sizeof *b);
    *b = s;
    return (hg_word)b;
}
static HgString *sbox(hg_word s) { return (HgString *)s; }
hg_word hg_fast_string_from_cstr(const char *s) {
    return string_box(hg_string_from_cstr(s ? s : ""));
}
hg_word hg_fast_string_from_parts(const char *data, hg_word len) {
    return string_box(hg_string_from_parts(data, (size_t)len));
}
hg_word hg_fast_string_clone(hg_word s) {
    return string_box(hg_string_clone(*sbox(s)));
}
void hg_fast_string_drop(hg_word s) {
    if (!s) return;
    hg_string_drop(*sbox(s));
    free((void *)s);
}
hg_word hg_fast_string_len(hg_word s) { return (hg_word)sbox(s)->len; }
hg_word hg_fast_string_is_empty(hg_word s) { return sbox(s)->len == 0; }
hg_word hg_fast_string_eq(hg_word a, hg_word b) {
    return hg_string_eq(*sbox(a), *sbox(b));
}
hg_word hg_fast_string_cmp(hg_word a, hg_word b) {
    HgString x = *sbox(a), y = *sbox(b);
    size_t n = x.len < y.len ? x.len : y.len;
    int c = n ? memcmp(x.data, y.data, n) : 0;
    if (c) return c < 0 ? -1 : 1;
    return x.len < y.len ? -1 : x.len > y.len ? 1 : 0;
}
hg_word hg_fast_string_hash(hg_word s) {
    HgString x = *sbox(s);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < x.len; i++) {
        h ^= (uint8_t)x.data[i];
        h *= 1099511628211ULL;
    }
    return (hg_word)h;
}
hg_word hg_fast_string_contains(hg_word s, hg_word needle) {
    return hg_string_contains(*sbox(s), *sbox(needle));
}
hg_word hg_fast_string_concat(hg_word a, hg_word b) {
    return string_box(hg_string_concat(*sbox(a), *sbox(b)));
}
void hg_fast_string_push_str(hg_word *place, hg_word other) {
    hg_string_push_str(sbox(*place), *sbox(other));
}
void hg_fast_string_push_char(hg_word *place, hg_word cp) {
    hg_string_push_char(sbox(*place), (int32_t)cp);
}
void hg_fast_string_clear(hg_word *place) { hg_string_clear(sbox(*place)); }
hg_word hg_fast_string_slice(hg_word s, hg_word start, hg_word end,
                             const char *file, hg_word line, hg_word col) {
    return string_box(hg_string_slice(*sbox(s), (size_t)start, (size_t)end,
                                      file, (int)line, (int)col));
}
hg_word hg_fast_string_parse_f64(hg_word s, hg_word *out_bits) {
    double d;
    if (!hg_parse_f64(*sbox(s), &d)) return 0;
    memcpy(out_bits, &d, 8);
    return 1;
}
hg_word hg_fast_string_from_i64(hg_word v, const char *fmt) {
    return string_box(hg_string_from_i64_fmt(v, fmt));
}
hg_word hg_fast_string_from_u64(hg_word v, const char *fmt) {
    return string_box(hg_string_from_u64_fmt((uint64_t)v, fmt));
}
hg_word hg_fast_string_from_f64(hg_word bits, const char *fmt) {
    double d; memcpy(&d, &bits, 8);
    return string_box(hg_string_from_f64(d, fmt));
}
hg_word hg_fast_string_from_bool(hg_word v) {
    return string_box(hg_string_from_bool(v != 0));
}
hg_word hg_fast_string_from_char(hg_word cp) {
    return string_box(hg_string_from_char((int32_t)cp));
}
hg_word hg_fast_string_debug(hg_word s) {
    return string_box(hg_string_debug(*sbox(s)));
}
hg_word hg_fast_string_debug_char(hg_word cp) {
    return string_box(hg_string_debug_char((int32_t)cp));
}
hg_word hg_fast_string_pad(hg_word s, const char *fmt) {
    HgString r = hg_string_pad(*sbox(s), fmt); /* takes ownership */
    free((void *)s);
    return string_box(r);
}
hg_word hg_fast_bytes_from_string(hg_word s) {
    return string_box(hg_string_clone(*sbox(s)));
}
hg_word hg_fast_string_from_bytes(hg_word s) {
    return string_box(hg_string_clone(*sbox(s)));
}
hg_word hg_fast_string_index(hg_word s, hg_word i,
                             const char *file, hg_word line, hg_word col) {
    HgString x = *sbox(s);
    if (i < 0 || (uint64_t)i >= x.len)
        hg_panic_at(file, (int)line, (int)col, "index out of bounds");
    return (uint8_t)x.data[i];
}
hg_word hg_fast_string_starts_with(hg_word s, hg_word prefix) {
    HgString x = *sbox(s), p = *sbox(prefix);
    return x.len >= p.len && (p.len == 0 || memcmp(x.data, p.data, p.len) == 0);
}
hg_word hg_fast_string_ends_with(hg_word s, hg_word suffix) {
    HgString x = *sbox(s), p = *sbox(suffix);
    return x.len >= p.len &&
           (p.len == 0 || memcmp(x.data + x.len - p.len, p.data, p.len) == 0);
}
hg_word hg_fast_string_trim(hg_word s) {
    HgString x = *sbox(s);
    size_t a = 0, b = x.len;
    while (a < b && (x.data[a] == ' ' || x.data[a] == '\t' ||
                     x.data[a] == '\n' || x.data[a] == '\r')) a++;
    while (b > a && (x.data[b-1] == ' ' || x.data[b-1] == '\t' ||
                     x.data[b-1] == '\n' || x.data[b-1] == '\r')) b--;
    return string_box(hg_string_from_parts(x.data + a, b - a));
}
hg_word hg_fast_string_as_ptr(hg_word s) {
    return (hg_word)hg_cstring_as_ptr(*sbox(s));
}
hg_word hg_fast_cstring_from_string(hg_word s, hg_word *out) {
    HgString r;
    if (!hg_cstring_from_string(*sbox(s), &r)) return 0;
    *out = string_box(r);
    return 1;
}
hg_word hg_fast_cstr_from_ptr(hg_word p) {
    return string_box(hg_cstr_from_ptr((const uint8_t *)p));
}

/* ---- Chars ---- */
typedef struct { HgChars it; } FastChars;
hg_word hg_fast_chars_new(hg_word s) {
    FastChars *c = xmalloc(sizeof *c);
    c->it = hg_chars_new(*sbox(s)); /* takes ownership of header */
    free((void *)s);
    return (hg_word)c;
}
hg_word hg_fast_chars_clone(hg_word c) {
    FastChars *r = xmalloc(sizeof *r);
    r->it = hg_chars_clone(((FastChars *)c)->it);
    return (hg_word)r;
}
void hg_fast_chars_drop(hg_word c) {
    if (!c) return;
    hg_chars_drop(((FastChars *)c)->it);
    free((void *)c);
}
hg_word hg_fast_chars_next(hg_word *place, hg_word *out_cp) {
    int32_t cp;
    if (!hg_chars_next(&((FastChars *)*place)->it, &cp)) return 0;
    *out_cp = cp;
    return 1;
}
hg_word hg_fast_chars_len(hg_word c) {
    return (hg_word)hg_chars_len(((FastChars *)c)->it);
}

/* ---- COW word list ---- */
typedef struct FastList {
    _Atomic int64_t rc;
    int64_t len, cap;
    hg_word clone_fn, drop_fn, ctx;
    hg_word items[];
} FastList;
static FastList *lbox(hg_word l) { return (FastList *)l; }
static FastList *list_alloc(int64_t cap, hg_word clone_fn, hg_word drop_fn,
                            hg_word ctx) {
    if (cap < 4) cap = 4;
    FastList *l = xcalloc(1, sizeof *l + (size_t)cap * 8);
    atomic_init(&l->rc, 1);
    l->cap = cap;
    l->clone_fn = clone_fn; l->drop_fn = drop_fn; l->ctx = ctx;
    return l;
}
hg_word hg_fast_list_new(hg_word clone_fn, hg_word drop_fn, hg_word ctx) {
    return (hg_word)list_alloc(4, clone_fn, drop_fn, ctx);
}
hg_word hg_fast_list_clone(hg_word l) {
    if (!l) return hg_fast_list_new(0, 0, 0);
    atomic_fetch_add_explicit(&lbox(l)->rc, 1, memory_order_seq_cst);
    return l;
}
void hg_fast_list_drop(hg_word l) {
    if (!l) return;
    FastList *x = lbox(l);
    if (atomic_fetch_sub_explicit(&x->rc, 1, memory_order_seq_cst) != 1)
        return;
    for (int64_t i = 0; i < x->len; i++)
        hg_fast_drop_via(x->drop_fn, x->ctx, x->items[i]);
    free(x);
}
static void list_ensure_unique(hg_word *place) {
    FastList *x = lbox(*place);
    if (atomic_load_explicit(&x->rc, memory_order_seq_cst) == 1) return;
    FastList *n = list_alloc(x->len > 4 ? x->len : 4,
                             x->clone_fn, x->drop_fn, x->ctx);
    n->len = x->len;
    for (int64_t i = 0; i < x->len; i++)
        n->items[i] = hg_fast_clone_via(x->clone_fn, x->ctx, x->items[i]);
    hg_fast_list_drop(*place);
    *place = (hg_word)n;
}
static void list_reserve(hg_word *place, int64_t need) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    if (x->cap >= need) return;
    int64_t cap = x->cap ? x->cap : 4;
    while (cap < need) cap *= 2;
    FastList *n = xcalloc(1, sizeof *n + (size_t)cap * 8);
    atomic_init(&n->rc, 1);
    n->len = x->len; n->cap = cap;
    n->clone_fn = x->clone_fn; n->drop_fn = x->drop_fn; n->ctx = x->ctx;
    memcpy(n->items, x->items, (size_t)x->len * 8);
    free(x);
    *place = (hg_word)n;
}
hg_word hg_fast_list_len(hg_word l) { return l ? lbox(l)->len : 0; }
hg_word hg_fast_list_is_empty(hg_word l) { return !l || lbox(l)->len == 0; }
void hg_fast_list_push(hg_word *place, hg_word elem) {
    list_reserve(place, lbox(*place)->len + 1);
    FastList *x = lbox(*place);
    x->items[x->len++] = elem;
}
hg_word hg_fast_list_elem_ptr(hg_word l, hg_word i,
                              const char *file, hg_word line, hg_word col) {
    FastList *x = lbox(l);
    if (i < 0 || i >= x->len)
        hg_panic_at(file, (int)line, (int)col, "index out of bounds");
    return (hg_word)&x->items[i];
}
hg_word hg_fast_list_get_opt(hg_word l, hg_word i, hg_word *out) {
    FastList *x = lbox(l);
    if (i < 0 || i >= x->len) return 0;
    *out = x->items[i];
    return 1;
}
static _Thread_local hg_word g_sort_cmp, g_sort_ctx;
static int fast_elem_cmp(const void *a, const void *b) {
    hg_word r = ((HgFastCmpFn)g_sort_cmp)(g_sort_ctx,
                                          *(const hg_word *)a,
                                          *(const hg_word *)b);
    return r < 0 ? -1 : r > 0 ? 1 : 0;
}
void hg_fast_list_sort(hg_word *place, hg_word cmp_fn, hg_word ctx) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    if (x->len < 2 || !cmp_fn) return;
    g_sort_cmp = cmp_fn; g_sort_ctx = ctx;
    qsort(x->items, (size_t)x->len, 8, fast_elem_cmp);
}
hg_word hg_fast_list_remove_at(hg_word *place, hg_word i,
                               const char *file, hg_word line, hg_word col) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    if (i < 0 || i >= x->len)
        hg_panic_at(file, (int)line, (int)col, "index out of bounds");
    hg_word v = x->items[i];
    memmove(&x->items[i], &x->items[i + 1],
            (size_t)(x->len - i - 1) * 8);
    x->len--;
    return v;
}
void hg_fast_list_clear(hg_word *place) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    for (int64_t i = 0; i < x->len; i++)
        hg_fast_drop_via(x->drop_fn, x->ctx, x->items[i]);
    x->len = 0;
}
void hg_fast_list_reverse(hg_word *place) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    for (int64_t i = 0, j = x->len - 1; i < j; i++, j--) {
        hg_word t = x->items[i]; x->items[i] = x->items[j]; x->items[j] = t;
    }
}
hg_word hg_fast_list_eq(hg_word a, hg_word b, hg_word eq_fn, hg_word ctx) {
    FastList *x = lbox(a), *y = lbox(b);
    if (x->len != y->len) return 0;
    for (int64_t i = 0; i < x->len; i++) {
        hg_word eq = eq_fn ? ((HgFastEqFn)eq_fn)(ctx, x->items[i], y->items[i])
                            : x->items[i] == y->items[i];
        if (!eq) return 0;
    }
    return 1;
}
hg_word hg_fast_list_cmp(hg_word a, hg_word b, hg_word cmp_fn, hg_word ctx) {
    FastList *x = lbox(a), *y = lbox(b);
    int64_t n = x->len < y->len ? x->len : y->len;
    for (int64_t i = 0; i < n; i++) {
        hg_word c = cmp_fn ? ((HgFastCmpFn)cmp_fn)(ctx, x->items[i], y->items[i])
                           : (x->items[i] < y->items[i] ? -1
                              : x->items[i] > y->items[i] ? 1 : 0);
        if (c) return c < 0 ? -1 : 1;
    }
    return x->len < y->len ? -1 : x->len > y->len ? 1 : 0;
}
hg_word hg_fast_list_hash(hg_word l, hg_word hash_fn, hg_word ctx) {
    FastList *x = lbox(l);
    uint64_t h = 1469598103934665603ULL;
    for (int64_t i = 0; i < x->len; i++) {
        uint64_t v = hash_fn ? (uint64_t)((HgFastHashFn)hash_fn)(ctx, x->items[i])
                             : (uint64_t)x->items[i];
        h = hg_hash_mix(h, v);
    }
    return (hg_word)h;
}
hg_word hg_fast_list_contains(hg_word l, hg_word elem, hg_word eq_fn,
                              hg_word ctx) {
    FastList *x = lbox(l);
    for (int64_t i = 0; i < x->len; i++) {
        hg_word eq = eq_fn ? ((HgFastEqFn)eq_fn)(ctx, x->items[i], elem)
                            : x->items[i] == elem;
        if (eq) return 1;
    }
    return 0;
}
hg_word hg_fast_list_slice(hg_word l, hg_word start, hg_word end,
                           const char *file, hg_word line, hg_word col) {
    FastList *x = lbox(l);
    if (start < 0 || end < start || end > x->len)
        hg_panic_at(file, (int)line, (int)col, "slice out of bounds");
    FastList *n = list_alloc(end - start, x->clone_fn, x->drop_fn, x->ctx);
    n->len = end - start;
    for (int64_t i = 0; i < n->len; i++)
        n->items[i] = hg_fast_clone_via(x->clone_fn, x->ctx,
                                        x->items[start + i]);
    return (hg_word)n;
}
hg_word hg_fast_chars_collect(hg_word c) {
    HgList raw = hg_chars_collect(((FastChars *)c)->it);
    FastList *n = list_alloc((int64_t)hg_list_len(raw), 0, 0, 0);
    n->len = (int64_t)hg_list_len(raw);
    for (int64_t i = 0; i < n->len; i++)
        n->items[i] = *(int32_t *)hg_list_get_unchecked(raw, (size_t)i);
    hg_list_drop(raw);
    return (hg_word)n;
}

/* ---- Span (snapshot of cloned words) ---- */
typedef struct FastSpan {
    _Atomic int64_t rc;
    int64_t len;
    hg_word clone_fn, drop_fn, ctx;
    hg_word items[];
} FastSpan;
static FastSpan *span_alloc(int64_t len, hg_word clone_fn, hg_word drop_fn,
                            hg_word ctx) {
    FastSpan *s = xcalloc(1, sizeof *s + (size_t)(len > 0 ? len : 1) * 8);
    atomic_init(&s->rc, 1);
    s->len = len;
    s->clone_fn = clone_fn; s->drop_fn = drop_fn; s->ctx = ctx;
    return s;
}
hg_word hg_fast_list_span(hg_word l) {
    FastList *x = lbox(l);
    FastSpan *s = span_alloc(x->len, x->clone_fn, x->drop_fn, x->ctx);
    for (int64_t i = 0; i < x->len; i++)
        s->items[i] = hg_fast_clone_via(x->clone_fn, x->ctx, x->items[i]);
    return (hg_word)s;
}
hg_word hg_fast_string_span(hg_word s) {
    HgString x = *sbox(s);
    FastSpan *sp = span_alloc((int64_t)x.len, 0, 0, 0);
    for (size_t i = 0; i < x.len; i++) sp->items[i] = (uint8_t)x.data[i];
    return (hg_word)sp;
}
hg_word hg_fast_span_clone(hg_word s) {
    atomic_fetch_add_explicit(&((FastSpan *)s)->rc, 1, memory_order_seq_cst);
    return s;
}
void hg_fast_span_drop(hg_word s) {
    if (!s) return;
    FastSpan *x = (FastSpan *)s;
    if (atomic_fetch_sub_explicit(&x->rc, 1, memory_order_seq_cst) != 1)
        return;
    for (int64_t i = 0; i < x->len; i++)
        hg_fast_drop_via(x->drop_fn, x->ctx, x->items[i]);
    free(x);
}
hg_word hg_fast_span_len(hg_word s) { return ((FastSpan *)s)->len; }
hg_word hg_fast_span_elem_ptr(hg_word s, hg_word i,
                              const char *file, hg_word line, hg_word col) {
    FastSpan *x = (FastSpan *)s;
    if (i < 0 || i >= x->len)
        hg_panic_at(file, (int)line, (int)col, "index out of bounds");
    return (hg_word)&x->items[i];
}
hg_word hg_fast_span_get_opt(hg_word s, hg_word i, hg_word *out) {
    FastSpan *x = (FastSpan *)s;
    if (i < 0 || i >= x->len) return 0;
    *out = x->items[i];
    return 1;
}
hg_word hg_fast_span_slice(hg_word s, hg_word start, hg_word end,
                           const char *file, hg_word line, hg_word col) {
    FastSpan *x = (FastSpan *)s;
    if (start < 0 || end < start || end > x->len)
        hg_panic_at(file, (int)line, (int)col, "slice out of bounds");
    FastSpan *n = span_alloc(end - start, x->clone_fn, x->drop_fn, x->ctx);
    for (int64_t i = 0; i < n->len; i++)
        n->items[i] = hg_fast_clone_via(x->clone_fn, x->ctx,
                                        x->items[start + i]);
    return (hg_word)n;
}

/* ---- Map/Set over word lists ---- */
static int64_t map_find(FastList *x, hg_word key, hg_word eq_fn, hg_word ctx) {
    for (int64_t i = 0; i < x->len; i++) {
        hg_word *pair = (hg_word *)x->items[i];
        hg_word eq = eq_fn ? ((HgFastEqFn)eq_fn)(ctx, pair[0], key)
                            : pair[0] == key;
        if (eq) return i;
    }
    return -1;
}
hg_word hg_fast_map_insert(hg_word *place, hg_word key, hg_word value,
                           hg_word eq_fn, hg_word ctx, hg_word key_drop_fn,
                           hg_word *had) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    int64_t i = map_find(x, key, eq_fn, ctx);
    if (i >= 0) {
        hg_word *pair = (hg_word *)x->items[i];
        hg_word old = pair[1];
        pair[1] = value;
        hg_fast_drop_via(key_drop_fn, ctx, key);
        *had = 1;
        return old;
    }
    hg_word *pair = xcalloc(2, 8);
    pair[0] = key; pair[1] = value;
    hg_fast_list_push(place, (hg_word)pair);
    *had = 0;
    return 0;
}
hg_word hg_fast_map_get(hg_word m, hg_word key, hg_word eq_fn, hg_word ctx,
                        hg_word val_clone_fn, hg_word clone_ctx,
                        hg_word *out) {
    FastList *x = lbox(m);
    int64_t i = map_find(x, key, eq_fn, ctx);
    if (i < 0) return 0;
    hg_word *pair = (hg_word *)x->items[i];
    *out = hg_fast_clone_via(val_clone_fn, clone_ctx, pair[1]);
    return 1;
}
hg_word hg_fast_map_remove(hg_word *place, hg_word key, hg_word eq_fn,
                           hg_word ctx, hg_word key_drop_fn, hg_word *out) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    int64_t i = map_find(x, key, eq_fn, ctx);
    if (i < 0) return 0;
    hg_word *pair = (hg_word *)x->items[i];
    *out = pair[1];
    hg_fast_drop_via(key_drop_fn, ctx, pair[0]);
    free(pair);
    memmove(&x->items[i], &x->items[i + 1], (size_t)(x->len - i - 1) * 8);
    x->len--;
    return 1;
}
hg_word hg_fast_map_contains(hg_word m, hg_word key, hg_word eq_fn,
                             hg_word ctx) {
    return map_find(lbox(m), key, eq_fn, ctx) >= 0;
}
hg_word hg_fast_set_insert(hg_word *place, hg_word elem, hg_word eq_fn,
                           hg_word ctx, hg_word drop_fn) {
    if (hg_fast_list_contains(*place, elem, eq_fn, ctx)) {
        hg_fast_drop_via(drop_fn, ctx, elem);
        return 0;
    }
    hg_fast_list_push(place, elem);
    return 1;
}
hg_word hg_fast_set_remove(hg_word *place, hg_word elem, hg_word eq_fn,
                           hg_word ctx, hg_word drop_fn) {
    list_ensure_unique(place);
    FastList *x = lbox(*place);
    for (int64_t i = 0; i < x->len; i++) {
        hg_word eq = eq_fn ? ((HgFastEqFn)eq_fn)(ctx, x->items[i], elem)
                            : x->items[i] == elem;
        if (eq) {
            hg_fast_drop_via(drop_fn, ctx, x->items[i]);
            memmove(&x->items[i], &x->items[i + 1],
                    (size_t)(x->len - i - 1) * 8);
            x->len--;
            return 1;
        }
    }
    return 0;
}
hg_word hg_fast_set_contains(hg_word s, hg_word elem, hg_word eq_fn,
                             hg_word ctx) {
    return hg_fast_list_contains(s, elem, eq_fn, ctx);
}

/* ---- closures ---- */
/* env box: [fn, rc, drop_fn, captures...] */
hg_word hg_fast_closure_retain(hg_word env) {
    if (env) atomic_fetch_add_explicit((_Atomic int64_t *)env + 1, 1,
                                       memory_order_seq_cst);
    return env;
}
void hg_fast_closure_release(hg_word env) {
    if (!env) return;
    hg_word *e = (hg_word *)env;
    if (atomic_fetch_sub_explicit((_Atomic int64_t *)env + 1, 1,
                                  memory_order_seq_cst) != 1)
        return;
    void (*drop_fn)(hg_word) = (void (*)(hg_word))e[2];
    if (drop_fn) drop_fn(env);
    else free(e);
}
void hg_fast_closure_drop_env(hg_word env) { free((void *)env); }

/* ---- tasks / scope / select bridges ---- */
typedef struct { hg_word fn, env, drop_env; } SpawnEnv;
static void *spawn_trampoline(void *cenv) {
    SpawnEnv *s = cenv;
    hg_word (*wrap)(hg_word) = (hg_word (*)(hg_word))s->fn;
    return (void *)wrap(s->env);
}
static void spawn_drop(void *cenv) {
    SpawnEnv *s = cenv;
    void (*drop_fn)(hg_word) = (void (*)(hg_word))s->drop_env;
    /* env ownership: closure release semantics (rc in env[1]) */
    hg_fast_closure_release(s->env);
    (void)drop_fn;
}
static HgClosure make_spawn_closure(hg_word fn, hg_word env, hg_word drop_env) {
    HgClosure c = hg_closure_new((void *)spawn_trampoline, sizeof(SpawnEnv),
                                 spawn_drop, NULL);
    SpawnEnv *s = c.env;
    s->fn = fn; s->env = env; s->drop_env = drop_env;
    return c;
}
hg_word hg_fast_task_spawn(hg_word fn, hg_word env, hg_word drop_env) {
    return (hg_word)hg_task_spawn(make_spawn_closure(fn, env, drop_env));
}
hg_word hg_fast_scope_spawn(hg_word scope, hg_word fn, hg_word env,
                            hg_word drop_env) {
    return (hg_word)hg_scope_spawn((void *)scope,
                                   make_spawn_closure(fn, env, drop_env));
}
hg_word hg_fast_join(hg_word handle, hg_word clone_fn, hg_word ctx,
                     hg_word *out) {
    void *box = NULL;
    HgPanicInfo info;
    memset(&info, 0, sizeof info);
    if (!hg_join_wait((void *)handle, &box, &info)) {
        *out = hg_fast_string_from_cstr(info.msg);
        return 0;
    }
    hg_word v = box ? *(hg_word *)hg_box_data(box) : 0;
    *out = hg_fast_clone_via(clone_fn, ctx, v);
    if (box) hg_box_release(box);
    return 1;
}
hg_word hg_fast_scope_join_all(hg_word scope, hg_word *out) {
    HgPanicInfo info;
    memset(&info, 0, sizeof info);
    if (!hg_scope_join_all((void *)scope, &info)) {
        *out = hg_fast_string_from_cstr(info.msg);
        return 0;
    }
    return 1;
}
hg_word hg_fast_chan_select(hg_word receivers_list, hg_word *out_value) {
    FastList *x = lbox(receivers_list);
    void **handles = xmalloc((size_t)(x->len > 0 ? x->len : 1) * sizeof(void *));
    for (int64_t i = 0; i < x->len; i++) handles[i] = (void *)x->items[i];
    hg_word v = 0;
    int64_t idx = hg_chan_select_any(handles, x->len, &v);
    free(handles);
    *out_value = v;
    return idx;
}

/* ---- misc ---- */
static hg_word string_clone_adapter(hg_word ctx, hg_word v) {
    (void)ctx; return hg_fast_string_clone(v);
}
static void string_drop_adapter(hg_word ctx, hg_word v) {
    (void)ctx; hg_fast_string_drop(v);
}
hg_word hg_fast_process_args(void) {
    HgList raw = hg_rt_process_args();
    FastList *n = list_alloc((int64_t)hg_list_len(raw),
                             (hg_word)string_clone_adapter,
                             (hg_word)string_drop_adapter, 0);
    n->len = (int64_t)hg_list_len(raw);
    for (int64_t i = 0; i < n->len; i++) {
        HgString s = *(HgString *)hg_list_get_unchecked(raw, (size_t)i);
        n->items[i] = string_box(hg_string_clone(s));
    }
    hg_list_drop(raw);
    return (hg_word)n;
}
hg_word hg_fast_panic_error_box(const char *msg) {
    return hg_fast_string_from_cstr(msg ? msg : "panic");
}
void hg_fast_assert(hg_word cond, const char *file, hg_word line, hg_word col) {
    if (!cond) hg_panic_at(file, (int)line, (int)col, "assertion failed");
}
void hg_fast_unreachable(const char *file, hg_word line, hg_word col) {
    hg_panic_at(file, (int)line, (int)col, "unreachable");
}
void hg_fast_panic_string_box(hg_word s, const char *file, hg_word line,
                              hg_word col) {
    HgString x = *sbox(s);
    char *buf = xmalloc(x.len + 1);
    memcpy(buf, x.data, x.len);
    buf[x.len] = 0;
    hg_panic_at(file, (int)line, (int)col, buf);
}

/* ---- checked arithmetic dispatch ---- */
#define CHECKED_OP(NAME)                                                     \
    hg_word hg_fast_checked_##NAME(hg_word a, hg_word b, hg_word bits,       \
                                   hg_word is_signed, const char *file,      \
                                   hg_word line, hg_word col) {              \
        int l = (int)line, c = (int)col;                                     \
        if (is_signed) {                                                     \
            switch (bits) {                                                  \
            case 8: return hg_checked_##NAME##_i8((int8_t)a, (int8_t)b, file, l, c); \
            case 16: return hg_checked_##NAME##_i16((int16_t)a, (int16_t)b, file, l, c); \
            case 32: return hg_checked_##NAME##_i32((int32_t)a, (int32_t)b, file, l, c); \
            default: return hg_checked_##NAME##_i64(a, b, file, l, c);       \
            }                                                                \
        }                                                                    \
        switch (bits) {                                                      \
        case 8: return hg_checked_##NAME##_u8((uint8_t)a, (uint8_t)b, file, l, c); \
        case 16: return hg_checked_##NAME##_u16((uint16_t)a, (uint16_t)b, file, l, c); \
        case 32: return hg_checked_##NAME##_u32((uint32_t)a, (uint32_t)b, file, l, c); \
        default: return (hg_word)hg_checked_##NAME##_u64((uint64_t)a, (uint64_t)b, file, l, c); \
        }                                                                    \
    }
CHECKED_OP(add) CHECKED_OP(sub) CHECKED_OP(mul)
CHECKED_OP(div) CHECKED_OP(mod) CHECKED_OP(shl) CHECKED_OP(shr)
#undef CHECKED_OP
hg_word hg_fast_checked_neg(hg_word a, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col) {
    int l = (int)line, c = (int)col;
    if (is_signed) {
        switch (bits) {
        case 8: return hg_checked_neg_i8((int8_t)a, file, l, c);
        case 16: return hg_checked_neg_i16((int16_t)a, file, l, c);
        case 32: return hg_checked_neg_i32((int32_t)a, file, l, c);
        default: return hg_checked_neg_i64(a, file, l, c);
        }
    }
    switch (bits) {
    case 8: return hg_checked_neg_u8((uint8_t)a, file, l, c);
    case 16: return hg_checked_neg_u16((uint16_t)a, file, l, c);
    case 32: return hg_checked_neg_u32((uint32_t)a, file, l, c);
    default: return (hg_word)hg_checked_neg_u64((uint64_t)a, file, l, c);
    }
}

/* ---- dictionary dispatch (11-word HgFastDict) ---- */
typedef struct {
    hg_word clone, drop, cmp, eq, hash, display, methods, method_count;
    const char *type_name, *trait_name;
    hg_word ctx;
} FastDict;
hg_word hg_fast_dict_eq(hg_word dict, hg_word a, hg_word b) {
    FastDict *d = (FastDict *)dict;
    if (!d) return a == b;
    if (d->eq) return ((HgFastEqFn)d->eq)(d->ctx, a, b);
    if (d->cmp) return ((HgFastCmpFn)d->cmp)(d->ctx, a, b) == 0;
    return a == b;
}
hg_word hg_fast_dict_cmp(hg_word dict, hg_word a, hg_word b) {
    FastDict *d = (FastDict *)dict;
    if (!d || !d->cmp) return 0;
    return ((HgFastCmpFn)d->cmp)(d->ctx, a, b);
}
hg_word hg_fast_dict_hash(hg_word dict, hg_word v) {
    FastDict *d = (FastDict *)dict;
    if (!d || !d->hash) return (hg_word)hg_hash_mix(0, (uint64_t)v);
    return ((HgFastHashFn)d->hash)(d->ctx, v);
}
hg_word hg_fast_dict_display(hg_word dict, hg_word v) {
    FastDict *d = (FastDict *)dict;
    if (!d || !d->display)
        return hg_fast_string_from_cstr(d && d->type_name ? d->type_name : "?");
    return ((HgFastCloneFn)d->display)(d->ctx, v);
}

/* ---- io + __rt_* bridges ---- */
void hg_fast_print(hg_word s) { hg_rt_print(*sbox(s)); }
void hg_fast_println(hg_word s) { hg_rt_println(*sbox(s)); }
void hg_fast_eprintln(hg_word s) { hg_rt_eprintln(*sbox(s)); }
static hg_word store_string_out(hg_word *place, HgString s) {
    hg_fast_string_drop(*place);
    *place = string_box(s);
    return 1;
}
hg_word hg_fast_rt_read_line(hg_word *out, hg_word *msg, hg_word *code) {
    HgString o = {0}, m = {0};
    bool ok = hg_rt_read_line(&o, &m, code);
    if (ok) store_string_out(out, o);
    else store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_file_open(hg_word path, hg_word create, hg_word *handle,
                             hg_word *msg, hg_word *code) {
    HgString m = {0};
    bool ok = hg_rt_file_open(*sbox(path), create != 0, handle, &m, code);
    if (!ok) store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_file_read_to_string(hg_word handle, hg_word *out,
                                       hg_word *msg, hg_word *code) {
    HgString o = {0}, m = {0};
    bool ok = hg_rt_file_read_to_string(handle, &o, &m, code);
    if (ok) store_string_out(out, o); else store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_file_write(hg_word handle, hg_word data, hg_word *written,
                              hg_word *msg, hg_word *code) {
    HgString m = {0};
    uint64_t w = 0;
    bool ok = hg_rt_file_write(handle, *sbox(data), &w, &m, code);
    *written = (hg_word)w;
    if (!ok) store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_file_sync(hg_word handle, hg_word *msg, hg_word *code) {
    HgString m = {0};
    bool ok = hg_rt_file_sync(handle, &m, code);
    if (!ok) store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_file_close(hg_word handle, hg_word *msg, hg_word *code) {
    HgString m = {0};
    bool ok = hg_rt_file_close(handle, &m, code);
    if (!ok) store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_file_release(hg_word handle, hg_word *msg, hg_word *code) {
    HgString m = {0};
    bool ok = hg_rt_file_release(handle, &m, code);
    if (!ok) store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_fs_read_to_string(hg_word path, hg_word *out,
                                     hg_word *msg, hg_word *code) {
    HgString o = {0}, m = {0};
    bool ok = hg_rt_fs_read_to_string(*sbox(path), &o, &m, code);
    if (ok) store_string_out(out, o); else store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_fs_write_string(hg_word path, hg_word data,
                                   hg_word *msg, hg_word *code) {
    HgString m = {0};
    bool ok = hg_rt_fs_write_string(*sbox(path), *sbox(data), &m, code);
    if (!ok) store_string_out(msg, m);
    return ok;
}
hg_word hg_fast_rt_fs_exists(hg_word path) {
    return hg_rt_fs_exists(*sbox(path));
}
hg_word hg_fast_rt_process_run(hg_word cmd, hg_word args, hg_word *status,
                               hg_word *out, hg_word *err,
                               hg_word *msg, hg_word *code) {
    /* args: fast List<String> -> HgList of HgString (borrowed headers) */
    FastList *x = lbox(args);
    HgList raw = hg_list_new_typed(sizeof(HgString), hg_elem_clone_string,
                                   hg_elem_drop_string);
    for (int64_t i = 0; i < x->len; i++) {
        HgString s = hg_string_clone(*sbox(x->items[i]));
        hg_list_push_copy(&raw, &s, sizeof s);
    }
    HgString o = {0}, e = {0}, m = {0};
    bool ok = hg_rt_process_run(*sbox(cmd), raw, status, &o, &e, &m, code);
    hg_list_drop(raw);
    if (ok) { store_string_out(out, o); store_string_out(err, e); }
    else store_string_out(msg, m);
    return ok;
}

/* ---- test harness ---- */
hg_word hg_fast_run_test(hg_word fn, const char *name) {
    HgPanicFrame frame;
    hg_panic_push(&frame);
    volatile int ok = 1;
    if (setjmp(frame.buf) == 0) {
        ((void (*)(void))fn)();
    } else {
        ok = 0;
        HgPanicInfo info;
        memset(&info, 0, sizeof info);
        hg_panic_capture(&info);
        fprintf(stderr, "test %s... FAILED\n  panic: %s\n  --> %s:%d:%d\n",
                name, info.msg, info.file, info.line, info.col);
    }
    hg_panic_pop(&frame);
    if (ok) printf("test %s... ok\n", name);
    fflush(stdout);
    return ok;
}
void hg_fast_printf3(const char *fmt, hg_word a, hg_word b, hg_word c) {
    printf(fmt, (int)a, (int)b, (int)c);
    fflush(stdout);
}
