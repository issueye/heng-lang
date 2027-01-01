#define _POSIX_C_SOURCE 200809L
#include "heng_rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif
#include "hg_os.h"

/* ---------------- panic / unwinding ---------------- */
static _Thread_local HgPanicFrame *g_panic_top;
static _Thread_local char g_panic_msg[512];
static _Thread_local char g_panic_file[256];
static _Thread_local int g_panic_line, g_panic_col;
static _Thread_local bool g_panic_active;

static void panic_store(const char *file, int line, int col, const char *msg) {
    if (g_panic_active) return; /* keep the original panic during unwinding */
    g_panic_active = true;
    snprintf(g_panic_msg, sizeof g_panic_msg, "%s", msg ? msg : "panic");
    snprintf(g_panic_file, sizeof g_panic_file, "%s", file ? file : "<unknown>");
    g_panic_line = line;
    g_panic_col = col;
}
static void panic_finish(void) {
    fprintf(stderr, "panic: %s\n  --> %s:%d:%d\n",
            g_panic_msg, g_panic_file, g_panic_line, g_panic_col);
    exit(101);
}
void hg_panic_push(HgPanicFrame *frame) {
    frame->prev = g_panic_top;
    g_panic_top = frame;
}
void hg_panic_pop(HgPanicFrame *frame) {
    if (g_panic_top == frame) g_panic_top = frame->prev;
}
void hg_panic_rethrow(void) {
    if (g_panic_top) longjmp(g_panic_top->buf, 1);
    panic_finish();
}
void hg_panic_at(const char *file, int line, int col, const char *msg) {
    panic_store(file, line, col, msg);
    if (g_panic_top) longjmp(g_panic_top->buf, 1);
    panic_finish();
}
void hg_panic_msg_at(const char *file, int line, int col, HgString msg) {
    char buf[512];
    size_t n = msg.len < sizeof buf - 1 ? msg.len : sizeof buf - 1;
    if (msg.data) memcpy(buf, msg.data, n);
    buf[n] = 0;
    hg_string_drop(msg);
    hg_panic_at(file, line, col, buf);
}
void hg_panic(const char *msg) { hg_panic_at("<runtime>", 0, 0, msg); }
bool hg_panic_capture(HgPanicInfo *out) {
    if (!g_panic_active) return false;
    if (out) {
        snprintf(out->msg, sizeof out->msg, "%s", g_panic_msg);
        snprintf(out->file, sizeof out->file, "%s", g_panic_file);
        out->line = g_panic_line; out->col = g_panic_col;
    }
    g_panic_active = false;
    return true;
}
void hg_panic_raise_info(const HgPanicInfo *info) {
    hg_panic_at(info->file, info->line, info->col, info->msg);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) hg_panic("out of memory");
    return p;
}
static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) hg_panic("out of memory");
    return q;
}

/* ---------------- String / Bytes COW ---------------- */
static HgStrBuf *strbuf_new(size_t cap) {
    HgStrBuf *b = xmalloc(sizeof *b + cap + 1);
    atomic_init(&b->rc, 1);
    b->len = 0;
    b->cap = cap;
    b->data[0] = 0;
    return b;
}
static HgString string_wrap(HgStrBuf *b) {
    HgString s = { b ? b->data : (char *)"", b ? b->len : 0, b };
    return s;
}
HgString hg_string_new(void) { return string_wrap(NULL); }
HgString hg_string_from_parts(const char *data, size_t len) {
    if (len == 0) return string_wrap(NULL);
    HgStrBuf *b = strbuf_new(len);
    memcpy(b->data, data, len);
    b->len = len;
    b->data[len] = 0;
    return string_wrap(b);
}
HgString hg_string_from_cstr(const char *s) { return hg_string_from_parts(s, strlen(s)); }
HgString hg_string_clone(HgString s) {
    if (s.buf) atomic_fetch_add_explicit(&s.buf->rc, 1, memory_order_seq_cst);
    return string_wrap(s.buf);
}
void hg_string_drop(HgString s) {
    if (s.buf && atomic_fetch_sub_explicit(&s.buf->rc, 1, memory_order_seq_cst) == 1) free(s.buf);
}
void hg_string_ensure_unique(HgString *s) {
    if (!s->buf) {
        s->buf = strbuf_new(16);
        *s = string_wrap(s->buf);
        return;
    }
    if (atomic_load_explicit(&s->buf->rc, memory_order_seq_cst) > 1) {
        HgStrBuf *b = strbuf_new(s->buf->len > 16 ? s->buf->len : 16);
        memcpy(b->data, s->buf->data, s->buf->len);
        b->len = s->buf->len;
        b->data[b->len] = 0;
        atomic_fetch_sub_explicit(&s->buf->rc, 1, memory_order_seq_cst);
        s->buf = b;
    }
    *s = string_wrap(s->buf);
}
static void string_reserve(HgString *s, size_t extra) {
    hg_string_ensure_unique(s);
    size_t need = s->buf->len + extra;
    if (need > s->buf->cap) {
        size_t cap = s->buf->cap ? s->buf->cap : 16;
        while (cap < need) cap *= 2;
        s->buf = xrealloc(s->buf, sizeof *s->buf + cap + 1);
        s->buf->cap = cap;
    }
    *s = string_wrap(s->buf);
}
void hg_string_push_str(HgString *s, HgString other) {
    if (other.len == 0) { hg_string_ensure_unique(s); return; }
    /* other may alias *s: snapshot length/data before reserve reallocates */
    size_t olen = other.len;
    bool alias = other.buf && other.buf == s->buf;
    string_reserve(s, olen);
    const char *src = alias ? s->buf->data : other.data;
    memcpy(s->buf->data + s->buf->len, src, olen);
    s->buf->len += olen;
    s->buf->data[s->buf->len] = 0;
    *s = string_wrap(s->buf);
}
void hg_string_push_char(HgString *s, int32_t cp) {
    char buf[8];
    HgString tmp = hg_string_from_char(cp);
    size_t n = tmp.len;
    memcpy(buf, tmp.data, n);
    hg_string_drop(tmp);
    string_reserve(s, n);
    memcpy(s->buf->data + s->buf->len, buf, n);
    s->buf->len += n;
    s->buf->data[s->buf->len] = 0;
    *s = string_wrap(s->buf);
}
void hg_string_clear(HgString *s) {
    hg_string_ensure_unique(s);
    s->buf->len = 0;
    s->buf->data[0] = 0;
    *s = string_wrap(s->buf);
}
HgString hg_string_concat(HgString a, HgString b) {
    if (a.len == 0) return hg_string_clone(b);
    if (b.len == 0) return hg_string_clone(a);
    HgStrBuf *buf = strbuf_new(a.len + b.len);
    memcpy(buf->data, a.data, a.len);
    memcpy(buf->data + a.len, b.data, b.len);
    buf->len = a.len + b.len;
    buf->data[buf->len] = 0;
    return string_wrap(buf);
}
HgString hg_string_concat2(HgString a, HgString b, bool drop_a, bool drop_b) {
    HgString s = hg_string_concat(a, b);
    if (drop_a) hg_string_drop(a);
    if (drop_b) hg_string_drop(b);
    return s;
}
HgString hg_string_slice(HgString s, size_t start, size_t end,
                         const char *file, int line, int col) {
    if (start > end || end > s.len)
        hg_panic_at(file, line, col, "slice out of bounds");
    return hg_string_from_parts(s.data + start, end - start);
}
size_t hg_string_len(HgString s) { return s.len; }
bool hg_string_is_empty(HgString s) { return s.len == 0; }
bool hg_string_eq(HgString a, HgString b) {
    return a.len == b.len && (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);
}
bool hg_string_eq_cstr(HgString a, const char *b) {
    size_t bl = strlen(b);
    return a.len == bl && (bl == 0 || memcmp(a.data, b, bl) == 0);
}
bool hg_string_contains(HgString s, HgString needle) {
    if (needle.len == 0) return true;
    if (needle.len > s.len) return false;
    for (size_t i = 0; i + needle.len <= s.len; i++)
        if (memcmp(s.data + i, needle.data, needle.len) == 0) return true;
    return false;
}
bool hg_parse_f64(HgString s, double *out) {
    if (s.len == 0) return false;
    char *end = NULL;
    double v = strtod(s.data, &end);
    if (end != s.data + s.len) return false;
    *out = v;
    return true;
}
int32_t hg_utf8_decode(const char *data, size_t len, size_t *advance) {
    if (len == 0) { *advance = 0; return -1; }
    const unsigned char *p = (const unsigned char *)data;
    if (p[0] < 0x80) { *advance = 1; return p[0]; }
    int n; uint32_t cp;
    if ((p[0] & 0xE0) == 0xC0) { n = 2; cp = p[0] & 0x1F; }
    else if ((p[0] & 0xF0) == 0xE0) { n = 3; cp = p[0] & 0x0F; }
    else if ((p[0] & 0xF8) == 0xF0) { n = 4; cp = p[0] & 0x07; }
    else { *advance = 1; return 0xFFFD; }
    if ((size_t)n > len) { *advance = len; return 0xFFFD; }
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) { *advance = 1; return 0xFFFD; }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *advance = (size_t)n;
    return (int32_t)cp;
}

