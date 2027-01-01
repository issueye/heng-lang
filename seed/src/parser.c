#include "parser.h"
#include <ctype.h>
#include <string.h>

typedef struct {
    HgArena *arena; HgDiags *diags; const char *file;
    HgToken **toks; size_t len, pos;
    int no_struct_lit;
} Parser;

static HgToken *cur(Parser *p) { return p->toks[p->pos < p->len ? p->pos : p->len - 1]; }
static HgToken *peekn(Parser *p, size_t n) {
    size_t i = p->pos + n; if (i >= p->len) i = p->len - 1;
    return p->toks[i];
}
static HgToken *advance(Parser *p) { HgToken *t = cur(p); if (p->pos < p->len - 1) p->pos++; return t; }
static bool text_eq(const char *a, const char *b) {
    return a[0] == b[0] && strcmp(a, b) == 0;
}
static bool is_punct(Parser *p, const char *s) {
    HgToken *t = cur(p); return t->kind == TK_PUNCT && text_eq(t->text, s);
}
static bool is_kw(Parser *p, const char *s) {
    HgToken *t = cur(p); return t->kind == TK_KEYWORD && text_eq(t->text, s);
}
static bool is_ident(Parser *p, const char *s) {
    HgToken *t = cur(p); return t->kind == TK_IDENT && (!s || text_eq(t->text, s));
}
static bool eat_punct(Parser *p, const char *s) { if (is_punct(p, s)) { advance(p); return true; } return false; }
static bool eat_kw(Parser *p, const char *s) { if (is_kw(p, s)) { advance(p); return true; } return false; }
static void expect_punct(Parser *p, const char *s) {
    if (!eat_punct(p, s))
        hg_diag_add(p->diags, "E0300", cur(p)->span, "期望 '%s'，得到 '%s'", s, cur(p)->text);
}
/* Generic angle brackets: the lexer maximal-munches >> / >>= / >=, so a
   closing > may need splitting off a compound token (nested generics:
   Option<Shared<Node>>). The remainder stays as the current token. */
static bool eat_gt(Parser *p) {
    HgToken *t = cur(p);
    if (t->kind != TK_PUNCT) return false;
    if (strcmp(t->text, ">") == 0) { advance(p); return true; }
    const char *rest = NULL;
    if (strcmp(t->text, ">>") == 0) rest = ">";
    else if (strcmp(t->text, ">>=") == 0) rest = ">=";
    else if (strcmp(t->text, ">=") == 0) rest = "=";
    if (!rest) return false;
    t->text = hg_arena_strdup(p->arena, rest);
    t->span.col += 1;
    return true;
}
static void expect_gt(Parser *p) {
    if (!eat_gt(p))
        hg_diag_add(p->diags, "E0300", cur(p)->span, "期望 '>'，得到 '%s'", cur(p)->text);
}
static void old_generic_diag(Parser *p, HgSpan span) {
    hg_diag_add_fix(p->diags, "E0300", span,
                    "泛型改用 <>：List<T>、fn sort<T: Ord>(...)、Channel.bounded<i64>(...)",
                    "泛型不再使用 []（[] 只用于数组 [T; N]、索引与切片）");
}
static HgNode *node(Parser *p, HgNodeKind k, HgSpan span) { return hg_node_new(p->arena, k, span); }
/* Node name/aux strings are never mutated in place and token text /
   literals outlive the module, so share instead of copying per node.
   Stack-buffer strings must use hg_arena_strdup directly. */
static char *dup(Parser *p, const char *s) { (void)p; return (char *)s; }

/* Collect consecutive /// doc tokens; returns joined text or NULL. */
static char *collect_doc(Parser *p) {
    char *out = NULL;
    while (cur(p)->kind == TK_DOC) {
        HgToken *t = advance(p);
        if (!out) out = dup(p, t->text ? t->text : "");
        else {
            char buf[4096];
            snprintf(buf, sizeof buf, "%s\n%s", out, t->text ? t->text : "");
            out = hg_arena_strdup(p->arena, buf);
        }
    }
    return out;
}
static HgNode *parse_expr(Parser *p);
static HgNode *parse_block(Parser *p);
static HgNode *parse_type(Parser *p);
static HgNode *parse_pattern(Parser *p);
static HgNode *parse_fn(Parser *p, int flags);

/* dotted path text: ident (.ident)* ; stops before .field-call handled by caller contexts */
static char *parse_path_text(Parser *p) {
    HgToken *t = advance(p); /* ident/keyword Self */
    char buf[512]; snprintf(buf, sizeof buf, "%s", t->text);
    /* Only Capitalized segments join the path (Shape.Circle, fs.File);
       lowercase segments are field/method access via postfix (io.println, x.area). */
    while (is_punct(p, ".") && (peekn(p, 1)->kind == TK_IDENT || peekn(p, 1)->kind == TK_KEYWORD) &&
           (isupper((unsigned char)peekn(p, 1)->text[0]) ||
            strcmp(buf, "std") == 0 || strncmp(buf, "std.", 4) == 0)) {
        advance(p); HgToken *seg = advance(p);
        strncat(buf, ".", sizeof buf - strlen(buf) - 1);
        strncat(buf, seg->text, sizeof buf - strlen(buf) - 1);
    }
    return hg_arena_strdup(p->arena, buf);
}

