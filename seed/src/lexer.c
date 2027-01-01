#include "lexer.h"
#include <ctype.h>
#include <string.h>

/* sorted for binary search (every identifier goes through here) */
static const char *KEYWORDS[] = {
    "Self","as","break","const","continue","defer","dyn","else",
    "enum","extern","false","fn","for","if","impl","import",
    "in","let","loop","match","mut","pub","return","self",
    "static","struct","take","test","trait","true","type","unsafe",
    "var","while",
};
static const char *RESERVED[] = {
    "async","await","comptime","macro","yield",
};
static bool in_sorted_table(const char *const *tab, size_t n, const char *s) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(s, tab[mid]);
        if (c == 0) return true;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return false;
}
bool hg_is_keyword(const char *s) {
    return in_sorted_table(KEYWORDS, sizeof KEYWORDS / sizeof *KEYWORDS, s);
}
static bool is_reserved(const char *s) {
    return in_sorted_table(RESERVED, sizeof RESERVED / sizeof *RESERVED, s);
}

typedef struct {
    HgArena *arena; HgDiags *diags; const char *file;
    const unsigned char *src; size_t len, pos;
    int line, col;
    HgVec toks;
} Lex;

static HgSpan span_at(Lex *l, int line, int col) {
    HgSpan s = { l->file, line, col, l->line, l->col };
    return s;
}
static int peekc(Lex *l) { return l->pos < l->len ? l->src[l->pos] : -1; }
static int peek2(Lex *l) { return l->pos + 1 < l->len ? l->src[l->pos + 1] : -1; }
static int adv(Lex *l) {
    if (l->pos >= l->len) return -1;
    unsigned char c = l->src[l->pos++];
    if (c == '\n') { l->line++; l->col = 1; }
    else if ((c & 0xC0) != 0x80) l->col++; /* count codepoints, not bytes */
    return c;
}
static HgToken *tok_new(Lex *l, HgTokKind k, int line, int col) {
    HgToken *t = hg_arena_alloc(l->arena, sizeof *t);
    t->kind = k; t->span = span_at(l, line, col);
    hg_vec_push(&l->toks, t);
    return t;
}

/* validate UTF-8, report first invalid byte E0101 */
static void validate_utf8(Lex *l) {
    size_t i = 0; int line = 1, col = 1;
    while (i < l->len) {
        unsigned char c = l->src[i];
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = n > 0 && i + (size_t)n <= l->len;
        for (int j = 1; ok && j < n; j++) ok = (l->src[i + j] & 0xC0) == 0x80;
        if (!ok) {
            HgSpan s = { l->file, line, col, line, col + 1 };
            hg_diag_add(l->diags, "E0101", s, "非法 UTF-8 字节");
            return;
        }
        if (c == '\n') { line++; col = 1; } else col++;
        i += (size_t)n;
    }
}

/* C locale is never changed, so ASCII ranges == isalpha/isalnum here */
static bool ident_start(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}
static bool ident_cont(int c) {
    return ident_start(c) || (c >= '0' && c <= '9');
}