/* ---- char classification + Chars.collect (S8, SPEC §12.3) ---- */
bool hg_char_is_digit(int32_t cp) { return cp >= '0' && cp <= '9'; }
bool hg_char_is_alphabetic(int32_t cp) {
    /* Unicode letter ranges for major scripts (not a full UCD table):
       combining marks, punctuation blocks and unassigned planes are false.
       Full UCD fidelity is a std-data task for stage1; S8 needs lexer
       identifier classification (ASCII + CJK + common scripts). */
    static const struct { int32_t lo, hi; } ranges[] = {
        {'A','Z'}, {'a','z'},
        {0x00AA,0x00AA}, {0x00B5,0x00B5}, {0x00BA,0x00BA},
        {0x00C0,0x00D6}, {0x00D8,0x00F6}, {0x00F8,0x02FF}, /* Latin-1 + Ext-A/B */
        {0x0370,0x0377}, {0x037A,0x037D}, {0x0386,0x0386},
        {0x0388,0x038A}, {0x038C,0x038C}, {0x038E,0x03A1},
        {0x03A3,0x03F5}, {0x03F7,0x0481}, {0x048A,0x052F}, /* Greek + Cyrillic */
        {0x0531,0x0556}, {0x0561,0x0587}, /* Armenian */
        {0x05D0,0x05EA}, {0x05F0,0x05F2}, /* Hebrew */
        {0x0620,0x064A}, {0x066E,0x06D3}, {0x06D5,0x06DC},
        {0x06E5,0x06E6}, {0x06EE,0x06FC}, {0x06FF,0x06FF}, /* Arabic */
        {0x0710,0x074A}, {0x074D,0x07B1}, {0x07C0,0x07EA},
        {0x0800,0x0828}, {0x0840,0x0858}, {0x08A0,0x08B4},
        {0x0904,0x0939}, {0x093D,0x093D}, {0x0958,0x0961},
        {0x0971,0x0980}, {0x0985,0x098C}, {0x098F,0x0990},
        {0x0993,0x09A8}, {0x09AA,0x09B0}, {0x09B2,0x09B2},
        {0x09B6,0x09B9}, {0x09DC,0x09DD}, {0x09DF,0x09E1},
        {0x0A05,0x0A0A}, {0x0A0F,0x0A10}, {0x0A13,0x0A28},
        {0x0A2A,0x0A30}, {0x0A32,0x0A33}, {0x0A35,0x0A36},
        {0x0A38,0x0A39}, {0x0A59,0x0A5C}, {0x0A72,0x0A74},
        {0x0A85,0x0A8D}, {0x0A8F,0x0A91}, {0x0A93,0x0AA8},
        {0x0AAA,0x0AB0}, {0x0AB2,0x0AB3}, {0x0AB5,0x0AB9},
        {0x0B05,0x0B0C}, {0x0B0F,0x0B10}, {0x0B13,0x0B28},
        {0x0B2A,0x0B30}, {0x0B32,0x0B33}, {0x0B35,0x0B39},
        {0x0B5C,0x0B5D}, {0x0B5F,0x0B61},
        {0x0B85,0x0B8A}, {0x0B8E,0x0B90}, {0x0B92,0x0B95},
        {0x0B99,0x0B9A}, {0x0B9C,0x0B9C}, {0x0B9E,0x0B9F},
        {0x0BA3,0x0BA4}, {0x0BA8,0x0BAA}, {0x0BAE,0x0BB9},
        {0x0C05,0x0C0C}, {0x0C0E,0x0C10}, {0x0C12,0x0C28},
        {0x0C2A,0x0C33}, {0x0C35,0x0C39}, {0x0C60,0x0C61},
        {0x0C85,0x0C8C}, {0x0C8E,0x0C90}, {0x0C92,0x0CA8},
        {0x0CAA,0x0CB3}, {0x0CB5,0x0CB9}, {0x0CE0,0x0CE1},
        {0x0D05,0x0D0C}, {0x0D0E,0x0D10}, {0x0D12,0x0D3A},
        {0x0D60,0x0D61}, {0x0E01,0x0E30}, {0x0E32,0x0E33},
        {0x0E40,0x0E46}, {0x0E81,0x0E82}, {0x0E84,0x0E84},
        {0x0E87,0x0E88}, {0x0E8A,0x0E8A}, {0x0E8D,0x0E8D},
        {0x0E94,0x0E97}, {0x0E99,0x0E9F}, {0x0EA1,0x0EA3},
        {0x0EA5,0x0EA5}, {0x0EA7,0x0EA7}, {0x0EAA,0x0EAB},
        {0x0EAD,0x0EB0}, {0x0EB2,0x0EB3}, {0x0EBD,0x0EBD},
        {0x0EC0,0x0EC4}, {0x0EC6,0x0EC6},
        {0x0F40,0x0F47}, {0x0F49,0x0F6C}, {0x0F88,0x0F8C},
        {0x1000,0x102A}, {0x103F,0x103F}, {0x1050,0x1055},
        {0x105A,0x105D}, {0x1061,0x1061}, {0x1065,0x1066},
        {0x106E,0x1070}, {0x1075,0x1081}, {0x108E,0x108E},
        {0x10A0,0x10C5}, {0x10C7,0x10C7}, {0x10CD,0x10CD},
        {0x10D0,0x10FA}, {0x10FC,0x10FF}, /* Georgian */
        {0x1100,0x11FF}, /* Hangul Jamo */
        {0x1200,0x137F}, {0x1380,0x139F}, {0x13A0,0x13FF},
        {0x1400,0x167F}, {0x1681,0x169A}, {0x16A0,0x16FF},
        {0x1700,0x171F}, {0x1720,0x173F}, {0x1740,0x175F},
        {0x1760,0x177F}, {0x1780,0x17B3}, {0x1820,0x18AA},
        {0x18B0,0x18FF}, {0x1900,0x194F}, {0x1950,0x197F},
        {0x1980,0x19DF}, {0x1A00,0x1A1F}, {0x1B00,0x1B7F},
        {0x1B80,0x1BBF}, {0x1BC0,0x1BFF}, {0x1C00,0x1C4F},
        {0x1C5A,0x1C7F},
        {0x2C00,0x2C5F}, {0x2C60,0x2C7F}, {0x2C80,0x2CFF},
        {0x2D00,0x2D2F}, {0x2D30,0x2D7F}, {0x2D80,0x2DDF},
        {0x3005,0x3007}, {0x3021,0x3029}, {0x3031,0x3035},
        {0x3038,0x303C}, {0x3041,0x3096}, {0x309D,0x309F},
        {0x30A1,0x30FA}, {0x30FC,0x30FF}, {0x3105,0x312F},
        {0x3131,0x318E}, {0x31A0,0x31BF}, {0x31F0,0x31FF},
        {0x3400,0x4DBF}, {0x4E00,0x9FFF}, {0xA000,0xA48F},
        {0xA4D0,0xA4FF}, {0xA500,0xA62F}, {0xA640,0xA69F},
        {0xA6A0,0xA6FF}, {0xA717,0xA71F}, {0xA788,0xA788},
        {0xA7AA,0xA7FF}, {0xA800,0xA82F}, {0xA840,0xA87F},
        {0xA880,0xA8DF}, {0xA8F2,0xA8FF}, {0xA900,0xA92F},
        {0xA930,0xA95F}, {0xA960,0xA97F}, {0xA980,0xA9DF},
        {0xA9E0,0xA9FF}, {0xAA00,0xAA5F}, {0xAA60,0xAA7F},
        {0xAA80,0xAADF}, {0xAAE0,0xAAFF}, {0xAB00,0xAB2F},
        {0xABC0,0xABFF}, {0xAC00,0xD7A3}, {0xF900,0xFAFF},
        {0xFB00,0xFB4F}, {0xFB50,0xFBC1}, {0xFBD3,0xFD3F},
        {0xFD50,0xFD8F}, {0xFD92,0xFDC7}, {0xFDF0,0xFDFB},
        {0xFE70,0xFE74}, {0xFE76,0xFEFC},
        {0xFF21,0xFF3A}, {0xFF41,0xFF5A}, {0xFF66,0xFFDC},
        {0x10000,0x100FA}, {0x10280,0x102FF}, {0x10300,0x1034F},
        {0x10380,0x103FF}, {0x10400,0x104AF}, {0x104B0,0x104FF},
        {0x10500,0x1056F}, {0x10600,0x1077F}, {0x10800,0x108FF},
        {0x10900,0x1091F}, {0x10920,0x1093F}, {0x10980,0x109FF},
        {0x10A00,0x10AFF}, {0x10B00,0x10B7F}, {0x10B80,0x10B9F},
        {0x10C00,0x10C4F}, {0x10C80,0x10CFF}, {0x10D00,0x10D8F},
        {0x10E80,0x10EBF}, {0x10F00,0x10F2F}, {0x10F30,0x10F6F},
        {0x10F70,0x10F8F}, {0x11000,0x1107F}, {0x11080,0x110CF},
        {0x110D0,0x110FF}, {0x11100,0x1114F}, {0x11150,0x1117F},
        {0x11180,0x111DF}, {0x11200,0x1124F}, {0x11280,0x112AF},
        {0x112B0,0x112FF}, {0x11300,0x1137F}, {0x11400,0x1147F},
        {0x11480,0x114DF}, {0x11580,0x115FF}, {0x11600,0x1165F},
        {0x11680,0x116CF}, {0x11700,0x1174F}, {0x11800,0x1184F},
        {0x118A0,0x118FF}, {0x11900,0x1195F}, {0x119A0,0x119FF},
        {0x11A00,0x11A4F}, {0x11A50,0x11AAF}, {0x11AB0,0x11ABF},
        {0x11AC0,0x11AFF}, {0x11B00,0x11B5F}, {0x11C00,0x11C6F},
        {0x11C70,0x11CBF}, {0x11D00,0x11D5F}, {0x11D60,0x11DAF},
        {0x11EE0,0x11EFF}, {0x11F00,0x11F5F},
        {0x12000,0x1247F}, {0x12480,0x1254F}, {0x12FF0,0x12FFF},
        {0x13000,0x1342F}, {0x13430,0x1345F}, {0x14400,0x1467F},
        {0x16800,0x16A3F}, {0x16A40,0x16A6F}, {0x16A70,0x16ACF},
        {0x16AD0,0x16AFF}, {0x16B00,0x16B8F}, {0x16E40,0x16E9F},
        {0x16F00,0x16F9F}, {0x16FE0,0x16FE4},
        {0x17000,0x187FF}, {0x18800,0x18D1F},
        {0x1AFF0,0x1AFFF}, {0x1B000,0x1B0FF}, {0x1B100,0x1B12F},
        {0x1B150,0x1B16F}, {0x1B170,0x1B2FF}, {0x1BC00,0x1BC9F},
        {0x1D400,0x1D7CB}, {0x1E030,0x1E08F}, {0x1E100,0x1E14F},
        {0x1E2C0,0x1E2FF}, {0x1E4D0,0x1E4FF}, {0x1E7E0,0x1E7FF},
        {0x1E800,0x1E8DF}, {0x1E900,0x1E95F}, {0x1EE00,0x1EEFF},
        {0x20000,0x2A6DF}, {0x2A700,0x2B73F}, {0x2B740,0x2B81F},
        {0x2B820,0x2CEAF}, {0x2CEB0,0x2EBEF}, {0x2F800,0x2FA1F},
        {0x30000,0x3134F},
    };
    size_t lo = 0, hi = sizeof ranges / sizeof ranges[0];
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < ranges[mid].lo) hi = mid;
        else if (cp > ranges[mid].hi) lo = mid + 1;
        else return true;
    }
    return false;
}
int64_t hg_char_to_digit_at(int32_t cp, const char *file, int line, int col) {
    if (!hg_char_is_digit(cp))
        hg_panic_at(file, line, col, "to_digit on non-digit char");
    return cp - '0';
}

