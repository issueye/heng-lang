#include "parser.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static HgNode *parse(HgArena *a, HgDiags *d, const char *src) {
    hg_diags_init(d, a, src);
    return hg_parse(a, "t.heng", src, strlen(src), d);
}
int main(void) {
    HgArena *a = hg_arena_new();
    HgDiags d;
    const char *examples[] = {
        "docs/examples/01-hello.heng","docs/examples/02-struct-enum-error.heng",
        "docs/examples/03-generics.heng","docs/examples/04-ownership.heng",
        "docs/examples/05-autofix.heng","docs/examples/06-concurrency.heng",
        "docs/examples/07-file-io.heng","docs/examples/08-lexer-fragment.heng", NULL };
    for (int i = 0; examples[i]; i++) {
        size_t len; char *src = hg_read_file(examples[i], &len);
        assert(src);
        hg_diags_init(&d, a, src);
        HgNode *m = hg_parse(a, examples[i], src, len, &d);
        if (hg_diags_has_errors(&d)) { hg_diags_print_human(&d, stderr); assert(0); }
        assert(m->kind == ND_MODULE && m->kids.len > 0);
        printf("parse ok %s (%zu items)\n", examples[i], m->kids.len);
        hg_vec_free(&d.diags); free(src);
    }
    HgNode *m = parse(a, &d, "struct P { x: i64 } fn main() { if P { x: 1 }.x == 1 {} }");
    (void)m;
    assert(strcmp(hg_diags_first_error_code(&d), "E0300") == 0);
    hg_vec_free(&d.diags);

    m = parse(a, &d, "fn f(x: &i64) {}");
    assert(strcmp(hg_diags_first_error_code(&d), "E0403") == 0);
    hg_vec_free(&d.diags);
    /* return must not swallow a next-line expression (SPEC §2.1) */
    m = parse(a, &d, "fn f() { return\n 42 }");
    assert(!hg_diags_has_errors(&d));
    {
        HgNode *fn = hg_node_kid(m, 0);
        HgNode *body = NULL;
        for (size_t i = 0; i < fn->kids.len; i++)
            if (hg_node_kid(fn, i)->kind == ND_BLOCK) body = hg_node_kid(fn, i);
        assert(body && body->kids.len == 2);
        HgNode *ret = hg_node_kid(hg_node_kid(body, 0), 0);
        assert(ret->kind == ND_RETURN && ret->kids.len == 0);
    }
    hg_vec_free(&d.diags);
    hg_arena_free(a);
    printf("test_parser ok\n");
    return 0;
}
