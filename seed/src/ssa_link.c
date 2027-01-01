#include "ssa.h"
#include "ssa_emit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Self-contained ELF64 linker for the fast backend (M3-b).
   Inputs: SSA module (per-function emitted blobs + data) and the
   precompiled runtime objects (heng_rt.o + heng_fast_rt.o, function
   sections, local-exec TLS). Output: ET_DYN PIE, dynamic dependency
   libc (+libm for extern math), PT_TLS, BIND_NOW PLT/GOT, section
   GC by symbol reachability. No system cc/ld is invoked.
   Targets: 0 = x86_64, 1 = aarch64 (same object model). */

typedef struct {
    char *name;
    int kind;          /* 0 text 1 rodata 2 data 3 bss 4 tdata 5 tbss 6 init */
    const uint8_t *bytes;
    size_t len;
    size_t size;
    size_t align;
    uint64_t addr;
    int marked;
    int obj;
    int sec;
} Item;

typedef struct {
    char *name;
    int item;
    uint64_t value;
    int bind;
    int type;
    int common;
    int dyn_index;
    int need_plt, need_got;
    uint64_t plt_addr, got_addr;
} Sym;

typedef struct {
    size_t item;
    size_t offset;
    uint32_t type;
    int sym;
    int64_t addend;
    int sec_item;
} Reloc;
#define R_SSA_PC32 0x10000
#define R_SSA_ABS64 0x10001
#define R_SSA_ADRP 0x10002
#define R_SSA_ADD12 0x10003

typedef struct {
    uint8_t *data;
    size_t len;
    int nsec;
    struct Sec {
        char *name;
        uint32_t type;
        uint64_t flags, offset, size, link, info, align, entsize;
        int item;
    } *secs;
    int nsym;
    struct OSym {
        char *name;
        uint8_t info;
        uint16_t shndx;
        uint64_t value, size;
        int sym;
    } *syms;
} Obj;

typedef struct {
    int target;
    Item *items; size_t nitems, items_cap;
    Sym *syms; size_t nsyms, syms_cap;
    int *sym_hash; size_t sym_hash_cap; /* open addressing, idx+1 */
    Reloc *relocs; size_t nrelocs, relocs_cap;
    size_t *item_reloc_off; int *item_reloc_list; /* adjacency */
    Obj objs[2];
    int nobjs;
    char err[512];
} Link;

static void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz);
    if (!p) { fprintf(stderr, "heng: out of memory\n"); exit(2); }
    return p;
}
static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) { fprintf(stderr, "heng: out of memory\n"); exit(2); }
    return p;
}
static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xcalloc(1, n);
    memcpy(p, s, n);
    return p;
}
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static int add_item(Link *lk, const char *name, int kind,
                    const uint8_t *bytes, size_t len, size_t size,
                    size_t align, int obj, int sec) {
    if (lk->nitems == lk->items_cap) {
        lk->items_cap = lk->items_cap ? lk->items_cap * 2 : 256;
        lk->items = xrealloc(lk->items, lk->items_cap * sizeof *lk->items);
    }
    Item *it = &lk->items[lk->nitems];
    memset(it, 0, sizeof *it);
    it->name = xstrdup(name);
    it->kind = kind; it->bytes = bytes; it->len = len; it->size = size;
    it->align = align ? align : 1; it->obj = obj; it->sec = sec;
    return (int)lk->nitems++;
}
static uint64_t sym_hash_of(const char *name) {
    uint64_t h = 1469598103934665603ULL;
    while (*name) { h ^= (uint8_t)*name++; h *= 1099511628211ULL; }
    return h;
}
static void sym_hash_grow(Link *lk) {
    size_t ncap = lk->sym_hash_cap ? lk->sym_hash_cap * 2 : 1024;
    int *nt = xcalloc(ncap, sizeof(int));
    for (size_t i = 0; i < lk->nsyms; i++) {
        size_t j = (size_t)sym_hash_of(lk->syms[i].name) & (ncap - 1);
        while (nt[j]) j = (j + 1) & (ncap - 1);
        nt[j] = (int)i + 1;
    }
    free(lk->sym_hash);
    lk->sym_hash = nt; lk->sym_hash_cap = ncap;
}
static int find_sym(Link *lk, const char *name) {
    if (!lk->sym_hash_cap) return -1;
    size_t j = (size_t)sym_hash_of(name) & (lk->sym_hash_cap - 1);
    while (lk->sym_hash[j]) {
        int i = lk->sym_hash[j] - 1;
        if (strcmp(lk->syms[i].name, name) == 0) return i;
        j = (j + 1) & (lk->sym_hash_cap - 1);
    }
    return -1;
}
static int add_sym(Link *lk, const char *name) {
    int i = find_sym(lk, name);
    if (i >= 0) return i;
    if ((lk->nsyms + 1) * 10 > lk->sym_hash_cap * 7) sym_hash_grow(lk);
    if (lk->nsyms == lk->syms_cap) {
        lk->syms_cap = lk->syms_cap ? lk->syms_cap * 2 : 256;
        lk->syms = xrealloc(lk->syms, lk->syms_cap * sizeof *lk->syms);
    }
    Sym *s = &lk->syms[lk->nsyms];
    memset(s, 0, sizeof *s);
    s->name = xstrdup(name);
    s->item = -1; s->bind = 1;
    int idx = (int)lk->nsyms++;
    size_t j = (size_t)sym_hash_of(name) & (lk->sym_hash_cap - 1);
    while (lk->sym_hash[j]) j = (j + 1) & (lk->sym_hash_cap - 1);
    lk->sym_hash[j] = idx + 1;
    return idx;
}
static void add_reloc(Link *lk, size_t item, size_t offset, uint32_t type,
                      int sym, int64_t addend, int sec_item) {
    if (lk->nrelocs == lk->relocs_cap) {
        lk->relocs_cap = lk->relocs_cap ? lk->relocs_cap * 2 : 1024;
        lk->relocs = xrealloc(lk->relocs, lk->relocs_cap * sizeof *lk->relocs);
    }
    lk->relocs[lk->nrelocs++] = (Reloc){ item, offset, type, sym, addend,
                                         sec_item };
}

static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}
static int locate_rt(Link *lk, char *dir, size_t dirsz) {
    const char *tname = lk->target == 0 ? "x86_64" : "aarch64";
    const char *env = getenv("HENG_FAST_RT_DIR");
    char cand[1024];
    if (env && *env) {
        snprintf(cand, sizeof cand, "%s/%s/heng_rt.o", env, tname);
        if (file_exists(cand)) {
            snprintf(dir, dirsz, "%s/%s", env, tname);
            return 0;
        }
        snprintf(cand, sizeof cand, "%s/heng_rt.o", env);
        if (file_exists(cand)) { snprintf(dir, dirsz, "%s", env); return 0; }
    }
    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) *slash = 0;
        const char *rel[] = { "fast-rt", "../build/fast-rt", NULL };
        for (int i = 0; rel[i]; i++) {
            snprintf(cand, sizeof cand, "%.700s/%s/%s/heng_rt.o", exe, rel[i],
                     tname);
            if (file_exists(cand)) {
                snprintf(dir, dirsz, "%.700s/%s/%s", exe, rel[i], tname);
                return 0;
            }
        }
    }
    snprintf(cand, sizeof cand, "build/fast-rt/%s/heng_rt.o", tname);
    if (file_exists(cand)) {
        snprintf(dir, dirsz, "build/fast-rt/%s", tname);
        return 0;
    }
    snprintf(lk->err, sizeof lk->err,
             "找不到快速后端运行时对象（build/fast-rt/%s/）；先运行 make%s",
             tname, lk->target ? " fast-rt-aarch64" : "");
    return -1;
}

