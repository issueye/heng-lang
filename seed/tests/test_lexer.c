#include "lexer.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static HgTokens lex(HgArena *a, HgDiags *d, const char *src) {
    hg_diags_init(d, a, src);
    return hg_lex(a, "t.heng", src, strlen(src), d);
}
int main(void) {
    HgArena *a = hg_arena_new();
    HgDiags d;
    HgTokens t = lex(a, &d, "fn main() { let x = 0xFF; /* a /* b */ c */ io.println(\"hi {x + 1:.2} {{}}\"); }");
    assert(!hg_diags_has_errors(&d));
    int strings = 0, ints = 0;
    for (size_t i = 0; i < t.toks.len; i++) {
        HgToken *tk = t.toks.items[i];
        if (tk->kind == TK_STRING) {
            strings++;
            assert(tk->parts.len == 3); /* "hi " expr " {}" */
            HgStrPart *e = tk->parts.items[1];
            assert(e->is_expr && strcmp(e->fmt, ".2") == 0);
        }
        if (tk->kind == TK_INT) { ints++; assert(strcmp(tk->text, "0xFF") == 0); }
    }
    assert(strings == 1 && ints == 1);
    hg_vec_free(&t.toks); hg_vec_free(&d.diags);

    t = lex(a, &d, "fn async() {}");
    assert(hg_diags_has_errors(&d));
    assert(strcmp(hg_diags_first_error_code(&d), "E0102") == 0);
    hg_vec_free(&t.toks); hg_vec_free(&d.diags);

    t = lex(a, &d, "let s = \"abc;");
    assert(strcmp(hg_diags_first_error_code(&d), "E0103") == 0);
    hg_vec_free(&t.toks); hg_vec_free(&d.diags);

    t = lex(a, &d, "let a = r#\"x\"#; let b = b\"y\\x41\"; let c = '衡'; let d = 1_000u32; let e = 1.5e-3f32;");
    assert(!hg_diags_has_errors(&d));
    hg_vec_free(&t.toks); hg_vec_free(&d.diags);

    /* smoke: all examples lex clean */
    const char *examples[] = {
        "docs/examples/01-hello.heng","docs/examples/02-struct-enum-error.heng",
        "docs/examples/03-generics.heng","docs/examples/04-ownership.heng",
        "docs/examples/05-autofix.heng","docs/examples/06-concurrency.heng",
        "docs/examples/07-file-io.heng","docs/examples/08-lexer-fragment.heng", NULL };
    for (int i = 0; examples[i]; i++) {
        size_t len; char *src = hg_read_file(examples[i], &len);
        assert(src);
        hg_diags_init(&d, a, src);
        HgTokens et = hg_lex(a, examples[i], src, len, &d);
        if (hg_diags_has_errors(&d)) { hg_diags_print_human(&d, stderr); assert(0); }
        printf("lex ok %s (%zu tokens)\n", examples[i], et.toks.len);
        hg_vec_free(&et.toks); hg_vec_free(&d.diags); free(src);
    }
    hg_arena_free(a);
    printf("test_lexer ok\n");
    return 0;
}
