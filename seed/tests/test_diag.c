#include "diag.h"
#include <assert.h>
#include <string.h>

int main(void) {
    HgArena *a = hg_arena_new();
    HgDiags d; hg_diags_init(&d, a, "let x = 1;\nlet y = \"s\";\n");
    HgSpan sp = { "t.heng", 2, 9, 2, 12 };
    hg_diag_add_fix(&d, "E0200", sp, "改标注为 String", "类型不匹配: 期望 i64, 得到 String");
    HgSpan sp2 = { "t.heng", 1, 5, 1, 6 };
    hg_diag_label_last(&d, sp2, "此处定义");
    hg_diag_fix_last(&d, "改为 i64 字面量", sp, "42");
    hg_diag_autofix(&d, "clone", 1, sp, "自动克隆");
    assert(hg_diags_has_errors(&d));
    assert(strcmp(hg_diags_first_error_code(&d), "E0200") == 0);

    FILE *f = tmpfile(); assert(f);
    hg_diags_print_human(&d, f);
    hg_diags_print_json(&d, f);
    fflush(f); rewind(f);
    char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0;
    assert(strstr(buf, "error[E0200]") && strstr(buf, "t.heng:2:9"));
    assert(strstr(buf, "\"code\":\"E0200\"") && strstr(buf, "\"severity\":\"autofix\""));
    assert(strstr(buf, "\"kind\":\"clone\"") && strstr(buf, "\"tier\":1"));
    /* §12.4 shape: labels/fixes with edits, span start/end */
    assert(strstr(buf, "\"labels\":[{\"span\"") && strstr(buf, "此处定义"));
    assert(strstr(buf, "\"replacement\":\"42\""));
    assert(strstr(buf, "\"start\":{\"line\":2,\"col\":9}"));
    assert(strstr(buf, "\"end\":{\"line\":2,\"col\":12}"));
    assert(strstr(buf, "\"autofix\":null"));
    fclose(f);
    hg_vec_free(&d.diags);
    hg_arena_free(a);
    printf("test_diag ok\n");
    return 0;
}
