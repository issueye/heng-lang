#include "diag.h"
#include <assert.h>
#include <string.h>

int main(void) {
    HgArena *a = hg_arena_new();
    HgDiags d; hg_diags_init(&d, a, "let x = 1;\nlet y = \"s\";\n");
    HgSpan sp = { "t.heng", 2, 9, 2, 12 };
    hg_diag_add_fix(&d, "E0200", sp, "改标注为 String", "类型不匹配: 期望 i64, 得到 String");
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
    fclose(f);
    hg_vec_free(&d.diags);
    hg_arena_free(a);
    printf("test_diag ok\n");
    return 0;
}