static HgNode *parse_type(Parser *p) {
    HgSpan span = cur(p)->span;
    if (eat_punct(p, "*")) {
        HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "ptr");
        hg_node_add(n, parse_type(p)); return n;
    }
    if (is_punct(p, "&")) {
        advance(p);
        hg_diag_add_fix(p->diags, "E0403", span, "参数约定写 fn f(x: T) / mut / take，无需引用类型",
                        "引用不是一等类型（SPEC §6.3）");
        return parse_type(p);
    }
    if (eat_punct(p, "(")) {
        if (eat_punct(p, ")")) { HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "()"); return n; }
        HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "tuple");
        hg_node_add(n, parse_type(p));
        while (eat_punct(p, ",")) {
            if (is_punct(p, ")")) break;
            hg_node_add(n, parse_type(p));
        }
        expect_punct(p, ")");
        if (n->kids.len == 1) return hg_node_kid(n, 0);
        return n;
    }
    if (eat_punct(p, "[")) {
        HgNode *elem = parse_type(p);
        expect_punct(p, ";");
        HgNode *sz = parse_expr(p);
        expect_punct(p, "]");
        HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "array");
        hg_node_add(n, elem); hg_node_add(n, sz); return n;
    }
    if (eat_kw(p, "dyn")) {
        HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "dyn");
        hg_node_add(n, parse_type(p)); return n;
    }
    if (is_kw(p, "fn")) {
        advance(p);
        HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "fn");
        expect_punct(p, "(");
        if (!is_punct(p, ")")) {
            /* params may be `mut T` in fn types (SPEC §12.3 with_lock) */
            for (;;) {
                HgNode *prm = node(p, ND_PARAM, cur(p)->span);
                if (is_punct(p, "...")) {
                    advance(p);
                    prm->name = dup(p, "...");
                    hg_node_add(n, prm);
                    if (!eat_punct(p, ",")) break;
                    continue;
                }
                if (eat_kw(p, "mut")) prm->flags |= HG_FLAG_MUT;
                if (eat_kw(p, "take")) prm->flags |= HG_FLAG_TAKE;
                hg_node_add(prm, parse_type(p));
                hg_node_add(n, prm);
                if (!eat_punct(p, ",")) break;
            }
        }
        expect_punct(p, ")");
        if (eat_punct(p, "->")) hg_node_add(n, parse_type(p));
        while (is_punct(p, "!") && peekn(p, 1)->kind == TK_IDENT) {
            advance(p); HgNode *e = node(p, ND_EFFECT, cur(p)->span);
            e->name = dup(p, advance(p)->text); hg_node_add(n, e);
        }
        return n;
    }
    if (eat_punct(p, "!")) { HgNode *n = node(p, ND_TYPE, span); n->name = dup(p, "!"); return n; }
    /* named type with optional <args> */
    HgNode *n = node(p, ND_TYPE, span);
    n->name = parse_path_text(p);
    if (eat_punct(p, "<")) {
        hg_node_add(n, parse_type(p));
        while (eat_punct(p, ",")) {
            if (is_punct(p, ">")) break;
            hg_node_add(n, parse_type(p));
        }
        expect_gt(p);
    } else if (is_punct(p, "[")) {
        old_generic_diag(p, cur(p)->span);
        advance(p);
        hg_node_add(n, parse_type(p));
        while (eat_punct(p, ",")) hg_node_add(n, parse_type(p));
        expect_punct(p, "]");
    }
    return n;
}

static void parse_generics(Parser *p, HgNode *parent) {
    bool old = false;
    if (eat_punct(p, "<")) {
    } else if (is_punct(p, "[")) {
        old_generic_diag(p, cur(p)->span);
        advance(p);
        old = true;
    } else return;
    for (;;) {
        HgNode *g = node(p, ND_GENERIC, cur(p)->span);
        g->name = dup(p, advance(p)->text);
        if (eat_punct(p, ":")) {
            /* bounds: Trait (+ Trait)* ; bound may have <args> */
            for (;;) {
                hg_node_add(g, parse_type(p));
                if (!eat_punct(p, "+")) break;
            }
        }
        hg_node_add(parent, g);
        if (!eat_punct(p, ",")) break;
        if (is_punct(p, ">") || is_punct(p, "]")) break;
    }
    if (old) expect_punct(p, "]");
    else expect_gt(p);
}

static HgNode *parse_param(Parser *p) {
    HgNode *prm = node(p, ND_PARAM, cur(p)->span);
    if (is_punct(p, "...")) { /* variadic extern (M3-c bindgen) */
        advance(p);
        prm->name = dup(p, "...");
        return prm;
    }
    if (eat_kw(p, "mut")) prm->flags |= HG_FLAG_MUT;
    else if (eat_kw(p, "take")) prm->flags |= HG_FLAG_TAKE;
    HgToken *t = advance(p);
    prm->name = dup(p, t->text);
    if (eat_punct(p, ":")) hg_node_add(prm, parse_type(p));
    return prm;
}

static HgNode *parse_fn(Parser *p, int flags) {
    HgSpan span = cur(p)->span;
    HgNode *fn = node(p, ND_FN, span);
    fn->flags = flags;
    if (eat_kw(p, "mut")) fn->flags |= HG_FLAG_MUT;
    if (eat_kw(p, "unsafe")) fn->flags |= HG_FLAG_UNSAFE;
    if (is_kw(p, "extern")) {
        advance(p);
        fn->flags |= HG_FLAG_EXTERN;
        if (cur(p)->kind == TK_STRING) { fn->aux = dup(p, cur(p)->text ? cur(p)->text : ""); advance(p); }
    }
    if (!eat_kw(p, "fn")) {
        /* init/deinit contextual */
        if (is_ident(p, "init") || is_ident(p, "deinit")) fn->name = dup(p, advance(p)->text);
        else hg_diag_add(p->diags, "E0300", cur(p)->span, "期望 fn，得到 '%s'", cur(p)->text);
    } else {
        fn->name = dup(p, advance(p)->text);
    }
    parse_generics(p, fn);
    expect_punct(p, "(");
    if (!is_punct(p, ")")) {
        hg_node_add(fn, parse_param(p));
        while (eat_punct(p, ",")) {
            if (is_punct(p, ")")) break;
            hg_node_add(fn, parse_param(p));
        }
    }
    expect_punct(p, ")");
    /* SPEC §3: `mut fn m(self)` is mut-self receiver sugar; normalize
       onto the self param so checker/own/codegen share one convention. */
    if (fn->flags & HG_FLAG_MUT) {
        for (size_t i = 0; i < fn->kids.len; i++) {
            HgNode *prm = hg_node_kid(fn, i);
            if (prm->kind == ND_PARAM && prm->name &&
                strcmp(prm->name, "self") == 0 && !(prm->flags & HG_FLAG_TAKE))
                prm->flags |= HG_FLAG_MUT;
        }
    }
    if (eat_punct(p, "->")) {
        HgNode *ret = parse_type(p);
        ret->aux = dup(p, "return");
        hg_node_add(fn, ret);
    }
    /* effects: !ident ... or pure */
    while (is_punct(p, "!") &&
           (peekn(p, 1)->kind == TK_IDENT ||
            (peekn(p, 1)->kind == TK_KEYWORD &&
             strcmp(peekn(p, 1)->text, "unsafe") == 0))) {
        advance(p);
        HgNode *e = node(p, ND_EFFECT, cur(p)->span);
        e->name = dup(p, advance(p)->text);
        hg_node_add(fn, e);
    }
    if (is_ident(p, "pure")) {
        advance(p);
        HgNode *e = node(p, ND_EFFECT, span); e->name = dup(p, "pure");
        hg_node_add(fn, e);
    }
    if (is_punct(p, "{")) hg_node_add(fn, parse_block(p));
    else eat_punct(p, ";");
    return fn;
}