static int parse_obj(Link *lk, const char *path, int objidx) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(lk->err, sizeof lk->err, "无法打开运行时对象 %.400s", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long flen = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = xcalloc(1, (size_t)flen);
    if (fread(data, 1, (size_t)flen, f) != (size_t)flen) {
        fclose(f);
        snprintf(lk->err, sizeof lk->err, "读取运行时对象失败 %.400s", path);
        return -1;
    }
    fclose(f);
    if (flen < 64 || memcmp(data, "\x7f""ELF", 4) != 0 || data[4] != 2 ||
        data[5] != 1 || rd16(data + 16) != 1) {
        snprintf(lk->err, sizeof lk->err, "%.400s 不是 ELF64 可重定位对象", path);
        return -1;
    }
    uint16_t machine = rd16(data + 18);
    uint16_t want = lk->target == 0 ? 62 : 183;
    if (machine != want) {
        snprintf(lk->err, sizeof lk->err,
                 "%.400s 机器类型 %d 与目标不符（期望 %d）", path, machine, want);
        return -1;
    }
    Obj *o = &lk->objs[objidx];
    o->data = data;
    o->len = (size_t)flen;
    uint64_t shoff = rd64(data + 40);
    int shentsize = rd16(data + 58);
    int nsec = rd16(data + 60);
    int shstrndx = rd16(data + 62);
    if (nsec == 0) nsec = (int)rd64(data + shoff + 32);
    if (shstrndx == 0xffff) shstrndx = (int)rd32(data + shoff + 40);
    o->nsec = nsec;
    o->secs = xcalloc((size_t)nsec, sizeof *o->secs);
    const uint8_t *shstr = NULL;
    if (shstrndx < nsec) {
        const uint8_t *sh = data + shoff + (size_t)shstrndx * shentsize;
        shstr = data + rd64(sh + 24);
    }
    for (int i = 0; i < nsec; i++) {
        const uint8_t *sh = data + shoff + (size_t)i * shentsize;
        struct Sec *s = &o->secs[i];
        s->name = xstrdup(shstr ? (const char *)shstr + rd32(sh) : "");
        s->type = rd32(sh + 4);
        s->flags = rd64(sh + 8);
        s->offset = rd64(sh + 24);
        s->size = rd64(sh + 32);
        s->link = rd32(sh + 40);
        s->info = rd32(sh + 44);
        s->align = rd64(sh + 48);
        s->entsize = rd64(sh + 56);
        s->item = -1;
    }
    for (int i = 0; i < nsec; i++) {
        struct Sec *s = &o->secs[i];
        if (!(s->flags & 0x2)) continue;
        if (s->type == 7) continue;
        if (strcmp(s->name, ".eh_frame") == 0 ||
            strcmp(s->name, ".gcc_except_table") == 0)
            continue;
        int kind;
        if (s->flags & 0x400)
            kind = s->type == 8 ? 5 : 4;
        else if (s->type == 14 || s->type == 15)
            kind = 6;
        else if (s->flags & 0x4)
            kind = 0;
        else if (s->flags & 0x1)
            kind = s->type == 8 ? 3 : 2;
        else
            kind = 1;
        const uint8_t *bytes = s->type == 8 ? NULL : data + s->offset;
        size_t len = s->type == 8 ? 0 : (size_t)s->size;
        s->item = add_item(lk, s->name, kind, bytes, len, (size_t)s->size,
                           (size_t)s->align, objidx, i);
        if (s->flags & 0x200000) lk->items[s->item].marked = 1;
        if (kind == 6) lk->items[s->item].marked = 1;
    }
    for (int i = 0; i < nsec; i++) {
        struct Sec *s = &o->secs[i];
        if (s->type != 2) continue;
        struct Sec *strs = &o->secs[s->link];
        const char *strtab = (const char *)data + strs->offset;
        int nsym = (int)(s->size / 24);
        o->nsym = nsym;
        o->syms = xcalloc((size_t)nsym, sizeof *o->syms);
        for (int j = 0; j < nsym; j++) {
            const uint8_t *sp = data + s->offset + (size_t)j * 24;
            struct OSym *os = &o->syms[j];
            os->name = xstrdup(strtab + rd32(sp));
            os->info = sp[4];
            os->shndx = rd16(sp + 6);
            os->value = rd64(sp + 8);
            os->size = rd64(sp + 16);
            os->sym = -1;
            int bind = os->info >> 4;
            if (bind == 0) continue;
            if (!os->name[0]) continue;
            int si = add_sym(lk, os->name);
            os->sym = si;
            Sym *gs = &lk->syms[si];
            gs->type = os->info & 0xf;
            if (os->shndx == 0xfff2) {
                if (gs->item < 0 && !gs->common) {
                    gs->common = 1;
                    gs->value = os->size;
                    gs->bind = bind;
                }
            } else if (os->shndx != 0 && os->shndx < nsec &&
                       o->secs[os->shndx].item >= 0) {
                int item = o->secs[os->shndx].item;
                if (gs->item < 0 || (gs->bind == 2 && bind == 1)) {
                    gs->item = item;
                    gs->value = os->value;
                    gs->bind = bind;
                    gs->common = 0;
                }
            } else if (gs->item < 0 && !gs->common) {
                gs->bind = bind;
            }
        }
    }
    return 0;
}

static void collect_relocs(Link *lk, int objidx) {
    Obj *o = &lk->objs[objidx];
    for (int i = 0; i < o->nsec; i++) {
        struct Sec *s = &o->secs[i];
        if (s->type != 4) continue;
        struct Sec *target = &o->secs[s->info];
        if (target->item < 0) continue;
        size_t n = (size_t)(s->size / 24);
        for (size_t j = 0; j < n; j++) {
            const uint8_t *rp = o->data + s->offset + j * 24;
            uint64_t off = rd64(rp);
            uint64_t info = rd64(rp + 8);
            int64_t addend = (int64_t)rd64(rp + 16);
            uint32_t type = (uint32_t)info;
            int osymidx = (int)(info >> 32);
            struct OSym *os = &o->syms[osymidx];
            int bind = os->info >> 4;
            if (bind == 0) {
                if (os->shndx >= o->nsec || o->secs[os->shndx].item < 0)
                    continue;
                int sec_item = o->secs[os->shndx].item;
                add_reloc(lk, (size_t)target->item, (size_t)off, type, -1,
                          addend + (int64_t)os->value, sec_item);
            } else {
                add_reloc(lk, (size_t)target->item, (size_t)off, type,
                          os->sym, addend, -1);
            }
        }
    }
}