/* formatting */
static HgString format_int(const char *fmt, bool is_signed, int64_t sv, uint64_t uv) {
    char buf[160];
    if (fmt && strcmp(fmt, "x") == 0) {
        snprintf(buf, sizeof buf, "%llx", (unsigned long long)uv);
    } else if (fmt && fmt[0] == '0' && fmt[1]) {
        int width = atoi(fmt + 1);
        if (is_signed) snprintf(buf, sizeof buf, "%0*lld", width, (long long)sv);
        else snprintf(buf, sizeof buf, "%0*llu", width, (unsigned long long)uv);
    } else if (fmt && (fmt[0] == '>' || fmt[0] == '<')) {
        int width = atoi(fmt + 1);
        char num[64];
        if (is_signed) snprintf(num, sizeof num, "%lld", (long long)sv);
        else snprintf(num, sizeof num, "%llu", (unsigned long long)uv);
        if (fmt[0] == '>') snprintf(buf, sizeof buf, "%*s", width, num);
        else snprintf(buf, sizeof buf, "%-*s", width, num);
    } else if (is_signed) snprintf(buf, sizeof buf, "%lld", (long long)sv);
    else snprintf(buf, sizeof buf, "%llu", (unsigned long long)uv);
    return hg_string_from_cstr(buf);
}
HgString hg_string_from_i64(int64_t v) { return format_int(NULL, true, v, (uint64_t)v); }
HgString hg_string_from_i64_fmt(int64_t v, const char *fmt) { return format_int(fmt, true, v, (uint64_t)v); }
HgString hg_string_from_u64(uint64_t v) { return format_int(NULL, false, 0, v); }
HgString hg_string_from_u64_fmt(uint64_t v, const char *fmt) { return format_int(fmt, false, 0, v); }
HgString hg_string_from_f64(double v, const char *fmt) {
    char buf[192];
    if (fmt && fmt[0] == '.') {
        snprintf(buf, sizeof buf, "%.*f", atoi(fmt + 1), v);
    } else if (fmt && fmt[0] == '>') {
        char num[128]; snprintf(num, sizeof num, "%g", v);
        snprintf(buf, sizeof buf, "%*s", atoi(fmt + 1), num);
    } else if (fmt && fmt[0] == '<') {
        char num[128]; snprintf(num, sizeof num, "%g", v);
        snprintf(buf, sizeof buf, "%-*s", atoi(fmt + 1), num);
    } else if (fmt && fmt[0] == '0' && fmt[1]) {
        snprintf(buf, sizeof buf, "%0*g", atoi(fmt + 1), v);
    } else if (fmt && strcmp(fmt, "x") == 0) {
        snprintf(buf, sizeof buf, "%llx", (unsigned long long)v);
    } else {
        snprintf(buf, sizeof buf, "%g", v);
        if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'n') && !strchr(buf, 'i'))
            strncat(buf, ".0", sizeof buf - strlen(buf) - 1);
    }
    return hg_string_from_cstr(buf);
}
HgString hg_string_from_bool(bool v) { return hg_string_from_cstr(v ? "true" : "false"); }
HgString hg_string_from_char(int32_t cp) {
    char buf[8]; int n = 0;
    unsigned c = (unsigned)cp;
    if (c < 0x80) buf[n++] = (char)c;
    else if (c < 0x800) { buf[n++] = (char)(0xC0 | (c >> 6)); buf[n++] = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { buf[n++] = (char)(0xE0 | (c >> 12)); buf[n++] = (char)(0x80 | ((c >> 6) & 63)); buf[n++] = (char)(0x80 | (c & 63)); }
    else { buf[n++] = (char)(0xF0 | (c >> 18)); buf[n++] = (char)(0x80 | ((c >> 12) & 63)); buf[n++] = (char)(0x80 | ((c >> 6) & 63)); buf[n++] = (char)(0x80 | (c & 63)); }
    return hg_string_from_parts(buf, (size_t)n);
}
HgString hg_string_pad(HgString s, const char *fmt) {
    if (!fmt || (fmt[0] != '>' && fmt[0] != '<')) return s;
    int width = atoi(fmt + 1);
    if (width <= 0 || (size_t)width <= s.len) return s;
    size_t pad = (size_t)width - s.len;
    HgStrBuf *b = strbuf_new((size_t)width);
    if (fmt[0] == '>') {
        memset(b->data, ' ', pad);
        memcpy(b->data + pad, s.data, s.len);
    } else {
        memcpy(b->data, s.data, s.len);
        memset(b->data + s.len, ' ', pad);
    }
    b->len = (size_t)width;
    b->data[b->len] = 0;
    hg_string_drop(s);
    return string_wrap(b);
}
HgString hg_string_debug(HgString s) {
    HgString out = hg_string_from_cstr("\"");
    for (size_t i = 0; i < s.len; i++) {
        char c = s.data[i];
        const char *esc = c == '"' ? "\\\"" : c == '\\' ? "\\\\" :
                          c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : NULL;
        if (esc) hg_string_push_str(&out, (HgString){ (char *)esc, strlen(esc), NULL });
        else hg_string_push_str(&out, (HgString){ &c, 1, NULL });
    }
    hg_string_push_str(&out, (HgString){ (char *)"\"", 1, NULL });
    return out;
}

/* ---------------- List COW ---------------- */
static HgList list_wrap(HgListBuf *b) {
    HgList l = { b ? b->items : NULL, b ? b->len : 0, b ? b->cap : 0, b };
    return l;
}
static HgListBuf *listbuf_new(size_t cap, size_t elem_size, HgCloneFn clone, HgDropFn drop) {
    HgListBuf *b = xmalloc(sizeof *b);
    atomic_init(&b->rc, 1); b->len = 0; b->cap = cap;
    b->elem_size = elem_size; b->clone_elem = clone; b->drop_elem = drop;
    b->items = cap ? xmalloc(cap * sizeof(void *)) : NULL;
    return b;
}
HgList hg_list_new(void) { return list_wrap(NULL); }
HgList hg_list_new_typed(size_t elem_size, HgCloneFn clone, HgDropFn drop) {
    return list_wrap(listbuf_new(0, elem_size, clone, drop));
}
HgList hg_list_clone(HgList l) {
    if (l.buf) atomic_fetch_add_explicit(&l.buf->rc, 1, memory_order_seq_cst);
    return list_wrap(l.buf);
}
static void listbuf_free(HgListBuf *b) {
    for (size_t i = 0; i < b->len; i++) {
        if (b->drop_elem) b->drop_elem(b->items[i]);
        free(b->items[i]);
    }
    free(b->items);
    free(b);
}
void hg_list_drop(HgList l) {
    if (l.buf && atomic_fetch_sub_explicit(&l.buf->rc, 1, memory_order_seq_cst) == 1) listbuf_free(l.buf);
}
void hg_list_ensure_unique(HgList *l) {
    if (!l->buf) {
        l->buf = listbuf_new(0, 0, NULL, NULL);
        *l = list_wrap(l->buf);
        return;
    }
    if (atomic_load_explicit(&l->buf->rc, memory_order_seq_cst) > 1) {
        HgListBuf *old = l->buf;
        HgListBuf *b = listbuf_new(old->cap, old->elem_size, old->clone_elem, old->drop_elem);
        b->len = old->len;
        for (size_t i = 0; i < old->len; i++) {
            b->items[i] = xmalloc(old->elem_size ? old->elem_size : 1);
            memcpy(b->items[i], old->items[i], old->elem_size);
            if (b->clone_elem) b->clone_elem(b->items[i]);
        }
        atomic_fetch_sub_explicit(&old->rc, 1, memory_order_seq_cst);
        l->buf = b;
    }
    *l = list_wrap(l->buf);
}
void hg_list_push_copy(HgList *list, const void *elem, size_t elem_size) {
    if (!list->buf) {
        list->buf = listbuf_new(8, elem_size, NULL, NULL);
        *list = list_wrap(list->buf);
    } else {
        hg_list_ensure_unique(list);
        if (list->buf->elem_size == 0) list->buf->elem_size = elem_size;
    }
    HgListBuf *b = list->buf;
    if (b->len == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8;
        b->items = xrealloc(b->items, b->cap * sizeof(void *));
    }
    void *copy = xmalloc(elem_size ? elem_size : 1);
    memcpy(copy, elem, elem_size);
    b->items[b->len++] = copy;
    *list = list_wrap(b);
}
void *hg_list_get_at(HgList list, size_t i, const char *file, int line, int col) {
    if (i >= list.len) hg_panic_at(file, line, col, "index out of bounds");
    return list.items[i];
}
void *hg_list_get(HgList list, size_t i) { return hg_list_get_at(list, i, "<runtime>", 0, 0); }
void *hg_list_get_opt(HgList list, size_t i) {
    return i < list.len ? list.items[i] : NULL;
}
size_t hg_list_len(HgList list) { return list.len; }
void hg_list_remove_at(HgList *l, size_t i) {
    hg_list_ensure_unique(l);
    HgListBuf *b = l->buf;
    if (!b || i >= b->len) return;
    free(b->items[i]);
    memmove(&b->items[i], &b->items[i + 1], (b->len - i - 1) * sizeof(void *));
    b->len--;
    *l = list_wrap(b);
}
bool hg_list_is_empty(HgList list) { return list.len == 0; }
HgChars hg_chars_new(HgString s) { HgChars c = { s, 0 }; return c; }
HgChars hg_chars_clone(HgChars c) {
    c.s = hg_string_clone(c.s);
    return c;
}
void hg_chars_drop(HgChars c) { hg_string_drop(c.s); }
bool hg_chars_next(HgChars *c, int32_t *out) {
    if (c->pos >= c->s.len) return false;
    size_t adv = 0;
    int32_t cp = hg_utf8_decode(c->s.data + c->pos, c->s.len - c->pos, &adv);
    if (adv == 0) { c->pos = c->s.len; return false; }
    c->pos += adv;
    *out = cp;
    return true;
}
size_t hg_chars_len(HgChars c) { return c.pos < c.s.len ? c.s.len - c.pos : 0; }
HgList hg_chars_collect(HgChars chars) {
    HgList out = hg_list_new_typed(sizeof(int32_t), NULL, NULL);
    size_t i = chars.pos;
    while (i < chars.s.len) {
        size_t adv = 0;
        int32_t cp = hg_utf8_decode(chars.s.data + i, chars.s.len - i, &adv);
        if (adv == 0) break;
        hg_list_push_copy(&out, &cp, sizeof cp);
        i += adv;
    }
    return out;
}
void hg_elem_clone_chars(void *elem) { *(HgChars *)elem = hg_chars_clone(*(HgChars *)elem); }
void hg_elem_drop_chars(void *elem) { hg_chars_drop(*(HgChars *)elem); }
struct HgSpanOwner {
    _Atomic size_t rc;
    int is_list; /* 1: list, 0: string/bytes */
    HgList list;     /* retained clone (valid if is_list) */
    HgString string; /* retained clone (valid if !is_list) */
};
static HgSpanOwner *span_owner_new(int is_list, HgList list, HgString string) {
    HgSpanOwner *o = xmalloc(sizeof *o);
    atomic_init(&o->rc, 1); o->is_list = is_list; o->list = list; o->string = string;
    return o;
}
HgSpan hg_list_span(HgList list) {
    /* Span over boxed elements: data is void** array, elem_size = sizeof(void*).
       Retains the COW buffer: source mutation copies (snapshot, S5 A2). */
    HgList keep = hg_list_clone(list);
    HgSpan s = { keep.items, keep.len, sizeof(void *),
                 span_owner_new(1, keep, (HgString){0}), 1 };
    return s;
}
HgSpan hg_string_span(HgString s) {
    HgString keep = hg_string_clone(s);
    HgSpan sp = { keep.data, keep.len, 1,
                  span_owner_new(0, (HgList){0}, keep), 0 };
    return sp;
}
HgSpan hg_span_clone(HgSpan span) {
    if (span.owner) atomic_fetch_add_explicit(&span.owner->rc, 1, memory_order_seq_cst);
    return span;
}
void hg_span_drop(HgSpan span) {
    HgSpanOwner *o = span.owner;
    if (!o || atomic_fetch_sub_explicit(&o->rc, 1, memory_order_seq_cst) > 1) return;
    if (o->is_list) hg_list_drop(o->list);
    else hg_string_drop(o->string);
    free(o);
}
void *hg_span_get_at(HgSpan span, size_t i, const char *file, int line, int col) {
    if (i >= span.len) hg_panic_at(file, line, col, "index out of bounds");
    if (span.boxed) return ((void **)span.data)[i];
    return (char *)span.data + i * span.elem_size;
}
void *hg_span_get_opt(HgSpan span, size_t i) {
    if (i >= span.len) return NULL;
    if (span.boxed) return ((void **)span.data)[i];
    return (char *)span.data + i * span.elem_size;
}
HgSpan hg_span_slice(HgSpan span, size_t start, size_t end,
                     const char *file, int line, int col) {
    if (start > end || end > span.len)
        hg_panic_at(file, line, col, "slice out of bounds");
    HgSpan s = { (char *)span.data + start * span.elem_size, end - start,
                 span.elem_size, span.owner, span.boxed };
    if (s.owner) atomic_fetch_add_explicit(&s.owner->rc, 1, memory_order_seq_cst);
    return s;
}

static int cmp_i64_elem(const void *a, const void *b) {
    int64_t x = **(int64_t *const *)a, y = **(int64_t *const *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}
static int cmp_f64_elem(const void *a, const void *b) {
    double x = **(double *const *)a, y = **(double *const *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}
static int cmp_string_elem(const void *a, const void *b) {
    HgString x = **(HgString *const *)a, y = **(HgString *const *)b;
    size_t n = x.len < y.len ? x.len : y.len;
    int c = n ? memcmp(x.data, y.data, n) : 0;
    if (c) return c;
    return x.len < y.len ? -1 : x.len > y.len ? 1 : 0;
}
void hg_list_sort_i64(HgList *l) {
    hg_list_ensure_unique(l);
    if (l->buf && l->buf->len > 1)
        qsort(l->buf->items, l->buf->len, sizeof(void *), cmp_i64_elem);
    *l = list_wrap(l->buf);
}
void hg_list_sort_f64(HgList *l) {
    hg_list_ensure_unique(l);
    if (l->buf && l->buf->len > 1)
        qsort(l->buf->items, l->buf->len, sizeof(void *), cmp_f64_elem);
    *l = list_wrap(l->buf);
}
void hg_list_sort_string(HgList *l) {
    hg_list_ensure_unique(l);
    if (l->buf && l->buf->len > 1)
        qsort(l->buf->items, l->buf->len, sizeof(void *), cmp_string_elem);
    *l = list_wrap(l->buf);
}

/* ---------------- Box / dictionary / dyn (S4 erasure) ---------------- */
typedef struct { _Atomic size_t rc; const HgDict *dict; _Alignas(16) unsigned char data[]; } HgBox;
void *hg_box_new(const HgDict *dict, const void *src) {
    HgBox *b = xmalloc(sizeof *b + (dict->size ? dict->size : 1));
    atomic_init(&b->rc, 1);
    b->dict = dict;
    if (dict->size) memcpy(b->data, src, dict->size);
    if (dict->clone) dict->clone(b->data);
    return b;
}
void *hg_box_new_move(const HgDict *dict, const void *src) {
    HgBox *b = xmalloc(sizeof *b + (dict->size ? dict->size : 1));
    atomic_init(&b->rc, 1);
    b->dict = dict;
    if (dict->size) memcpy(b->data, src, dict->size);
    return b;
}
void *hg_box_retain(void *box) {
    if (box) atomic_fetch_add_explicit(&((HgBox *)box)->rc, 1, memory_order_seq_cst);
    return box;
}
void hg_box_release(void *box) {
    if (!box) return;
    HgBox *b = box;
    if (atomic_fetch_sub_explicit(&b->rc, 1, memory_order_seq_cst) == 1) {
        if (b->dict->drop) b->dict->drop(b->data);
        free(b);
    }
}
void *hg_box_data(void *box) { return box ? ((HgBox *)box)->data : NULL; }
const HgDict *hg_box_dict(void *box) { return box ? ((HgBox *)box)->dict : NULL; }
void hg_box_ensure_unique(void **box) {
    if (!*box) return;
    HgBox *b = *box;
    if (atomic_load_explicit(&b->rc, memory_order_seq_cst) > 1) {
        void *copy = hg_box_new(b->dict, b->data);
        hg_box_release(b);
        *box = copy;
    }
}
bool hg_box_eq(void *a, void *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    const HgDict *d = ((HgBox *)a)->dict;
    if (d->eq) return d->eq(((HgBox *)a)->data, ((HgBox *)b)->data);
    return d->size == 0 || memcmp(((HgBox *)a)->data, ((HgBox *)b)->data, d->size) == 0;
}
int hg_box_cmp(void *a, void *b) {
    const HgDict *d = ((HgBox *)a)->dict;
    if (d->cmp) return d->cmp(((HgBox *)a)->data, ((HgBox *)b)->data);
    hg_panic("cmp on type without Ord");
    return 0;
}
uint64_t hg_box_hash(void *box) {
    const HgDict *d = ((HgBox *)box)->dict;
    if (d->hash) return d->hash(((HgBox *)box)->data);
    hg_panic("hash on type without Hash");
    return 0;
}
HgString hg_box_display(void *box) {
    const HgDict *d = ((HgBox *)box)->dict;
    if (d->display) return d->display(((HgBox *)box)->data);
    return hg_string_from_cstr(d->type_name ? d->type_name : "<value>");
}
void hg_box_trace(void *box, HgTraceVisit visit, void *ctx) {
    HgBox *b = box;
    if (b && b->dict->trace) b->dict->trace(b->data, visit, ctx);
}
void hg_elem_clone_box(void *elem) { *(void **)elem = hg_box_retain(*(void **)elem); }
void hg_elem_drop_box(void *elem) { hg_box_release(*(void **)elem); }

HgDyn hg_dyn_new(const HgDict *trait_dict, const void *src) {
    HgDyn d = { hg_box_new(trait_dict, src), trait_dict };
    return d;
}
HgDyn hg_dyn_clone(HgDyn d) {
    HgDyn out = { NULL, d.dict };
    if (d.data) out.data = hg_box_new(d.dict, hg_box_data(d.data));
    return out;
}
HgDyn hg_dyn_new_move(const HgDict *trait_dict, const void *src) {
    HgDyn d = { hg_box_new_move(trait_dict, src), trait_dict };
    return d;
}
void hg_dyn_drop(HgDyn d) { hg_box_release(d.data); }
void hg_elem_clone_dyn(void *elem) { *(HgDyn *)elem = hg_dyn_clone(*(HgDyn *)elem); }
void hg_elem_drop_dyn(void *elem) { hg_dyn_drop(*(HgDyn *)elem); }

static _Thread_local const HgDict *g_sort_dict;
static int cmp_dict_elem(const void *a, const void *b) {
    return g_sort_dict->cmp(*(void *const *)a, *(void *const *)b);
}
void hg_list_sort_dict(HgList *l, const HgDict *dict) {
    hg_list_ensure_unique(l);
    if (l->buf && l->buf->len > 1) {
        g_sort_dict = dict;
        qsort(l->buf->items, l->buf->len, sizeof(void *), cmp_dict_elem);
        g_sort_dict = NULL;
    }
    *l = list_wrap(l->buf);
}
static int cmp_boxed_elem(const void *a, const void *b) {
    return hg_box_cmp(**(void *const *const *)a, **(void *const *const *)b);
}
void hg_list_sort_boxed(HgList *l) {
    hg_list_ensure_unique(l);
    if (l->buf && l->buf->len > 1)
        qsort(l->buf->items, l->buf->len, sizeof(void *), cmp_boxed_elem);
    *l = list_wrap(l->buf);
}

/* ---------------- Shared / SyncShared / Weak + cycle collection (S6) ----------------
   Trial deletion (Bacon-Rajan style): every live box is in a registry.
   A collection pass counts internal strong edges via trace callbacks;
   boxes whose strong count is fully explained by internal edges and that
   are unreachable from externally-rooted boxes form garbage cycles.
   Garbage data is dropped exactly once (marked first, so nested drops of
   garbage handles are no-ops); a box with live Weak handles stays as a
   zombie so upgrade() returns NULL instead of dangling. */
#include <stdatomic.h>

typedef struct HgSharedBox {
    _Atomic size_t strong;
    _Atomic size_t weak;
    _Atomic int sync;              /* atomic counts + data mutex in use */
    size_t elem_size;
    HgDropFn drop_elem;
    HgTraceFn trace_elem;
    HgMutex mutex;         /* data lock for SyncShared access */
    struct HgSharedBox *reg_next, *reg_prev;
    size_t internal;               /* collector scratch: internal in-edges */
    int mark;                      /* collector scratch: 0 ?, 1 live, 2 garbage */
    bool data_dropped;
    _Alignas(16) unsigned char data[];
} HgSharedBox;

static HgMutex g_shared_reg_mu = HG_MUTEX_INIT;
static HgSharedBox *g_shared_reg;
static bool g_cycle_collection = true;
static bool g_collecting;
static size_t g_drops_since_collect;
static HgMutex g_collect_mu = HG_MUTEX_INIT;
static _Atomic size_t g_active_tasks; /* S7: collector defers while tasks run */

static void shared_reg_add(HgSharedBox *b) {
    hg_os_mutex_lock(&g_shared_reg_mu);
    b->reg_prev = NULL;
    b->reg_next = g_shared_reg;
    if (g_shared_reg) g_shared_reg->reg_prev = b;
    g_shared_reg = b;
    hg_os_mutex_unlock(&g_shared_reg_mu);
}
static void shared_reg_remove(HgSharedBox *b) {
    hg_os_mutex_lock(&g_shared_reg_mu);
    if (b->reg_prev) b->reg_prev->reg_next = b->reg_next;
    else if (g_shared_reg == b) g_shared_reg = b->reg_next;
    if (b->reg_next) b->reg_next->reg_prev = b->reg_prev;
    b->reg_next = b->reg_prev = NULL;
    hg_os_mutex_unlock(&g_shared_reg_mu);
}

void *hg_shared_new_traced(const void *elem, size_t elem_size,
                           HgDropFn drop_elem, HgTraceFn trace_elem, bool sync) {
    HgSharedBox *b = xmalloc(sizeof *b + (elem_size ? elem_size : 1));
    atomic_init(&b->strong, 1);
    atomic_init(&b->weak, 0);
    atomic_init(&b->sync, sync ? 1 : 0);
    b->elem_size = elem_size;
    b->drop_elem = drop_elem;
    b->trace_elem = trace_elem;
    hg_os_mutex_init(&b->mutex);
    b->reg_next = b->reg_prev = NULL;
    b->internal = 0;
    b->mark = 0;
    b->data_dropped = false;
    if (elem_size) memcpy(b->data, elem, elem_size);
    shared_reg_add(b);
    return b;
}
void *hg_shared_new_typed(const void *elem, size_t elem_size, HgDropFn drop_elem) {
    return hg_shared_new_traced(elem, elem_size, drop_elem, NULL, false);
}
void *hg_shared_new(const void *elem, size_t elem_size) {
    return hg_shared_new_typed(elem, elem_size, NULL);
}
bool hg_shared_is_sync(void *p) {
    return p && atomic_load_explicit(&((HgSharedBox *)p)->sync, memory_order_relaxed);
}
static size_t shared_strong_inc(HgSharedBox *b) {
    if (atomic_load_explicit(&b->sync, memory_order_relaxed))
        return atomic_fetch_add_explicit(&b->strong, 1, memory_order_seq_cst);
    size_t v = atomic_load_explicit(&b->strong, memory_order_relaxed);
    atomic_store_explicit(&b->strong, v + 1, memory_order_relaxed);
    return v;
}
static size_t shared_strong_dec(HgSharedBox *b) {
    if (atomic_load_explicit(&b->sync, memory_order_relaxed))
        return atomic_fetch_sub_explicit(&b->strong, 1, memory_order_seq_cst);
    size_t v = atomic_load_explicit(&b->strong, memory_order_relaxed);
    atomic_store_explicit(&b->strong, v - 1, memory_order_relaxed);
    return v;
}
void *hg_shared_clone(void *p) {
    if (p) shared_strong_inc((HgSharedBox *)p);
    return p;
}
void *hg_shared_data(void *p) { return p ? ((HgSharedBox *)p)->data : NULL; }
void *hg_shared_upgrade_sync(void *p) {
    if (p) atomic_store_explicit(&((HgSharedBox *)p)->sync, 1, memory_order_seq_cst);
    return p;
}
void hg_shared_lock(void *p) { if (p) hg_os_mutex_lock(&((HgSharedBox *)p)->mutex); }
void hg_shared_unlock(void *p) { if (p) hg_os_mutex_unlock(&((HgSharedBox *)p)->mutex); }

/* Deferred destruction queue: dropping a deep Shared chain (or a garbage
   cycle) enqueues nested boxes instead of recursing on the C stack. */
typedef struct HgDropJob { HgSharedBox *box; struct HgDropJob *next; } HgDropJob;
static _Thread_local HgDropJob *g_drop_queue_head, *g_drop_queue_tail;
static _Thread_local bool g_drop_processing;

static void shared_free_box(HgSharedBox *b) {
    shared_reg_remove(b);
    hg_os_mutex_destroy(&b->mutex);
    free(b);
}
static void shared_destroy_data(HgSharedBox *b) {
    if (b->data_dropped) return;
    b->data_dropped = true;
    if (b->drop_elem) b->drop_elem(b->data);
}
static void shared_enqueue_destroy(HgSharedBox *b) {
    HgDropJob *j = xmalloc(sizeof *j);
    j->box = b;
    j->next = NULL;
    if (g_drop_queue_tail) g_drop_queue_tail->next = j;
    else g_drop_queue_head = j;
    g_drop_queue_tail = j;
}
static void shared_process_drop_queue(void) {
    if (g_drop_processing) return;
    g_drop_processing = true;
    /* Garbage-cycle boxes are freed only after the queue drains: destroying
       one garbage node's data drops handles to peer garbage nodes, which
       must still be allocated so the mark check can no-op. */
    HgSharedBox *deferred[256];
    size_t ndeferred = 0;
    HgDropJob *deferred_jobs = NULL;
    while (g_drop_queue_head) {
        HgDropJob *j = g_drop_queue_head;
        g_drop_queue_head = j->next;
        if (!g_drop_queue_head) g_drop_queue_tail = NULL;
        HgSharedBox *b = j->box;
        free(j);
        bool garbage = b->mark == 2;
        shared_destroy_data(b);
        if (atomic_load_explicit(&b->weak, memory_order_relaxed) != 0) {
            if (garbage) b->mark = 0; /* zombie kept alive by Weak */
            continue;
        }
        if (garbage && ndeferred < 256) {
            deferred[ndeferred++] = b;
        } else if (garbage) {
            HgDropJob *dj = xmalloc(sizeof *dj);
            dj->box = b;
            dj->next = deferred_jobs;
            deferred_jobs = dj;
        } else {
            shared_free_box(b);
        }
    }
    for (size_t i = 0; i < ndeferred; i++) shared_free_box(deferred[i]);
    while (deferred_jobs) {
        HgDropJob *dj = deferred_jobs;
        deferred_jobs = dj->next;
        shared_free_box(dj->box);
        free(dj);
    }
    g_drop_processing = false;
}

void hg_shared_collect_cycles(void);
void hg_shared_drop(void *p) {
    if (!p) return;
    HgSharedBox *b = p;
    if (b->mark == 2) return; /* garbage: collector owns destruction */
    size_t before = shared_strong_dec(b);
    if (before == 1) {
        shared_enqueue_destroy(b);
        shared_process_drop_queue();
        return;
    }
    /* A strong count that stays positive after a drop may be a cycle.
       Collect on a threshold so acyclic programs do not pay per drop;
       hg_shared_collect_cycles() forces a pass. */
    if (g_cycle_collection && !g_collecting && b->trace_elem &&
        ++g_drops_since_collect >= 64) {
        g_drops_since_collect = 0;
        hg_shared_collect_cycles();
    }
}
void hg_shared_set_cycle_collection(bool enabled) { g_cycle_collection = enabled; }

void *hg_weak_new(void *shared) {
    if (!shared) return NULL;
    HgSharedBox *b = shared;
    if (atomic_load_explicit(&b->sync, memory_order_relaxed))
        atomic_fetch_add_explicit(&b->weak, 1, memory_order_seq_cst);
    else
        atomic_store_explicit(&b->weak,
            atomic_load_explicit(&b->weak, memory_order_relaxed) + 1,
            memory_order_relaxed);
    return b;
}
void *hg_weak_clone(void *p) { return hg_weak_new(p); }
void hg_weak_drop(void *p) {
    if (!p) return;
    HgSharedBox *b = p;
    size_t before;
    if (atomic_load_explicit(&b->sync, memory_order_relaxed))
        before = atomic_fetch_sub_explicit(&b->weak, 1, memory_order_seq_cst);
    else {
        before = atomic_load_explicit(&b->weak, memory_order_relaxed);
        atomic_store_explicit(&b->weak, before - 1, memory_order_relaxed);
    }
    if (before == 1 && b->data_dropped &&
        atomic_load_explicit(&b->strong, memory_order_relaxed) == 0)
        shared_free_box(b);
}
void *hg_weak_upgrade(void *p) {
    if (!p) return NULL;
    HgSharedBox *b = p;
    if (b->data_dropped || b->mark == 2) return NULL;
    size_t cur = atomic_load_explicit(&b->strong, memory_order_seq_cst);
    while (cur > 0) {
        if (atomic_compare_exchange_weak_explicit(&b->strong, &cur, cur + 1,
                memory_order_seq_cst, memory_order_seq_cst))
            return b;
    }
    return NULL;
}

typedef struct { HgSharedBox **items; size_t len, cap; } BoxVec;
static void boxvec_push(BoxVec *v, HgSharedBox *b) {
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->items = xrealloc(v->items, v->cap * sizeof *v->items);
    }
    v->items[v->len++] = b;
}
static void collect_count_visit(void *shared, void *ctx) {
    (void)ctx;
    if (shared) ((HgSharedBox *)shared)->internal++;
}
typedef struct { BoxVec *stack; } MarkCtx;
static void collect_mark_visit(void *shared, void *ctx) {
    HgSharedBox *b = shared;
    if (!b || b->mark == 1 || b->data_dropped) return;
    b->mark = 1;
    boxvec_push(((MarkCtx *)ctx)->stack, b);
}

void hg_shared_collect_cycles(void) {
    /* Trial deletion traces live data; while task threads may mutate
       Shared graphs concurrently, defer (cycles leak until a later pass,
       never UB). Serialize concurrent passes. */
    if (atomic_load_explicit(&g_active_tasks, memory_order_seq_cst) > 0) return;
    if (!hg_os_mutex_trylock(&g_collect_mu)) return;
    if (g_collecting) { hg_os_mutex_unlock(&g_collect_mu); return; }
    /* Snapshot the registry; trace callbacks are pure enumerations. */
    BoxVec boxes = { NULL, 0, 0 };
    hg_os_mutex_lock(&g_shared_reg_mu);
    for (HgSharedBox *b = g_shared_reg; b; b = b->reg_next)
        if (!b->data_dropped) boxvec_push(&boxes, b);
    hg_os_mutex_unlock(&g_shared_reg_mu);
    if (boxes.len == 0) { free(boxes.items); hg_os_mutex_unlock(&g_collect_mu); return; }

    g_collecting = true;
    for (size_t i = 0; i < boxes.len; i++) {
        boxes.items[i]->internal = 0;
        boxes.items[i]->mark = 0;
    }
    for (size_t i = 0; i < boxes.len; i++) {
        HgSharedBox *b = boxes.items[i];
        if (b->trace_elem) b->trace_elem(b->data, collect_count_visit, NULL);
    }
    /* Roots: strong handles not explained by internal edges. */
    BoxVec stack = { NULL, 0, 0 };
    MarkCtx mc = { &stack };
    for (size_t i = 0; i < boxes.len; i++) {
        HgSharedBox *b = boxes.items[i];
        size_t strong = atomic_load_explicit(&b->strong, memory_order_relaxed);
        if (strong > b->internal && b->mark == 0) {
            b->mark = 1;
            boxvec_push(&stack, b);
        }
    }
    while (stack.len) {
        HgSharedBox *b = stack.items[--stack.len];
        if (b->trace_elem) b->trace_elem(b->data, collect_mark_visit, &mc);
    }
    free(stack.items);
    /* Unmarked boxes are garbage cycles. Mark before destroying so the
       nested strong drops inside drop_elem are no-ops. */
    BoxVec garbage = { NULL, 0, 0 };
    for (size_t i = 0; i < boxes.len; i++) {
        HgSharedBox *b = boxes.items[i];
        if (b->mark == 0) {
            b->mark = 2;
            boxvec_push(&garbage, b);
        }
    }
    for (size_t i = 0; i < boxes.len; i++)
        if (boxes.items[i]->mark == 1) boxes.items[i]->mark = 0;
    g_collecting = false;
    for (size_t i = 0; i < garbage.len; i++)
        shared_enqueue_destroy(garbage.items[i]);
    free(garbage.items);
    free(boxes.items);
    shared_process_drop_queue();
    /* Zombies whose weak handles are gone were freed in the queue pass;
       clear garbage marks on survivors so later drops behave normally. */
    hg_os_mutex_lock(&g_shared_reg_mu);
    for (HgSharedBox *b = g_shared_reg; b; b = b->reg_next)
        if (b->mark == 2 && b->data_dropped) b->mark = 0;
    hg_os_mutex_unlock(&g_shared_reg_mu);
    hg_os_mutex_unlock(&g_collect_mu);
}

/* ---------------- Mutex<T> ---------------- */
typedef struct {
    _Atomic size_t rc;
    size_t elem_size;
    HgDropFn drop_elem;
    HgTraceFn trace_elem;
    HgMutex mutex;
    _Alignas(16) unsigned char data[];
} HgMutexBox;
void *hg_mutex_new_typed(const void *elem, size_t elem_size,
                         HgDropFn drop_elem, HgTraceFn trace_elem) {
    HgMutexBox *b = xmalloc(sizeof *b + (elem_size ? elem_size : 1));
    atomic_init(&b->rc, 1);
    b->elem_size = elem_size;
    b->drop_elem = drop_elem;
    b->trace_elem = trace_elem;
    hg_os_mutex_init(&b->mutex);
    if (elem_size) memcpy(b->data, elem, elem_size);
    return b;
}
void *hg_mutex_clone(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgMutexBox *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_mutex_drop(void *p) {
    if (!p) return;
    HgMutexBox *b = p;
    if (atomic_fetch_sub_explicit(&b->rc, 1, memory_order_seq_cst) == 1) {
        if (b->drop_elem) b->drop_elem(b->data);
        hg_os_mutex_destroy(&b->mutex);
        free(b);
    }
}
void *hg_mutex_data(void *p) { return p ? ((HgMutexBox *)p)->data : NULL; }
void hg_mutex_lock(void *p) { if (p) hg_os_mutex_lock(&((HgMutexBox *)p)->mutex); }
void hg_mutex_unlock(void *p) { if (p) hg_os_mutex_unlock(&((HgMutexBox *)p)->mutex); }
void hg_mutex_trace(void *p, HgTraceVisit visit, void *ctx) {
    HgMutexBox *b = p;
    if (b && b->trace_elem) b->trace_elem(b->data, visit, ctx);
}

/* ---------------- RwLock<T> + lock guards + Atomic* (SPEC §9.3) ---------------- */
typedef struct {
    _Atomic size_t rc;
    size_t elem_size;
    HgDropFn drop_elem;
    HgTraceFn trace_elem;
    HgRwLock rwlock;
    _Alignas(16) unsigned char data[];
} HgRwLockBox;
void *hg_rwlock_new_typed(const void *elem, size_t elem_size,
                          HgDropFn drop_elem, HgTraceFn trace_elem) {
    HgRwLockBox *b = xmalloc(sizeof *b + (elem_size ? elem_size : 1));
    atomic_init(&b->rc, 1);
    b->elem_size = elem_size;
    b->drop_elem = drop_elem;
    b->trace_elem = trace_elem;
    hg_os_rw_init(&b->rwlock);
    if (elem_size) memcpy(b->data, elem, elem_size);
    return b;
}
void *hg_rwlock_clone(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgRwLockBox *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_rwlock_drop(void *p) {
    if (!p) return;
    HgRwLockBox *b = p;
    if (atomic_fetch_sub_explicit(&b->rc, 1, memory_order_seq_cst) == 1) {
        if (b->drop_elem) b->drop_elem(b->data);
        hg_os_rw_destroy(&b->rwlock);
        free(b);
    }
}
void *hg_rwlock_data(void *p) { return p ? ((HgRwLockBox *)p)->data : NULL; }
void hg_rwlock_rdlock(void *p) { if (p) hg_os_rw_rdlock(&((HgRwLockBox *)p)->rwlock); }
void hg_rwlock_wrlock(void *p) { if (p) hg_os_rw_wrlock(&((HgRwLockBox *)p)->rwlock); }
void hg_rwlock_unlock(void *p, bool write) {
    if (!p) return;
    if (write) hg_os_rw_unlock_write(&((HgRwLockBox *)p)->rwlock);
    else hg_os_rw_unlock_read(&((HgRwLockBox *)p)->rwlock);
}
void hg_rwlock_trace(void *p, HgTraceVisit visit, void *ctx) {
    HgRwLockBox *b = p;
    if (b && b->trace_elem) b->trace_elem(b->data, visit, ctx);
}

/* Guard kinds: 0 = MutexGuard, 1 = RwReadGuard, 2 = RwWriteGuard.
   The guard retains its box; the lock is released exactly once, when
   the last guard reference drops (panic unwinding included, since
   generated cleanup drops locals). */
typedef struct {
    _Atomic size_t rc;
    void *box;
    int kind;
} HgGuard;
static void *guard_new(void *box, int kind) {
    HgGuard *g = xmalloc(sizeof *g);
    atomic_init(&g->rc, 1);
    g->box = box;
    g->kind = kind;
    return g;
}
void *hg_mutex_lock_guard(void *p) {
    hg_mutex_lock(p);
    return guard_new(hg_mutex_clone(p), 0);
}
void *hg_rwlock_read_guard(void *p) {
    hg_rwlock_rdlock(p);
    return guard_new(hg_rwlock_clone(p), 1);
}
void *hg_rwlock_write_guard(void *p) {
    hg_rwlock_wrlock(p);
    return guard_new(hg_rwlock_clone(p), 2);
}
void *hg_guard_clone(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgGuard *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_guard_drop(void *p) {
    if (!p) return;
    HgGuard *g = p;
    if (atomic_fetch_sub_explicit(&g->rc, 1, memory_order_seq_cst) != 1) return;
    if (g->kind == 0) { hg_mutex_unlock(g->box); hg_mutex_drop(g->box); }
    else { hg_rwlock_unlock(g->box, g->kind == 2); hg_rwlock_drop(g->box); }
    free(g);
}
void *hg_guard_data(void *p) {
    HgGuard *g = p;
    if (!g) return NULL;
    return g->kind == 0 ? hg_mutex_data(g->box) : hg_rwlock_data(g->box);
}
void hg_guard_trace(void *p, HgTraceVisit visit, void *ctx) {
    HgGuard *g = p;
    if (!g) return;
    if (g->kind == 0) hg_mutex_trace(g->box, visit, ctx);
    else hg_rwlock_trace(g->box, visit, ctx);
}
void hg_elem_clone_rwlock(void *elem) { *(void **)elem = hg_rwlock_clone(*(void **)elem); }
void hg_elem_drop_rwlock(void *elem) { hg_rwlock_drop(*(void **)elem); }
void hg_elem_clone_guard(void *elem) { *(void **)elem = hg_guard_clone(*(void **)elem); }
void hg_elem_drop_guard(void *elem) { hg_guard_drop(*(void **)elem); }

/* AtomicI64/U64/Bool: one box, value kept as uint64 bits (bool: 0/1).
   All operations are sequentially consistent (SPEC §9.3 default). */
typedef struct {
    _Atomic size_t rc;
    _Atomic uint64_t value;
} HgAtomicBox;
static void *atomic_new_bits(uint64_t v) {
    HgAtomicBox *b = xmalloc(sizeof *b);
    atomic_init(&b->rc, 1);
    atomic_init(&b->value, v);
    return b;
}
void *hg_atomic_new_i64(int64_t v) { return atomic_new_bits((uint64_t)v); }
void *hg_atomic_new_u64(uint64_t v) { return atomic_new_bits(v); }
void *hg_atomic_new_bool(bool v) { return atomic_new_bits(v ? 1 : 0); }
void *hg_atomic_clone(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgAtomicBox *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_atomic_drop(void *p) {
    if (!p) return;
    HgAtomicBox *b = p;
    if (atomic_fetch_sub_explicit(&b->rc, 1, memory_order_seq_cst) == 1) free(b);
}
void hg_elem_clone_atomic(void *elem) { *(void **)elem = hg_atomic_clone(*(void **)elem); }
void hg_elem_drop_atomic(void *elem) { hg_atomic_drop(*(void **)elem); }
static uint64_t atomic_load_bits(void *p) {
    return atomic_load_explicit(&((HgAtomicBox *)p)->value, memory_order_seq_cst);
}
int64_t hg_atomic_load_i64(void *p) { return (int64_t)atomic_load_bits(p); }
uint64_t hg_atomic_load_u64(void *p) { return atomic_load_bits(p); }
bool hg_atomic_load_bool(void *p) { return atomic_load_bits(p) != 0; }
void hg_atomic_store_i64(void *p, int64_t v) {
    atomic_store_explicit(&((HgAtomicBox *)p)->value, (uint64_t)v, memory_order_seq_cst);
}
void hg_atomic_store_u64(void *p, uint64_t v) {
    atomic_store_explicit(&((HgAtomicBox *)p)->value, v, memory_order_seq_cst);
}
void hg_atomic_store_bool(void *p, bool v) {
    atomic_store_explicit(&((HgAtomicBox *)p)->value, v ? 1 : 0, memory_order_seq_cst);
}
int64_t hg_atomic_swap_i64(void *p, int64_t v) {
    return (int64_t)atomic_exchange_explicit(&((HgAtomicBox *)p)->value,
                                             (uint64_t)v, memory_order_seq_cst);
}
uint64_t hg_atomic_swap_u64(void *p, uint64_t v) {
    return atomic_exchange_explicit(&((HgAtomicBox *)p)->value, v, memory_order_seq_cst);
}
bool hg_atomic_swap_bool(void *p, bool v) {
    return atomic_exchange_explicit(&((HgAtomicBox *)p)->value, v ? 1 : 0,
                                    memory_order_seq_cst) != 0;
}
static bool atomic_cas_bits(void *p, uint64_t expected, uint64_t desired, uint64_t *prev) {
    uint64_t cur = expected;
    bool ok = atomic_compare_exchange_strong_explicit(
        &((HgAtomicBox *)p)->value, &cur, desired,
        memory_order_seq_cst, memory_order_seq_cst);
    if (prev) *prev = cur;
    return ok;
}
bool hg_atomic_cas_i64(void *p, int64_t expected, int64_t desired, int64_t *prev) {
    uint64_t seen = 0;
    bool ok = atomic_cas_bits(p, (uint64_t)expected, (uint64_t)desired, &seen);
    if (prev) *prev = (int64_t)seen;
    return ok;
}
bool hg_atomic_cas_u64(void *p, uint64_t expected, uint64_t desired, uint64_t *prev) {
    return atomic_cas_bits(p, expected, desired, prev);
}
bool hg_atomic_cas_bool(void *p, bool expected, bool desired, bool *prev) {
    uint64_t seen = 0;
    bool ok = atomic_cas_bits(p, expected ? 1 : 0, desired ? 1 : 0, &seen);
    if (prev) *prev = seen != 0;
    return ok;
}
/* Checked fetch_add/sub via CAS loop: overflow panics before storing,
   matching integer arithmetic (SPEC §12.2 item 1). */
int64_t hg_atomic_fetch_add_i64(void *p, int64_t delta, const char *file, int line, int col) {
    for (;;) {
        int64_t cur = hg_atomic_load_i64(p);
        if ((delta > 0 && cur > INT64_MAX - delta) ||
            (delta < 0 && cur < INT64_MIN - delta))
            hg_panic_at(file, line, col, "integer overflow");
        int64_t prev;
        if (hg_atomic_cas_i64(p, cur, cur + delta, &prev)) return prev;
    }
}
int64_t hg_atomic_fetch_sub_i64(void *p, int64_t delta, const char *file, int line, int col) {
    for (;;) {
        int64_t cur = hg_atomic_load_i64(p);
        if ((delta > 0 && cur < INT64_MIN + delta) ||
            (delta < 0 && cur > INT64_MAX + delta))
            hg_panic_at(file, line, col, "integer overflow");
        int64_t prev;
        if (hg_atomic_cas_i64(p, cur, cur - delta, &prev)) return prev;
    }
}
uint64_t hg_atomic_fetch_add_u64(void *p, uint64_t delta, const char *file, int line, int col) {
    for (;;) {
        uint64_t cur = hg_atomic_load_u64(p);
        if (cur > UINT64_MAX - delta)
            hg_panic_at(file, line, col, "integer overflow");
        uint64_t prev;
        if (hg_atomic_cas_u64(p, cur, cur + delta, &prev)) return prev;
    }
}
uint64_t hg_atomic_fetch_sub_u64(void *p, uint64_t delta, const char *file, int line, int col) {
    for (;;) {
        uint64_t cur = hg_atomic_load_u64(p);
        if (cur < delta)
            hg_panic_at(file, line, col, "integer overflow");
        uint64_t prev;
        if (hg_atomic_cas_u64(p, cur, cur - delta, &prev)) return prev;
    }
}
bool hg_atomic_fetch_and_bool(void *p, bool v) {
    return atomic_fetch_and_explicit(&((HgAtomicBox *)p)->value, v ? 1 : 0,
                                     memory_order_seq_cst) != 0;
}
bool hg_atomic_fetch_or_bool(void *p, bool v) {
    return atomic_fetch_or_explicit(&((HgAtomicBox *)p)->value, v ? 1 : 0,
                                    memory_order_seq_cst) != 0;
}
bool hg_atomic_fetch_xor_bool(void *p, bool v) {
    return atomic_fetch_xor_explicit(&((HgAtomicBox *)p)->value, v ? 1 : 0,
                                     memory_order_seq_cst) != 0;
}

/* ---------------- closures ---------------- */
typedef struct {
    _Atomic size_t rc;
    void *fn;
    size_t env_size;
    HgDropFn drop_env;
    HgTraceFn trace_env;
    _Alignas(16) unsigned char env[];
} HgClosureObj;
HgClosure hg_closure_new(void *fn, size_t env_size,
                         HgDropFn drop_env, HgTraceFn trace_env) {
    HgClosureObj *o = xmalloc(sizeof *o + (env_size ? env_size : 1));
    atomic_init(&o->rc, 1);
    o->fn = fn;
    o->env_size = env_size;
    o->drop_env = drop_env;
    o->trace_env = trace_env;
    memset(o->env, 0, env_size ? env_size : 1);
    HgClosure c = { fn, o->env, o };
    return c;
}
HgClosure hg_closure_clone(HgClosure c) {
    if (c.obj)
        atomic_fetch_add_explicit(&((HgClosureObj *)c.obj)->rc, 1, memory_order_seq_cst);
    return c;
}
void hg_closure_drop(HgClosure c) {
    if (!c.obj) return;
    HgClosureObj *o = c.obj;
    if (atomic_fetch_sub_explicit(&o->rc, 1, memory_order_seq_cst) == 1) {
        if (o->drop_env) o->drop_env(o->env);
        free(o);
    }
}
void hg_closure_trace(HgClosure c, HgTraceVisit visit, void *ctx) {
    HgClosureObj *o = c.obj;
    if (o && o->trace_env) o->trace_env(o->env, visit, ctx);
}

/* ---------------- shared capture cells ---------------- */
typedef struct {
    _Atomic size_t rc;
    size_t elem_size;
    HgDropFn drop_elem;
    HgTraceFn trace_elem;
    bool with_mutex;
    HgMutex mutex;
    _Alignas(16) unsigned char data[];
} HgCell;
void *hg_cell_new_typed(const void *elem, size_t elem_size,
                        HgDropFn drop_elem, HgTraceFn trace_elem, bool with_mutex) {
    HgCell *c = xmalloc(sizeof *c + (elem_size ? elem_size : 1));
    atomic_init(&c->rc, 1);
    c->elem_size = elem_size;
    c->drop_elem = drop_elem;
    c->trace_elem = trace_elem;
    c->with_mutex = with_mutex;
    hg_os_mutex_init(&c->mutex);
    if (elem_size) memcpy(c->data, elem, elem_size);
    return c;
}
void *hg_cell_retain(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgCell *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_cell_release(void *p) {
    if (!p) return;
    HgCell *c = p;
    if (atomic_fetch_sub_explicit(&c->rc, 1, memory_order_seq_cst) == 1) {
        if (c->drop_elem) c->drop_elem(c->data);
        hg_os_mutex_destroy(&c->mutex);
        free(c);
    }
}
void *hg_cell_data(void *p) { return p ? ((HgCell *)p)->data : NULL; }
void hg_cell_lock(void *p) {
    HgCell *c = p;
    if (c && c->with_mutex) hg_os_mutex_lock(&c->mutex);
}
void hg_cell_unlock(void *p) {
    HgCell *c = p;
    if (c && c->with_mutex) hg_os_mutex_unlock(&c->mutex);
}
void hg_cell_trace(void *p, HgTraceVisit visit, void *ctx) {
    HgCell *c = p;
    if (c && c->trace_elem) c->trace_elem(c->data, visit, ctx);
}

/* ---------------- recursive-type heap box ---------------- */
void *hg_recbox_new(const void *elem, size_t elem_size) {
    void *p = xmalloc(elem_size ? elem_size : 1);
    if (elem_size) memcpy(p, elem, elem_size);
    return p;
}
void *hg_recbox_clone(void *p, size_t elem_size, HgCloneFn clone_elem) {
    if (!p) return NULL;
    void *q = hg_recbox_new(p, elem_size);
    if (clone_elem) clone_elem(q);
    return q;
}
typedef struct HgRecDropJob { void *p; HgDropFn drop_elem; struct HgRecDropJob *next; } HgRecDropJob;
static _Thread_local HgRecDropJob *g_rec_queue_head, *g_rec_queue_tail;
static _Thread_local bool g_rec_processing;
void hg_recbox_drop(void *p, HgDropFn drop_elem) {
    if (!p) return;
    HgRecDropJob *j = xmalloc(sizeof *j);
    j->p = p;
    j->drop_elem = drop_elem;
    j->next = NULL;
    if (g_rec_queue_tail) g_rec_queue_tail->next = j;
    else g_rec_queue_head = j;
    g_rec_queue_tail = j;
    if (g_rec_processing) return;
    g_rec_processing = true;
    while (g_rec_queue_head) {
        HgRecDropJob *cur = g_rec_queue_head;
        g_rec_queue_head = cur->next;
        if (!g_rec_queue_head) g_rec_queue_tail = NULL;
        void *ptr = cur->p;
        HgDropFn d = cur->drop_elem;
        free(cur);
        if (d) d(ptr);
        free(ptr);
    }
    g_rec_processing = false;
}

/* ---------------- checked arithmetic ---------------- */
#define HG_CHECKED_IMPL(T, NAME, SIGNED, BITS) \
    T hg_checked_add_##NAME(T a, T b, const char *f, int l, int c) { \
        T r; if (__builtin_add_overflow(a, b, &r)) hg_panic_at(f, l, c, "overflow"); return r; } \
    T hg_checked_sub_##NAME(T a, T b, const char *f, int l, int c) { \
        T r; if (__builtin_sub_overflow(a, b, &r)) hg_panic_at(f, l, c, "overflow"); return r; } \
    T hg_checked_mul_##NAME(T a, T b, const char *f, int l, int c) { \
        T r; if (__builtin_mul_overflow(a, b, &r)) hg_panic_at(f, l, c, "overflow"); return r; } \
    T hg_checked_div_##NAME(T a, T b, const char *f, int l, int c) { \
        if (b == 0) hg_panic_at(f, l, c, "division by zero"); \
        if (SIGNED && a == (T)((uint64_t)1 << (BITS - 1)) && b == (T)-1) \
            hg_panic_at(f, l, c, "overflow"); \
        return (T)(a / b); } \
    T hg_checked_mod_##NAME(T a, T b, const char *f, int l, int c) { \
        if (b == 0) hg_panic_at(f, l, c, "division by zero"); \
        if (SIGNED && a == (T)((uint64_t)1 << (BITS - 1)) && b == (T)-1) return 0; \
        return (T)(a % b); } \
    T hg_checked_neg_##NAME(T a, const char *f, int l, int c) { \
        if (SIGNED && a == (T)((uint64_t)1 << (BITS - 1))) hg_panic_at(f, l, c, "overflow"); \
        if (!SIGNED && a != 0) hg_panic_at(f, l, c, "overflow"); \
        return (T)(-a); } \
    T hg_checked_shl_##NAME(T a, int64_t b, const char *f, int l, int c) { \
        if (b < 0 || b >= BITS) hg_panic_at(f, l, c, "shift out of bounds"); \
        if (SIGNED) { __int128 r = (__int128)a << b; \
            __int128 lo = -((__int128)1 << (BITS - 1)); \
            __int128 hi = (((__int128)1 << (BITS - 1)) - 1); \
            if (r < lo || r > hi) hg_panic_at(f, l, c, "overflow"); \
            return (T)r; } \
        unsigned __int128 r = (unsigned __int128)(uint64_t)a << b; \
        if (r > (unsigned __int128)(((unsigned __int128)1 << BITS) - 1)) \
            hg_panic_at(f, l, c, "overflow"); \
        return (T)r; } \
    T hg_checked_shr_##NAME(T a, int64_t b, const char *f, int l, int c) { \
        if (b < 0 || b >= BITS) hg_panic_at(f, l, c, "shift out of bounds"); \
        return (T)(a >> b); }
