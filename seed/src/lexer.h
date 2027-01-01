#ifndef HG_LEXER_H
#define HG_LEXER_H
#include "base.h"
#include "diag.h"

typedef enum {
    TK_EOF, TK_IDENT, TK_KEYWORD, TK_RESERVED,
    TK_INT, TK_FLOAT, TK_CHAR, TK_STRING, TK_BYTES,
    TK_PUNCT, /* text holds operator */
    TK_DOC,  /* /// doc comment, text is the content after /// (S8) */
    TK_MODDOC /* //! module doc comment (SPEC \u00a72.5, M3-c doc) */
} HgTokKind;

typedef struct {
    bool is_expr;
    char *text;   /* literal chunk (decoded) or expr source */
    char *fmt;    /* format spec after ':' or NULL */
    HgSpan span;
} HgStrPart;

typedef struct {
    HgTokKind kind;
    char *text;        /* ident/keyword/punct/literal raw (suffix stripped for numbers) */
    char *suffix;      /* numeric suffix or NULL */
    HgVec parts;       /* HgStrPart* for TK_STRING */
    HgSpan span;
} HgToken;

typedef struct {
    HgVec toks;        /* HgToken* */
} HgTokens;

/* Lex whole source. Diagnostics appended to diags. Never fails hard. */
HgTokens hg_lex(HgArena *arena, const char *file, const char *src, size_t len, HgDiags *diags);
bool hg_is_keyword(const char *s);

#endif