static void mark_item(Link *lk, int item);
static void mark_sym(Link *lk, int si) {
    if (si < 0) return;
    Sym *s = &lk->syms[si];
    if (s->item >= 0) mark_item(lk, s->item);
}
static void mark_item(Link *lk, int item) {
    if (item < 0 || lk->items[item].marked) return;
    lk->items[item].marked = 1;
    if (lk->item_reloc_off) {
        for (size_t k = lk->item_reloc_off[item];
             k < lk->item_reloc_off[item + 1]; k++) {
            Reloc *r = &lk->relocs[lk->item_reloc_list[k]];
            if (r->sym >= 0) mark_sym(lk, r->sym);
            else if (r->sec_item >= 0) mark_item(lk, r->sec_item);
        }
        return;
    }
    for (size_t i = 0; i < lk->nrelocs; i++) {
        Reloc *r = &lk->relocs[i];
        if ((int)r->item != item) continue;
        if (r->sym >= 0) mark_sym(lk, r->sym);
        else if (r->sec_item >= 0) mark_item(lk, r->sec_item);
    }
}
static void build_reloc_adjacency(Link *lk) {
    lk->item_reloc_off = xcalloc(lk->nitems + 1, sizeof(size_t));
    for (size_t i = 0; i < lk->nrelocs; i++)
        lk->item_reloc_off[lk->relocs[i].item + 1]++;
    for (size_t i = 0; i < lk->nitems; i++)
        lk->item_reloc_off[i + 1] += lk->item_reloc_off[i];
    lk->item_reloc_list = xcalloc(lk->nrelocs ? lk->nrelocs : 1,
                                  sizeof(int));
    size_t *cur = xcalloc(lk->nitems, sizeof(size_t));
    memcpy(cur, lk->item_reloc_off, lk->nitems * sizeof(size_t));
    for (size_t i = 0; i < lk->nrelocs; i++)
        lk->item_reloc_list[cur[lk->relocs[i].item]++] = (int)i;
    free(cur);
}

typedef struct {
    uint8_t *buf;
    size_t len, cap;
} Out;
static void out_reserve(Out *o, size_t n) {
    if (o->len + n > o->cap) {
        size_t nc = o->cap ? o->cap * 2 : 65536;
        while (nc < o->len + n) nc *= 2;
        o->buf = xrealloc(o->buf, nc);
        memset(o->buf + o->len, 0, nc - o->len);
        o->cap = nc;
    }
}
static void out_put(Out *o, size_t off, const void *p, size_t n) {
    if (off + n > o->len) {
        out_reserve(o, off + n - o->len);
        o->len = off + n;
    }
    if (n) memcpy(o->buf + off, p, n);
}
static void out_u64(Out *o, size_t off, uint64_t v) { out_put(o, off, &v, 8); }
static void out_u32(Out *o, size_t off, uint32_t v) { out_put(o, off, &v, 4); }
static size_t align_up(size_t v, size_t a) {
    return a <= 1 ? v : (v + a - 1) & ~(a - 1);
}


/* ---- incremental per-function blob cache (M3-b batch 5) ----
   Key: hg_ssa_fn_hash(fn, target) (includes backend version seed).
   Dir: $HENG_FAST_CACHE or ~/.cache/heng/fast/<target>;
   HENG_FAST_NO_CACHE=1 disables; HENG_FAST_CACHE_STATS=1 reports
   hits/misses to stderr. Storage: pack files pack-*.hgp, one per
   build that had misses (per-function files cost ~1k syscalls per
   build and dominated cold time). Record: magic HGP1, u64 hash,
   u32 len, u32 nrelocs, u32 total, code bytes, relocs {u32 off,
   u32 kind, i64 addend, u32 symlen, sym bytes}. The index is built
   by scanning record headers once per link. Corrupt records are
   misses. Packs accumulate; delete the dir to reset (compaction is
   future work, noted in docs/FAST-BACKEND.md). */
#include <dirent.h>
static int g_cache_hits, g_cache_misses;

typedef struct {
    uint64_t hash;
    int pack;          /* index into g_cache_packs */
    long offset;       /* record offset in pack file */
} CacheEnt;
static CacheEnt *g_cache_ents;
static size_t g_cache_nents, g_cache_ents_cap;
static char (*g_cache_packs)[1400];
static FILE **g_cache_files;
static int g_cache_npacks;
static int g_cache_indexed;
static uint8_t *g_cache_pending;      /* records to flush */
static size_t g_cache_pending_len, g_cache_pending_cap;

static void cache_dir(int target, char *buf, size_t cap) {
    const char *env = getenv("HENG_FAST_CACHE");
    if (env && *env) {
        snprintf(buf, cap, "%s/%s", env, target ? "aarch64" : "x86_64");
        return;
    }
    const char *home = getenv("HOME");
    snprintf(buf, cap, "%s/.cache/heng/fast/%s", home ? home : "/tmp",
             target ? "aarch64" : "x86_64");
}
static void mkdir_p(const char *path) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}
static void cache_index(const char *dir) {
    if (g_cache_indexed) return;
    g_cache_indexed = 1;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t nl = strlen(de->d_name);
        if (nl < 9 || strncmp(de->d_name, "pack-", 5) != 0 ||
            strcmp(de->d_name + nl - 4, ".hgp") != 0)
            continue;
        g_cache_packs = xrealloc(g_cache_packs,
                                 (g_cache_npacks + 1) * sizeof *g_cache_packs);
        g_cache_files = xrealloc(g_cache_files,
                                 (g_cache_npacks + 1) * sizeof *g_cache_files);
        snprintf(g_cache_packs[g_cache_npacks], 1400, "%s/%s", dir,
                 de->d_name);
        g_cache_files[g_cache_npacks] = NULL;
        int pack = g_cache_npacks++;
        FILE *f = fopen(g_cache_packs[pack], "rb");
        if (!f) continue;
        for (;;) {
            long off = ftell(f);
            uint8_t hdr[24];
            if (fread(hdr, 1, 24, f) != 24) break;
            if (memcmp(hdr, "HGP1", 4) != 0) break;
            uint64_t h; uint32_t total;
            memcpy(&h, hdr + 4, 8); memcpy(&total, hdr + 20, 4);
            if (total < 24 || total > (256u << 20)) break;
            if (g_cache_nents == g_cache_ents_cap) {
                g_cache_ents_cap = g_cache_ents_cap
                                 ? g_cache_ents_cap * 2 : 1024;
                g_cache_ents = xrealloc(g_cache_ents,
                    g_cache_ents_cap * sizeof *g_cache_ents);
            }
            g_cache_ents[g_cache_nents++] =
                (CacheEnt){ h, pack, off };
            if (fseek(f, off + (long)total, SEEK_SET) != 0) break;
        }
        fclose(f);
    }
    closedir(d);
}
static int cache_load(const char *dir, uint64_t hash, EmitBlob *out) {
    cache_index(dir);
    CacheEnt *ent = NULL;
    for (size_t i = 0; i < g_cache_nents; i++)
        if (g_cache_ents[i].hash == hash) { ent = &g_cache_ents[i]; break; }
    if (!ent) return 0;
    FILE **fp = &g_cache_files[ent->pack];
    if (!*fp) *fp = fopen(g_cache_packs[ent->pack], "rb");
    if (!*fp) return 0;
    FILE *f = *fp;
    if (fseek(f, ent->offset, SEEK_SET) != 0) return 0;
    uint8_t hdr[24];
    int ok = fread(hdr, 1, 24, f) == 24 && memcmp(hdr, "HGP1", 4) == 0;
    uint64_t h = 0; uint32_t len = 0, nrel = 0;
    if (ok) {
        memcpy(&h, hdr + 4, 8); memcpy(&len, hdr + 12, 4);
        memcpy(&nrel, hdr + 16, 4);
        ok = h == hash && len <= (64u << 20) && nrel <= (1u << 20);
    }
    if (ok) {
        uint8_t *bytes = malloc(len ? len : 1);
        ok = fread(bytes, 1, len, f) == len;
        if (ok) emit_blob_put(out, bytes, len);
        free(bytes);
    }
    for (uint32_t i = 0; ok && i < nrel; i++) {
        uint8_t rh[20];
        ok = fread(rh, 1, 20, f) == 20;
        if (!ok) break;
        uint32_t off, kind, symlen; int64_t addend;
        memcpy(&off, rh, 4); memcpy(&kind, rh + 4, 4);
        memcpy(&addend, rh + 8, 8); memcpy(&symlen, rh + 16, 4);
        if (symlen > 4096 || off > len) { ok = 0; break; }
        char *sym = malloc(symlen + 1);
        ok = fread(sym, 1, symlen, f) == symlen;
        if (ok) {
            sym[symlen] = 0;
            emit_blob_reloc(out, off, (int)kind, sym, addend);
            /* sym intentionally leaked: reloc names live for the
               link duration, same as arena strings elsewhere */
        } else free(sym);
    }
    if (!ok) { emit_blob_free(out); emit_blob_init(out); }
    return ok;
}
static void cache_pending_put(const void *p, size_t n) {
    if (g_cache_pending_len + n > g_cache_pending_cap) {
        size_t nc = g_cache_pending_cap ? g_cache_pending_cap * 2 : 65536;
        while (nc < g_cache_pending_len + n) nc *= 2;
        g_cache_pending = xrealloc(g_cache_pending, nc);
        g_cache_pending_cap = nc;
    }
    memcpy(g_cache_pending + g_cache_pending_len, p, n);
    g_cache_pending_len += n;
}
static void cache_store(const char *dir, uint64_t hash, EmitBlob *b) {
    (void)dir;
    size_t total = 24 + b->len;
    for (size_t i = 0; i < b->nrelocs; i++)
        total += 20 + strlen(b->relocs[i].sym);
    uint8_t hdr[24];
    memcpy(hdr, "HGP1", 4);
    memcpy(hdr + 4, &hash, 8);
    uint32_t len = (uint32_t)b->len, nrel = (uint32_t)b->nrelocs;
    uint32_t tot = (uint32_t)total;
    memcpy(hdr + 12, &len, 4); memcpy(hdr + 16, &nrel, 4);
    memcpy(hdr + 20, &tot, 4);
    cache_pending_put(hdr, 24);
    cache_pending_put(b->bytes, b->len);
    for (size_t i = 0; i < b->nrelocs; i++) {
        EmitReloc *r = &b->relocs[i];
        uint8_t rh[20];
        uint32_t off = (uint32_t)r->offset, kind = (uint32_t)r->kind;
        uint32_t symlen = (uint32_t)strlen(r->sym);
        memcpy(rh, &off, 4); memcpy(rh + 4, &kind, 4);
        memcpy(rh + 8, &r->addend, 8); memcpy(rh + 16, &symlen, 4);
        cache_pending_put(rh, 20);
        cache_pending_put(r->sym, symlen);
    }
}
static void cache_flush(const char *dir) {
    if (!g_cache_pending_len) return;
    mkdir_p(dir);
    char path[1400], tmp[1450];
    snprintf(path, sizeof path, "%s/pack-%ld-%zu.hgp", dir,
             (long)getpid(), g_cache_pending_len);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fwrite(g_cache_pending, 1, g_cache_pending_len, f);
    if (fclose(f) == 0) rename(tmp, path);
    else unlink(tmp);
    g_cache_pending_len = 0;
}