HG_CHECKED_IMPL(int64_t, i64, 1, 64)
HG_CHECKED_IMPL(int32_t, i32, 1, 32)
HG_CHECKED_IMPL(int16_t, i16, 1, 16)
HG_CHECKED_IMPL(int8_t, i8, 1, 8)
HG_CHECKED_IMPL(uint64_t, u64, 0, 64)
HG_CHECKED_IMPL(uint32_t, u32, 0, 32)
HG_CHECKED_IMPL(uint16_t, u16, 0, 16)
HG_CHECKED_IMPL(uint8_t, u8, 0, 8)
#undef HG_CHECKED_IMPL

void hg_elem_clone_string(void *elem) { *(HgString *)elem = hg_string_clone(*(HgString *)elem); }
void hg_elem_drop_string(void *elem) { hg_string_drop(*(HgString *)elem); }
void hg_elem_clone_list(void *elem) { *(HgList *)elem = hg_list_clone(*(HgList *)elem); }
void hg_elem_drop_list(void *elem) { hg_list_drop(*(HgList *)elem); }
void hg_elem_clone_shared(void *elem) { *(void **)elem = hg_shared_clone(*(void **)elem); }
void hg_elem_drop_shared(void *elem) { hg_shared_drop(*(void **)elem); }
void hg_elem_clone_weak(void *elem) { *(void **)elem = hg_weak_clone(*(void **)elem); }
void hg_elem_drop_weak(void *elem) { hg_weak_drop(*(void **)elem); }
void hg_elem_clone_closure(void *elem) { *(HgClosure *)elem = hg_closure_clone(*(HgClosure *)elem); }
void hg_elem_drop_closure(void *elem) { hg_closure_drop(*(HgClosure *)elem); }
void hg_elem_clone_mutex(void *elem) { *(void **)elem = hg_mutex_clone(*(void **)elem); }
void hg_elem_drop_mutex(void *elem) { hg_mutex_drop(*(void **)elem); }

