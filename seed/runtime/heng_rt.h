#ifndef HENG_RT_H
#define HENG_RT_H
/* Runtime ABI: contract between seed codegen and generated C (M1-PLAN §2).
   Changes must stay in sync with stage1.

   S3 COW representation: HgString/HgList values are small headers pointing at
   a reference-counted buffer. Copying a value shares the buffer (clone =
   retain); the first mutation through a place calls *_ensure_unique, which
   copies the buffer (cloning elements for lists) when it is shared, giving
   value semantics. `data`/`items`+`len` are cached views of the buffer at
   the time this header was produced; after a COW mutation only the mutated
   place's header is refreshed, aliases keep viewing their snapshot buffer. */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <setjmp.h>
#include <stdatomic.h>

typedef struct HgStrBuf {
    _Atomic size_t rc;
    size_t len;
    size_t cap;        /* capacity of data[] excluding NUL */
    char data[];
} HgStrBuf;
typedef struct { char *data; size_t len; HgStrBuf *buf; } HgString; /* UTF-8, NUL-terminated; Bytes shares layout */

typedef void (*HgCloneFn)(void *elem);  /* retain/clone nested owned fields in place */
typedef void (*HgDropFn)(void *elem);   /* drop nested owned fields in place */
/* Cycle-collector tracing (S6): a trace callback enumerates the strong
   Shared/SyncShared edges reachable from a value. Weak edges are not
   reported. The visit callback receives the Shared box pointer. */
typedef void (*HgTraceVisit)(void *shared, void *ctx);
typedef void (*HgTraceFn)(void *elem, HgTraceVisit visit, void *ctx);
typedef struct HgListBuf {
    _Atomic size_t rc;
    size_t len;
    size_t cap;
    size_t elem_size;
    HgCloneFn clone_elem;
    HgDropFn drop_elem;
    void **items;      /* boxed elements, each elem_size bytes */
} HgListBuf;
typedef struct { void **items; size_t len; size_t cap; HgListBuf *buf; } HgList;

/* Span<T> view (S5 snapshot semantics): data points into a String/List
   buffer retained by `owner` (refcounted). Creating a span retains the
   COW buffer, so later mutation of the source copies instead of
   invalidating the span (autofix A2/A7 snapshot). Span values are owned:
   clone retains the owner, drop releases it. owner may be NULL for
   empty/static spans. */
typedef struct HgSpanOwner HgSpanOwner;
/* boxed=1: data is void** of boxed elements (List span); element access
   returns items[i] itself, not &items[i]. boxed=0: contiguous bytes
   (String/Bytes span), access returns data + i*elem_size. */
typedef struct { void *data; size_t len; size_t elem_size; HgSpanOwner *owner; int boxed; } HgSpan;

/* ---- panic + unwinding ----
   Generated functions push a frame; hg_panic_* longjmps to the innermost
   frame, whose cleanup label runs defer/drop guards, then rethrows.
   With no frame, the panic is printed and the process exits 101. */
typedef struct HgPanicFrame {
    jmp_buf buf;
    struct HgPanicFrame *prev;
} HgPanicFrame;
void hg_panic_push(HgPanicFrame *frame);
void hg_panic_pop(HgPanicFrame *frame);
void hg_panic_rethrow(void); /* after cleanup: propagate to next frame or exit 101 */
void hg_panic(const char *msg);
void hg_panic_at(const char *file, int line, int col, const char *msg);
void hg_panic_msg_at(const char *file, int line, int col, HgString msg); /* takes ownership */
/* S7: task threads capture a panic instead of exiting the process. */
typedef struct { char msg[512]; char file[256]; int line; int col; } HgPanicInfo;
bool hg_panic_capture(HgPanicInfo *out); /* copy+clear this thread's panic */
void hg_panic_raise_info(const HgPanicInfo *info); /* rethrow in this thread */

