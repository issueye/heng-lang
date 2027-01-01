#ifndef HG_AST_H
#define HG_AST_H
#include "base.h"
#include "diag.h"
#include "lexer.h"

typedef enum {
    ND_MODULE, ND_IMPORT, ND_FN, ND_STRUCT, ND_ENUM, ND_VARIANT, ND_TRAIT, ND_IMPL,
    ND_CONST, ND_STATIC, ND_TYPE_ALIAS, ND_EXTERN_BLOCK, ND_TEST, ND_ATTR,
    ND_PARAM, ND_FIELD, ND_GENERIC, ND_TYPE, ND_EFFECT,
    ND_BLOCK, ND_LET, ND_ASSIGN, ND_EXPR_STMT, ND_DEFER,
    ND_INT, ND_FLOAT, ND_BOOL, ND_CHAR, ND_STRING, ND_BYTES, ND_STR_PART,
    ND_PATH, ND_CALL, ND_INDEX, ND_FIELD_ACCESS, ND_QUESTION, ND_AS,
    ND_BINARY, ND_UNARY, ND_IF, ND_MATCH, ND_MATCH_ARM, ND_WHILE, ND_FOR, ND_LOOP,
    ND_CLOSURE, ND_RETURN, ND_BREAK, ND_CONTINUE, ND_UNSAFE,
    ND_LIST_LIT, ND_TUPLE_LIT, ND_STRUCT_LIT, ND_FIELD_INIT,
    ND_PATTERN, ND_RANGE
} HgNodeKind;

typedef struct HgNode {
    HgNodeKind kind;
    HgSpan span;
    char *name;        /* ident / operator / literal text / type name */
    char *aux;         /* suffix, fmt spec, convention (mut/take), visibility... */
    HgVec kids;        /* HgNode* */
    /* checker annotations */
    char *ty;          /* inferred type, canonical string e.g. List<Shape> */
    void *decl;        /* resolved declaration node */
    int flags;
    char *doc;         /* /// doc comment text joined by \n, or NULL (S8) */
} HgNode;

#define HG_FLAG_PUB      1
#define HG_FLAG_MUT      2
#define HG_FLAG_TAKE     4
#define HG_FLAG_UNSAFE   8
#define HG_FLAG_TAIL     16  /* block tail expression statement */
#define HG_FLAG_VAR      32
#define HG_FLAG_AUTOFIX_CLONE 64 /* S5: ownership pass inserted clone at this
                                    argument/receiver; codegen clones instead of
                                    moving, caller binding stays owned */
#define HG_FLAG_CELL_CAPTURE 128 /* S6: let/param declaration captured by an
                                    escaping closure as a shared cell (A5/A8);
                                    codegen allocates cell storage */
#define HG_FLAG_EVAL_FIRST 256   /* S6: pure read reordered before a mut
                                    borrow of the same root (A2) */
#define HG_FLAG_SYNC_UPGRADE 512
#define HG_FLAG_EXTERN   2048  /* S8: extern "C" declaration or definition */
#define HG_FLAG_PUB_CRATE 4096 /* M3-c: pub(crate); set together with PUB */
#define HG_FLAG_CELL_MUTEX 1024  /* S6: shared cell carries a mutex (A8) */ /* S6: Shared value crossing a task/channel
                                    boundary; codegen upgrades in place (A8) */

static inline HgNode *hg_node_new(HgArena *a, HgNodeKind kind, HgSpan span) {
    HgNode *n = hg_arena_alloc(a, sizeof *n); /* arena zeroes the rest */
    n->kind = kind; n->span = span;
    return n;
}
static inline void hg_node_add(HgNode *parent, HgNode *kid) {
    if (kid) hg_vec_push(&parent->kids, kid);
}
static inline HgNode *hg_node_kid(HgNode *n, size_t i) {
    return i < n->kids.len ? (HgNode *)n->kids.items[i] : NULL;
}
const char *hg_node_kind_name(HgNodeKind k);
void hg_ast_print(HgNode *n, FILE *out, int indent);

#endif
