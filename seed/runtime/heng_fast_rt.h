#ifndef HENG_FAST_RT_H
#define HENG_FAST_RT_H
/* Fast-backend runtime ABI (M3-b, docs/FAST-BACKEND.md §2/§5).
   Every Heng value is one 64-bit word. Aggregates are pointers to
   heap boxes; String/Bytes boxes hold an HgString header, List/Map/Set
   boxes hold a COW word-list header, struct/enum/tuple/Option/Result
   boxes are plain word arrays (tag first for enums).
   Callback convention: clone/drop/cmp/eq/hash/display are word-style
   function pointers emitted by the compiler as synthetic SSA
   functions; ctx is an opaque word (usually a dictionary pointer)
   passed through untouched. */
#include "heng_rt.h"

typedef int64_t hg_word;
typedef hg_word (*HgFastCloneFn)(hg_word ctx, hg_word v);
typedef void (*HgFastDropFn)(hg_word ctx, hg_word v);
typedef hg_word (*HgFastCmpFn)(hg_word ctx, hg_word a, hg_word b); /* -1/0/1 */
typedef hg_word (*HgFastEqFn)(hg_word ctx, hg_word a, hg_word b);  /* 0/1 */
typedef hg_word (*HgFastHashFn)(hg_word ctx, hg_word v);

/* ---- generic boxes ---- */
hg_word hg_fast_alloc(hg_word nwords);          /* zeroed word array */
void hg_fast_free(hg_word p);
hg_word hg_fast_clone_via(hg_word fn, hg_word ctx, hg_word v); /* fn==0: identity */
void hg_fast_drop_via(hg_word fn, hg_word ctx, hg_word v);

/* ---- String / Bytes boxes (wrap HgString COW) ---- */
hg_word hg_fast_string_from_cstr(const char *s);
hg_word hg_fast_string_from_parts(const char *data, hg_word len);
hg_word hg_fast_string_clone(hg_word s);
void hg_fast_string_drop(hg_word s);
hg_word hg_fast_string_len(hg_word s);
hg_word hg_fast_string_is_empty(hg_word s);
hg_word hg_fast_string_eq(hg_word a, hg_word b);
hg_word hg_fast_string_contains(hg_word s, hg_word needle);
hg_word hg_fast_string_concat(hg_word a, hg_word b); /* borrows */
void hg_fast_string_push_str(hg_word *place, hg_word other);  /* borrows other */
void hg_fast_string_push_char(hg_word *place, hg_word cp);
void hg_fast_string_clear(hg_word *place);
hg_word hg_fast_string_slice(hg_word s, hg_word start, hg_word end,
                             const char *file, hg_word line, hg_word col);
hg_word hg_fast_string_parse_f64(hg_word s, hg_word *out_bits); /* 1 = Some */
hg_word hg_fast_string_from_i64(hg_word v, const char *fmt);
hg_word hg_fast_string_from_u64(hg_word v, const char *fmt);
hg_word hg_fast_string_from_f64(hg_word bits, const char *fmt);
hg_word hg_fast_string_from_bool(hg_word v);
hg_word hg_fast_string_from_char(hg_word cp);
hg_word hg_fast_string_debug(hg_word s);        /* quoted+escaped */
hg_word hg_fast_string_pad(hg_word s, const char *fmt); /* takes ownership */
hg_word hg_fast_bytes_from_string(hg_word s);   /* clone header */
hg_word hg_fast_string_from_bytes(hg_word s);
hg_word hg_fast_string_index(hg_word s, hg_word i,
                             const char *file, hg_word line, hg_word col); /* u8 */

/* ---- Chars iterator box ---- */
hg_word hg_fast_chars_new(hg_word s);           /* takes ownership of s */
hg_word hg_fast_chars_clone(hg_word c);
void hg_fast_chars_drop(hg_word c);
hg_word hg_fast_chars_next(hg_word *place, hg_word *out_cp); /* 1 = Some */
hg_word hg_fast_chars_collect(hg_word c);       /* List<char>, borrows */

/* ---- COW word list (List/Map/Set backing) ---- */
hg_word hg_fast_list_new(hg_word clone_fn, hg_word drop_fn, hg_word ctx);
hg_word hg_fast_list_clone(hg_word l);
void hg_fast_list_drop(hg_word l);
hg_word hg_fast_list_len(hg_word l);
hg_word hg_fast_list_is_empty(hg_word l);
void hg_fast_list_push(hg_word *place, hg_word elem); /* takes ownership */
hg_word hg_fast_list_elem_ptr(hg_word l, hg_word i,
                              const char *file, hg_word line, hg_word col);