/* ---------------- io primitives ---------------- */
void hg_print(HgString s) { if (s.len) fwrite(s.data, 1, s.len, stdout); }
void hg_println(HgString s) { hg_print(s); fputc('\n', stdout); }
void hg_println_owned(HgString s, bool drop) {
    hg_println(s);
    if (drop) hg_string_drop(s);
}
void hg_eprintln(HgString s) {
    if (s.len) fwrite(s.data, 1, s.len, stderr);
    fputc('\n', stderr);
}
void hg_rt_print(HgString s) { hg_print(s); }
void hg_rt_println(HgString s) { hg_println(s); }
void hg_rt_eprintln(HgString s) { hg_eprintln(s); }

static bool set_err(HgString *err_msg, int64_t *err_code) {
    int e = errno;
    *err_code = e;
    *err_msg = hg_string_from_cstr(strerror(e));
    return false;
}
bool hg_rt_read_line(HgString *out, HgString *err_msg, int64_t *err_code) {
    /* portable getline: fgets chunks (getline is POSIX-only) */
    HgString s = hg_string_new();
    char chunk[1024];
    bool any = false;
    while (fgets(chunk, sizeof chunk, stdin)) {
        any = true;
        size_t n = strlen(chunk);
        bool eol = n > 0 && chunk[n - 1] == '\n';
        while (n > 0 && (chunk[n - 1] == '\n' || chunk[n - 1] == '\r')) n--;
        hg_string_push_str(&s, (HgString){ chunk, n, NULL });
        if (eol) break;
    }
    if (!any) {
        hg_string_drop(s);
        if (feof(stdin)) {
            *err_code = 0;
            *err_msg = hg_string_from_cstr("end of input");
            return false;
        }
        return set_err(err_msg, err_code);
    }
    *out = s;
    return true;
}

