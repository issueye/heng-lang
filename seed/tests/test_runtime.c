#include "heng_rt.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void clone_string_elem(void *p) { *(HgString *)p = hg_string_clone(*(HgString *)p); }
static void drop_string_elem(void *p) { hg_string_drop(*(HgString *)p); }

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

    printf("test_runtime ok\n");
    return 0;
}