/* ---- String / Bytes (COW) ---- */
HgString hg_string_new(void);
HgString hg_string_from_cstr(const char *s);
HgString hg_string_from_parts(const char *data, size_t len);
HgString hg_string_clone(HgString s);          /* retain shared buffer */
void hg_string_drop(HgString s);               /* release; frees at rc 0 */
void hg_string_ensure_unique(HgString *s);     /* COW: copy buffer if shared */
HgString hg_string_concat(HgString a, HgString b); /* borrows inputs */
HgString hg_string_concat2(HgString a, HgString b, bool drop_a, bool drop_b);
void hg_string_push_str(HgString *s, HgString other); /* borrows other */
void hg_string_push_owned(HgString *s, HgString other); /* consumes other */
HgString hg_string_debug_char(int32_t cp);
uint64_t hg_hash_u64(uint64_t x);
uint64_t hg_hash_string(HgString s);
uint64_t hg_hash_mix(uint64_t h, uint64_t x);
void hg_string_push_char(HgString *s, int32_t cp);
void hg_string_clear(HgString *s);
HgString hg_string_slice(HgString s, size_t start, size_t end,
                         const char *file, int line, int col); /* byte range, panics OOB */
HgString hg_string_from_i64(int64_t v);
HgString hg_string_from_i64_fmt(int64_t v, const char *fmt);
HgString hg_string_from_u64(uint64_t v);
HgString hg_string_from_u64_fmt(uint64_t v, const char *fmt);
HgString hg_string_from_f64(double v, const char *fmt); /* fmt: NULL/.2/>10/04/x/? */
HgString hg_string_from_bool(bool v);
HgString hg_string_from_char(int32_t cp);
HgString hg_string_pad(HgString s, const char *fmt); /* width/align spec; takes ownership */
HgString hg_string_debug(HgString s);                /* quoted+escaped; borrows */
size_t hg_string_len(HgString s);
bool hg_string_is_empty(HgString s);
bool hg_string_eq(HgString a, HgString b);
bool hg_string_eq_cstr(HgString a, const char *b);
bool hg_string_contains(HgString s, HgString needle);
bool hg_parse_f64(HgString s, double *out);
int32_t hg_utf8_decode(const char *data, size_t len, size_t *advance); /* -1 at end/invalid */
/* char methods (SPEC §12.3 core): is_digit is ASCII 0-9 (lexer digit);
   is_alphabetic covers Unicode letter ranges (table in heng_rt.c);
   to_digit panics on a non-digit (return type is i64, not Option). */
bool hg_char_is_digit(int32_t cp);
bool hg_char_is_alphabetic(int32_t cp);
int64_t hg_char_to_digit_at(int32_t cp, const char *file, int line, int col);
/* Chars: owning UTF-8 iterator state (SPEC §12.3 Iterator::next).
   pos is a byte offset into s; clone retains s and copies pos. */
typedef struct { HgString s; size_t pos; } HgChars;
HgChars hg_chars_new(HgString s);            /* takes ownership of s */
HgChars hg_chars_clone(HgChars c);
void hg_chars_drop(HgChars c);
bool hg_chars_next(HgChars *c, int32_t *out); /* false at end */
size_t hg_chars_len(HgChars c);               /* remaining bytes */
HgList hg_chars_collect(HgChars chars);       /* remaining chars; borrows */
void hg_elem_clone_chars(void *elem);
void hg_elem_drop_chars(void *elem);

/* ---- List (COW) ---- */
HgList hg_list_new(void);
HgList hg_list_new_typed(size_t elem_size, HgCloneFn clone_elem, HgDropFn drop_elem);
HgList hg_list_clone(HgList l);                /* retain shared buffer */
void hg_list_drop(HgList l);                   /* release; drops elements at rc 0 */
void hg_list_ensure_unique(HgList *l);         /* COW: copy buffer+clone elements if shared */
void hg_list_push_copy(HgList *list, const void *elem, size_t elem_size); /* takes ownership of *elem contents */
void *hg_list_get(HgList list, size_t i);      /* panics on OOB (no location) */
void *hg_list_get_at(HgList list, size_t i, const char *file, int line, int col);
void *hg_list_get_opt(HgList list, size_t i);  /* NULL on OOB */
size_t hg_list_len(HgList list);
void hg_list_remove_at(HgList *l, size_t i); /* frees slot, no elem drop */
bool hg_list_is_empty(HgList list);
HgSpan hg_list_span(HgList list);
HgSpan hg_string_span(HgString s);             /* Span<u8> over bytes */
void *hg_span_get_at(HgSpan span, size_t i, const char *file, int line, int col);
void *hg_span_get_opt(HgSpan span, size_t i);
HgSpan hg_span_slice(HgSpan span, size_t start, size_t end,
                     const char *file, int line, int col);
