#include "diag.h"
#include <stdarg.h>
#include <string.h>

void hg_diags_init(HgDiags *d, HgArena *arena, const char *source) {
    memset(d, 0, sizeof *d); d->arena = arena; d->source = source;
}
static char *vfmt(HgArena *a, const char *fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof buf, fmt, ap);
    return hg_arena_strdup(a, buf);
}
static HgDiag *diag_new(HgDiags *d, const char *code, HgSpan span) {
    HgDiag *g = hg_arena_alloc(d->arena, sizeof *g);
    snprintf(g->code, sizeof g->code, "%s", code);
    g->span = span;
    g->severity = code[0] == 'W' ? 1 : 0;
    if (g->severity == 0) d->error_count++;
    hg_vec_push(&d->diags, g);
    return g;
}
void hg_diag_add(HgDiags *d, const char *code, HgSpan span, const char *fmt, ...) {
    HgDiag *g = diag_new(d, code, span);
    va_list ap; va_start(ap, fmt); g->message = vfmt(d->arena, fmt, ap); va_end(ap);
}
void hg_diag_add_fix(HgDiags *d, const char *code, HgSpan span, const char *fix, const char *fmt, ...) {
    HgDiag *g = diag_new(d, code, span);
    va_list ap; va_start(ap, fmt); g->message = vfmt(d->arena, fmt, ap); va_end(ap);
    g->fix = fix ? hg_arena_strdup(d->arena, fix) : NULL;
}
void hg_diag_autofix(HgDiags *d, const char *kind, int tier, HgSpan span, const char *fmt, ...) {
    HgDiag *g = diag_new(d, "A0000", span);
    g->severity = 2; d->error_count--;
    g->autofix_kind = hg_arena_strdup(d->arena, kind);
    g->autofix_tier = tier;
    va_list ap; va_start(ap, fmt); g->message = vfmt(d->arena, fmt, ap); va_end(ap);
}
void hg_diag_autofix_rule(HgDiags *d, const char *rule, const char *kind, int tier,
                          HgSpan span, const char *fmt, ...) {
    HgDiag *g = diag_new(d, rule, span);
    g->severity = 2; d->error_count--;
    g->autofix_kind = hg_arena_strdup(d->arena, kind);
    g->autofix_tier = tier;
    snprintf(g->autofix_rule, sizeof g->autofix_rule, "%s", rule);
    va_list ap; va_start(ap, fmt); g->message = vfmt(d->arena, fmt, ap); va_end(ap);
}
int hg_diags_autofix_count(HgDiags *d, int tier) {
    int n = 0;
    for (size_t i = 0; i < d->diags.len; i++) {
        HgDiag *g = d->diags.items[i];
        if (g->severity == 2 && (tier == 0 || g->autofix_tier == tier)) n++;
    }
    return n;
}
bool hg_diags_has_errors(HgDiags *d) { return d->error_count > 0; }
const char *hg_diags_first_error_code(HgDiags *d) {
    for (size_t i = 0; i < d->diags.len; i++) {
        HgDiag *g = d->diags.items[i];
        if (g->severity == 0) return g->code;
    }
    return NULL;
}
static const char *sev_name(int s) { return s == 0 ? "error" : s == 1 ? "warning" : "autofix"; }

static void print_one_human(HgDiags *d, HgDiag *g, FILE *out) {
    if (g->severity == 2)
        fprintf(out, "autofix[%s] %s tier%d: %s\n", g->autofix_rule,
                g->autofix_kind, g->autofix_tier, g->message);
    else
        fprintf(out, "%s[%s]: %s\n", sev_name(g->severity), g->code, g->message);
    if (g->span.file)
        fprintf(out, "  --> %s:%d:%d\n", g->span.file, g->span.line, g->span.col);
    /* snippet only when the span belongs to the main source file */
    if (d->source && g->span.line > 0 && g->span.file &&
        (!d->main_file || strcmp(d->main_file, g->span.file) == 0)) {
        const char *p = d->source;
        for (int ln = 1; ln < g->span.line && *p; p++) if (*p == '\n') ln++;
        const char *e = strchr(p, '\n');
        fprintf(out, "   | %.*s\n", e ? (int)(e - p) : (int)strlen(p), p);
        fprintf(out, "   | %*s^\n", g->span.col > 0 ? g->span.col - 1 : 0, "");
    }
    if (g->fix) fprintf(out, "  修复建议: %s\n", g->fix);
}
void hg_diags_print_human(HgDiags *d, FILE *out) {
    for (size_t i = 0; i < d->diags.len; i++)
        print_one_human(d, d->diags.items[i], out);
}
static void json_escape(FILE *out, const char *s) {
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"') fputs("\\\"", out);
        else if (c == '\\') fputs("\\\\", out);
        else if (c == '\n') fputs("\\n", out);
        else if (c == '\r') fputs("\\r", out);
        else if (c == '\t') fputs("\\t", out);
        else if (c < 0x20) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
}
static void print_one_json(HgDiags *d, HgDiag *g, FILE *out) {
    (void)d;
    {
        fprintf(out, "{\"code\":\"%s\",\"severity\":\"%s\",\"message\":\"",
                g->code, sev_name(g->severity));
        json_escape(out, g->message);
        fprintf(out, "\",\"span\":{\"file\":\"");
        json_escape(out, g->span.file ? g->span.file : "");
        fprintf(out, "\",\"start\":{\"line\":%d,\"col\":%d},\"end\":{\"line\":%d,\"col\":%d}},"
                     "\"labels\":[],\"fixes\":[",
                g->span.line, g->span.col,
                g->span.end_line ? g->span.end_line : g->span.line,
                g->span.end_col ? g->span.end_col : g->span.col);
        if (g->fix) {
            fputs("{\"title\":\"", out); json_escape(out, g->fix);
            fputs("\",\"edits\":[]}", out);
        }
        fputs("],\"autofix\":", out);
        if (g->autofix_kind) {
            fprintf(out, "{\"rule\":\"%s\",\"kind\":\"%s\",\"tier\":%d,\"reason\":\"",
                    g->autofix_rule, g->autofix_kind, g->autofix_tier);
            json_escape(out, g->message);
            fputs("\"}", out);
        } else fputs("null", out);
        fputs("}\n", out);
    }
}
void hg_diags_print_json(HgDiags *d, FILE *out) {
    for (size_t i = 0; i < d->diags.len; i++)
        print_one_json(d, d->diags.items[i], out);
}
void hg_diags_print_range(HgDiags *d, size_t from, bool json, bool report_autofix, FILE *out) {
    for (size_t i = from; i < d->diags.len; i++) {
        HgDiag *g = d->diags.items[i];
        if (g->severity == 2 && !report_autofix) continue;
        if (json) print_one_json(d, g, out);
        else print_one_human(d, g, out);
    }
}
