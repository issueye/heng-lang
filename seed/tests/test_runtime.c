#include "heng_rt.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void clone_string_elem(void *p) { *(HgString *)p = hg_string_clone(*(HgString *)p); }
static void drop_string_elem(void *p) { hg_string_drop(*(HgString *)p); }
static int g_node_drops;
typedef struct { int64_t v; void *next; } RtNode;
static void drop_node(void *p) { g_node_drops++; hg_shared_drop(((RtNode *)p)->next); }
static void trace_node(void *p, HgTraceVisit visit, void *ctx) {
    if (((RtNode *)p)->next) visit(((RtNode *)p)->next, ctx);
}
static void drop_i64(void *p) { (void)p; }

static const HgDict rt_i64_dict = { sizeof(int64_t), NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, 0, "i64", NULL, NULL };
static void drop_ptr(void *p) { hg_sender_drop(*(void **)p); }
static void *task_send_fn(void *env) {
    int64_t v = 42;
    hg_channel_send(*(void **)env, &v);
    int64_t r = 7;
    return hg_box_new_move(&rt_i64_dict, &r);
}
static void *task_panic_fn(void *env) {
    (void)env;
    hg_panic("boom");
    return NULL;
}
int main(void) {
    /* String COW: alias shares, mutation unique-ifies, alias unchanged */
    HgString a = hg_string_from_cstr("衡");
    HgString b = hg_string_clone(a);
    assert(a.buf == b.buf && a.buf->rc == 2);
    hg_string_push_str(&b, (HgString){ (char *)"语言", 6, NULL });
    assert(strcmp(a.data, "衡") == 0 && a.len == 3);
    assert(strcmp(b.data, "衡语言") == 0);
    assert(a.buf != b.buf);
    hg_string_drop(a);
    hg_string_drop(b);

    /* push_str self-alias doubles content */
    HgString s = hg_string_from_cstr("ab");
    hg_string_push_str(&s, s);
    assert(strcmp(s.data, "abab") == 0);
    hg_string_clear(&s);
    assert(s.len == 0 && hg_string_is_empty(s));
    hg_string_push_char(&s, 0x8861); /* 衡 */
    assert(s.len == 3);
    hg_string_drop(s);

    /* List COW with String elements: element clone/drop callbacks */
    HgList xs = hg_list_new_typed(sizeof(HgString), clone_string_elem, drop_string_elem);
    HgString e1 = hg_string_from_cstr("one");
    hg_list_push_copy(&xs, &e1, sizeof e1); /* takes ownership */
    HgList ys = hg_list_clone(xs);
    assert(xs.buf == ys.buf && xs.buf->rc == 2);
    HgString e2 = hg_string_from_cstr("two");
    hg_list_push_copy(&ys, &e2, sizeof e2); /* COW copy + element clone */
    assert(hg_list_len(xs) == 1 && hg_list_len(ys) == 2);
    assert(strcmp(((HgString *)hg_list_get(xs, 0))->data, "one") == 0);
    assert(strcmp(((HgString *)hg_list_get(ys, 0))->data, "one") == 0);
    /* mutating an element through ys must not affect xs (element was cloned) */
    HgString *elem = hg_list_get(ys, 0);
    hg_string_push_str(elem, (HgString){ (char *)"!", 1, NULL });
    assert(strcmp(((HgString *)hg_list_get(xs, 0))->data, "one") == 0);
    assert(strcmp(((HgString *)hg_list_get(ys, 0))->data, "one!") == 0);
    hg_list_drop(xs);
    hg_list_drop(ys);

    /* checked arithmetic happy paths */
    assert(hg_checked_add_i64(40, 2, __FILE__, __LINE__, 1) == 42);
    assert(hg_checked_div_i64(-7, 2, __FILE__, __LINE__, 1) == -3);
    assert(hg_checked_mod_i64(-7, 2, __FILE__, __LINE__, 1) == -1);
    assert(hg_checked_shl_u64(1, 10, __FILE__, __LINE__, 1) == 1024);

    /* panic unwinding: frame catches, cleanup runs, rethrow exits frame chain */
    HgPanicFrame frame;
    volatile int cleaned = 0;
    if (setjmp(frame.buf) == 0) {
        hg_panic_push(&frame);
        hg_panic_at("t.heng", 3, 5, "overflow");
        assert(0 && "unreachable");
    } else {
        cleaned = 1; /* cleanup label equivalent */
        hg_panic_pop(&frame);
    }
    assert(cleaned == 1);

    /* fs intrinsics round-trip */
    HgString err; int64_t code = 0;
    HgString path = hg_string_from_cstr("/tmp/heng-rt-test.txt");
    HgString data = hg_string_from_cstr("衡\n");
    assert(hg_rt_fs_write_string(path, data, &err, &code));
    assert(hg_rt_fs_exists(path));
    HgString content;
    assert(hg_rt_fs_read_to_string(path, &content, &err, &code));
    hg_string_drop(path);
    hg_string_drop(data);
    assert(content.len == 4);
    hg_string_drop(content);

    /* Box/dict/dyn erasure (S4): retain/release, COW unique, dyn clone/drop */
    {
        static const HgDict str_dict = {
            .size = sizeof(HgString), .clone = clone_string_elem,
            .drop = drop_string_elem, .type_name = "String",
        };
        HgString v = hg_string_from_cstr("衡");
        void *box = hg_box_new(&str_dict, &v); /* clones in */
        hg_string_drop(v);
        void *alias = hg_box_retain(box);
        hg_box_ensure_unique(&alias); /* shared -> deep copy */
        assert(alias != box);
        hg_string_push_str((HgString *)hg_box_data(alias),
                           (HgString){ (char *)"!", 1, NULL });
        assert(strcmp(((HgString *)hg_box_data(box))->data, "衡") == 0);
        assert(strcmp(((HgString *)hg_box_data(alias))->data, "衡!") == 0);
        assert(!hg_box_eq(box, alias));
        hg_box_release(box);
        hg_box_release(alias);

        HgString w = hg_string_from_cstr("dyn");
        HgDyn d = hg_dyn_new(&str_dict, &w);
        hg_string_drop(w);
        HgDyn d2 = hg_dyn_clone(d);
        assert(hg_box_eq(d.data, d2.data));
        hg_dyn_drop(d);
        hg_dyn_drop(d2);

    }

    /* Shared cycle + Weak + SyncShared upgrade (S6) */
    {
        g_node_drops = 0;
        RtNode na = { 1, NULL }, nb = { 2, NULL };
        void *a = hg_shared_new_traced(&na, sizeof na, drop_node, trace_node, false);
        void *b = hg_shared_new_traced(&nb, sizeof nb, drop_node, trace_node, false);
        ((RtNode *)hg_shared_data(a))->next = hg_shared_clone(b);
        ((RtNode *)hg_shared_data(b))->next = hg_shared_clone(a);
        void *weak_a = hg_weak_new(a);
        void *up = hg_weak_upgrade(weak_a);
        assert(up == a);
        hg_shared_drop(up);
        assert(!hg_shared_is_sync(a));
        void *sync_a = hg_shared_upgrade_sync(hg_shared_clone(a));
        assert(sync_a == a && hg_shared_is_sync(a));
        hg_shared_lock(a); hg_shared_unlock(a);
        hg_shared_drop(sync_a);
        hg_shared_drop(a);
        hg_shared_drop(b);
        assert(g_node_drops == 0); /* cycle keeps both alive */
        hg_shared_collect_cycles();
        assert(g_node_drops == 2);
        assert(hg_weak_upgrade(weak_a) == NULL);
        hg_weak_drop(weak_a);
    }
    /* Mutex / cell / closure retain-release (S6) */
    {
        int64_t v = 41;
        void *m = hg_mutex_new_typed(&v, sizeof v, drop_i64, NULL);
        hg_mutex_lock(m);
        *(int64_t *)hg_mutex_data(m) += 1;
        hg_mutex_unlock(m);
        assert(*(int64_t *)hg_mutex_data(m) == 42);
        hg_mutex_drop(m);
        void *cell = hg_cell_new_typed(&v, sizeof v, drop_i64, NULL, true);
        void *cell2 = hg_cell_retain(cell);
        hg_cell_lock(cell2);
        *(int64_t *)hg_cell_data(cell2) = 7;
        hg_cell_unlock(cell2);
        assert(*(int64_t *)hg_cell_data(cell) == 7);
        hg_cell_release(cell);
        hg_cell_release(cell2);
        HgClosure c = hg_closure_new(NULL, sizeof(int64_t), drop_i64, NULL);
        *(int64_t *)c.env = 9;
        HgClosure c2 = hg_closure_clone(c);
        hg_closure_drop(c);
        assert(*(int64_t *)c2.env == 9);
        hg_closure_drop(c2);
        void *rb = hg_recbox_new(&v, sizeof v);
        void *rb2 = hg_recbox_clone(rb, sizeof v, NULL);
        assert(*(int64_t *)rb2 == 41);
        hg_recbox_drop(rb, drop_i64);
        hg_recbox_drop(rb2, drop_i64);
    }

    /* task/channel/scope (S7) */
    {
        void *tx, *rx;
        hg_channel_new(sizeof(int64_t), NULL, 2, &tx, &rx);
        int64_t v = 1, out = 0; int st = -1;
        assert(hg_channel_send(tx, &v));
        v = 2; assert(hg_channel_send(tx, &v));
        v = 3; assert(!hg_channel_try_send(tx, &v, &st) && st == 1); /* full */
        assert(hg_channel_recv(rx, &out) && out == 1);
        assert(hg_channel_try_send(tx, &v, &st) && st == 0);
        void *tx2 = hg_sender_clone(tx);
        hg_sender_drop(tx);
        assert(hg_channel_recv(rx, &out) && out == 2);
        hg_sender_drop(tx2); /* last sender closes */
        assert(hg_channel_recv(rx, &out) && out == 3);
        assert(!hg_channel_recv(rx, &out));
        assert(!hg_channel_try_recv(rx, &out, &st) && st == 2);
        hg_receiver_drop(rx);
        /* send after receiver gone fails, elem untouched */
        hg_channel_new(sizeof(int64_t), NULL, 0, &tx, &rx);
        hg_receiver_drop(rx);
        v = 9; assert(!hg_channel_send(tx, &v) && v == 9);
        hg_sender_drop(tx);
    }
    {
        /* spawn a closure that sends through a channel and returns a box */
        void *tx, *rx;
        hg_channel_new(sizeof(int64_t), NULL, 0, &tx, &rx);
        HgClosure c = hg_closure_new((void *)task_send_fn, sizeof(void *), drop_ptr, NULL);
        *(void **)c.env = tx;
        void *h = hg_task_spawn(c);
        int64_t out = 0;
        assert(hg_channel_recv(rx, &out) && out == 42);
        void *box = NULL; HgPanicInfo info;
        assert(hg_join_wait(h, &box, &info));
        assert(box && *(int64_t *)hg_box_data(box) == 7);
        hg_box_release(box);
        assert(!hg_channel_recv(rx, &out)); /* sender dropped with env */
        hg_receiver_drop(rx);
        /* panicking task: join reports, process survives */
        HgClosure pc = hg_closure_new((void *)task_panic_fn, 0, NULL, NULL);
        void *ph = hg_task_spawn(pc);
        assert(!hg_join_wait(ph, &box, &info));
        assert(strstr(info.msg, "boom") != NULL);
        /* scope joins children and propagates first panic */
        void *scope = hg_scope_new();
        HgClosure sc = hg_closure_new((void *)task_panic_fn, 0, NULL, NULL);
        void *sh = hg_scope_spawn(scope, sc);
        hg_join_drop(sh);
        assert(!hg_scope_join_all(scope, &info));
        hg_scope_drop(scope);
    }

    printf("test_runtime ok\n");
    return 0;
}