HgSpan hg_span_clone(HgSpan span); /* retain owner */
void hg_span_drop(HgSpan span);    /* release owner */

void hg_list_sort_i64(HgList *l);
void hg_list_sort_f64(HgList *l);
void hg_list_sort_string(HgList *l);

/* ---- generic erasure: Box + dictionary passing + dyn (S4) ----
   Layout frozen in docs/DICT-LAYOUT.md. A type parameter value is a
   reference-counted Box (void*) carrying its concrete type dictionary;
   clone = retain, drop = release, mut access COW-unique-ifies.
   A trait dictionary adds a method thunk table (trait declaration order).
   dyn Trait is the fat pointer { Box, trait dictionary }. */
#define HG_DICT_ABI_VERSION 2 /* S6: appended trace slot for cycle collection */
typedef struct HgDict {
    size_t size;                                   /* concrete value bytes */
    void (*clone)(void *v);                        /* in-place clone */
    void (*drop)(void *v);                         /* in-place drop (no free) */
    int (*cmp)(const void *a, const void *b);      /* -1/0/1, NULL: no Ord */
    bool (*eq)(const void *a, const void *b);      /* NULL: no Eq */
    uint64_t (*hash)(const void *v);               /* NULL: no Hash */
    HgString (*display)(const void *v);            /* owned; NULL: no Display */
    const void *const *methods;                    /* trait thunks; NULL: type dict */
    size_t method_count;
    const char *type_name;
    const char *trait_name;                        /* NULL: type dict */
    HgTraceFn trace;                               /* strong Shared edges; NULL: none */
} HgDict;
typedef struct { void *data; const HgDict *dict; } HgDyn; /* data is a Box */

void *hg_box_new(const HgDict *dict, const void *src);
void *hg_box_new_move(const HgDict *dict, const void *src); /* no clone */ /* deep-clones *src in */
void *hg_box_retain(void *box);
void hg_box_release(void *box);
void *hg_box_data(void *box);
const HgDict *hg_box_dict(void *box);
void hg_box_ensure_unique(void **box);   /* COW: copy if shared */
bool hg_box_eq(void *a, void *b);        /* via type dict eq (fallback memcmp) */
int hg_box_cmp(void *a, void *b);        /* via type dict cmp, -1/0/1 */
uint64_t hg_box_hash(void *box);
HgString hg_box_display(void *box);      /* owned string */
void hg_box_trace(void *box, HgTraceVisit visit, void *ctx);
void hg_elem_clone_box(void *elem);      /* List<Box> callbacks */
void hg_elem_drop_box(void *elem);
void hg_elem_clone_dyn(void *elem);      /* List<dyn Trait> callbacks */
void hg_elem_drop_dyn(void *elem);

HgDyn hg_dyn_new(const HgDict *trait_dict, const void *src);
HgDyn hg_dyn_new_move(const HgDict *trait_dict, const void *src);
HgDyn hg_dyn_clone(HgDyn d);             /* internal deep clone of box content */
void hg_dyn_drop(HgDyn d);

/* sort via dictionary cmp: concrete elements vs Box elements */
void hg_list_sort_dict(HgList *l, const HgDict *dict);
void hg_list_sort_boxed(HgList *l);      /* elements are Boxes */

/* ---- Shared / SyncShared / Weak (S6) ----
   One box backs all three: Shared is a non-atomic strong handle,
   SyncShared is the same box with atomic counts plus a data mutex
   (upgrade is in place, so aliases keep identity), Weak is a weak
   handle to the same box. The data is dropped when the strong count
   reaches zero; the box memory is freed when both counts reach zero.
   Strong cycles are reclaimed by the trial-deletion collector below. */