hg_word hg_fast_list_get_opt(hg_word l, hg_word i, hg_word *out); /* borrowed elem */
void hg_fast_list_sort(hg_word *place, hg_word cmp_fn, hg_word ctx);
hg_word hg_fast_list_remove_at(hg_word *place, hg_word i,
                               const char *file, hg_word line, hg_word col);
void hg_fast_list_clear(hg_word *place);
hg_word hg_fast_list_eq(hg_word a, hg_word b, hg_word eq_fn, hg_word ctx);
hg_word hg_fast_list_cmp(hg_word a, hg_word b, hg_word cmp_fn, hg_word ctx);
hg_word hg_fast_list_hash(hg_word l, hg_word hash_fn, hg_word ctx);
hg_word hg_fast_list_span(hg_word l);           /* Span box, snapshot */
hg_word hg_fast_string_span(hg_word s);         /* Span<u8> box */

/* ---- Span box ---- */
hg_word hg_fast_span_clone(hg_word s);
void hg_fast_span_drop(hg_word s);
hg_word hg_fast_span_len(hg_word s);
hg_word hg_fast_span_elem_ptr(hg_word s, hg_word i,
                              const char *file, hg_word line, hg_word col);
hg_word hg_fast_span_get_opt(hg_word s, hg_word i, hg_word *out);
hg_word hg_fast_span_slice(hg_word s, hg_word start, hg_word end,
                           const char *file, hg_word line, hg_word col);

/* ---- Map/Set over word lists (linear Eq scan, insertion order) ---- */
/* Map entries are 2-word pair boxes [key, value]. insert returns the
   previous value word or 0 with *had = 0; takes ownership of key/value
   (on replace the passed key is dropped via key_drop). */
hg_word hg_fast_map_insert(hg_word *place, hg_word key, hg_word value,
                           hg_word eq_fn, hg_word ctx, hg_word key_drop_fn,
                           hg_word *had);
hg_word hg_fast_map_get(hg_word m, hg_word key, hg_word eq_fn, hg_word ctx,
                        hg_word val_clone_fn, hg_word clone_ctx,
                        hg_word *out); /* 1 = Some, cloned value */
hg_word hg_fast_map_remove(hg_word *place, hg_word key, hg_word eq_fn,
                           hg_word ctx, hg_word key_drop_fn,
                           hg_word *out); /* 1 = Some, owned */
hg_word hg_fast_map_contains(hg_word m, hg_word key, hg_word eq_fn, hg_word ctx);
hg_word hg_fast_set_insert(hg_word *place, hg_word elem, hg_word eq_fn,
                           hg_word ctx, hg_word drop_fn); /* 1 = changed */
hg_word hg_fast_set_remove(hg_word *place, hg_word elem, hg_word eq_fn,
                           hg_word ctx, hg_word drop_fn);
hg_word hg_fast_set_contains(hg_word s, hg_word elem, hg_word eq_fn, hg_word ctx);

/* ---- closures / tasks (bridge to HgClosure erased ABI) ---- */
/* env box layout: [fn, capture...]; drop_env is a synthetic
   void(void*) adapter that drops captures and frees the box. */
hg_word hg_fast_task_spawn(hg_word fn, hg_word env, hg_word drop_env);
hg_word hg_fast_scope_spawn(hg_word scope, hg_word fn, hg_word env,
                            hg_word drop_env);
/* join: consumes handle; returns 1 with *out = result word (owned,
   unboxed via dict clone) or 0 with *out = PanicError string box. */
hg_word hg_fast_join(hg_word handle, hg_word clone_fn, hg_word ctx,
                     hg_word *out);
/* scope join-all: 1 = ok; 0 = panicked, *out = PanicError string box */
hg_word hg_fast_scope_join_all(hg_word scope, hg_word *out);

/* ---- channel select (conc-06): receivers are word array in a list box
   of Receiver handles; returns Option<(i64,T)> box or 0-tag box.
   elem_drop adapter drops queued values of the taken element type. */
hg_word hg_fast_chan_select(hg_word receivers_list, hg_word *out_value);