static HgNode *parse_struct(Parser *p, int flags) {
    HgNode *n = node(p, ND_STRUCT, cur(p)->span); n->flags = flags;
    advance(p); /* struct */
    n->name = dup(p, advance(p)->text);
    parse_generics(p, n);
    if (eat_punct(p, ";")) return n;
    if (eat_punct(p, "(")) {
        n->aux = dup(p, "tuple");
        int idx = 0;
        for (;;) {
            HgNode *f = node(p, ND_FIELD, cur(p)->span);
            char buf[16]; snprintf(buf, sizeof buf, "%d", idx++);
            f->name = hg_arena_strdup(p->arena, buf);
            hg_node_add(f, parse_type(p));
            hg_node_add(n, f);
            if (!eat_punct(p, ",")) break;
            if (is_punct(p, ")")) break;
        }
        expect_punct(p, ")");
        eat_punct(p, ";");
        return n;
    }
    expect_punct(p, "{");
    while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
        HgNode *f = node(p, ND_FIELD, cur(p)->span);
        if (eat_kw(p, "pub")) { f->flags |= HG_FLAG_PUB; if (eat_punct(p, "(")) { advance(p); f->flags |= HG_FLAG_PUB_CRATE; expect_punct(p, ")"); } }
        f->name = dup(p, advance(p)->text);
        expect_punct(p, ":");
        hg_node_add(f, parse_type(p));
        hg_node_add(n, f);
        eat_punct(p, ",");
    }
    expect_punct(p, "}");
    return n;
}

static HgNode *parse_enum(Parser *p, int flags) {
    HgNode *n = node(p, ND_ENUM, cur(p)->span); n->flags = flags;
    advance(p);
    n->name = dup(p, advance(p)->text);
    parse_generics(p, n);
    expect_punct(p, "{");
    while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
        HgNode *v = node(p, ND_VARIANT, cur(p)->span);
        v->name = dup(p, advance(p)->text);
        if (eat_punct(p, "{")) {
            v->aux = dup(p, "named");
            while (!is_punct(p, "}")) {
                HgNode *f = node(p, ND_FIELD, cur(p)->span);
                f->name = dup(p, advance(p)->text);
                expect_punct(p, ":");
                hg_node_add(f, parse_type(p));
                hg_node_add(v, f);
                if (!eat_punct(p, ",")) break;
            }
            expect_punct(p, "}");
        } else if (eat_punct(p, "(")) {
            v->aux = dup(p, "tuple");
            int idx = 0;
            for (;;) {
                HgNode *f = node(p, ND_FIELD, cur(p)->span);
                char buf[16]; snprintf(buf, sizeof buf, "%d", idx++);
                f->name = hg_arena_strdup(p->arena, buf);
                hg_node_add(f, parse_type(p));
                hg_node_add(v, f);
                if (!eat_punct(p, ",")) break;
                if (is_punct(p, ")")) break;
            }
            expect_punct(p, ")");
        } else if (eat_punct(p, "=")) {
            v->aux = dup(p, advance(p)->text);
        }
        hg_node_add(n, v);
        eat_punct(p, ",");
    }
    expect_punct(p, "}");
    return n;
}

static HgNode *parse_item(Parser *p);
static HgNode *parse_attr(Parser *p);

static HgNode *parse_impl(Parser *p, int flags) {
    HgNode *n = node(p, ND_IMPL, cur(p)->span); n->flags = flags;
    advance(p); /* impl */
    parse_generics(p, n);
    HgNode *first = parse_type(p);
    if (eat_kw(p, "for")) {
        n->name = first->name; /* trait name (may carry args in first) */
        hg_node_add(n, first);
        HgNode *target = parse_type(p);
        target->aux = dup(p, "target");
        hg_node_add(n, target);
    } else {
        first->aux = dup(p, "target");
        hg_node_add(n, first);
    }
    expect_punct(p, "{");
    while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
        char *doc = collect_doc(p);
        HgVec attrs = {0};
        while (is_punct(p, "#")) hg_vec_push(&attrs, parse_attr(p));
        if (!doc) doc = collect_doc(p);
        int mf = 0;
        if (eat_kw(p, "pub")) mf |= HG_FLAG_PUB;
        if (is_kw(p, "type")) {
            /* associated type binding: type Item = i64; */
            advance(p);
            HgNode *a = node(p, ND_TYPE_ALIAS, cur(p)->span);
            a->name = dup(p, advance(p)->text);
            expect_punct(p, "=");
            hg_node_add(a, parse_type(p));
            eat_punct(p, ";");
            a->doc = doc;
            for (size_t i = 0; i < attrs.len; i++) hg_node_add(a, attrs.items[i]);
            hg_vec_free(&attrs);
            hg_node_add(n, a);
            continue;
        }
        HgNode *m = parse_fn(p, mf);
        m->doc = doc;
        for (size_t i = 0; i < attrs.len; i++) hg_node_add(m, attrs.items[i]);
        hg_vec_free(&attrs);
        hg_node_add(n, m);
    }
    expect_punct(p, "}");
    return n;
}

static HgNode *parse_trait(Parser *p, int flags) {
    HgNode *n = node(p, ND_TRAIT, cur(p)->span); n->flags = flags;
    advance(p);
    n->name = dup(p, advance(p)->text);
    parse_generics(p, n);
    if (eat_punct(p, ":")) { /* supertraits */
        for (;;) {
            hg_node_add(n, parse_type(p));
            if (!eat_punct(p, "+")) break;
        }
    }
    expect_punct(p, "{");
    while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
        char *doc = collect_doc(p);
        HgVec attrs = {0};
        while (is_punct(p, "#")) hg_vec_push(&attrs, parse_attr(p));
        if (!doc) doc = collect_doc(p);
        if (is_kw(p, "type")) {
            advance(p);
            HgNode *a = node(p, ND_TYPE_ALIAS, cur(p)->span);
            a->name = dup(p, advance(p)->text);
            if (eat_punct(p, ":")) {
                for (;;) { hg_node_add(a, parse_type(p)); if (!eat_punct(p, "+")) break; }
            }
            eat_punct(p, ";");
            a->doc = doc;
            for (size_t i = 0; i < attrs.len; i++) hg_node_add(a, attrs.items[i]);
            hg_node_add(n, a);
        } else {
            HgNode *m = parse_fn(p, 0);
            m->doc = doc;
            for (size_t i = 0; i < attrs.len; i++) hg_node_add(m, attrs.items[i]);
            hg_node_add(n, m);
        }
        hg_vec_free(&attrs);
    }
    expect_punct(p, "}");
    return n;
}

