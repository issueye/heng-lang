#include "fmt.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

typedef enum { FT_WORD, FT_NUM, FT_STR, FT_COMMENT, FT_PUNCT } FmtKind;
typedef struct {
    FmtKind kind;
    const char *text;
    size_t len;
    int newlines_before;
    bool line_comment;
} FmtTok;

typedef struct { char *buf; size_t len, cap; } Out;
static void out_push(Out *o, const char *s, size_t n) {
    if (o->len + n + 1 > o->cap) {
        o->cap = (o->len + n + 1) * 2;
        o->buf = realloc(o->buf, o->cap);
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
    o->buf[o->len] = 0;
}
static void out_str(Out *o, const char *s) { out_push(o, s, strlen(s)); }

static bool tok_is(const FmtTok *t, const char *s) {
    size_t n = strlen(s);
    return t && t->len == n && memcmp(t->text, s, n) == 0;
}
static bool word_is(const FmtTok *t, const char *s) {
    return t && t->kind == FT_WORD && tok_is(t, s);
}

static const char *PUNCTS[] = {
    "..=", "==", "!=", "<=", ">=", "&&", "||", "->", "=>", "<<", ">>",
    "+=", "-=", "*=", "/=", "%=", "..", "::", "?.", NULL
};

static bool is_word_start(unsigned char c) {
    return isalpha(c) || c == '_' || c >= 0x80;
}
static bool is_word_char(unsigned char c) {
    return isalnum(c) || c == '_' || c >= 0x80;
}

/* scan string starting at quote (raw prefix handled by caller offset) */
static size_t scan_string(const char *s, size_t len, size_t i, int hashes) {
    /* s[i] == '"' */
    i++;
    int brace = 0;
    while (i < len) {
        char c = s[i];
        if (hashes == 0 && brace == 0 && c == '\\') { i += 2; continue; }
        if (c == '"' && brace == 0) {
            i++;
            int h = 0;
            while (h < hashes && i < len && s[i] == '#') { i++; h++; }
            return i;
        }
        if (hashes == 0 && c == '{') {
            if (i + 1 < len && s[i + 1] == '{' && brace == 0) { i += 2; continue; }
            brace++; i++; continue;
        }
        if (hashes == 0 && c == '}' && brace > 0) { brace--; i++; continue; }
        if (brace > 0 && c == '"') { i = scan_string(s, len, i, 0); continue; }
        if (brace > 0 && c == '\\') { i += 2; continue; }
        i++;
    }
    return i;
}

static FmtTok *scan(const char *s, size_t len, size_t *out_n) {
    size_t cap = 256, n = 0;
    FmtTok *toks = malloc(cap * sizeof *toks);
    size_t i = 0;
    int newlines = 0;
    while (i < len) {
        char c = s[i];
        if (c == '\n') { newlines++; i++; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        FmtTok t = { FT_PUNCT, s + i, 1, newlines, false };
        newlines = 0;
        if (c == '/' && i + 1 < len && s[i + 1] == '/') {
            size_t j = i;
            while (j < len && s[j] != '\n') j++;
            while (j > i && (s[j - 1] == ' ' || s[j - 1] == '\t' || s[j - 1] == '\r')) j--;
            t.kind = FT_COMMENT; t.len = j - i; t.line_comment = true;
            i = j;
        } else if (c == '/' && i + 1 < len && s[i + 1] == '*') {
            size_t j = i + 2; int depth = 1;
            while (j < len && depth > 0) {
                if (s[j] == '/' && j + 1 < len && s[j + 1] == '*') { depth++; j += 2; }
                else if (s[j] == '*' && j + 1 < len && s[j + 1] == '/') { depth--; j += 2; }
                else j++;
            }
            t.kind = FT_COMMENT; t.len = j - i;
            i = j;
        } else if ((c == 'r' || c == 'b') && i + 1 < len &&
                   (s[i + 1] == '"' || s[i + 1] == '#')) {
            size_t j = i + 1; int hashes = 0;
            while (j < len && s[j] == '#') { hashes++; j++; }
            if (j < len && s[j] == '"') {
                size_t e = scan_string(s, len, j, c == 'r' ? hashes : 0);
                t.kind = FT_STR; t.len = e - i; i = e;
            } else {
                t.kind = FT_WORD;
                while (i < len && is_word_char((unsigned char)s[i])) i++;
                t.len = i - (size_t)(t.text - s);
            }
        } else if (c == '"') {
            size_t e = scan_string(s, len, i, 0);
            t.kind = FT_STR; t.len = e - i; i = e;
        } else if (c == '\'') {
            size_t j = i + 1;
            while (j < len && s[j] != '\n') {
                if (s[j] == '\\') { j += 2; continue; }
                if (s[j] == '\'') { j++; break; }
                j++;
            }
            t.kind = FT_STR; t.len = j - i; i = j;
        } else if (isdigit((unsigned char)c)) {
            size_t j = i;
            while (j < len && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            if (j < len && s[j] == '.' && j + 1 < len && isdigit((unsigned char)s[j + 1])) {
                j++;
                while (j < len && (isdigit((unsigned char)s[j]) || s[j] == '_')) j++;
            }
            t.kind = FT_NUM; t.len = j - i; i = j;
        } else if (is_word_start((unsigned char)c)) {
            size_t j = i;
            while (j < len && is_word_char((unsigned char)s[j])) j++;
            t.kind = FT_WORD; t.len = j - i; i = j;
        } else {
            size_t plen = 1;
            for (int p = 0; PUNCTS[p]; p++) {
                size_t m = strlen(PUNCTS[p]);
                if (i + m <= len && memcmp(s + i, PUNCTS[p], m) == 0) { plen = m; break; }
            }
            t.kind = FT_PUNCT; t.len = plen; i += plen;
        }
        if (n == cap) { cap *= 2; toks = realloc(toks, cap * sizeof *toks); }
        toks[n++] = t;
    }
    *out_n = n;
    return toks;
}

static bool is_type_word(const FmtTok *t) {
    if (!t || t->kind != FT_WORD) return false;
    if (isupper((unsigned char)t->text[0])) return true;
    static const char *prims[] = {
        "i8","i16","i32","i64","u8","u16","u32","u64","usize","isize",
        "f32","f64","bool","char","str","dyn","fn", NULL
    };
    for (int i = 0; prims[i]; i++) if (tok_is(t, prims[i])) return true;
    return false;
}

/* decide whether '<' at index i opens generic args */
static bool generic_lt(FmtTok *toks, size_t n, size_t i, int generic_depth) {
    if (i == 0) return false;
    FmtTok *prev = &toks[i - 1];
    if (tok_is(prev, ">") || tok_is(prev, ">>")) return generic_depth > 0;
    if (prev->kind != FT_WORD) return false;
    if (i + 1 >= n) return false;
    FmtTok *next = &toks[i + 1];
    if (!is_type_word(next) && !tok_is(next, "(")) return false;
    if (isupper((unsigned char)prev->text[0])) return true;
    /* lowercase associated generic: bounded<i64>( / alloc<T>( :
       require closing > immediately followed by '(' */
    int depth = 0;
    for (size_t j = i; j < n && j < i + 64; j++) {
        if (tok_is(&toks[j], "<")) depth++;
        else if (tok_is(&toks[j], ">")) {
            depth--;
            if (depth == 0)
                return j + 1 < n && tok_is(&toks[j + 1], "(");
        } else if (tok_is(&toks[j], ">>")) {
            depth -= 2;
            if (depth <= 0)
                return j + 1 < n && tok_is(&toks[j + 1], "(");
        } else if (toks[j].kind == FT_PUNCT && !tok_is(&toks[j], ",") &&
                   !tok_is(&toks[j], ".") && !tok_is(&toks[j], "(") &&
                   !tok_is(&toks[j], ")") && !tok_is(&toks[j], "!") &&
                   !tok_is(&toks[j], "&") && !tok_is(&toks[j], "*") &&
                   !tok_is(&toks[j], "[") && !tok_is(&toks[j], "]") &&
                   !tok_is(&toks[j], ";") && !tok_is(&toks[j], ":"))
            return false;
    }
    return false;
}

static bool is_binary_op(const FmtTok *t) {
    static const char *ops[] = {
        "=","==","!=","<=",">=","&&","||","+","-","*","/","%",
        "&","|","^","<<",">>","+=","-=","*=","/=","%=","..","..=",
        "=>","->", NULL
    };
    if (!t || t->kind != FT_PUNCT) return false;
    for (int i = 0; ops[i]; i++) if (tok_is(t, ops[i])) return true;
    return false;
}

char *hg_fmt_source(const char *src, size_t len) {
    size_t n = 0;
    FmtTok *toks = scan(src, len, &n);
    Out o = {0};
    int brace_depth = 0, paren_depth = 0, generic_depth = 0;
    bool closure_pipe_open = false;
    for (size_t i = 0; i < n; i++) {
        FmtTok *t = &toks[i];
        FmtTok *prev = i ? &toks[i - 1] : NULL;
        bool lt_generic = tok_is(t, "<") && generic_lt(toks, n, i, generic_depth);
        bool gt_generic = (tok_is(t, ">") || tok_is(t, ">>")) && generic_depth > 0;

        if (i == 0) {
            /* no leading blank lines */
        } else if (t->newlines_before > 0 || (prev && prev->line_comment)) {
            int nl = t->newlines_before;
            if (prev && prev->line_comment && nl < 1) nl = 1;
            if (nl > 2) nl = 2;
            for (int k = 0; k < nl; k++) out_str(&o, "\n");
            int depth = brace_depth + (paren_depth > 0 ? 1 : 0);
            if (tok_is(t, "}")) depth = brace_depth - 1 + (paren_depth > 0 ? 1 : 0);
            if (depth < 0) depth = 0;
            for (int k = 0; k < depth * 4; k++) out_str(&o, " ");
        } else {
            /* same-line spacing */
            bool space = true;
            if (tok_is(t, ",") || tok_is(t, ";") || tok_is(t, ")") ||
                tok_is(t, "]") || tok_is(t, ".") || tok_is(t, "?.") ||
                tok_is(t, "::") || tok_is(t, "?") || tok_is(t, ":"))
                space = false;
            else if (prev && (tok_is(prev, "(") || tok_is(prev, "[") ||
                              tok_is(prev, ".") || tok_is(prev, "?.") ||
                              tok_is(prev, "::") || tok_is(prev, "#") ||
                              tok_is(prev, "!")))
                space = false;
            else if (lt_generic || gt_generic)
                space = false;
            else if (prev && tok_is(prev, "<") && generic_depth > 0)
                space = false;
            else if (prev && (tok_is(prev, ">") || tok_is(prev, ">>")) &&
                     generic_depth > 0)
                space = false;
            else if (tok_is(t, "(")) {
                /* call/index tight; control keywords keep space */
                space = prev && prev->kind == FT_WORD &&
                        (word_is(prev, "if") || word_is(prev, "while") ||
                         word_is(prev, "for") || word_is(prev, "match") ||
                         word_is(prev, "return"));
                if (prev && (tok_is(prev, ")") || tok_is(prev, "]") ||
                             prev->kind == FT_STR))
                    space = false;
            } else if (tok_is(t, "[")) {
                space = !(prev && (prev->kind == FT_WORD || prev->kind == FT_NUM ||
                                   prev->kind == FT_STR || tok_is(prev, ")") ||
                                   tok_is(prev, "]") || tok_is(prev, "#")));
            } else if (tok_is(t, "|")) {
                /* closure pipes tight inside; binary or spaced */
                space = !closure_pipe_open &&
                        !(prev && (tok_is(prev, "=") || tok_is(prev, "(") ||
                                   tok_is(prev, ",") || tok_is(prev, "{") ||
                                   tok_is(prev, ";") || word_is(prev, "return")));
                if (closure_pipe_open) space = false;
            } else if (prev && tok_is(prev, "|") && closure_pipe_open)
                space = false;
            else if (prev && (tok_is(prev, "-") || tok_is(prev, "*") ||
                              tok_is(prev, "&")) && i >= 2 &&
                     (is_binary_op(&toks[i - 2]) || tok_is(&toks[i - 2], "(") ||
                      tok_is(&toks[i - 2], ",") || tok_is(&toks[i - 2], "{") ||
                      tok_is(&toks[i - 2], ";") || tok_is(&toks[i - 2], "[") ||
                      word_is(&toks[i - 2], "return")))
                space = false; /* unary */
            else if (tok_is(t, "!"))
                space = true; /* effect !io / logical not after space */
            else if (prev && is_binary_op(prev))
                space = true;
            else if (is_binary_op(t))
                space = true;
            if (space) out_str(&o, " ");
        }

        /* emit token; block comments: normalize CRLF inside */
        if (t->kind == FT_COMMENT) {
            for (size_t k = 0; k < t->len; k++)
                if (t->text[k] != '\r') out_push(&o, t->text + k, 1);
        } else {
            out_push(&o, t->text, t->len);
        }

        if (tok_is(t, "{")) brace_depth++;
        else if (tok_is(t, "}")) brace_depth--;
        else if (tok_is(t, "(") || tok_is(t, "[")) paren_depth++;
        else if (tok_is(t, ")") || tok_is(t, "]")) paren_depth--;
        if (lt_generic) generic_depth++;
        else if (tok_is(t, ">") && generic_depth > 0) generic_depth--;
        else if (tok_is(t, ">>") && generic_depth > 0) {
            generic_depth -= 2;
            if (generic_depth < 0) generic_depth = 0;
        }
        if (tok_is(t, "|")) {
            if (closure_pipe_open) closure_pipe_open = false;
            else if (prev && (tok_is(prev, "=") || tok_is(prev, "(") ||
                              tok_is(prev, ",") || tok_is(prev, "{") ||
                              tok_is(prev, ";") || word_is(prev, "return")))
                closure_pipe_open = true;
        }
        if (brace_depth < 0) brace_depth = 0;
        if (paren_depth < 0) paren_depth = 0;
    }
    if (n > 0) out_str(&o, "\n");
    free(toks);
    if (!o.buf) { o.buf = malloc(1); o.buf[0] = 0; }
    return o.buf;
}