void *hg_shared_new(const void *elem, size_t elem_size);
void *hg_shared_new_typed(const void *elem, size_t elem_size, HgDropFn drop_elem);
void *hg_shared_new_traced(const void *elem, size_t elem_size,
                           HgDropFn drop_elem, HgTraceFn trace_elem, bool sync);
void *hg_shared_clone(void *p);          /* strong retain */
void hg_shared_drop(void *p);            /* strong release */
void *hg_shared_data(void *p);
bool hg_shared_is_sync(void *p);
void *hg_shared_upgrade_sync(void *p);   /* takes ownership; same box, now sync */
void hg_shared_lock(void *p);            /* data mutex (SyncShared access) */
void hg_shared_unlock(void *p);
void *hg_weak_new(void *shared);         /* downgrade: weak retain */
void *hg_weak_clone(void *p);
void hg_weak_drop(void *p);
void *hg_weak_upgrade(void *p);          /* strong retain or NULL if dead */
void hg_shared_collect_cycles(void);     /* trial-deletion pass (also automatic) */
void hg_shared_set_cycle_collection(bool enabled); /* SPEC §6.7: default on */

/* ---- Mutex<T> (S6): unique-owner box with an OS mutex (hg_os.h) ---- */
void *hg_mutex_new_typed(const void *elem, size_t elem_size,
                         HgDropFn drop_elem, HgTraceFn trace_elem);
void *hg_mutex_clone(void *p);           /* internal retain (container COW) */
void hg_mutex_drop(void *p);
void *hg_mutex_data(void *p);
void hg_mutex_lock(void *p);
void hg_mutex_unlock(void *p);
void hg_mutex_trace(void *p, HgTraceVisit visit, void *ctx);

/* ---- RwLock<T> / lock guards / Atomic* (M1 收口, SPEC §9.3) ----
   Guards are refcounted handles: the lock is released when the last
   guard reference drops (destructor unlock), so a guard may be moved
   into containers/closures on the same task. Guards are neither Send
   nor Sync (unlock must happen on the locking task). Atomic* values
   are refcounted handles with sequentially-consistent operations. */
void *hg_rwlock_new_typed(const void *elem, size_t elem_size,
                          HgDropFn drop_elem, HgTraceFn trace_elem);
void *hg_rwlock_clone(void *p);          /* internal retain (container COW) */
void hg_rwlock_drop(void *p);
void *hg_rwlock_data(void *p);
void hg_rwlock_rdlock(void *p);
void hg_rwlock_wrlock(void *p);
void hg_rwlock_unlock(void *p, bool write); /* write: exclusive release */
void hg_rwlock_trace(void *p, HgTraceVisit visit, void *ctx);
void *hg_mutex_lock_guard(void *p);      /* locks, retains box -> MutexGuard */
void *hg_rwlock_read_guard(void *p);     /* rdlocks, retains box */
void *hg_rwlock_write_guard(void *p);    /* wrlocks, retains box */
void *hg_guard_clone(void *p);           /* internal retain; unlock at last drop */
void hg_guard_drop(void *p);
void *hg_guard_data(void *p);
void hg_guard_trace(void *p, HgTraceVisit visit, void *ctx);
void hg_elem_clone_rwlock(void *elem);
void hg_elem_drop_rwlock(void *elem);
void hg_elem_clone_guard(void *elem);
void hg_elem_drop_guard(void *elem);
void hg_elem_clone_atomic(void *elem);
void hg_elem_drop_atomic(void *elem);