static HgNode *parse_attr(Parser *p) {
    HgNode *n = node(p, ND_ATTR, cur(p)->span);
    advance(p); /* # */
    expect_punct(p, "[");
    n->name = dup(p, advance(p)->text);
    if (eat_punct(p, "(")) {
        char buf[256] = "";
        int depth = 1;
        while (depth > 0 && cur(p)->kind != TK_EOF) {
            HgToken *t = advance(p);
            if (t->kind == TK_PUNCT && strcmp(t->text, "(") == 0) depth++;
            if (t->kind == TK_PUNCT && strcmp(t->text, ")") == 0) { depth--; if (!depth) break; }
            strncat(buf, t->text ? t->text : "", sizeof buf - strlen(buf) - 2);
            strncat(buf, " ", sizeof buf - strlen(buf) - 1);
        }
        n->aux = hg_arena_strdup(p->arena, buf);
    }
    expect_punct(p, "]");
    return n;
}

static HgNode *parse_item(Parser *p) {
    HgVec attrs = {0};
    char *doc = NULL;
    for (;;) {
        char *d = collect_doc(p);
        if (d && !doc) doc = d;
        if (is_punct(p, "#")) { hg_vec_push(&attrs, parse_attr(p)); continue; }
        break;
    }
    int flags = 0;
    if (eat_kw(p, "pub")) {
        flags |= HG_FLAG_PUB;
        if (eat_punct(p, "(")) {
            advance(p); /* crate */
            flags |= HG_FLAG_PUB_CRATE;
            expect_punct(p, ")");
        }
    }
    HgNode *item = NULL;
    if (is_kw(p, "import") || is_ident(p, "use")) {
        advance(p);
        item = node(p, ND_IMPORT, cur(p)->span); item->flags = flags;
        /* module path: ident (.ident)*, all segments (SPEC \u00a710.1);
           parse_path_text only joins Capitalized/std segments */
        {
            char buf[512];
            snprintf(buf, sizeof buf, "%s", advance(p)->text);
            while (is_punct(p, ".") &&
                   (peekn(p, 1)->kind == TK_IDENT ||
                    peekn(p, 1)->kind == TK_KEYWORD)) {
                advance(p);
                strncat(buf, ".", sizeof buf - strlen(buf) - 1);
                strncat(buf, advance(p)->text,
                        sizeof buf - strlen(buf) - 1);
            }
            item->name = hg_arena_strdup(p->arena, buf);
        }
        if (eat_kw(p, "as")) item->aux = dup(p, advance(p)->text);
        eat_punct(p, ";");
    } else if (is_kw(p, "struct")) item = parse_struct(p, flags);
    else if (is_kw(p, "enum")) item = parse_enum(p, flags);
    else if (is_kw(p, "trait")) item = parse_trait(p, flags);
    else if (is_kw(p, "impl")) item = parse_impl(p, flags);
    else if (is_kw(p, "const") && peekn(p, 1)->kind == TK_KEYWORD && strcmp(peekn(p, 1)->text, "fn") == 0) {
        advance(p); item = parse_fn(p, flags); item->aux = dup(p, "const");
    } else if (is_kw(p, "const") || is_kw(p, "static")) {
        bool is_static = is_kw(p, "static");
        advance(p);
        item = node(p, is_static ? ND_STATIC : ND_CONST, cur(p)->span); item->flags = flags;
        item->name = dup(p, advance(p)->text);
        expect_punct(p, ":");
        hg_node_add(item, parse_type(p));
        expect_punct(p, "=");
        hg_node_add(item, parse_expr(p));
        eat_punct(p, ";");
    } else if (is_kw(p, "type")) {
        advance(p);
        item = node(p, ND_TYPE_ALIAS, cur(p)->span); item->flags = flags;
        item->name = dup(p, advance(p)->text);
        parse_generics(p, item);
        expect_punct(p, "=");
        hg_node_add(item, parse_type(p));
        eat_punct(p, ";");
    } else if (is_kw(p, "extern") && peekn(p, 1)->kind == TK_STRING &&
               peekn(p, 2)->kind == TK_PUNCT && strcmp(peekn(p, 2)->text, "{") == 0) {
        advance(p);
        item = node(p, ND_EXTERN_BLOCK, cur(p)->span);
        item->aux = dup(p, cur(p)->text ? cur(p)->text : ""); advance(p);
        expect_punct(p, "{");
        while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
            char *mdoc = collect_doc(p);
            HgVec mattrs = {0};
            while (is_punct(p, "#")) hg_vec_push(&mattrs, parse_attr(p));
            if (!mdoc) mdoc = collect_doc(p);
            int mf = 0;
            if (eat_kw(p, "pub")) mf |= HG_FLAG_PUB;
            HgNode *m;
            if (is_kw(p, "static")) {
                /* extern variable: static name: T; (M3-c bindgen) */
                advance(p);
                m = node(p, ND_STATIC, cur(p)->span);
                m->flags = mf | HG_FLAG_EXTERN;
                m->name = dup(p, advance(p)->text);
                expect_punct(p, ":");
                hg_node_add(m, parse_type(p));
                eat_punct(p, ";");
            } else {
                m = parse_fn(p, mf);
            }
            m->doc = mdoc;
            for (size_t i = 0; i < mattrs.len; i++) hg_node_add(m, mattrs.items[i]);
            hg_vec_free(&mattrs);
            hg_node_add(item, m);
        }
        expect_punct(p, "}");
    } else if (is_kw(p, "test")) {
        advance(p);
        item = node(p, ND_TEST, cur(p)->span);
        if (cur(p)->kind == TK_STRING) { item->name = dup(p, cur(p)->text ? cur(p)->text : ""); advance(p); }
        hg_node_add(item, parse_block(p));
    } else if (is_kw(p, "fn") || is_kw(p, "mut") || is_kw(p, "unsafe") || is_kw(p, "extern")) {
        item = parse_fn(p, flags);
    } else {
        hg_diag_add(p->diags, "E0300", cur(p)->span, "期望声明，得到 '%s'", cur(p)->text);
        /* synchronize */
        while (cur(p)->kind != TK_EOF && !is_punct(p, ";") && !is_punct(p, "}")) advance(p);
        eat_punct(p, ";");
        item = node(p, ND_EXPR_STMT, cur(p)->span);
    }
    item->doc = doc;
    for (size_t i = 0; i < attrs.len; i++) hg_node_add(item, attrs.items[i]);
    hg_vec_free(&attrs);
    return item;
}

/* ---------- expressions (basic layer; control flow added in S1 expr commit) ---------- */
static HgNode *parse_primary(Parser *p);
static HgNode *parse_postfix(Parser *p);
static HgNode *parse_unary(Parser *p);

/* interpolation sub-parse spans are relative to the part text; shift them
   into file coordinates (part span points at the '{' of {expr}) */