/* decode escape after backslash; appends to buf (arena-grown via vec of chars) */
typedef struct { char *buf; size_t len, cap; HgArena *arena; } StrBuf;
static void sb_putc(StrBuf *b, char c) {
    if (b->len + 2 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 32;
        char *nb = hg_arena_alloc(b->arena, ncap);
        if (b->buf) memcpy(nb, b->buf, b->len);
        b->buf = nb; b->cap = ncap;
    }
    b->buf[b->len++] = c; b->buf[b->len] = 0;
}
static void sb_puts(StrBuf *b, const char *s) { while (*s) sb_putc(b, *s++); }
static void sb_utf8(StrBuf *b, unsigned cp) {
    if (cp < 0x80) sb_putc(b, (char)cp);
    else if (cp < 0x800) { sb_putc(b, (char)(0xC0 | (cp >> 6))); sb_putc(b, (char)(0x80 | (cp & 63))); }
    else if (cp < 0x10000) { sb_putc(b, (char)(0xE0 | (cp >> 12))); sb_putc(b, (char)(0x80 | ((cp >> 6) & 63))); sb_putc(b, (char)(0x80 | (cp & 63))); }
    else { sb_putc(b, (char)(0xF0 | (cp >> 18))); sb_putc(b, (char)(0x80 | ((cp >> 12) & 63))); sb_putc(b, (char)(0x80 | ((cp >> 6) & 63))); sb_putc(b, (char)(0x80 | (cp & 63))); }
}
/* assumes backslash consumed; returns false on bad escape */
static bool lex_escape(Lex *l, StrBuf *b) {
    int c = adv(l);
    switch (c) {
    case 'n': sb_putc(b, '\n'); return true;
    case 'r': sb_putc(b, '\r'); return true;
    case 't': sb_putc(b, '\t'); return true;
    case '0': sb_putc(b, '\0'); return true;
    case '\\': sb_putc(b, '\\'); return true;
    case '"': sb_putc(b, '"'); return true;
    case '\'': sb_putc(b, '\''); return true;
    case 'x': {
        int v = 0, n = 0;
        while (n < 2 && isxdigit(peekc(l))) {
            int d = adv(l);
            v = v * 16 + (isdigit(d) ? d - '0' : (tolower(d) - 'a' + 10));
            n++;
        }
        if (!n) return false;
        sb_putc(b, (char)v); return true;
    }
    case 'u': {
        if (peekc(l) != '{') return false;
        adv(l);
        unsigned v = 0; int n = 0;
        while (isxdigit(peekc(l))) {
            int d = adv(l);
            v = v * 16 + (unsigned)(isdigit(d) ? d - '0' : (tolower(d) - 'a' + 10));
            n++;
        }
        if (!n || peekc(l) != '}') return false;
        adv(l); sb_utf8(b, v); return true;
    }
    default: return false;
    }
}

static void lex_string(Lex *l, int line, int col, bool bytes) {
    /* opening quote consumed */
    HgToken *t = tok_new(l, bytes ? TK_BYTES : TK_STRING, line, col);
    StrBuf cur = { .arena = l->arena };
    for (;;) {
        int c = peekc(l);
        if (c < 0 || c == '\n') {
            hg_diag_add(l->diags, "E0103", span_at(l, line, col), "字符串未闭合");
            break;
        }
        if (c == '"') { adv(l); break; }
        if (c == '\\') {
            adv(l);
            if (!lex_escape(l, &cur))
                hg_diag_add(l->diags, "E0103", span_at(l, l->line, l->col), "非法转义序列");
            continue;
        }
        if (!bytes && c == '{') {
            if (peek2(l) == '{') { adv(l); adv(l); sb_putc(&cur, '{'); continue; }
            /* interpolation: flush literal part, capture expr source */
            HgStrPart *lit = hg_arena_alloc(l->arena, sizeof *lit);
            lit->text = cur.buf ? cur.buf : (char *)"";
            lit->span = span_at(l, line, col);
            hg_vec_push(&t->parts, lit);
            cur = (StrBuf){ .arena = l->arena };
            int eline = l->line, ecol = l->col;
            adv(l); /* { */
            StrBuf expr = { .arena = l->arena };
            int depth = 1;
            while (depth > 0) {
                int e = peekc(l);
                if (e < 0) { hg_diag_add(l->diags, "E0103", span_at(l, eline, ecol), "插值未闭合"); break; }
                if (e == '"') { /* nested string: copy verbatim */
                    sb_putc(&expr, (char)adv(l));
                    while (peekc(l) >= 0 && peekc(l) != '"') {
                        if (peekc(l) == '\\') sb_putc(&expr, (char)adv(l));
                        if (peekc(l) >= 0) sb_putc(&expr, (char)adv(l));
                    }
                    if (peekc(l) == '"') sb_putc(&expr, (char)adv(l));
                    continue;
                }
                if (e == '{') depth++;
                if (e == '}') { depth--; if (depth == 0) { adv(l); break; } }
                sb_putc(&expr, (char)adv(l));
            }
            HgStrPart *ep = hg_arena_alloc(l->arena, sizeof *ep);
            ep->is_expr = true;
            ep->span = span_at(l, eline, ecol);
            /* split format spec at top-level ':' (not ::, not in nested) */
            char *src = expr.buf ? expr.buf : (char *)"";
            int d2 = 0; char *colon = NULL;
            for (char *p = src; *p; p++) {
                if (*p == '(' || *p == '[' || *p == '{') d2++;
                else if (*p == ')' || *p == ']' || *p == '}') d2--;
                else if (*p == ':' && d2 == 0 && p[1] != ':') { colon = p; break; }
            }
            if (colon) { *colon = 0; ep->fmt = colon + 1; }
            ep->text = src;
            hg_vec_push(&t->parts, ep);
            continue;
        }
        if (!bytes && c == '}' && peek2(l) == '}') { adv(l); adv(l); sb_putc(&cur, '}'); continue; }
        sb_putc(&cur, (char)adv(l));
    }
    HgStrPart *lit = hg_arena_alloc(l->arena, sizeof *lit);
    lit->text = cur.buf ? cur.buf : (char *)"";
    lit->span = span_at(l, line, col);
    hg_vec_push(&t->parts, lit);
    t->span = span_at(l, line, col);
    /* plain text convenience when no interpolation */
    if (t->parts.len == 1) t->text = ((HgStrPart *)t->parts.items[0])->text;
}