/* ---------------- file registry (handles are small integers) ---------------- */
#define HG_MAX_FILES 256
typedef struct { FILE *fp; size_t rc; } HgFileSlot;
static HgFileSlot g_files[HG_MAX_FILES];
static HgMutex g_files_mu = HG_MUTEX_INIT;
static FILE *file_of(int64_t handle) {
    if (handle <= 0 || handle > HG_MAX_FILES) return NULL;
    return g_files[handle - 1].fp;
}
bool hg_rt_file_open(HgString path, bool create, int64_t *out_handle,
                     HgString *err_msg, int64_t *err_code) {
    FILE *fp = fopen(path.data, create ? "wb" : "rb");
    if (!fp) return set_err(err_msg, err_code);
    hg_os_mutex_lock(&g_files_mu);
    for (int i = 0; i < HG_MAX_FILES; i++) {
        if (!g_files[i].fp && g_files[i].rc == 0) {
            g_files[i].fp = fp;
            g_files[i].rc = 1;
            *out_handle = i + 1;
            hg_os_mutex_unlock(&g_files_mu);
            return true;
        }
    }
    hg_os_mutex_unlock(&g_files_mu);
    fclose(fp);
    *err_code = 0;
    *err_msg = hg_string_from_cstr("too many open files");
    return false;
}
static bool read_all(FILE *fp, HgString *out, HgString *err_msg, int64_t *err_code) {
    HgString s = hg_string_new();
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, fp)) > 0)
        hg_string_push_str(&s, (HgString){ chunk, n, NULL });
    if (ferror(fp)) {
        hg_string_drop(s);
        return set_err(err_msg, err_code);
    }
    *out = s;
    return true;
}
bool hg_rt_file_read_to_string(int64_t handle, HgString *out,
                               HgString *err_msg, int64_t *err_code) {
    FILE *fp = file_of(handle);
    if (!fp) {
        *err_code = 0;
        *err_msg = hg_string_from_cstr("file is closed");
        return false;
    }
    return read_all(fp, out, err_msg, err_code);
}
bool hg_rt_file_write(int64_t handle, HgString data, uint64_t *out_written,
                      HgString *err_msg, int64_t *err_code) {
    FILE *fp = file_of(handle);
    if (!fp) {
        *err_code = 0;
        *err_msg = hg_string_from_cstr("file is closed");
        return false;
    }
    size_t n = data.len ? fwrite(data.data, 1, data.len, fp) : 0;
    *out_written = n;
    if (n != data.len) return set_err(err_msg, err_code);
    return true;
}
bool hg_rt_file_sync(int64_t handle, HgString *err_msg, int64_t *err_code) {
    FILE *fp = file_of(handle);
    if (!fp) {
        *err_code = 0;
        *err_msg = hg_string_from_cstr("file is closed");
        return false;
    }
    if (fflush(fp) != 0) return set_err(err_msg, err_code);
#if defined(_WIN32)
    if (_commit(_fileno(fp)) != 0) return set_err(err_msg, err_code);
#else
    if (fsync(fileno(fp)) != 0) return set_err(err_msg, err_code);
#endif
    return true;
}
bool hg_rt_file_close(int64_t handle, HgString *err_msg, int64_t *err_code) {
    FILE *fp = file_of(handle);
    if (!fp) return true; /* idempotent: deinit after explicit close is fine */
    g_files[handle - 1].fp = NULL;
    if (fclose(fp) != 0) return set_err(err_msg, err_code);
    return true;
}
int64_t hg_rt_file_clone(int64_t handle) {
    hg_os_mutex_lock(&g_files_mu);
    if (handle > 0 && handle <= HG_MAX_FILES && g_files[handle - 1].rc > 0)
        g_files[handle - 1].rc++;
    hg_os_mutex_unlock(&g_files_mu);
    return handle;
}
bool hg_rt_file_release(int64_t handle, HgString *err_msg, int64_t *err_code) {
    if (handle <= 0 || handle > HG_MAX_FILES) return true;
    hg_os_mutex_lock(&g_files_mu);
    HgFileSlot *slot = &g_files[handle - 1];
    if (slot->rc > 0) slot->rc--;
    FILE *fp = NULL;
    if (slot->rc == 0 && slot->fp) { fp = slot->fp; slot->fp = NULL; }
    hg_os_mutex_unlock(&g_files_mu);
    if (fp && fclose(fp) != 0) return set_err(err_msg, err_code);
    return true;
}
bool hg_rt_fs_read_to_string(HgString path, HgString *out,
                             HgString *err_msg, int64_t *err_code) {
    FILE *fp = fopen(path.data, "rb");
    if (!fp) return set_err(err_msg, err_code);
    bool ok = read_all(fp, out, err_msg, err_code);
    fclose(fp);
    return ok;
}
bool hg_rt_fs_write_string(HgString path, HgString data,
                           HgString *err_msg, int64_t *err_code) {
    FILE *fp = fopen(path.data, "wb");
    if (!fp) return set_err(err_msg, err_code);
    size_t n = data.len ? fwrite(data.data, 1, data.len, fp) : 0;
    bool ok = n == data.len;
    if (!ok) set_err(err_msg, err_code);
    if (fclose(fp) != 0 && ok) ok = set_err(err_msg, err_code);
    return ok;
}
bool hg_rt_fs_exists(HgString path) {
#if defined(_WIN32)
    return _access(path.data, 0) == 0;
#else
    return access(path.data, F_OK) == 0;
#endif
}