static void shift_spans(HgNode *n, HgSpan base) {
    if (!n) return;
    if (n->span.line == 1) n->span.col += base.col;
    n->span.line += base.line - 1;
    if (n->span.end_line == 1) n->span.end_col += base.col;
    if (n->span.end_line) n->span.end_line += base.line - 1;
    for (size_t i = 0; i < n->kids.len; i++)
        shift_spans(hg_node_kid(n, i), base);
}
static HgNode *parse_string_node(Parser *p, HgToken *t) {
    HgNode *n = node(p, ND_STRING, t->span);
    for (size_t i = 0; i < t->parts.len; i++) {
        HgStrPart *part = t->parts.items[i];
        HgNode *pn = node(p, ND_STR_PART, part->span);
        if (part->is_expr) {
            pn->aux = part->fmt ? dup(p, part->fmt) : NULL;
            /* sub-parse interpolation expression */
            HgDiags sub; hg_diags_init(&sub, p->arena, part->text);
            HgTokens toks = hg_lex(p->arena, p->file, part->text, strlen(part->text), &sub);
            Parser sp = { .arena = p->arena, .diags = p->diags, .file = p->file,
                          .toks = (HgToken **)toks.toks.items, .len = toks.toks.len };
            HgNode *expr = parse_expr(&sp);
            shift_spans(expr, part->span);
            hg_node_add(pn, expr);
            hg_vec_free(&toks.toks); hg_vec_free(&sub.diags);
        } else {
            pn->name = dup(p, part->text);
        }
        hg_node_add(n, pn);
    }
    return n;
}


/* ---------- control-flow expressions ---------- */
static HgNode *parse_cond(Parser *p) {
    if (is_kw(p, "let")) {
        HgNode *n = node(p, ND_LET, cur(p)->span);
        advance(p);
        hg_node_add(n, parse_pattern(p));
        expect_punct(p, "=");
        int save = p->no_struct_lit; p->no_struct_lit = 1;
        hg_node_add(n, parse_expr(p));
        p->no_struct_lit = save;
        return n;
    }
    int save = p->no_struct_lit; p->no_struct_lit = 1;
    HgNode *e = parse_expr(p);
    p->no_struct_lit = save;
    return e;
}
static HgNode *parse_if(Parser *p) {
    HgNode *n = node(p, ND_IF, cur(p)->span);
    advance(p);
    hg_node_add(n, parse_cond(p));
    hg_node_add(n, parse_block(p));
    if (eat_kw(p, "else")) {
        if (is_kw(p, "if")) hg_node_add(n, parse_if(p));
        else hg_node_add(n, parse_block(p));
    }
    return n;
}
static HgNode *parse_match(Parser *p) {
    HgNode *n = node(p, ND_MATCH, cur(p)->span);
    advance(p);
    int save = p->no_struct_lit; p->no_struct_lit = 1;
    hg_node_add(n, parse_expr(p));
    p->no_struct_lit = save;
    expect_punct(p, "{");
    while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
        HgNode *arm = node(p, ND_MATCH_ARM, cur(p)->span);
        hg_node_add(arm, parse_pattern(p));
        if (eat_kw(p, "if")) {
            HgNode *g = parse_expr(p); g->aux = dup(p, "guard");
            hg_node_add(arm, g);
        }
        expect_punct(p, "=>");
        hg_node_add(arm, parse_expr(p));
        eat_punct(p, ",");
        hg_node_add(n, arm);
    }
    expect_punct(p, "}");
    return n;
}
static HgNode *parse_closure(Parser *p) {
    HgNode *n = node(p, ND_CLOSURE, cur(p)->span);
    if (eat_punct(p, "||")) {
        /* no params */
    } else {
        expect_punct(p, "|");
        if (!is_punct(p, "|")) {
            for (;;) {
                HgNode *prm = node(p, ND_PARAM, cur(p)->span);
                if (is_punct(p, "...")) {
                    advance(p);
                    prm->name = dup(p, "...");
                    hg_node_add(n, prm);
                    if (!eat_punct(p, ",")) break;
                    continue;
                }
                if (eat_kw(p, "mut")) prm->flags |= HG_FLAG_MUT;
                if (eat_kw(p, "take")) prm->flags |= HG_FLAG_TAKE;
                prm->name = dup(p, advance(p)->text);
                if (eat_punct(p, ":")) hg_node_add(prm, parse_type(p));
                hg_node_add(n, prm);
                if (!eat_punct(p, ",")) break;
            }
        }
        expect_punct(p, "|");
    }
    if (is_punct(p, "{")) hg_node_add(n, parse_block(p));
    else hg_node_add(n, parse_expr(p));
    return n;
}
static bool expr_can_start(Parser *p) {
    HgToken *t = cur(p);
    if (t->kind == TK_PUNCT)
        return !strchr("}),;]", t->text[0]) || strcmp(t->text, "(") == 0 ||
               strcmp(t->text, "[") == 0 || strcmp(t->text, "{") == 0 ||
               strcmp(t->text, "-") == 0 || strcmp(t->text, "!") == 0 ||
               strcmp(t->text, "|") == 0;
    return t->kind != TK_EOF;
}

/* Expression-position generic args Name<T>(...) vs comparison/shift:
   scan ahead; the bracketed part must consist solely of type-shaped
   tokens (Capitalized or primitive type names, nested <>, tuples,
   arrays, fn/dyn, module paths, effects) and be followed by '('
   (or a struct-literal '{'). `a < b > c` stays a comparison because
   b is not type-shaped; `a << b` / `a >> b` are shift tokens and
   never reach here. A capitalized comparison operand followed by a
   call, `a < B > (c)`, parses as generic call (SPEC §3 要点 1);
   write (a < B) > c for the comparison reading. */