static void lex_raw_string(Lex *l, int line, int col, int hashes) {
    /* r###" consumed */
    HgToken *t = tok_new(l, TK_STRING, line, col);
    StrBuf cur = { .arena = l->arena };
    for (;;) {
        int c = peekc(l);
        if (c < 0) { hg_diag_add(l->diags, "E0103", span_at(l, line, col), "原始字符串未闭合"); break; }
        if (c == '"') {
            bool close = true;
            for (int i = 0; i < hashes; i++)
                if (l->pos + 1 + (size_t)i >= l->len || l->src[l->pos + 1 + i] != '#') close = false;
            if (close) { adv(l); for (int i = 0; i < hashes; i++) adv(l); break; }
        }
        sb_putc(&cur, (char)adv(l));
    }
    HgStrPart *lit = hg_arena_alloc(l->arena, sizeof *lit);
    lit->text = cur.buf ? cur.buf : (char *)"";
    lit->span = span_at(l, line, col);
    hg_vec_push(&t->parts, lit);
    t->text = lit->text;
    t->span = span_at(l, line, col);
}

static void lex_number(Lex *l, int line, int col) {
    StrBuf b = { .arena = l->arena };
    bool is_float = false;
    if (peekc(l) == '0' && (peek2(l) == 'x' || peek2(l) == 'b' || peek2(l) == 'o')) {
        sb_putc(&b, (char)adv(l)); sb_putc(&b, (char)adv(l));
        while (isalnum(peekc(l)) || peekc(l) == '_') {
            int c = adv(l); if (c != '_') sb_putc(&b, (char)c);
        }
    } else {
        while (isdigit(peekc(l)) || peekc(l) == '_') {
            int c = adv(l); if (c != '_') sb_putc(&b, (char)c);
        }
        /* fraction: '.' followed by digit (else range/field) */
        if (peekc(l) == '.' && isdigit(peek2(l))) {
            is_float = true;
            sb_putc(&b, (char)adv(l));
            while (isdigit(peekc(l)) || peekc(l) == '_') {
                int c = adv(l); if (c != '_') sb_putc(&b, (char)c);
            }
        }
        if (peekc(l) == 'e' || peekc(l) == 'E') {
            /* exponent only if digits follow (else suffix) */
            size_t save = l->pos; int sl = l->line, sc = l->col;
            StrBuf eb = { .arena = l->arena };
            sb_putc(&eb, (char)adv(l));
            if (peekc(l) == '+' || peekc(l) == '-') sb_putc(&eb, (char)adv(l));
            if (isdigit(peekc(l))) {
                is_float = true;
                while (isdigit(peekc(l))) sb_putc(&eb, (char)adv(l));
                sb_puts(&b, eb.buf);
            } else { l->pos = save; l->line = sl; l->col = sc; }
        }
    }
    StrBuf suf = { .arena = l->arena };
    while (isalnum(peekc(l))) sb_putc(&suf, (char)adv(l));
    HgToken *t = tok_new(l, is_float ? TK_FLOAT : TK_INT, line, col);
    t->text = b.buf;
    t->suffix = suf.buf;
    t->span = span_at(l, line, col);
}

