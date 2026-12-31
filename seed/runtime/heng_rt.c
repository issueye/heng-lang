#include "heng_rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) hg_panic("out of memory");
    return p;
}
void hg_panic(const char *msg) {
    fprintf(stderr, "panic: %s\n", msg);
    exit(101);
}
static HgString string_from_parts(const char *data, size_t len) {
    HgString s;
    s.data = xmalloc(len + 1);
    memcpy(s.data, data, len);
    s.data[len] = 0;
    s.len = len;
    return s;
}
HgString hg_string_from_cstr(const char *s) { return string_from_parts(s, strlen(s)); }
HgString hg_string_concat(HgString a, HgString b) {
    HgString s;
    s.len = a.len + b.len;
    s.data = xmalloc(s.len + 1);
    memcpy(s.data, a.data, a.len);
    memcpy(s.data + a.len, b.data, b.len);
    s.data[s.len] = 0;
    return s;
}
HgString hg_string_concat2(HgString a, HgString b, bool drop_a, bool drop_b) {
    HgString s = hg_string_concat(a, b);
    if (drop_a) free(a.data);
    if (drop_b) free(b.data);
    return s;
}
HgString hg_string_from_i64(int64_t v) {
    char buf[32]; snprintf(buf, sizeof buf, "%lld", (long long)v);
    return hg_string_from_cstr(buf);
}
HgString hg_string_from_u64(uint64_t v) {
    char buf[32]; snprintf(buf, sizeof buf, "%llu", (unsigned long long)v);
    return hg_string_from_cstr(buf);
}
HgString hg_string_from_f64(double v, const char *fmt) {
    char buf[128];
    if (fmt && fmt[0] == '.' ) {
        int prec = atoi(fmt + 1);
        snprintf(buf, sizeof buf, "%.*f", prec, v);
    } else if (fmt && fmt[0] == '>') {
        int width = atoi(fmt + 1);
        snprintf(buf, sizeof buf, "%*g", width, v);
    } else if (fmt && strcmp(fmt, "x") == 0) {
        snprintf(buf, sizeof buf, "%llx", (unsigned long long)v);
    } else {
        snprintf(buf, sizeof buf, "%g", v);
        if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'n')) /* nan/inf */
            strncat(buf, ".0", sizeof buf - strlen(buf) - 1);
    }
    return hg_string_from_cstr(buf);
}
HgString hg_string_from_bool(bool v) { return hg_string_from_cstr(v ? "true" : "false"); }
HgString hg_string_from_char(int32_t cp) {
    char buf[8]; int n = 0;
    unsigned c = (unsigned)cp;
    if (c < 0x80) buf[n++] = (char)c;
    else if (c < 0x800) { buf[n++] = (char)(0xC0 | (c >> 6)); buf[n++] = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { buf[n++] = (char)(0xE0 | (c >> 12)); buf[n++] = (char)(0x80 | ((c >> 6) & 63)); buf[n++] = (char)(0x80 | (c & 63)); }
    else { buf[n++] = (char)(0xF0 | (c >> 18)); buf[n++] = (char)(0x80 | ((c >> 12) & 63)); buf[n++] = (char)(0x80 | ((c >> 6) & 63)); buf[n++] = (char)(0x80 | (c & 63)); }
    return string_from_parts(buf, (size_t)n);
}
size_t hg_string_len(HgString s) { return s.len; }
bool hg_string_is_empty(HgString s) { return s.len == 0; }
bool hg_string_eq(HgString a, HgString b) {
    return a.len == b.len && memcmp(a.data, b.data, a.len) == 0;
}
void hg_string_drop(HgString s) { free(s.data); }
bool hg_parse_f64(HgString s, double *out) {
    if (s.len == 0) return false;
    char *end = NULL;
    double v = strtod(s.data, &end);
    if (end != s.data + s.len) return false;
    *out = v;
    return true;
}

HgList hg_list_new(void) { HgList l = { NULL, 0, 0 }; return l; }
void hg_list_push_copy(HgList *list, const void *elem, size_t elem_size) {
    if (list->len == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 8;
        list->items = realloc(list->items, list->cap * sizeof(void *));
        if (!list->items) hg_panic("out of memory");
    }
    void *copy = xmalloc(elem_size);
    memcpy(copy, elem, elem_size);
    list->items[list->len++] = copy;
}
void *hg_list_get(HgList list, size_t i) {
    if (i >= list.len) hg_panic("index out of bounds");
    return list.items[i];
}
size_t hg_list_len(HgList list) { return list.len; }
void hg_list_drop(HgList list) {
    for (size_t i = 0; i < list.len; i++) free(list.items[i]);
    free(list.items);
}
void *hg_shared_new(const void *elem, size_t elem_size) {
    void *copy = xmalloc(elem_size);
    memcpy(copy, elem, elem_size);
    return copy;
}
void hg_print(HgString s) { fwrite(s.data, 1, s.len, stdout); }
void hg_println(HgString s) { fwrite(s.data, 1, s.len, stdout); fputc('\n', stdout); }
void hg_println_owned(HgString s, bool drop) {
    hg_println(s);
    if (drop) free(s.data);
}
void hg_eprintln(HgString s) { fwrite(s.data, 1, s.len, stderr); fputc('\n', stderr); }