static bool type_shaped_ident(const char *t) {
    if (isupper((unsigned char)t[0])) return true;
    static const char *prim[] = {"i8","i16","i32","i64","i128","isize",
        "u8","u16","u32","u64","u128","usize","f32","f64","bool","char",
        "str",NULL};
    for (int i = 0; prim[i]; i++) if (strcmp(t, prim[i]) == 0) return true;
    return false;
}
static bool scan_generic_args(Parser *p, bool allow_brace) {
    if (!is_punct(p, "<")) return false;
    int depth = 1, paren = 0, brack = 0;
    for (size_t i = p->pos + 1; i < p->len; i++) {
        HgToken *tk = p->toks[i];
        HgToken *prev = p->toks[i - 1];
        if (tk->kind == TK_PUNCT) {
            const char *x = tk->text;
            if (strcmp(x, "<") == 0) depth++;
            else if (strcmp(x, ">>") == 0) {
                depth -= 2;
                if (depth == 0) goto follow;
                if (depth < 0) return false;
            } else if (strcmp(x, ">") == 0) {
                if (--depth == 0) goto follow;
            } else if (strcmp(x, ">=") == 0) {
                if (--depth == 0) return false; /* '=' remains: not a call */
            } else if (strcmp(x, "(") == 0) paren++;
            else if (strcmp(x, ")") == 0) { if (--paren < 0) return false; }
            else if (strcmp(x, "[") == 0) brack++;
            else if (strcmp(x, "]") == 0) { if (--brack < 0) return false; }
            else if (strcmp(x, ",") == 0 || strcmp(x, ".") == 0 ||
                     strcmp(x, "*") == 0 || strcmp(x, "!") == 0 ||
                     strcmp(x, ";") == 0 || strcmp(x, "->") == 0) {}
            else return false;
            continue;
        follow: {
            if (i == p->pos + 1) return false; /* <> empty */
            HgToken *next = i + 1 < p->len ? p->toks[i + 1] : tk;
            if (next->kind == TK_PUNCT && strcmp(next->text, "(") == 0)
                return paren == 0 && brack == 0;
            if (allow_brace && next->kind == TK_PUNCT &&
                strcmp(next->text, "{") == 0 &&
                i + 3 < p->len && p->toks[i + 2]->kind == TK_IDENT &&
                p->toks[i + 3]->kind == TK_PUNCT &&
                strcmp(p->toks[i + 3]->text, ":") == 0)
                return paren == 0 && brack == 0;
            return false;
        }
        }
        if (tk->kind == TK_IDENT) {
            if (type_shaped_ident(tk->text)) continue;
            /* module qualifier (io.Error) or effect name (!io) */
            HgToken *next = i + 1 < p->len ? p->toks[i + 1] : tk;
            if (prev->kind == TK_PUNCT &&
                (strcmp(prev->text, ".") == 0 || strcmp(prev->text, "!") == 0))
                continue;
            if (next->kind == TK_PUNCT && strcmp(next->text, ".") == 0)
                continue;
            return false;
        }
        if (tk->kind == TK_KEYWORD) {
            if (strcmp(tk->text, "dyn") == 0 || strcmp(tk->text, "fn") == 0 ||
                strcmp(tk->text, "mut") == 0 || strcmp(tk->text, "take") == 0 ||
                strcmp(tk->text, "Self") == 0) continue;
            return false;
        }
        if (tk->kind == TK_INT) continue; /* [T; N] size */
        return false;
    }
    return false;
}
static void parse_type_args_into(Parser *p, HgNode *n) {
    advance(p); /* < */
    hg_node_add(n, parse_type(p));
    while (eat_punct(p, ",")) {
        if (is_punct(p, ">")) break;
        hg_node_add(n, parse_type(p));
    }
    expect_gt(p);
}
/* Old [] generic call Name[T](...): diagnose + recover as type args. */
static bool scan_old_generic_args(Parser *p) {
    if (!is_punct(p, "[") || peekn(p, 1)->kind != TK_IDENT ||
        !type_shaped_ident(peekn(p, 1)->text)) return false;
    size_t depth = 0;
    for (size_t i = p->pos; i < p->len; i++) {
        HgToken *tk = p->toks[i];
        if (tk->kind != TK_PUNCT) continue;
        if (strcmp(tk->text, "[") == 0) depth++;
        else if (strcmp(tk->text, "]") == 0) {
            if (--depth == 0)
                return i + 1 < p->len && p->toks[i + 1]->kind == TK_PUNCT &&
                       strcmp(p->toks[i + 1]->text, "(") == 0;
        }
    }
    return false;
}
static void parse_old_type_args_into(Parser *p, HgNode *n) {
    old_generic_diag(p, cur(p)->span);
    advance(p); /* [ */
    hg_node_add(n, parse_type(p));
    while (eat_punct(p, ",")) hg_node_add(n, parse_type(p));
    expect_punct(p, "]");
}