static int dyn_elem_cmp(const void *a, const void *b) {
    const HgDyn *da = *(void *const *)a, *db = *(void *const *)b;
    if (!da->dict->cmp) hg_panic("dyn element without Ord");
    return da->dict->cmp(da->data, db->data);
}
void hg_list_sort_dyn(HgList *l) {
    hg_list_ensure_unique(l);
    if (l->buf && l->buf->len > 1)
        qsort(l->buf->items, l->buf->len, sizeof(void *), dyn_elem_cmp);
    *l = list_wrap(l->buf);
}

void hg_string_push_owned(HgString *s, HgString other) {
    hg_string_push_str(s, other);
    hg_string_drop(other);
}
HgString hg_string_debug_char(int32_t cp) {
    HgString s = hg_string_from_cstr("'");
    hg_string_push_owned(&s, hg_string_from_char(cp));
    hg_string_push_owned(&s, hg_string_from_cstr("'"));
    return s;
}
uint64_t hg_hash_u64(uint64_t x) {
    /* splitmix64 finalizer */
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}
uint64_t hg_hash_string(HgString s) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < s.len; i++) {
        h ^= (unsigned char)s.data[i];
        h *= 1099511628211ULL;
    }
    return h;
}
uint64_t hg_hash_mix(uint64_t h, uint64_t x) {
    return hg_hash_u64(h ^ (x + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)));
}

/* ---------------- concurrency: task / scope / channel (S7) ---------------- */
typedef struct HgTask {
    _Atomic size_t rc;
    HgThread thread;
    bool started;
    bool joined;          /* join/detach already performed (under mu) */
    bool done;
    bool panicked;
    void *result_box;     /* owned closure result Box or NULL */
    HgPanicInfo info;
    HgClosure closure;    /* owned until thread consumes it */
    HgMutex mu;
    HgCond cond;
} HgTask;