void *hg_atomic_new_i64(int64_t v);
void *hg_atomic_new_u64(uint64_t v);
void *hg_atomic_new_bool(bool v);
void *hg_atomic_clone(void *p);          /* internal retain */
void hg_atomic_drop(void *p);
int64_t hg_atomic_load_i64(void *p);
uint64_t hg_atomic_load_u64(void *p);
bool hg_atomic_load_bool(void *p);
void hg_atomic_store_i64(void *p, int64_t v);
void hg_atomic_store_u64(void *p, uint64_t v);
void hg_atomic_store_bool(void *p, bool v);
int64_t hg_atomic_swap_i64(void *p, int64_t v);
uint64_t hg_atomic_swap_u64(void *p, uint64_t v);
bool hg_atomic_swap_bool(void *p, bool v);
/* compare_exchange: true on success; *prev always receives the value seen */
bool hg_atomic_cas_i64(void *p, int64_t expected, int64_t desired, int64_t *prev);
bool hg_atomic_cas_u64(void *p, uint64_t expected, uint64_t desired, uint64_t *prev);
bool hg_atomic_cas_bool(void *p, bool expected, bool desired, bool *prev);
/* fetch_add/sub return the previous value; overflow panics (SPEC §12.2) */
int64_t hg_atomic_fetch_add_i64(void *p, int64_t delta, const char *file, int line, int col);
int64_t hg_atomic_fetch_sub_i64(void *p, int64_t delta, const char *file, int line, int col);
uint64_t hg_atomic_fetch_add_u64(void *p, uint64_t delta, const char *file, int line, int col);
uint64_t hg_atomic_fetch_sub_u64(void *p, uint64_t delta, const char *file, int line, int col);
bool hg_atomic_fetch_and_bool(void *p, bool v);
bool hg_atomic_fetch_or_bool(void *p, bool v);
bool hg_atomic_fetch_xor_bool(void *p, bool v);

/* ---- closures (S6): uniform erased ABI ----
   Every closure function has the C signature
     void *fn(void *env, void *arg0, ...)
   where arguments and the result are Boxes (NULL for ()). Borrow/mut/take
   conventions are handled by caller/callee conversion, so a closure value
   can cross generic, dyn and task boundaries without an adaptor.
   Clone retains the closure object (shared environment); clone captures
   are re-cloned into locals on each call. */
typedef struct HgClosure {
    void *fn;                            /* erased-ABI function pointer */
    void *env;                           /* captured environment (owned) */
    void *obj;                           /* refcounted object header (internal) */
} HgClosure;
HgClosure hg_closure_new(void *fn, size_t env_size,
                         HgDropFn drop_env, HgTraceFn trace_env);
HgClosure hg_closure_clone(HgClosure c); /* retain */
void hg_closure_drop(HgClosure c);       /* release; drops env at rc 0 */
void hg_closure_trace(HgClosure c, HgTraceVisit visit, void *ctx);

/* ---- shared capture cells (S6 A5/A8) ----
   A `var` captured by an escaping closure lives in a refcounted cell so
   the outer binding and the closure observe the same storage. The mutex
   variant serializes closure invocation (A8 lock-wrap). */
void *hg_cell_new_typed(const void *elem, size_t elem_size,
                        HgDropFn drop_elem, HgTraceFn trace_elem, bool with_mutex);
void *hg_cell_retain(void *p);
void hg_cell_release(void *p);
void *hg_cell_data(void *p);
void hg_cell_lock(void *p);              /* no-op without mutex */
void hg_cell_unlock(void *p);
void hg_cell_trace(void *p, HgTraceVisit visit, void *ctx);

/* ---- recursive-type heap box (S6 A6) ----
   A field whose type recurses through Option/enum payloads is stored as
   a pointer to a heap copy of the field value. Clone deep-clones the
   pointee; drop is queued so deep chains do not recurse on the stack. */
void *hg_recbox_new(const void *elem, size_t elem_size);
void *hg_recbox_clone(void *p, size_t elem_size, HgCloneFn clone_elem);
void hg_recbox_drop(void *p, HgDropFn drop_elem);

/* ---- checked integer arithmetic (panic with location, SPEC §12.2) ---- */
#define HG_CHECKED_DECL(T, NAME) \
    T hg_checked_add_##NAME(T a, T b, const char *f, int l, int c); \
    T hg_checked_sub_##NAME(T a, T b, const char *f, int l, int c); \
    T hg_checked_mul_##NAME(T a, T b, const char *f, int l, int c); \
    T hg_checked_div_##NAME(T a, T b, const char *f, int l, int c); \
    T hg_checked_mod_##NAME(T a, T b, const char *f, int l, int c); \
    T hg_checked_neg_##NAME(T a, const char *f, int l, int c); \
    T hg_checked_shl_##NAME(T a, int64_t b, const char *f, int l, int c); \
    T hg_checked_shr_##NAME(T a, int64_t b, const char *f, int l, int c)