static HgNode *parse_primary(Parser *p) {
    HgToken *t = cur(p);
    if (is_kw(p, "if")) return parse_if(p);
    if (is_kw(p, "match")) return parse_match(p);
    if (is_kw(p, "while")) {
        HgNode *n = node(p, ND_WHILE, t->span); advance(p);
        hg_node_add(n, parse_cond(p));
        hg_node_add(n, parse_block(p));
        return n;
    }
    if (is_kw(p, "for")) {
        HgNode *n = node(p, ND_FOR, t->span); advance(p);
        hg_node_add(n, parse_pattern(p));
        if (!eat_kw(p, "in")) hg_diag_add(p->diags, "E0300", cur(p)->span, "for 期望 in");
        int save = p->no_struct_lit; p->no_struct_lit = 1;
        hg_node_add(n, parse_expr(p));
        p->no_struct_lit = save;
        hg_node_add(n, parse_block(p));
        return n;
    }
    if (is_kw(p, "loop")) {
        HgNode *n = node(p, ND_LOOP, t->span); advance(p);
        hg_node_add(n, parse_block(p));
        return n;
    }
    if (is_kw(p, "return") || is_kw(p, "break")) {
        bool is_ret = is_kw(p, "return");
        HgNode *n = node(p, is_ret ? ND_RETURN : ND_BREAK, t->span); advance(p);
        /* statement termination by newline: an expression starting on the
           next line is a new statement, not the return/break value */
        if (expr_can_start(p) && !is_punct(p, "}") && cur(p)->span.line == t->span.line)
            hg_node_add(n, parse_expr(p));
        return n;
    }
    if (eat_kw(p, "continue")) return node(p, ND_CONTINUE, t->span);
    if (is_kw(p, "unsafe")) {
        HgNode *n = node(p, ND_UNSAFE, t->span); advance(p);
        hg_node_add(n, parse_block(p));
        return n;
    }
    if (is_punct(p, "|") || is_punct(p, "||")) return parse_closure(p);
    if (t->kind == TK_INT) { advance(p); HgNode *n = node(p, ND_INT, t->span); n->name = dup(p, t->text); n->aux = t->suffix ? dup(p, t->suffix) : NULL; return n; }
    if (t->kind == TK_FLOAT) { advance(p); HgNode *n = node(p, ND_FLOAT, t->span); n->name = dup(p, t->text); n->aux = t->suffix ? dup(p, t->suffix) : NULL; return n; }
    if (t->kind == TK_CHAR) { advance(p); HgNode *n = node(p, ND_CHAR, t->span); n->name = dup(p, t->text); return n; }
    if (t->kind == TK_STRING) { advance(p); return parse_string_node(p, t); }
    if (t->kind == TK_BYTES) { advance(p); HgNode *n = node(p, ND_BYTES, t->span); n->name = dup(p, t->text ? t->text : ""); return n; }
    if (is_kw(p, "true") || is_kw(p, "false")) {
        advance(p); HgNode *n = node(p, ND_BOOL, t->span); n->name = dup(p, t->text); return n;
    }
    if (eat_punct(p, "(")) {
        if (eat_punct(p, ")")) return node(p, ND_TUPLE_LIT, t->span);
        HgNode *first = parse_expr(p);
        if (eat_punct(p, ",")) {
            HgNode *n = node(p, ND_TUPLE_LIT, t->span);
            hg_node_add(n, first);
            while (!is_punct(p, ")")) {
                hg_node_add(n, parse_expr(p));
                if (!eat_punct(p, ",")) break;
            }
            expect_punct(p, ")");
            return n;
        }
        expect_punct(p, ")");
        return first;
    }
    if (eat_punct(p, "[")) {
        HgNode *n = node(p, ND_LIST_LIT, t->span);
        if (eat_punct(p, "]")) return n;
        hg_node_add(n, parse_expr(p));
        if (eat_punct(p, ";")) {
            n->aux = dup(p, "repeat");
            hg_node_add(n, parse_expr(p));
            expect_punct(p, "]");
            return n;
        }
        while (eat_punct(p, ",")) {
            if (is_punct(p, "]")) break;
            hg_node_add(n, parse_expr(p));
        }
        expect_punct(p, "]");
        return n;
    }
    if (is_punct(p, "{")) return parse_block(p);
    if (t->kind == TK_IDENT || is_kw(p, "self") || is_kw(p, "Self")) {
        char *path = parse_path_text(p);
        HgNode *n = node(p, ND_PATH, t->span);
        n->name = path;
        /* explicit generic args: Name<T>(...) / Pair<T> { ... } */
        if (scan_generic_args(p, true)) parse_type_args_into(p, n);
        else if (scan_old_generic_args(p)) parse_old_type_args_into(p, n);
        /* struct literal: Path { field: expr, ... } */
        if (is_punct(p, "{") && peekn(p, 1)->kind == TK_IDENT &&
            peekn(p, 2)->kind == TK_PUNCT && strcmp(peekn(p, 2)->text, ":") == 0) {
            if (p->no_struct_lit)
                hg_diag_add_fix(p->diags, "E0300", t->span, "给结构体字面量加括号",
                                "条件位置禁止裸结构体字面量（SPEC §3 要点 2）");
            advance(p); /* { */
            n->kind = ND_STRUCT_LIT;
            while (!is_punct(p, "}")) {
                HgNode *fi = node(p, ND_FIELD_INIT, cur(p)->span);
                fi->name = dup(p, advance(p)->text);
                expect_punct(p, ":");
                int save = p->no_struct_lit; p->no_struct_lit = 0;
                hg_node_add(fi, parse_expr(p));
                p->no_struct_lit = save;
                hg_node_add(n, fi);
                if (!eat_punct(p, ",")) break;
            }
            expect_punct(p, "}");
            return n;
        }
        return n;
    }
    hg_diag_add(p->diags, "E0300", t->span, "期望表达式，得到 '%s'", t->text);
    advance(p);
    return node(p, ND_INT, t->span);
}

static HgNode *parse_postfix(Parser *p) {
    HgNode *e = parse_primary(p);
    for (;;) {
        HgSpan span = cur(p)->span;
        if (eat_punct(p, "(")) {
            HgNode *n = node(p, ND_CALL, span);
            hg_node_add(n, e);
            if (!is_punct(p, ")")) {
                hg_node_add(n, parse_expr(p));
                while (eat_punct(p, ",")) {
                    if (is_punct(p, ")")) break;
                    hg_node_add(n, parse_expr(p));
                }
            }
            expect_punct(p, ")");
            e = n;
        } else if (eat_punct(p, "[")) {
            HgNode *n = node(p, ND_INDEX, span);
            hg_node_add(n, e);
            hg_node_add(n, parse_expr(p));
            expect_punct(p, "]");
            e = n;
        } else if (is_punct(p, ".") && (peekn(p, 1)->kind == TK_IDENT || peekn(p, 1)->kind == TK_INT)) {
            advance(p);
            HgNode *n = node(p, ND_FIELD_ACCESS, span);
            n->name = dup(p, advance(p)->text);
            hg_node_add(n, e);
            if (scan_generic_args(p, false)) parse_type_args_into(p, n);
            else if (scan_old_generic_args(p)) parse_old_type_args_into(p, n);
            e = n;
        } else if (eat_punct(p, "?")) {
            HgNode *n = node(p, ND_QUESTION, span);
            hg_node_add(n, e); e = n;
        } else if (is_kw(p, "as")) {
            advance(p);
            HgNode *n = node(p, ND_AS, span);
            hg_node_add(n, e);
            hg_node_add(n, parse_type(p));
            e = n;
        } else break;
    }
    return e;
}

static HgNode *parse_unary(Parser *p) {
    /* S8: prefix *p dereference (SPEC §11); checker requires unsafe */
    if (is_punct(p, "-") || is_punct(p, "!") || is_punct(p, "*")) {
        HgToken *t = advance(p);
        HgNode *n = node(p, ND_UNARY, t->span);
        n->name = dup(p, t->text);
        hg_node_add(n, parse_unary(p));
        return n;
    }
    return parse_postfix(p);
}

typedef struct { const char *op; int prec; } BinOp;
static const BinOp BINOPS[] = {
    {"||",1},{"&&",2},{"==",3},{"!=",3},{"<",3},{"<=",3},{">",3},{">=",3},
    {"..",3},{"..=",3},{"|",4},{"^",5},{"&",6},{"<<",7},{">>",7},
    {"+",8},{"-",8},{"*",9},{"/",9},{"%",9},{"===",3},{"!==",3},{NULL,0}
};
static HgNode *parse_binary(Parser *p, int min_prec) {
    HgNode *lhs = parse_unary(p);
    for (;;) {
        HgToken *t = cur(p);
        if (t->kind != TK_PUNCT) break;
        const BinOp *found = NULL;
        for (int i = 0; BINOPS[i].op; i++)
            if (strcmp(t->text, BINOPS[i].op) == 0) { found = &BINOPS[i]; break; }
        if (!found || found->prec < min_prec) break;
        advance(p);
        HgNode *rhs = parse_binary(p, found->prec + 1);
        HgNode *n = node(p, (strcmp(found->op, "..") == 0 || strcmp(found->op, "..=") == 0)
                             ? ND_RANGE : ND_BINARY, t->span);
        n->name = dup(p, found->op);
        hg_node_add(n, lhs); hg_node_add(n, rhs);
        lhs = n;
    }
    return lhs;
}