HgTokens hg_lex(HgArena *arena, const char *file, const char *src, size_t len, HgDiags *diags) {
    Lex l = { .arena = arena, .diags = diags, .file = file,
              .src = (const unsigned char *)src, .len = len, .line = 1, .col = 1 };
    validate_utf8(&l);
    while (l.pos < l.len) {
        int c = peekc(&l);
        int line = l.line, col = l.col;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { adv(&l); continue; }
        if (c == '/' && peek2(&l) == '/') {
            /* /// doc comment (not ////) becomes a token for W0702 etc. */
            bool doc = l.pos + 2 < l.len && src[l.pos + 2] == '/' &&
                       !(l.pos + 3 < l.len && src[l.pos + 3] == '/');
            bool moddoc = l.pos + 2 < l.len && src[l.pos + 2] == '!';
            adv(&l); adv(&l);
            if (doc || moddoc) {
                adv(&l);
                if (peekc(&l) == ' ') adv(&l);
                size_t start = l.pos;
                while (peekc(&l) >= 0 && peekc(&l) != '\n') adv(&l);
                HgToken *t = tok_new(&l, moddoc ? TK_MODDOC : TK_DOC, line, col);
                t->text = hg_arena_strndup(arena, src + start, l.pos - start);
                t->span = span_at(&l, line, col);
            } else {
                while (peekc(&l) >= 0 && peekc(&l) != '\n') adv(&l);
            }
            continue;
        }
        if (c == '/' && peek2(&l) == '*') {
            adv(&l); adv(&l); int depth = 1;
            while (depth > 0 && peekc(&l) >= 0) {
                if (peekc(&l) == '/' && peek2(&l) == '*') { adv(&l); adv(&l); depth++; }
                else if (peekc(&l) == '*' && peek2(&l) == '/') { adv(&l); adv(&l); depth--; }
                else adv(&l);
            }
            if (depth > 0) hg_diag_add(diags, "E0104", span_at(&l, line, col), "块注释未闭合");
            continue;
        }
        if (ident_start(c)) {
            size_t start = l.pos;
            while (ident_cont(peekc(&l))) adv(&l);
            char *word = hg_arena_strndup(arena, src + start, l.pos - start);
            /* raw / byte string prefixes */
            if (strcmp(word, "r") == 0 && (peekc(&l) == '"' || peekc(&l) == '#')) {
                int hashes = 0;
                while (peekc(&l) == '#') { adv(&l); hashes++; }
                if (peekc(&l) == '"') { adv(&l); lex_raw_string(&l, line, col, hashes); continue; }
            }
            if (strcmp(word, "b") == 0 && peekc(&l) == '"') {
                adv(&l); lex_string(&l, line, col, true); continue;
            }
            HgTokKind k = hg_is_keyword(word) ? TK_KEYWORD
                        : is_reserved(word) ? TK_RESERVED : TK_IDENT;
            HgToken *t = tok_new(&l, k, line, col);
            t->text = word; t->span = span_at(&l, line, col);
            if (k == TK_RESERVED)
                hg_diag_add_fix(diags, "E0102", t->span, "换一个名字",
                                "'%s' 是保留字（为未来特性预留），不能用作标识符", word);
            continue;
        }
        if (isdigit(c)) { lex_number(&l, line, col); continue; }
        if (c == '"') { adv(&l); lex_string(&l, line, col, false); continue; }
        if (c == '\'') {
            adv(&l);
            StrBuf b = { .arena = arena };
            if (peekc(&l) == '\\') { adv(&l); if (!lex_escape(&l, &b)) hg_diag_add(diags, "E0103", span_at(&l, line, col), "非法字符转义"); }
            else if (peekc(&l) >= 0 && peekc(&l) != '\'') {
                /* one codepoint */
                int first = adv(&l); sb_putc(&b, (char)first);
                while ((peekc(&l) & 0xC0) == 0x80) sb_putc(&b, (char)adv(&l));
            }
            if (peekc(&l) == '\'') adv(&l);
            else hg_diag_add(diags, "E0103", span_at(&l, line, col), "字符字面量须为单个字符");
            HgToken *t = tok_new(&l, TK_CHAR, line, col);
            t->text = b.buf ? b.buf : (char *)""; t->span = span_at(&l, line, col);
            continue;
        }
        /* operators / punctuation: maximal munch via first-char dispatch;
           token text points at string literals (never mutated) */
        {
            int c2 = peek2(&l);
            int c3 = l.pos + 2 < l.len ? src[l.pos + 2] : -1;
            const char *op = NULL;
            int oplen = 1;
            switch (c) {
            case '(': op = "("; break;
            case ')': op = ")"; break;
            case '{': op = "{"; break;
            case '}': op = "}"; break;
            case '[': op = "["; break;
            case ']': op = "]"; break;
            case ',': op = ","; break;
            case ':': op = ":"; break;
            case ';': op = ";"; break;
            case '#': op = "#"; break;
            case '?': op = "?"; break;
            case '.':
                if (c2 == '.' && c3 == '.') { op = "..."; oplen = 3; }
                else if (c2 == '.' && c3 == '=') { op = "..="; oplen = 3; }
                else if (c2 == '.') { op = ".."; oplen = 2; }
                else op = ".";
                break;
            case '+': if (c2 == '=') { op = "+="; oplen = 2; } else op = "+"; break;
            case '-':
                if (c2 == '>') { op = "->"; oplen = 2; }
                else if (c2 == '=') { op = "-="; oplen = 2; }
                else op = "-";
                break;
            case '*': if (c2 == '=') { op = "*="; oplen = 2; } else op = "*"; break;
            case '/': if (c2 == '=') { op = "/="; oplen = 2; } else op = "/"; break;
            case '%': if (c2 == '=') { op = "%="; oplen = 2; } else op = "%"; break;
            case '<':
                if (c2 == '<' && c3 == '=') { op = "<<="; oplen = 3; }
                else if (c2 == '<') { op = "<<"; oplen = 2; }
                else if (c2 == '=') { op = "<="; oplen = 2; }
                else op = "<";
                break;
            case '>':
                if (c2 == '>' && c3 == '=') { op = ">>="; oplen = 3; }
                else if (c2 == '>') { op = ">>"; oplen = 2; }
                else if (c2 == '=') { op = ">="; oplen = 2; }
                else op = ">";
                break;
            case '=':
                if (c2 == '=' && c3 == '=') { op = "==="; oplen = 3; }
                else if (c2 == '=') { op = "=="; oplen = 2; }
                else if (c2 == '>') { op = "=>"; oplen = 2; }
                else op = "=";
                break;
            case '!':
                if (c2 == '=' && c3 == '=') { op = "!=="; oplen = 3; }
                else if (c2 == '=') { op = "!="; oplen = 2; }
                else op = "!";
                break;
            case '&':
                if (c2 == '&') { op = "&&"; oplen = 2; }
                else if (c2 == '=') { op = "&="; oplen = 2; }
                else op = "&";
                break;
            case '|':
                if (c2 == '|') { op = "||"; oplen = 2; }
                else if (c2 == '=') { op = "|="; oplen = 2; }
                else op = "|";
                break;
            case '^': if (c2 == '=') { op = "^="; oplen = 2; } else op = "^"; break;
            default: break;
            }
            if (op) {
                for (int i = 0; i < oplen; i++) adv(&l);
                HgToken *t = tok_new(&l, TK_PUNCT, line, col);
                t->text = (char *)op; t->span = span_at(&l, line, col);
                continue;
            }
        }
        hg_diag_add(diags, "E0101", span_at(&l, line, col), "无法识别的字符");
        adv(&l);
    }
    HgToken *eof = tok_new(&l, TK_EOF, l.line, l.col);
    eof->text = (char *)"";
    HgTokens out = { l.toks };
    return out;
}