HG_CHECKED_DECL(int64_t, i64);
HG_CHECKED_DECL(int32_t, i32);
HG_CHECKED_DECL(int16_t, i16);
HG_CHECKED_DECL(int8_t, i8);
HG_CHECKED_DECL(uint64_t, u64);
HG_CHECKED_DECL(uint32_t, u32);
HG_CHECKED_DECL(uint16_t, u16);
HG_CHECKED_DECL(uint8_t, u8);
#undef HG_CHECKED_DECL

/* element callbacks for List<T> COW clone/drop of common element types */
void hg_elem_clone_string(void *elem);
void hg_elem_drop_string(void *elem);
void hg_elem_clone_list(void *elem);
void hg_elem_drop_list(void *elem);
void hg_elem_clone_shared(void *elem);
void hg_elem_drop_shared(void *elem);
void hg_elem_clone_weak(void *elem);
void hg_elem_drop_weak(void *elem);
void hg_elem_clone_closure(void *elem);
void hg_elem_drop_closure(void *elem);
void hg_elem_clone_mutex(void *elem);
void hg_elem_drop_mutex(void *elem);

/* ---- io primitives (std Heng wrappers live in lib/std) ---- */
void hg_print(HgString s);
void hg_println(HgString s);
void hg_println_owned(HgString s, bool drop);
void hg_eprintln(HgString s);

/* ---- std intrinsics called from lib/std Heng wrappers (__rt_*) ----
   Fallible ops return bool; on false, *err_msg (owned) + *err_code are set. */
void hg_rt_print(HgString s);
void hg_rt_println(HgString s);
void hg_rt_eprintln(HgString s);
bool hg_rt_read_line(HgString *out, HgString *err_msg, int64_t *err_code);
bool hg_rt_file_open(HgString path, bool create, int64_t *out_handle,
                     HgString *err_msg, int64_t *err_code);
bool hg_rt_file_read_to_string(int64_t handle, HgString *out,
                               HgString *err_msg, int64_t *err_code);
bool hg_rt_file_write(int64_t handle, HgString data, uint64_t *out_written,
                      HgString *err_msg, int64_t *err_code);
bool hg_rt_file_sync(int64_t handle, HgString *err_msg, int64_t *err_code);
bool hg_rt_file_close(int64_t handle, HgString *err_msg, int64_t *err_code); /* explicit close */
int64_t hg_rt_file_clone(int64_t handle);   /* retain handle (resource clone) */
bool hg_rt_file_release(int64_t handle, HgString *err_msg, int64_t *err_code); /* deinit */
bool hg_rt_fs_read_to_string(HgString path, HgString *out,
                             HgString *err_msg, int64_t *err_code);
bool hg_rt_fs_write_string(HgString path, HgString data,
                           HgString *err_msg, int64_t *err_code);
bool hg_rt_fs_exists(HgString path);

#endif

/* ---- concurrency: task / scope / channel (S7, SPEC §9) ----
   Values cross threads as erased Boxes (closure result) or as raw
   element bytes moved into the channel queue (ownership transfer).
   Sender/Receiver/JoinHandle/Scope are refcounted handles (void*). */
void *hg_task_spawn(HgClosure closure);       /* takes ownership -> JoinHandle */
void *hg_join_clone(void *p);
void hg_join_drop(void *p);                   /* detach if never joined */
/* join: true = ok, *result_box owns closure result Box (NULL for ());
   false = panicked, *info filled. Consumes one handle reference. */