static void task_release_ref(HgTask *t) {
    if (atomic_fetch_sub_explicit(&t->rc, 1, memory_order_seq_cst) != 1) return;
    /* Last reference: thread must be finished (join/drop paths ensure the
       worker holds its own reference until it stores the result). */
    if (t->result_box) hg_box_release(t->result_box);
    hg_os_mutex_destroy(&t->mu);
    hg_os_cond_destroy(&t->cond);
    free(t);
}
static void *task_main(void *arg) {
    HgTask *t = arg;
    HgClosure c = t->closure;
    HgPanicFrame frame;
    hg_panic_push(&frame);
    void *volatile result = NULL;
    volatile bool panicked = false;
    HgPanicInfo info;
    memset(&info, 0, sizeof info);
    if (setjmp(frame.buf) == 0) {
        result = ((void *(*)(void *))c.fn)(c.env);
    } else {
        panicked = true;
        hg_panic_capture(&info);
    }
    hg_panic_pop(&frame);
    hg_closure_drop(c);
    hg_os_mutex_lock(&t->mu);
    t->result_box = (void *)result;
    t->panicked = panicked;
    t->info = info;
    t->done = true;
    hg_os_cond_broadcast(&t->cond);
    hg_os_mutex_unlock(&t->mu);
    atomic_fetch_sub_explicit(&g_active_tasks, 1, memory_order_seq_cst);
    task_release_ref(t); /* worker reference */
    return NULL;
}
void *hg_task_spawn(HgClosure closure) {
    HgTask *t = xmalloc(sizeof *t);
    memset(t, 0, sizeof *t);
    atomic_init(&t->rc, 2); /* handle + worker */
    t->closure = closure;
    hg_os_mutex_init(&t->mu);
    hg_os_cond_init(&t->cond);
    atomic_fetch_add_explicit(&g_active_tasks, 1, memory_order_seq_cst);
    if (!hg_os_thread_create(&t->thread, task_main, t)) {
        atomic_fetch_sub_explicit(&g_active_tasks, 1, memory_order_seq_cst);
        hg_closure_drop(closure);
        hg_os_mutex_destroy(&t->mu);
        hg_os_cond_destroy(&t->cond);
        free(t);
        hg_panic("task.spawn: cannot create thread");
    }
    t->started = true;
    return t;
}
void *hg_join_clone(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgTask *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_join_drop(void *p) {
    if (!p) return;
    HgTask *t = p;
    /* Detach semantics: dropping a handle never blocks; the worker keeps
       its reference and the result is dropped with the last reference. */
    hg_os_mutex_lock(&t->mu);
    if (t->started && !t->joined) {
        hg_os_thread_detach(t->thread);
        t->joined = true;
    }
    hg_os_mutex_unlock(&t->mu);
    task_release_ref(t);
}
bool hg_join_wait(void *p, void **result_box, HgPanicInfo *info) {
    HgTask *t = p;
    if (result_box) *result_box = NULL;
    hg_os_mutex_lock(&t->mu);
    bool need_join = t->started && !t->joined;
    if (need_join) t->joined = true;
    HgThread th = t->thread;
    hg_os_mutex_unlock(&t->mu);
    if (need_join) hg_os_thread_join(th);
    hg_os_mutex_lock(&t->mu);
    while (!t->done) hg_os_cond_wait(&t->cond, &t->mu);
    bool ok = !t->panicked;
    if (ok && result_box) {
        *result_box = t->result_box;
        t->result_box = NULL;
    }
    if (!ok && info) *info = t->info;
    hg_os_mutex_unlock(&t->mu);
    task_release_ref(t); /* consumes the caller's handle reference */
    return ok;
}

typedef struct HgScope {
    _Atomic size_t rc;
    HgMutex mu;
    HgTask **tasks;
    size_t len, cap;
} HgScope;
void *hg_scope_new(void) {
    HgScope *s = xmalloc(sizeof *s);
    atomic_init(&s->rc, 1);
    hg_os_mutex_init(&s->mu);
    s->tasks = NULL; s->len = s->cap = 0;
    return s;
}
void *hg_scope_clone(void *p) {
    if (p) atomic_fetch_add_explicit(&((HgScope *)p)->rc, 1, memory_order_seq_cst);
    return p;
}
void hg_scope_drop(void *p) {
    if (!p) return;
    HgScope *s = p;
    if (atomic_fetch_sub_explicit(&s->rc, 1, memory_order_seq_cst) != 1) return;
    for (size_t i = 0; i < s->len; i++) hg_join_drop(s->tasks[i]);
    free(s->tasks);
    hg_os_mutex_destroy(&s->mu);
    free(s);
}
void *hg_scope_spawn(void *scope, HgClosure closure) {
    HgScope *s = scope;
    void *handle = hg_task_spawn(closure);
    hg_os_mutex_lock(&s->mu);
    if (s->len == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->tasks = xrealloc(s->tasks, s->cap * sizeof *s->tasks);
    }
    s->tasks[s->len++] = hg_join_clone(handle); /* scope keeps its own ref */
    hg_os_mutex_unlock(&s->mu);
    return handle;
}
bool hg_scope_join_all(void *scope, HgPanicInfo *info) {
    HgScope *s = scope;
    bool ok = true;
    for (;;) {
        hg_os_mutex_lock(&s->mu);
        HgTask *t = s->len ? s->tasks[0] : NULL;
        if (t) {
            memmove(&s->tasks[0], &s->tasks[1], (s->len - 1) * sizeof *s->tasks);
            s->len--;
        }
        hg_os_mutex_unlock(&s->mu);
        if (!t) break;
        void *box = NULL;
        HgPanicInfo one;
        memset(&one, 0, sizeof one);
        if (!hg_join_wait(t, &box, &one)) {
            if (ok && info) *info = one; /* first panic wins (SPEC §9.1) */
            ok = false;
        }
        if (box) hg_box_release(box);
    }
    return ok;
}

/* Channel: bounded (cap>0, send blocks when full) or unbounded (cap==0).
   Element bytes are moved into heap slots; drop_elem runs for values
   still queued when the receiver goes away. */
void hg_rt_time_sleep_ns(uint64_t ns); /* defined below */
typedef struct HgChan {
    _Atomic size_t rc;        /* handle references (senders+receiver) */
    size_t elem_size;
    HgDropFn drop_elem;
    size_t capacity;          /* 0 = unbounded */
    void **queue;
    size_t qhead, qlen, qcap;
    size_t senders;
    size_t receivers;
    bool receiver_gone;
    HgMutex mu;
    HgCond not_empty;
    HgCond not_full;
} HgChan;
static void chan_release_ref(HgChan *ch) {
    if (atomic_fetch_sub_explicit(&ch->rc, 1, memory_order_seq_cst) != 1) return;
    for (size_t i = 0; i < ch->qlen; i++) {
        void *slot = ch->queue[(ch->qhead + i) % ch->qcap];
        if (ch->drop_elem) ch->drop_elem(slot);
        free(slot);
    }
    free(ch->queue);
    hg_os_mutex_destroy(&ch->mu);
    hg_os_cond_destroy(&ch->not_empty);
    hg_os_cond_destroy(&ch->not_full);
    free(ch);
}
void hg_channel_new(size_t elem_size, HgDropFn drop_elem, size_t capacity,
                    void **out_sender, void **out_receiver) {
    HgChan *ch = xmalloc(sizeof *ch);
    memset(ch, 0, sizeof *ch);
    atomic_init(&ch->rc, 2); /* one sender + receiver */
    ch->elem_size = elem_size;
    ch->drop_elem = drop_elem;
    ch->capacity = capacity;
    ch->senders = 1;
    ch->receivers = 1;
    hg_os_mutex_init(&ch->mu);
    hg_os_cond_init(&ch->not_empty);
    hg_os_cond_init(&ch->not_full);
    *out_sender = ch;
    *out_receiver = ch;
}
void *hg_sender_clone(void *p) {
    HgChan *ch = p;
    if (!ch) return NULL;
    atomic_fetch_add_explicit(&ch->rc, 1, memory_order_seq_cst);
    hg_os_mutex_lock(&ch->mu);
    ch->senders++;
    hg_os_mutex_unlock(&ch->mu);
    return ch;
}
void hg_sender_drop(void *p) {
    HgChan *ch = p;
    if (!ch) return;
    hg_os_mutex_lock(&ch->mu);
    if (ch->senders > 0) ch->senders--;
    if (ch->senders == 0) hg_os_cond_broadcast(&ch->not_empty);
    hg_os_mutex_unlock(&ch->mu);
    chan_release_ref(ch);
}
void *hg_receiver_clone(void *p) {
    HgChan *ch = p;
    if (!ch) return NULL;
    atomic_fetch_add_explicit(&ch->rc, 1, memory_order_seq_cst);
    hg_os_mutex_lock(&ch->mu);
    ch->receivers++;
    hg_os_mutex_unlock(&ch->mu);
    return ch;
}
void hg_receiver_drop(void *p) {
    HgChan *ch = p;
    if (!ch) return;
    hg_os_mutex_lock(&ch->mu);
    if (ch->receivers > 0) ch->receivers--;
    if (ch->receivers == 0) ch->receiver_gone = true;
    hg_os_cond_broadcast(&ch->not_full);
    hg_os_cond_broadcast(&ch->not_empty);
    hg_os_mutex_unlock(&ch->mu);
    chan_release_ref(ch);
}
static bool chan_push_locked(HgChan *ch, const void *elem) {
    if (ch->qlen == ch->qcap) {
        size_t ncap = ch->qcap ? ch->qcap * 2 : 8;
        void **nq = xmalloc(ncap * sizeof *nq);
        for (size_t i = 0; i < ch->qlen; i++)
            nq[i] = ch->queue[(ch->qhead + i) % ch->qcap];
        free(ch->queue);
        ch->queue = nq; ch->qcap = ncap; ch->qhead = 0;
    }
    void *slot = xmalloc(ch->elem_size ? ch->elem_size : 1);
    if (ch->elem_size) memcpy(slot, elem, ch->elem_size);
    ch->queue[(ch->qhead + ch->qlen) % ch->qcap] = slot;
    ch->qlen++;
    hg_os_cond_signal(&ch->not_empty);
    return true;
}
bool hg_channel_send(void *sender, const void *elem) {
    HgChan *ch = sender;
    hg_os_mutex_lock(&ch->mu);
    while (!ch->receiver_gone && ch->capacity > 0 && ch->qlen >= ch->capacity)
        hg_os_cond_wait(&ch->not_full, &ch->mu);
    bool ok = !ch->receiver_gone;
    if (ok) chan_push_locked(ch, elem);
    hg_os_mutex_unlock(&ch->mu);
    return ok;
}
bool hg_channel_try_send(void *sender, const void *elem, int *state) {
    HgChan *ch = sender;
    hg_os_mutex_lock(&ch->mu);
    bool ok = false;
    if (ch->receiver_gone) *state = 2;
    else if (ch->capacity > 0 && ch->qlen >= ch->capacity) *state = 1;
    else { chan_push_locked(ch, elem); *state = 0; ok = true; }
    hg_os_mutex_unlock(&ch->mu);
    return ok;
}
static bool chan_pop_locked(HgChan *ch, void *out) {
    if (ch->qlen == 0) return false;
    void *slot = ch->queue[ch->qhead];
    ch->qhead = (ch->qhead + 1) % ch->qcap;
    ch->qlen--;
    if (ch->elem_size) memcpy(out, slot, ch->elem_size);
    free(slot);
    hg_os_cond_signal(&ch->not_full);
    return true;
}
bool hg_channel_recv(void *receiver, void *out) {
    HgChan *ch = receiver;
    hg_os_mutex_lock(&ch->mu);
    while (ch->qlen == 0 && ch->senders > 0 && !ch->receiver_gone)
        hg_os_cond_wait(&ch->not_empty, &ch->mu);
    bool ok = chan_pop_locked(ch, out);
    hg_os_mutex_unlock(&ch->mu);
    return ok;
}
bool hg_channel_try_recv(void *receiver, void *out, int *state) {
    HgChan *ch = receiver;
    hg_os_mutex_lock(&ch->mu);
    bool ok = chan_pop_locked(ch, out);
    *state = ok ? 0 : (ch->senders == 0 ? 2 : 1);
    hg_os_mutex_unlock(&ch->mu);
    return ok;
}
int64_t hg_chan_select_any(void **receivers, int64_t count, void *out) {
    if (count <= 0) return -1;
    /* v1: round-robin polling with 100us backoff. A condvar fan-in
       needs a shared waiter list in HgChan; polling keeps the ABI
       unchanged and is correct, at up to ~100us wakeup latency. */
    static _Atomic int64_t start_counter;
    int64_t start = atomic_fetch_add_explicit(&start_counter, 1,
                                              memory_order_relaxed);
    for (;;) {
        bool any_open = false;
        for (int64_t k = 0; k < count; k++) {
            int64_t i = (start + k) % count;
            int state = 1;
            if (hg_channel_try_recv(receivers[i], out, &state)) return i;
            if (state != 2) any_open = true;
        }
        if (!any_open) return -1;
        hg_rt_time_sleep_ns(100000);
    }
}
void hg_elem_clone_sender(void *elem) { *(void **)elem = hg_sender_clone(*(void **)elem); }
void hg_elem_drop_sender(void *elem) { hg_sender_drop(*(void **)elem); }
void hg_elem_clone_receiver(void *elem) { *(void **)elem = hg_receiver_clone(*(void **)elem); }
void hg_elem_drop_receiver(void *elem) { hg_receiver_drop(*(void **)elem); }
void hg_elem_clone_join(void *elem) { *(void **)elem = hg_join_clone(*(void **)elem); }
void hg_elem_drop_join(void *elem) { hg_join_drop(*(void **)elem); }
void hg_elem_clone_scope(void *elem) { *(void **)elem = hg_scope_clone(*(void **)elem); }
void hg_elem_drop_scope(void *elem) { hg_scope_drop(*(void **)elem); }

/* ---- S8 FFI / unsafe (SPEC §11) ---- */
void *hg_mem_alloc(size_t count, size_t elem_size, const char *file, int line, int col) {
    if (count == 0 || elem_size == 0) return NULL;
    if (count > SIZE_MAX / elem_size)
        hg_panic_at(file, line, col, "mem.alloc size overflow");
    void *p = malloc(count * elem_size);
    if (!p) hg_panic_at(file, line, col, "mem.alloc out of memory");
    return p;
}
void hg_mem_free(void *p) { free(p); }
void *hg_list_get_unchecked(HgList list, size_t i) { return list.items[i]; }
void *hg_span_get_unchecked(HgSpan span, size_t i) {
    if (span.boxed) return ((void **)span.data)[i];
    return (char *)span.data + i * span.elem_size;
}
bool hg_cstring_from_string(HgString s, HgString *out) {
    if (s.len && memchr(s.data, '\0', s.len)) return false;
    *out = hg_string_clone(s);
    return true;
}
HgString hg_cstr_from_ptr(const uint8_t *p) {
    if (!p) return hg_string_new();
    return hg_string_from_cstr((const char *)p);
}
uint8_t *hg_cstring_as_ptr(HgString s) {
    /* buffer is NUL-terminated; mutating through this pointer is the
       caller's unsafe responsibility (COW aliases would observe it) */
    return (uint8_t *)(s.data ? s.data : "");
}
typedef struct {
    _Atomic size_t rc;
    void *ptr;
    void (*deleter)(void *);
} HgCBox;
void *hg_cbox_new(void *ptr, void (*deleter)(void *)) {
    HgCBox *b = malloc(sizeof *b);
    if (!b) hg_panic("CBox out of memory");
    atomic_init(&b->rc, 1);
    b->ptr = ptr;
    b->deleter = deleter;
    return b;
}
void *hg_cbox_clone(void *box) {
    if (box) atomic_fetch_add_explicit(&((HgCBox *)box)->rc, 1, memory_order_seq_cst);
    return box;
}
void hg_cbox_drop(void *box) {
    if (!box) return;
    HgCBox *b = box;
    if (atomic_fetch_sub_explicit(&b->rc, 1, memory_order_seq_cst) == 1) {
        if (b->deleter) b->deleter(b->ptr);
        free(b);
    }
}
void *hg_cbox_as_ptr(void *box) { return box ? ((HgCBox *)box)->ptr : NULL; }
void hg_elem_clone_cbox(void *elem) { *(void **)elem = hg_cbox_clone(*(void **)elem); }
void hg_elem_drop_cbox(void *elem) { hg_cbox_drop(*(void **)elem); }
void hg_ffi_panic_abort(void) {
    HgPanicInfo info;
    if (hg_panic_capture(&info))
        fprintf(stderr, "panic: %s\n  --> %s:%d:%d\n"
                        "heng: panic across FFI boundary, aborting\n",
                info.msg, info.file, info.line, info.col);
    else
        fprintf(stderr, "heng: panic across FFI boundary, aborting\n");
    fflush(stderr);
    abort();
}

/* ---------------- std.time / std.process (SPEC §12.3) ---------------- */
static int g_argc;
static char **g_argv;
void hg_rt_set_args(int argc, char **argv) { g_argc = argc; g_argv = argv; }

#if defined(_WIN32)
#include <windows.h>
int64_t hg_rt_time_now_ns(void) {
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (int64_t)((now.QuadPart / freq.QuadPart) * 1000000000LL +
                     (now.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
}
void hg_rt_time_sleep_ns(uint64_t ns) {
    Sleep((DWORD)((ns + 999999) / 1000000));
}
#else
#include <time.h>
int64_t hg_rt_time_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
void hg_rt_time_sleep_ns(uint64_t ns) {
    struct timespec req = { (time_t)(ns / 1000000000ULL),
                            (long)(ns % 1000000000ULL) };
    while (nanosleep(&req, &req) != 0 && errno == EINTR) { }
}
#endif

HgList hg_rt_process_args(void) {
    HgList out = hg_list_new_typed(sizeof(HgString),
                                   hg_elem_clone_string, hg_elem_drop_string);
    for (int i = 0; i < g_argc; i++) {
        HgString s = hg_string_from_cstr(g_argv[i] ? g_argv[i] : "");
        hg_list_push_copy(&out, &s, sizeof s);
    }
    return out;
}
void hg_rt_process_exit(int64_t code) {
    fflush(stdout);
    fflush(stderr);
    exit((int)code);
}

#if defined(_WIN32)
/* CreateProcess pipe capture not yet implemented (docs/WINDOWS.md);
   fail as io.Error instead of silently misbehaving. */
bool hg_rt_process_run(HgString cmd, HgList args, int64_t *out_status,
                       HgString *out_stdout, HgString *out_stderr,
                       HgString *err_msg, int64_t *err_code) {
    (void)cmd; (void)args; (void)out_status; (void)out_stdout; (void)out_stderr;
    *err_code = 0;
    *err_msg = hg_string_from_cstr("process.run not yet implemented on Windows");
    return false;
}
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <poll.h>
bool hg_rt_process_run(HgString cmd, HgList args, int64_t *out_status,
                       HgString *out_stdout, HgString *out_stderr,
                       HgString *err_msg, int64_t *err_code) {
    size_t nargs = hg_list_len(args);
    char **argv = xmalloc((nargs + 2) * sizeof(char *));
    argv[0] = cmd.data;
    for (size_t i = 0; i < nargs; i++)
        argv[i + 1] = ((HgString *)hg_list_get(args, i))->data;
    argv[nargs + 1] = NULL;
    int out_pipe[2], err_pipe[2];
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        free(argv);
        return set_err(err_msg, err_code);
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        free(argv);
        return set_err(err_msg, err_code);
    }
    if (pid == 0) {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        execvp(cmd.data, argv);
        _exit(127);
    }
    free(argv);
    close(out_pipe[1]);
    close(err_pipe[1]);
    HgString so = hg_string_new(), se = hg_string_new();
    struct pollfd fds[2] = { { out_pipe[0], POLLIN, 0 },
                             { err_pipe[0], POLLIN, 0 } };
    int open_fds = 2;
    while (open_fds > 0) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0) continue;
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                char chunk[4096];
                ssize_t n = read(fds[i].fd, chunk, sizeof chunk);
                if (n > 0) {
                    hg_string_push_str(i == 0 ? &so : &se,
                                       (HgString){ chunk, (size_t)n, NULL });
                } else {
                    close(fds[i].fd);
                    fds[i].fd = -1;
                    open_fds--;
                }
            }
        }
    }
    for (int i = 0; i < 2; i++)
        if (fds[i].fd >= 0) close(fds[i].fd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    if (WIFEXITED(status)) *out_status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) *out_status = 128 + WTERMSIG(status);
    else *out_status = 1;
    *out_stdout = so;
    *out_stderr = se;
    return true;
}
#endif

void *hg_static_get(void **slot, void *(*init)(void)) {
    static HgMutex mu = HG_MUTEX_INIT;
    hg_os_mutex_lock(&mu);
    if (!*slot) *slot = init();
    void *v = *slot;
    hg_os_mutex_unlock(&mu);
    return v;
}
