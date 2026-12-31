#ifndef HENG_RT_H
#define HENG_RT_H
/* Runtime ABI: contract between seed codegen and generated C (M1-PLAN §2).
   Changes must stay in sync with stage1. */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct { char *data; size_t len; } HgString;   /* UTF-8, NUL-terminated */
typedef struct { void **items; size_t len, cap; } HgList; /* boxed elements */

HgString hg_string_from_cstr(const char *s);
HgString hg_string_concat(HgString a, HgString b);
HgString hg_string_concat2(HgString a, HgString b, bool drop_a, bool drop_b);
HgString hg_string_from_i64(int64_t v);
HgString hg_string_from_u64(uint64_t v);
HgString hg_string_from_f64(double v, const char *fmt); /* fmt: NULL/.2/>10/04/x/? */
HgString hg_string_from_bool(bool v);
HgString hg_string_from_char(int32_t cp);
size_t hg_string_len(HgString s);
bool hg_string_is_empty(HgString s);
bool hg_string_eq(HgString a, HgString b);
void hg_string_drop(HgString s);
bool hg_parse_f64(HgString s, double *out);

HgList hg_list_new(void);
void hg_list_push_copy(HgList *list, const void *elem, size_t elem_size);
void *hg_list_get(HgList list, size_t i); /* panics on OOB */
size_t hg_list_len(HgList list);
void hg_list_drop(HgList list);

void *hg_shared_new(const void *elem, size_t elem_size);
void hg_print(HgString s);
void hg_println(HgString s);
void hg_println_owned(HgString s, bool drop);
void hg_eprintln(HgString s);
void hg_panic(const char *msg);

#endif