bool hg_join_wait(void *p, void **result_box, HgPanicInfo *info);
void *hg_scope_new(void);
void *hg_scope_clone(void *p);
void hg_scope_drop(void *p);
void *hg_scope_spawn(void *scope, HgClosure closure); /* -> JoinHandle */
/* join all scope children; true if none panicked, else first panic info */
bool hg_scope_join_all(void *scope, HgPanicInfo *info);

void hg_channel_new(size_t elem_size, HgDropFn drop_elem, size_t capacity,
                    void **out_sender, void **out_receiver); /* cap 0 = unbounded */
void *hg_sender_clone(void *p);
void hg_sender_drop(void *p);                 /* last sender closes channel */
void *hg_receiver_clone(void *p);
void hg_receiver_drop(void *p);               /* queued values are dropped */
/* send moves *elem into queue; false when receiver gone (elem untouched) */
bool hg_channel_send(void *sender, const void *elem);
bool hg_channel_try_send(void *sender, const void *elem, int *state); /* 0 ok 1 full 2 closed */
/* recv moves queued value into *out; false when closed and drained */
bool hg_channel_recv(void *receiver, void *out);
bool hg_channel_try_recv(void *receiver, void *out, int *state); /* 0 ok 1 empty 2 closed */
/* M2-b select (SPEC 9.2, stage1): block until any receiver yields a
   value; returns its index, or -1 when all are closed and drained.
   Handles are borrowed (caller keeps ownership). */
int64_t hg_chan_select_any(void **receivers, int64_t count, void *out);
void hg_elem_clone_sender(void *elem);
void hg_elem_drop_sender(void *elem);
void hg_elem_clone_receiver(void *elem);
void hg_elem_drop_receiver(void *elem);
void hg_elem_clone_join(void *elem);
void hg_elem_drop_join(void *elem);
void hg_elem_clone_scope(void *elem);
void hg_elem_drop_scope(void *elem);

/* ---- S8 FFI / unsafe (SPEC §11) ---- */
/* mem.alloc/free: uninitialized allocation; alloc(0) returns NULL;
   free(NULL) is a no-op. Overflow / OOM panics. */
void *hg_mem_alloc(size_t count, size_t elem_size, const char *file, int line, int col);
void hg_mem_free(void *p);
/* get_unchecked: no bounds check (caller guarantees, unsafe only). */
void *hg_list_get_unchecked(HgList list, size_t i);
void *hg_span_get_unchecked(HgSpan span, size_t i);
/* CString/CStr share HgString layout. from_string returns false (and
   leaves *out untouched) when the string contains an interior NUL. */
bool hg_cstring_from_string(HgString s, HgString *out);
HgString hg_cstr_from_ptr(const uint8_t *p); /* copies up to NUL; NULL -> empty */
uint8_t *hg_cstring_as_ptr(HgString s);
/* CBox<T>: owns a C pointer + deleter; refcounted handle (void*).
   Drop of the last reference calls deleter(ptr) exactly once. */
void *hg_cbox_new(void *ptr, void (*deleter)(void *));
void *hg_cbox_clone(void *box);
void hg_cbox_drop(void *box);
void *hg_cbox_as_ptr(void *box);
void hg_elem_clone_cbox(void *elem);
void hg_elem_drop_cbox(void *elem);
/* Panic must not unwind across FFI: print captured panic and abort. */
void hg_ffi_panic_abort(void);

/* ---- std.time / std.process intrinsics (SPEC §12.3) ---- */
void hg_rt_set_args(int argc, char **argv); /* generated main entry */
int64_t hg_rt_time_now_ns(void);            /* monotonic clock, ns */
void hg_rt_time_sleep_ns(uint64_t ns);
HgList hg_rt_process_args(void);            /* List<String>, argv[0] first */
void hg_rt_process_exit(int64_t code);      /* flushes stdio, exits */
bool hg_rt_process_run(HgString cmd, HgList args, int64_t *out_status,
                       HgString *out_stdout, HgString *out_stderr,
                       HgString *err_msg, int64_t *err_code);
/* static Mutex/RwLock/Atomic/SyncShared lazy init (SPEC §5.9):
   thread-safe once; init returns the handle stored in *slot. */
void *hg_static_get(void **slot, void *(*init)(void));