int hg_ssa_link_executable(HgArena *arena, SsaModule *m, int target,
                           const char *out_path) {
    (void)arena;
    Link lk = {0};
    lk.target = target;
    char rtdir[1024];
    if (locate_rt(&lk, rtdir, sizeof rtdir) != 0) {
        fprintf(stderr, "heng: %s\n", lk.err);
        return 2;
    }
    EmitBlob *blobs = xcalloc(m->fns.len ? m->fns.len : 1, sizeof *blobs);
    int use_cache = !getenv("HENG_FAST_NO_CACHE");
    char cdir[1200];
    cache_dir(target, cdir, sizeof cdir);
    g_cache_hits = g_cache_misses = 0;
    for (size_t i = 0; i < m->fns.len; i++) {
        SsaFn *fn = m->fns.items[i];
        emit_blob_init(&blobs[i]);
        uint64_t hash = hg_ssa_fn_hash(fn, target);
        if (use_cache && cache_load(cdir, hash, &blobs[i])) {
            g_cache_hits++;
        } else {
            g_cache_misses++;
            int rc = target == 0 ? hg_ssa_emit_x64(fn, &blobs[i])
                                 : hg_ssa_emit_arm64(fn, &blobs[i]);
            if (rc != 0) {
                fprintf(stderr, "heng: 快速后端发射失败 %s\n", fn->name);
                return 2;
            }
            if (use_cache) cache_store(cdir, hash, &blobs[i]);
        }
        int item = add_item(&lk, fn->name, 0, blobs[i].bytes, blobs[i].len,
                            blobs[i].len, 16, -1, -1);
        lk.items[item].marked = 1;
        int si = add_sym(&lk, fn->name);
        lk.syms[si].item = item;
        lk.syms[si].value = 0;
        lk.syms[si].type = 2;
        for (size_t j = 0; j < blobs[i].nrelocs; j++) {
            EmitReloc *r = &blobs[i].relocs[j];
            int rs = add_sym(&lk, r->sym);
            add_reloc(&lk, (size_t)item, r->offset,
                      r->kind == 0 ? R_SSA_PC32
                      : r->kind == 2 ? R_SSA_ADRP
                      : r->kind == 3 ? R_SSA_ADD12 : R_SSA_ABS64, rs,
                      r->addend, -1);
        }
    }
    if (use_cache) cache_flush(cdir);
    for (size_t i = 0; i < m->data.len; i++) {
        SsaData *d = m->data.items[i];
        int kind = d->writable ? (d->len ? 2 : 3)
                 : d->relocs.len ? 2 : 1;
        int item = add_item(&lk, d->name, kind, d->bytes, d->len, d->size,
                            8, -1, -1);
        lk.items[item].marked = 1;
        int si = add_sym(&lk, d->name);
        lk.syms[si].item = item;
        lk.syms[si].value = 0;
        lk.syms[si].type = 1;
        for (size_t j = 0; j < d->relocs.len; j++) {
            SsaDataReloc *r = d->relocs.items[j];
            int rs = add_sym(&lk, r->sym);
            add_reloc(&lk, (size_t)item, (size_t)r->offset, R_SSA_ABS64,
                      rs, r->addend, -1);
        }
    }
    const char *rtfiles[2] = { "heng_rt.o", "heng_fast_rt.o" };
    for (int i = 0; i < 2; i++) {
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", rtdir, rtfiles[i]);
        if (parse_obj(&lk, path, i) != 0) {
            fprintf(stderr, "heng: %s\n", lk.err);
            return 2;
        }
        lk.nobjs++;
    }
    for (int i = 0; i < lk.nobjs; i++) collect_relocs(&lk, i);
    for (size_t i = 0; i < lk.nsyms; i++) {
        Sym *s = &lk.syms[i];
        if (s->common && s->item < 0) {
            int item = add_item(&lk, s->name, 3, NULL, 0, (size_t)s->value,
                                8, -1, -1);
            s->item = item;
            s->value = 0;
        }
    }
    build_reloc_adjacency(&lk);
    for (size_t i = 0; i < lk.nitems; i++)
        if (lk.items[i].marked) {
            lk.items[i].marked = 0;
            mark_item(&lk, (int)i);
        }
    for (size_t i = 0; i < lk.nrelocs; i++) {
        Reloc *r = &lk.relocs[i];
        if (!lk.items[r->item].marked || r->sym < 0) continue;
        Sym *s = &lk.syms[r->sym];
        if (s->bind == 2 && s->item < 0) continue;
        if (strcmp(s->name, "_GLOBAL_OFFSET_TABLE_") == 0) continue;
        if (target == 0) {
            if (r->type == R_SSA_PC32 || r->type == 4 || r->type == 2)
                s->need_plt = 1;
            else if (r->type == 41 || r->type == 42 || r->type == 9)
                s->need_got = 1;
        } else {
            if (r->type == R_SSA_PC32 || r->type == 282 || r->type == 283)
                s->need_plt = 1;
            else if (r->type == 311 || r->type == 312)
                s->need_got = 1;
        }
    }
    int ndyn = 1;
    {
        char *used = xcalloc(lk.nsyms ? lk.nsyms : 1, 1);
        for (size_t j = 0; j < lk.nrelocs; j++)
            if (lk.relocs[j].sym >= 0 &&
                lk.items[lk.relocs[j].item].marked)
                used[lk.relocs[j].sym] = 1;
        for (size_t i = 0; i < lk.nsyms; i++) {
            Sym *s = &lk.syms[i];
            if (s->item < 0 && s->bind != 2 && used[i] &&
                strcmp(s->name, "_GLOBAL_OFFSET_TABLE_") != 0)
                s->dyn_index = ndyn++;
        }
        free(used);
    }
    EmitBlob start_blob, wrap_blob;
    emit_blob_init(&start_blob);
    emit_blob_init(&wrap_blob);
    if (target == 0) {
        static const uint8_t start_code[] = {
            0x31,0xED, 0x49,0x89,0xD1, 0x48,0x8B,0x34,0x24,
            0x48,0x8D,0x54,0x24,0x08, 0x48,0x8D,0x3D,0,0,0,0,
            0x31,0xC9, 0x45,0x31,0xC0, 0x48,0x89,0xE0,
            0x48,0x83,0xE4,0xF0, 0x48,0x83,0xEC,0x10,
            0x48,0x89,0x04,0x24, 0xE8,0,0,0,0, 0xF4,
        };
        emit_blob_put(&start_blob, start_code, sizeof start_code);
        emit_blob_reloc(&start_blob, 17, 0, "__heng_main_wrap", -4);
        emit_blob_reloc(&start_blob, 42, 0, "__libc_start_main", -4);
        static const uint8_t wrap_head[] = {
            0x55, 0x48,0x89,0xE5, 0x53, 0x41,0x54, 0x41,0x55,
            0x48,0x83,0xEC,0x08,      /* sub rsp,8 (align) */
            0x48,0x89,0xFB, 0x49,0x89,0xF4,
            0x4C,0x8D,0x2D,0,0,0,0,   /* lea r13,[rip+init_start] */
            0x48,0x8D,0x05,0,0,0,0,   /* lea rax,[rip+init_end] */
        };
        emit_blob_put(&wrap_blob, wrap_head, sizeof wrap_head);
        emit_blob_reloc(&wrap_blob, 22, 0, "__init_array_start", -4);
        emit_blob_reloc(&wrap_blob, 29, 0, "__init_array_end", -4);
        size_t loop = wrap_blob.len;
        static const uint8_t cmp_seq[] = {0x49,0x39,0xC5}; /* cmp r13,rax */
        emit_blob_put(&wrap_blob, cmp_seq, sizeof cmp_seq);
        size_t jae_off = wrap_blob.len;
        static const uint8_t jae_seq[] = {0x73,0x00};
        emit_blob_put(&wrap_blob, jae_seq, sizeof jae_seq);
        static const uint8_t call_seq[] = {0x41,0xFF,0x55,0x00};
        emit_blob_put(&wrap_blob, call_seq, sizeof call_seq);
        static const uint8_t add_seq[] = {0x49,0x83,0xC5,0x08};
        emit_blob_put(&wrap_blob, add_seq, sizeof add_seq);
        int8_t back = (int8_t)((int64_t)loop - (int64_t)(wrap_blob.len + 2));
        emit_blob_u8(&wrap_blob, 0xEB);
        emit_blob_u8(&wrap_blob, (uint8_t)back);
        wrap_blob.bytes[jae_off + 1] =
            (uint8_t)(wrap_blob.len - (jae_off + 2));
        static const uint8_t w4[] = {
            0x48,0x89,0xDF, 0x4C,0x89,0xE6, 0xE8,0,0,0,0,
            0x48,0x83,0xC4,0x08, 0x41,0x5D, 0x41,0x5C, 0x5B, 0x5D, 0xC3,
        };
        size_t w4off = wrap_blob.len;
        emit_blob_put(&wrap_blob, w4, sizeof w4);
        emit_blob_reloc(&wrap_blob, w4off + 7, 0, "hg_fast_entry", -4);
    } else {
        hg_arm64_start_blobs(&start_blob, &wrap_blob);
    }
    int start_item = add_item(&lk, "_start", 0, start_blob.bytes,
                              start_blob.len, start_blob.len, 16, -1, -1);
    lk.items[start_item].marked = 1;
    int wrap_item = add_item(&lk, "__heng_main_wrap", 0, wrap_blob.bytes,
                             wrap_blob.len, wrap_blob.len, 16, -1, -1);
    lk.items[wrap_item].marked = 1;
    {
        int si = add_sym(&lk, "_start");
        lk.syms[si].item = start_item; lk.syms[si].type = 2;
        si = add_sym(&lk, "__heng_main_wrap");
        lk.syms[si].item = wrap_item; lk.syms[si].type = 2;
        si = add_sym(&lk, "__libc_start_main");
        if (lk.syms[si].item < 0 && lk.syms[si].dyn_index == 0) {
            lk.syms[si].need_plt = 1;
            lk.syms[si].type = 2;
            lk.syms[si].dyn_index = ndyn++;
        }
    }
    for (size_t j = 0; j < start_blob.nrelocs; j++) {
        EmitReloc *r = &start_blob.relocs[j];
        add_reloc(&lk, (size_t)start_item, r->offset,
                  r->kind == 2 ? R_SSA_ADRP
                  : r->kind == 3 ? R_SSA_ADD12 : R_SSA_PC32,
                  add_sym(&lk, r->sym), r->addend, -1);
    }
    for (size_t j = 0; j < wrap_blob.nrelocs; j++) {
        EmitReloc *r = &wrap_blob.relocs[j];
        add_reloc(&lk, (size_t)wrap_item, r->offset,
                  r->kind == 2 ? R_SSA_ADRP
                  : r->kind == 3 ? R_SSA_ADD12 : R_SSA_PC32,
                  add_sym(&lk, r->sym), r->addend, -1);
    }
    int nplt = 0, ngot = 0;
    for (size_t i = 0; i < lk.nsyms; i++) {
        if (lk.syms[i].need_plt && lk.syms[i].dyn_index) nplt++;
        if (lk.syms[i].need_got ||
            (lk.syms[i].need_plt && lk.syms[i].dyn_index)) ngot++;
    }
    Out dynstr = {0};
    out_put(&dynstr, 0, "", 1);
    size_t *dyn_name_off = xcalloc(lk.nsyms ? lk.nsyms : 1, sizeof(size_t));
    for (size_t i = 0; i < lk.nsyms; i++) {
        if (!lk.syms[i].dyn_index) continue;
        dyn_name_off[i] = dynstr.len;
        out_put(&dynstr, dynstr.len, lk.syms[i].name,
                strlen(lk.syms[i].name) + 1);
    }
    const char *needed[] = { "libc.so.6", "libm.so.6" };
    size_t needed_off[2];
    for (int i = 0; i < 2; i++) {
        needed_off[i] = dynstr.len;
        out_put(&dynstr, dynstr.len, needed[i], strlen(needed[i]) + 1);
    }
    size_t max_dynrel = (size_t)ngot + 16;
    for (size_t i = 0; i < lk.nrelocs; i++) {
        Reloc *r = &lk.relocs[i];
        if (!lk.items[r->item].marked) continue;
        if (r->type == R_SSA_ABS64) max_dynrel++;
        else if (target == 0 && r->type == 1) max_dynrel++;
        else if (target == 1 && r->type == 257) max_dynrel++;
    }
    const size_t PAGE = 0x1000;
    int nphdr = 8;
    size_t hdr_size = 64 + (size_t)nphdr * 56;
    const char *interp = target == 0 ? "/lib64/ld-linux-x86-64.so.2"
                                     : "/lib/ld-linux-aarch64.so.1";
    size_t interp_off = hdr_size;
    size_t interp_len = strlen(interp) + 1;
    size_t dynstr_off = interp_off + interp_len;
    size_t dynsym_off = align_up(dynstr_off + dynstr.len, 8);
    size_t dynsym_size = (size_t)ndyn * 24;
    size_t hash_off = dynsym_off + dynsym_size;
    int nbucket = 64;
    size_t hash_size = (size_t)(2 + nbucket + ndyn) * 4;
    size_t ro_end = hash_off + hash_size;
    if (ro_end > PAGE) {
        fprintf(stderr, "heng: 动态符号过多，头部溢出\n");
        return 2;
    }
    size_t text_off = PAGE;
    size_t cur = text_off;
    for (size_t i = 0; i < lk.nitems; i++) {
        Item *it = &lk.items[i];
        if (!it->marked || it->kind != 0) continue;
        cur = align_up(cur, it->align);
        it->addr = cur;
        cur += it->size;
    }
    size_t plt_off = align_up(cur, 16);
    cur = plt_off + (size_t)nplt * 16;
    size_t text_end = cur;
    for (size_t i = 0; i < lk.nitems; i++) {
        Item *it = &lk.items[i];
        if (!it->marked || it->kind != 1) continue;
        cur = align_up(cur, it->align);
        it->addr = cur;
        cur += it->size;
    }
    size_t rx_end = cur;
    size_t rw_off = align_up(rx_end, PAGE);
    cur = rw_off;
    size_t reladyn_off = cur;
    cur += max_dynrel * 24;
    size_t dynamic_off = align_up(cur, 8);
    int ndynamic = 16;
    cur = dynamic_off + (size_t)ndynamic * 16;
    size_t got_off = align_up(cur, 8);
    cur = got_off + (size_t)ngot * 8;
    size_t init_start = 0, init_end = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < lk.nitems; i++) {
            Item *it = &lk.items[i];
            if (!it->marked) continue;
            if (pass == 0 && it->kind != 6) continue;
            if (pass == 1 && it->kind != 2) continue;
            cur = align_up(cur, it->align);
            it->addr = cur;
            if (it->kind == 6) {
                if (!init_start) init_start = cur;
                init_end = cur + it->size;
            }
            cur += it->size;
        }
    }
    if (!init_start) { init_start = cur; init_end = cur; }
    size_t tls_align = 1;
    for (size_t i = 0; i < lk.nitems; i++) {
        Item *it = &lk.items[i];
        if (it->marked && (it->kind == 4 || it->kind == 5) &&
            it->align > tls_align)
            tls_align = it->align;
    }
    cur = align_up(cur, tls_align);
    size_t tls_off = cur;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < lk.nitems; i++) {
            Item *it = &lk.items[i];
            if (!it->marked) continue;
            if (pass == 0 && it->kind != 4) continue;
            if (pass == 1 && it->kind != 5) continue;
            cur = align_up(cur, it->align);
            it->addr = cur;
            cur += it->size;
        }
    }
    size_t tls_filesz = 0;
    for (size_t i = 0; i < lk.nitems; i++) {
        Item *it = &lk.items[i];
        if (it->marked && it->kind == 4 &&
            it->addr + it->len > tls_off + tls_filesz)
            tls_filesz = it->addr + it->len - tls_off;
    }
    size_t tls_memsz = cur - tls_off;
    size_t bss_start = cur;
    for (size_t i = 0; i < lk.nitems; i++) {
        Item *it = &lk.items[i];
        if (!it->marked || it->kind != 3) continue;
        cur = align_up(cur, it->align);
        it->addr = cur;
        cur += it->size;
    }
    size_t rw_mem_end = cur;
    size_t rw_file_end = bss_start;
    {
        int pi = 0, gi = 0;
        for (size_t i = 0; i < lk.nsyms; i++) {
            Sym *s = &lk.syms[i];
            if (s->need_plt && s->dyn_index)
                s->plt_addr = plt_off + (size_t)pi++ * 16;
            if (s->need_got || (s->need_plt && s->dyn_index))
                s->got_addr = got_off + (size_t)gi++ * 8;
        }
    }
    Out out = {0};
    out_reserve(&out, rw_file_end);
    out.len = rw_file_end;
    for (size_t i = 0; i < lk.nitems; i++) {
        Item *it = &lk.items[i];
        if (!it->marked || !it->bytes || !it->len) continue;
        out_put(&out, (size_t)it->addr, it->bytes, it->len);
    }
    out_put(&out, interp_off, interp, interp_len);
    out_put(&out, dynstr_off, dynstr.buf, dynstr.len);
    for (size_t i = 0; i < lk.nsyms; i++) {
        Sym *s = &lk.syms[i];
        if (!s->dyn_index) continue;
        size_t off = dynsym_off + (size_t)s->dyn_index * 24;
        out_u32(&out, off, (uint32_t)dyn_name_off[i]);
        out.buf[off + 4] = (uint8_t)((1 << 4) | (s->type ? s->type : 2));
        out.buf[off + 5] = 0;
        wr16(out.buf + off + 6, 0);
    }
    {
        uint32_t *buckets = xcalloc((size_t)nbucket, 4);
        uint32_t *chains = xcalloc((size_t)ndyn, 4);
        for (size_t i = 0; i < lk.nsyms; i++) {
            Sym *s = &lk.syms[i];
            if (!s->dyn_index) continue;
            uint32_t h = 0;
            for (const uint8_t *p = (const uint8_t *)s->name; *p; p++) {
                h = (h << 4) + *p;
                uint32_t g = h & 0xf0000000;
                if (g) h ^= g >> 24;
                h &= ~g;
            }
            int b = (int)(h % (uint32_t)nbucket);
            chains[s->dyn_index] = buckets[b];
            buckets[b] = (uint32_t)s->dyn_index;
        }
        out_u32(&out, hash_off, (uint32_t)nbucket);
        out_u32(&out, hash_off + 4, (uint32_t)ndyn);
        for (int i = 0; i < nbucket; i++)
            out_u32(&out, hash_off + 8 + (size_t)i * 4, buckets[i]);
        for (int i = 0; i < ndyn; i++)
            out_u32(&out, hash_off + 8 + (size_t)(nbucket + i) * 4, chains[i]);
        free(buckets); free(chains);
    }
    for (size_t i = 0; i < lk.nsyms; i++) {
        Sym *s = &lk.syms[i];
        if (!s->dyn_index || !s->need_plt) continue;
        if (target == 0) {
            uint8_t stub[16] = {0xFF,0x25,0,0,0,0,0x90,0x90,0x90,0x90,
                                0x90,0x90,0x90,0x90,0x90,0x90};
            int32_t rel = (int32_t)((int64_t)s->got_addr -
                                    (int64_t)(s->plt_addr + 6));
            memcpy(stub + 2, &rel, 4);
            out_put(&out, (size_t)s->plt_addr, stub, 16);
        } else {
            uint8_t stub[16];
            hg_arm64_plt_stub(stub, s->plt_addr, s->got_addr);
            out_put(&out, (size_t)s->plt_addr, stub, 16);
        }
    }
    EmitDynReloc *dynrels = xcalloc(max_dynrel ? max_dynrel : 1,
                                    sizeof *dynrels);
    size_t ndynrel = 0;
    for (size_t i = 0; i < lk.nsyms; i++) {
        Sym *s = &lk.syms[i];
        if (!s->got_addr) continue;
        if (s->dyn_index) {
            uint32_t rtype = target == 0 ? (s->need_plt ? 7u : 6u)
                                         : (s->need_plt ? 1026u : 1025u);
            dynrels[ndynrel++] = (EmitDynReloc){
                s->got_addr,
                ((uint64_t)(uint32_t)s->dyn_index << 32) | rtype, 0 };
        } else if (s->item >= 0) {
            /* defined symbol via GOT: RELATIVE fills the slot */
            uint32_t rtype = target == 0 ? 8u : 1027u;
            dynrels[ndynrel++] = (EmitDynReloc){
                s->got_addr, rtype,
                (int64_t)(lk.items[s->item].addr + s->value) };
        }
    }
    int reloc_error = 0;
    for (size_t i = 0; i < lk.nrelocs && !reloc_error; i++) {
        Reloc *r = &lk.relocs[i];
        Item *it = &lk.items[r->item];
        if (!it->marked) continue;
        uint64_t P = it->addr + r->offset;
        uint64_t S = 0;
        Sym *s = r->sym >= 0 ? &lk.syms[r->sym] : NULL;
        int is_dyn = 0;
        if (r->sec_item >= 0) {
            S = lk.items[r->sec_item].addr;
        } else if (s) {
            if (strcmp(s->name, "__init_array_start") == 0) S = init_start;
            else if (strcmp(s->name, "__init_array_end") == 0) S = init_end;
            else if (strcmp(s->name, "_GLOBAL_OFFSET_TABLE_") == 0)
                S = got_off;
            else if (s->item >= 0) S = lk.items[s->item].addr + s->value;
            else if (s->dyn_index) is_dyn = 1;
            else S = 0;
        }
        int64_t A = r->addend;
        uint8_t *loc = out.buf + P;
        if (target == 0) {
            switch (r->type) {
            case 0: break;
            case R_SSA_PC32: case 2: case 4: {
                uint64_t T = is_dyn ? s->plt_addr : S;
                int64_t v = (int64_t)T + A - (int64_t)P;
                if (v < -2147483648LL || v > 2147483647LL) reloc_error = 1;
                wr32(loc, (uint32_t)(int32_t)v);
                break;
            }
            case R_SSA_ABS64: case 1: {
                if (is_dyn) {
                    wr64(loc, (uint64_t)A);
                    dynrels[ndynrel++] = (EmitDynReloc){
                        P, ((uint64_t)(uint32_t)s->dyn_index << 32) | 1, A };
                } else {
                    wr64(loc, S + (uint64_t)A);
                    dynrels[ndynrel++] = (EmitDynReloc){
                        P, 8, (int64_t)(S + (uint64_t)A) };
                }
                break;
            }
            case 9: case 41: case 42: {
                int64_t v = (int64_t)s->got_addr + A - (int64_t)P;
                wr32(loc, (uint32_t)(int32_t)v);
                break;
            }
            case 10: wr32(loc, (uint32_t)(S + (uint64_t)A)); break;
            case 11: wr32(loc, (uint32_t)(int32_t)(S + (uint64_t)A)); break;
            case 23: {
                int64_t v = (int64_t)(S - tls_off) + A - (int64_t)tls_memsz;
                wr32(loc, (uint32_t)(int32_t)v);
                break;
            }
            default:
                fprintf(stderr, "heng: 未支持的 x86-64 重定位类型 %u（%s）\n",
                        r->type, s ? s->name : "section");
                reloc_error = 1;
                break;
            }
        } else {
            reloc_error = hg_arm64_apply_reloc(
                r->type, loc, P, S, A, is_dyn,
                s ? s->plt_addr : 0, s ? s->got_addr : 0,
                s ? s->dyn_index : 0, dynrels, &ndynrel,
                tls_off, tls_memsz, s ? s->name : "section");
        }
    }
    if (reloc_error) return 2;
    size_t nrelative = 0;
    {
        size_t w = 0;
        uint32_t rel_type = target == 0 ? 8u : 1027u;
        for (size_t i = 0; i < ndynrel; i++)
            if ((dynrels[i].info & 0xffffffff) == rel_type) {
                EmitDynReloc t = dynrels[w];
                dynrels[w] = dynrels[i];
                dynrels[i] = t;
                w++;
            }
        nrelative = w;
    }
    for (size_t i = 0; i < ndynrel; i++) {
        size_t off = reladyn_off + i * 24;
        out_u64(&out, off, dynrels[i].offset);
        out_u64(&out, off + 8, dynrels[i].info);
        out_u64(&out, off + 16, (uint64_t)dynrels[i].addend);
    }
    {
        struct DynEnt { int64_t tag; uint64_t val; } dyn[16];
        int di = 0;
        dyn[di++] = (struct DynEnt){ 1, needed_off[0] };
        dyn[di++] = (struct DynEnt){ 1, needed_off[1] };
        dyn[di++] = (struct DynEnt){ 4, hash_off };
        dyn[di++] = (struct DynEnt){ 5, dynstr_off };
        dyn[di++] = (struct DynEnt){ 6, dynsym_off };
        dyn[di++] = (struct DynEnt){ 10, dynstr.len };
        dyn[di++] = (struct DynEnt){ 11, 24 };
        dyn[di++] = (struct DynEnt){ 7, reladyn_off };
        dyn[di++] = (struct DynEnt){ 8, ndynrel * 24 };
        dyn[di++] = (struct DynEnt){ 9, 24 };
        dyn[di++] = (struct DynEnt){ 0x6ffffffa, nrelative };
        dyn[di++] = (struct DynEnt){ 24, 0 };
        dyn[di++] = (struct DynEnt){ 30, 0x8 };
        dyn[di++] = (struct DynEnt){ 0, 0 };
        for (int i = 0; i < di; i++) {
            out_u64(&out, dynamic_off + (size_t)i * 16, (uint64_t)dyn[i].tag);
            out_u64(&out, dynamic_off + (size_t)i * 16 + 8, dyn[i].val);
        }
    }
    const char *secnames[] = { "", ".interp", ".hash", ".dynsym", ".dynstr",
        ".text", ".rodata", ".rela.dyn", ".dynamic", ".got", ".data",
        ".tdata", ".tbss", ".bss", ".shstrtab" };
    int nsec_out = 15;
    Out shstr = {0};
    size_t sec_name_off[15];
    for (int i = 0; i < nsec_out; i++) {
        sec_name_off[i] = shstr.len;
        out_put(&shstr, shstr.len, secnames[i], strlen(secnames[i]) + 1);
    }
    size_t shstr_off = rw_file_end;
    size_t shoff = align_up(shstr_off + shstr.len, 8);
    out_put(&out, shstr_off, shstr.buf, shstr.len);
    uint8_t eh[64] = {0};
    memcpy(eh, "\x7f""ELF", 4);
    eh[4] = 2; eh[5] = 1; eh[6] = 1;
    wr16(eh + 16, 3);
    wr16(eh + 18, target == 0 ? 62 : 183);
    wr32(eh + 20, 1);
    int start_sym = find_sym(&lk, "_start");
    wr64(eh + 24, lk.items[lk.syms[start_sym].item].addr);
    wr64(eh + 32, 64);
    wr64(eh + 40, shoff);
    wr16(eh + 52, 64);
    wr16(eh + 54, 56);
    wr16(eh + 56, (uint16_t)nphdr);
    wr16(eh + 58, 64);
    wr16(eh + 60, (uint16_t)nsec_out);
    wr16(eh + 62, 14);
    out_put(&out, 0, eh, 64);
    struct Phdr { uint32_t type, flags; uint64_t off, vaddr, filesz, memsz,
                  align; } ph[8];
    ph[0] = (struct Phdr){ 6, 4, 64, 64, (uint64_t)nphdr * 56,
                           (uint64_t)nphdr * 56, 8 };
    ph[1] = (struct Phdr){ 3, 4, interp_off, interp_off, interp_len,
                           interp_len, 1 };
    ph[2] = (struct Phdr){ 1, 4, 0, 0, ro_end, ro_end, PAGE };
    ph[3] = (struct Phdr){ 1, 5, text_off, text_off, rx_end - text_off,
                           rx_end - text_off, PAGE };
    ph[4] = (struct Phdr){ 1, 6, rw_off, rw_off, rw_file_end - rw_off,
                           rw_mem_end - rw_off, PAGE };
    ph[5] = (struct Phdr){ 2, 6, dynamic_off, dynamic_off,
                           (uint64_t)ndynamic * 16,
                           (uint64_t)ndynamic * 16, 8 };
    ph[6] = (struct Phdr){ 7, 4, tls_off, tls_off, tls_filesz,
                           tls_memsz, tls_align };
    ph[7] = (struct Phdr){ 0x6474e551, 6, 0, 0, 0, 0, 16 };
    for (int i = 0; i < nphdr; i++) {
        size_t off = 64 + (size_t)i * 56;
        out_u32(&out, off, ph[i].type);
        out_u32(&out, off + 4, ph[i].flags);
        out_u64(&out, off + 8, ph[i].off);
        out_u64(&out, off + 16, ph[i].vaddr);
        out_u64(&out, off + 24, ph[i].vaddr);
        out_u64(&out, off + 32, ph[i].filesz);
        out_u64(&out, off + 40, ph[i].memsz);
        out_u64(&out, off + 48, ph[i].align);
    }
    struct Shdr { uint32_t name, type; uint64_t flags, addr, off, size;
                  uint32_t link, info; uint64_t align, entsize; } sh[15];
    memset(sh, 0, sizeof sh);
    sh[1] = (struct Shdr){ (uint32_t)sec_name_off[1], 1, 2, interp_off,
                           interp_off, interp_len, 0, 0, 1, 0 };
    sh[2] = (struct Shdr){ (uint32_t)sec_name_off[2], 5, 2, hash_off,
                           hash_off, hash_size, 3, 0, 8, 4 };
    sh[3] = (struct Shdr){ (uint32_t)sec_name_off[3], 11, 2, dynsym_off,
                           dynsym_off, dynsym_size, 4, 1, 8, 24 };
    sh[4] = (struct Shdr){ (uint32_t)sec_name_off[4], 3, 2, dynstr_off,
                           dynstr_off, dynstr.len, 0, 0, 1, 0 };
    sh[5] = (struct Shdr){ (uint32_t)sec_name_off[5], 1, 6, text_off,
                           text_off, text_end - text_off, 0, 0, 16, 0 };
    sh[6] = (struct Shdr){ (uint32_t)sec_name_off[6], 1, 2, text_end,
                           text_end, rx_end - text_end, 0, 0, 8, 0 };
    sh[7] = (struct Shdr){ (uint32_t)sec_name_off[7], 4, 2, reladyn_off,
                           reladyn_off, ndynrel * 24, 3, 0, 8, 24 };
    sh[8] = (struct Shdr){ (uint32_t)sec_name_off[8], 6, 3, dynamic_off,
                           dynamic_off, (uint64_t)ndynamic * 16, 4, 0, 8, 16 };
    sh[9] = (struct Shdr){ (uint32_t)sec_name_off[9], 1, 3, got_off,
                           got_off, (uint64_t)ngot * 8, 0, 0, 8, 8 };
    sh[10] = (struct Shdr){ (uint32_t)sec_name_off[10], 1, 3, got_off,
                            got_off, tls_off - got_off, 0, 0, 8, 0 };
    sh[11] = (struct Shdr){ (uint32_t)sec_name_off[11], 1, 0x403, tls_off,
                            tls_off, tls_filesz, 0, 0, tls_align, 0 };
    sh[12] = (struct Shdr){ (uint32_t)sec_name_off[12], 8, 0x403,
                            tls_off + tls_filesz, tls_off + tls_filesz,
                            tls_memsz - tls_filesz, 0, 0, tls_align, 0 };
    sh[13] = (struct Shdr){ (uint32_t)sec_name_off[13], 8, 3, bss_start,
                            bss_start, rw_mem_end - bss_start, 0, 0, 8, 0 };
    sh[14] = (struct Shdr){ (uint32_t)sec_name_off[14], 3, 0, 0,
                            shstr_off, shstr.len, 0, 0, 1, 0 };
    for (int i = 0; i < nsec_out; i++) {
        size_t off = shoff + (size_t)i * 64;
        out_u32(&out, off, sh[i].name);
        out_u32(&out, off + 4, sh[i].type);
        out_u64(&out, off + 8, sh[i].flags);
        out_u64(&out, off + 16, sh[i].addr);
        out_u64(&out, off + 24, sh[i].off);
        out_u64(&out, off + 32, sh[i].size);
        out_u32(&out, off + 40, sh[i].link);
        out_u32(&out, off + 44, sh[i].info);
        out_u64(&out, off + 48, sh[i].align);
        out_u64(&out, off + 56, sh[i].entsize);
    }
    if (getenv("HENG_FAST_MAP")) {
        for (size_t i = 0; i < lk.nitems; i++)
            if (lk.items[i].marked)
                fprintf(stderr, "%lx %lx %s\n",
                        (unsigned long)lk.items[i].addr,
                        (unsigned long)lk.items[i].size, lk.items[i].name);
    }
    FILE *f = fopen(out_path, "wb");
    if (!f) {
        fprintf(stderr, "heng: 无法写出 %s\n", out_path);
        return 2;
    }
    fwrite(out.buf, 1, out.len, f);
    fclose(f);
    chmod(out_path, 0755);
    if (getenv("HENG_FAST_CACHE_STATS"))
        fprintf(stderr, "heng: fast cache hits=%d misses=%d\n",
                g_cache_hits, g_cache_misses);
    return 0;
}