/* ---- misc bridges ---- */
hg_word hg_fast_process_args(void);             /* List<String> box */
hg_word hg_fast_panic_error_box(const char *msg); /* string box */
void hg_fast_assert(hg_word cond, const char *file, hg_word line, hg_word col);
void hg_fast_unreachable(const char *file, hg_word line, hg_word col);
/* checked arithmetic with word semantics (panic messages match rt) */
hg_word hg_fast_checked_add(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_sub(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_mul(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_div(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_mod(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_neg(hg_word a, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_shl(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);
hg_word hg_fast_checked_shr(hg_word a, hg_word b, hg_word bits, hg_word is_signed,
                            const char *file, hg_word line, hg_word col);


/* ---- additions: closures, dict dispatch, string compare/hash ---- */
hg_word hg_fast_closure_retain(hg_word env);
void hg_fast_closure_release(hg_word env);
hg_word hg_fast_string_cmp(hg_word a, hg_word b);
hg_word hg_fast_string_hash(hg_word s);
hg_word hg_fast_string_debug_char(hg_word cp);
/* dictionary dispatch (HgFastDict layout in docs/FAST-BACKEND.md §4);
   NULL slots fall back: eq via cmp, cmp 0, hash of word, display
   type name. */
hg_word hg_fast_dict_eq(hg_word dict, hg_word a, hg_word b);
hg_word hg_fast_dict_cmp(hg_word dict, hg_word a, hg_word b);
hg_word hg_fast_dict_hash(hg_word dict, hg_word v);
hg_word hg_fast_dict_display(hg_word dict, hg_word v);

/* ---- io + __rt_* bridges (word-box places) ---- */
void hg_fast_print(hg_word s);
void hg_fast_println(hg_word s);
void hg_fast_eprintln(hg_word s);
hg_word hg_fast_rt_read_line(hg_word *out, hg_word *msg, hg_word *code);
hg_word hg_fast_rt_file_open(hg_word path, hg_word create, hg_word *handle,
                             hg_word *msg, hg_word *code);
hg_word hg_fast_rt_file_read_to_string(hg_word handle, hg_word *out,
                                       hg_word *msg, hg_word *code);
hg_word hg_fast_rt_file_write(hg_word handle, hg_word data, hg_word *written,
                              hg_word *msg, hg_word *code);
hg_word hg_fast_rt_file_sync(hg_word handle, hg_word *msg, hg_word *code);
hg_word hg_fast_rt_file_close(hg_word handle, hg_word *msg, hg_word *code);
hg_word hg_fast_rt_file_release(hg_word handle, hg_word *msg, hg_word *code);
hg_word hg_fast_rt_fs_read_to_string(hg_word path, hg_word *out,
                                     hg_word *msg, hg_word *code);
hg_word hg_fast_rt_fs_write_string(hg_word path, hg_word data,
                                   hg_word *msg, hg_word *code);
hg_word hg_fast_rt_process_run(hg_word cmd, hg_word args, hg_word *status,
                               hg_word *out, hg_word *err,
                               hg_word *msg, hg_word *code);
void hg_fast_panic_string_box(hg_word s, const char *file, hg_word line,
                              hg_word col);
hg_word hg_fast_list_contains(hg_word l, hg_word elem, hg_word eq_fn,
                              hg_word ctx);
void hg_fast_list_reverse(hg_word *place);
hg_word hg_fast_string_starts_with(hg_word s, hg_word prefix);
hg_word hg_fast_string_ends_with(hg_word s, hg_word suffix);
hg_word hg_fast_string_trim(hg_word s);
hg_word hg_fast_string_as_ptr(hg_word s);
hg_word hg_fast_chars_len(hg_word c);
hg_word hg_fast_list_slice(hg_word l, hg_word start, hg_word end,
                           const char *file, hg_word line, hg_word col);
void hg_fast_closure_drop_env(hg_word env); /* frees env box only */
hg_word hg_fast_cstring_from_string(hg_word s, hg_word *out);
hg_word hg_fast_cstr_from_ptr(hg_word p);
hg_word hg_fast_rt_fs_exists(hg_word path);
hg_word hg_fast_run_test(hg_word fn, const char *name);
void hg_fast_printf3(const char *fmt, hg_word a, hg_word b, hg_word c);

#endif
