#include "ast.h"

HgNode *hg_node_new(HgArena *a, HgNodeKind kind, HgSpan span) {
    HgNode *n = hg_arena_alloc(a, sizeof *n);
    n->kind = kind; n->span = span;
    return n;
}
void hg_node_add(HgNode *parent, HgNode *kid) { if (kid) hg_vec_push(&parent->kids, kid); }
HgNode *hg_node_kid(HgNode *n, size_t i) { return i < n->kids.len ? n->kids.items[i] : NULL; }

const char *hg_node_kind_name(HgNodeKind k) {
    static const char *names[] = {
        "module","import","fn","struct","enum","variant","trait","impl",
        "const","static","type-alias","extern-block","test","attr",
        "param","field","generic","type","effect",
        "block","let","assign","expr-stmt","defer",
        "int","float","bool","char","string","bytes","str-part",
        "path","call","index","field-access","question","as",
        "binary","unary","if","match","match-arm","while","for","loop",
        "closure","return","break","continue","unsafe",
        "list-lit","tuple-lit","struct-lit","field-init","pattern","range"
    };
    return names[k];
}
void hg_ast_print(HgNode *n, FILE *out, int indent) {
    if (!n) return;
    for (int i = 0; i < indent; i++) fputs("  ", out);
    fprintf(out, "(%s", hg_node_kind_name(n->kind));
    if (n->name) fprintf(out, " %s", n->name);
    if (n->aux) fprintf(out, " :%s", n->aux);
    if (n->ty) fprintf(out, " ::%s", n->ty);
    if (n->kids.len == 0) { fputs(")\n", out); return; }
    fputc('\n', out);
    for (size_t i = 0; i < n->kids.len; i++) hg_ast_print(n->kids.items[i], out, indent + 1);
    for (int i = 0; i < indent; i++) fputs("  ", out);
    fputs(")\n", out);
}