static HgNode *parse_expr(Parser *p) { return parse_binary(p, 1); }

static HgNode *parse_pattern(Parser *p) {
    HgToken *t = cur(p);
    HgNode *n = node(p, ND_PATTERN, t->span);
    if (is_punct(p, "(")) {
        advance(p); n->aux = dup(p, "tuple");
        hg_node_add(n, parse_pattern(p));
        while (eat_punct(p, ",")) {
            if (is_punct(p, ")")) break;
            hg_node_add(n, parse_pattern(p));
        }
        expect_punct(p, ")");
        return n;
    }
    if (t->kind == TK_INT || t->kind == TK_FLOAT || t->kind == TK_CHAR || t->kind == TK_STRING ||
        is_kw(p, "true") || is_kw(p, "false")) {
        advance(p);
        n->aux = dup(p, "literal"); n->name = dup(p, t->text ? t->text : "");
        if (is_punct(p, "..") || is_punct(p, "..=")) {
            n->aux = dup(p, advance(p)->text);
            HgNode *hi = node(p, ND_PATTERN, cur(p)->span);
            hi->aux = dup(p, "literal"); hi->name = dup(p, advance(p)->text);
            hg_node_add(n, hi);
        }
        return n;
    }
    if (is_punct(p, "-")) { /* negative literal pattern */
        advance(p);
        HgNode *inner = parse_pattern(p);
        inner->name = dup(p, inner->name ? inner->name : "");
        char buf[64]; snprintf(buf, sizeof buf, "-%s", inner->name);
        inner->name = hg_arena_strdup(p->arena, buf);
        return inner;
    }
    char *path = parse_path_text(p);
    n->name = path;
    if (eat_punct(p, "(")) {
        n->aux = dup(p, "variant");
        if (!is_punct(p, ")")) {
            hg_node_add(n, parse_pattern(p));
            while (eat_punct(p, ",")) hg_node_add(n, parse_pattern(p));
        }
        expect_punct(p, ")");
    } else if (is_punct(p, "{")) {
        advance(p);
        n->aux = dup(p, "struct");
        while (!is_punct(p, "}")) {
            if (eat_punct(p, "..")) {
                HgNode *rest = node(p, ND_PATTERN, cur(p)->span);
                rest->name = dup(p, "..");
                hg_node_add(n, rest);
            } else {
                HgNode *fp = node(p, ND_PATTERN, cur(p)->span);
                fp->aux = dup(p, "field");
                fp->name = dup(p, advance(p)->text);
                if (eat_punct(p, ":")) hg_node_add(fp, parse_pattern(p));
                hg_node_add(n, fp);
            }
            if (!eat_punct(p, ",")) break;
        }
        expect_punct(p, "}");
    } else if (strcmp(path, "_") == 0) {
        n->aux = dup(p, "wildcard");
    } else if (strchr(path, '.') || isupper((unsigned char)path[0])) {
        n->aux = dup(p, "variant");
    } else {
        n->aux = dup(p, "binding");
    }
    return n;
}

static bool is_assign_op(Parser *p) {
    static const char *ops[] = {"=","+=","-=","*=","/=","%=","&=","|=","^=","<<=",">>=",NULL};
    if (cur(p)->kind != TK_PUNCT) return false;
    for (int i = 0; ops[i]; i++) if (strcmp(cur(p)->text, ops[i]) == 0) return true;
    return false;
}

static HgNode *parse_stmt(Parser *p) {
    while (eat_punct(p, ";")) {}
    collect_doc(p); /* stray /// inside a body: not attached */
    HgSpan span = cur(p)->span;
    if (is_kw(p, "let") || is_kw(p, "var")) {
        bool is_var = is_kw(p, "var");
        advance(p);
        HgNode *n = node(p, ND_LET, span);
        if (is_var) n->flags |= HG_FLAG_VAR;
        hg_node_add(n, parse_pattern(p));
        if (eat_punct(p, ":")) hg_node_add(n, parse_type(p));
        expect_punct(p, "=");
        hg_node_add(n, parse_expr(p));
        eat_punct(p, ";");
        return n;
    }
    if (eat_kw(p, "defer")) {
        HgNode *n = node(p, ND_DEFER, span);
        hg_node_add(n, parse_expr(p));
        eat_punct(p, ";");
        return n;
    }
    HgNode *e = parse_expr(p);
    if (is_assign_op(p)) {
        HgNode *n = node(p, ND_ASSIGN, span);
        n->name = dup(p, advance(p)->text);
        hg_node_add(n, e);
        hg_node_add(n, parse_expr(p));
        eat_punct(p, ";");
        return n;
    }
    HgNode *n = node(p, ND_EXPR_STMT, span);
    hg_node_add(n, e);
    eat_punct(p, ";");
    return n;
}

static HgNode *parse_block(Parser *p) {
    HgNode *n = node(p, ND_BLOCK, cur(p)->span);
    expect_punct(p, "{");
    while (!is_punct(p, "}") && cur(p)->kind != TK_EOF) {
        HgNode *s = parse_stmt(p);
        if (s->kind == ND_EXPR_STMT && is_punct(p, "}")) s->flags |= HG_FLAG_TAIL;
        hg_node_add(n, s);
    }
    expect_punct(p, "}");
    return n;
}

HgNode *hg_parse(HgArena *arena, const char *file, const char *src, size_t len, HgDiags *diags) {
    HgTokens toks = hg_lex(arena, file, src, len, diags);
    Parser p = { .arena = arena, .diags = diags, .file = file,
                 .toks = (HgToken **)toks.toks.items, .len = toks.toks.len };
    HgNode *mod = node(&p, ND_MODULE, (HgSpan){ file, 1, 1, 1, 1 });
    mod->name = dup(&p, file);
    /* //! module doc (SPEC \u00a72.5): only before the first item */
    while (cur(&p)->kind == TK_MODDOC) {
        HgToken *t = advance(&p);
        if (!mod->doc) mod->doc = dup(&p, t->text ? t->text : "");
        else {
            char buf[8192];
            snprintf(buf, sizeof buf, "%s\n%s", mod->doc,
                     t->text ? t->text : "");
            mod->doc = hg_arena_strdup(arena, buf);
        }
    }
    while (cur(&p)->kind != TK_EOF) {
        if (cur(&p)->kind == TK_MODDOC) { advance(&p); continue; }
        size_t before = p.pos;
        hg_node_add(mod, parse_item(&p));
        if (p.pos == before) advance(&p); /* progress guarantee */
    }
    hg_vec_free(&toks.toks);
    return mod;
}
