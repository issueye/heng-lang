#define _DEFAULT_SOURCE 1
#include "codegen.h"
#include "check.h"
#include "mir.h"
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

/* Transpile-to-C codegen (S2 straight-through subset).
   Unsupported constructs report E0901, never silently miscompile. */

typedef struct {
    HgArena *arena;
    HgDiags *diags;
    HgNode *mod;
    char *buf; size_t len, cap;
    int tmp_counter;
    const char *ret_ty;
    const char *self_ty;
    HgHash *mut_params;   /* name -> 1 for mut params (pointer in C) */
    HgVec drops;          /* char* drop statements for current fn locals */
    bool failed;
} Gen;

static void emit(Gen *g, const char *fmt, ...) {
    char tmp[4096];
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    size_t n = strlen(tmp);
    if (g->len + n + 1 > g->cap) {
        g->cap = (g->len + n + 1) * 2 + 4096;
        g->buf = realloc(g->buf, g->cap);
        if (!g->buf) { fprintf(stderr, "heng: out of memory\n"); exit(1); }
    }
    memcpy(g->buf + g->len, tmp, n + 1);
    g->len += n;
}
static void unsupported(Gen *g, HgNode *n, const char *what) {
    if (!g->failed)
        hg_diag_add(g->diags, "E0901", n->span, "代码生成尚未支持: %s（M1 后续批次）", what);
    g->failed = true;
}
static char *mangle(Gen *g, const char *ty) {
    char buf[512]; size_t j = 0;
    for (size_t i = 0; ty[i] && j + 1 < sizeof buf; i++)
        buf[j++] = isalnum((unsigned char)ty[i]) ? ty[i] : '_';
    buf[j] = 0;
    return hg_arena_strdup(g->arena, buf);
}
/* Heng type string -> C type */
static const char *c_type(Gen *g, const char *ty) {
    if (!ty || strcmp(ty, "?") == 0) return "int64_t";
    if (strcmp(ty, "()") == 0) return "void";
    if (strcmp(ty, "i64") == 0 || strcmp(ty, "isize") == 0) return "int64_t";
    if (strcmp(ty, "i32") == 0) return "int32_t";
    if (strcmp(ty, "i16") == 0) return "int16_t";
    if (strcmp(ty, "i8") == 0) return "int8_t";
    if (strcmp(ty, "u64") == 0 || strcmp(ty, "usize") == 0) return "uint64_t";
    if (strcmp(ty, "u32") == 0) return "uint32_t";
    if (strcmp(ty, "u16") == 0) return "uint16_t";
    if (strcmp(ty, "u8") == 0) return "uint8_t";
    if (strcmp(ty, "f64") == 0) return "double";
    if (strcmp(ty, "f32") == 0) return "float";
    if (strcmp(ty, "bool") == 0) return "bool";
    if (strcmp(ty, "char") == 0) return "int32_t";
    if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) return "HgString";
    char base[128]; hg_type_base(ty, base, sizeof base);
    if (strcmp(base, "List") == 0 || strcmp(base, "Span") == 0 ||
        strcmp(base, "Map") == 0 || strcmp(base, "Set") == 0 || strcmp(base, "Deque") == 0)
        return "HgList";
    if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0 ||
        strcmp(base, "Weak") == 0 || strcmp(base, "dyn") == 0)
        return "void *";
    if (strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) {
        char buf[560];
        snprintf(buf, sizeof buf, "Hg_%s", mangle(g, ty));
        return hg_arena_strdup(g->arena, buf);
    }
    if (ty[0] == '*') return "void *";
    if (ty[0] == '(') return "int64_t"; /* tuple: unsupported beyond placeholder */
    HgNode *decl = hg_decl_lookup(base);
    if (decl && (decl->kind == ND_STRUCT || decl->kind == ND_ENUM))
        return hg_arena_strdup(g->arena, base);
    return "int64_t";
}
static void c_escape(Gen *g, const char *s) {
    emit(g, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"') emit(g, "\\\"");
        else if (*p == '\\') emit(g, "\\\\");
        else if (*p == '\n') emit(g, "\\n");
        else if (*p == '\r') emit(g, "\\r");
        else if (*p == '\t') emit(g, "\\t");
        else if (*p < 0x20) emit(g, "\\x%02x", *p);
        else emit(g, "%c", *p);
    }
    emit(g, "\"");
}
static int32_t utf8_first_cp(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) return p[0];
    if ((p[0] & 0xE0) == 0xC0) return ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    if ((p[0] & 0xF0) == 0xE0) return ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    return ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
}

static void gen_expr(Gen *g, HgNode *n, const char *expected);
static void gen_block(Gen *g, HgNode *block, const char *tail_target);
static void gen_stmt(Gen *g, HgNode *n);

/* Emit expr assigning to existing C variable `target` (handles match/if/block). */
static void gen_assign_expr(Gen *g, const char *target, const char *target_ty,
                            HgNode *n, const char *expected) {
    if (n->kind == ND_MATCH) {
        HgNode *scrut = hg_node_kid(n, 0);
        int id = g->tmp_counter++;
        emit(g, "%s __scrut%d = ", c_type(g, scrut->ty), id);
        gen_expr(g, scrut, NULL);
        emit(g, ";\n");
        char base[128]; hg_type_base(scrut->ty ? scrut->ty : "?", base, sizeof base);
        bool is_option = strcmp(base, "Option") == 0;
        bool is_result = strcmp(base, "Result") == 0;
        HgNode *decl = hg_decl_lookup(base);
        bool is_enum = decl && decl->kind == ND_ENUM;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *arm = hg_node_kid(n, i);
            HgNode *pat = hg_node_kid(arm, 0);
            HgNode *body = NULL, *guard = NULL;
            for (size_t j = 1; j < arm->kids.len; j++) {
                HgNode *k = hg_node_kid(arm, j);
                if (k->aux && strcmp(k->aux, "guard") == 0) guard = k; else body = k;
            }
            emit(g, "%s", i == 1 ? "if (" : "else if (");
            const char *aux = pat->aux ? pat->aux : "";
            if (strcmp(aux, "wildcard") == 0 || strcmp(aux, "binding") == 0) {
                emit(g, "1");
            } else if (strcmp(aux, "literal") == 0) {
                if (pat->name && pat->name[0] && (unsigned char)pat->name[0] >= 0x80)
                    emit(g, "__scrut%d == %d", id, utf8_first_cp(pat->name));
                else if (pat->name && strlen(pat->name) == 1 && !isdigit((unsigned char)pat->name[0]))
                    emit(g, "__scrut%d == %d", id, (unsigned char)pat->name[0]);
                else emit(g, "__scrut%d == %s", id, pat->name);
            } else {
                const char *vname = strrchr(pat->name, '.');
                vname = vname ? vname + 1 : pat->name;
                if (is_option) emit(g, "__scrut%d.tag == %d", id, strcmp(vname, "Some") == 0 ? 1 : 0);
                else if (is_result) emit(g, "__scrut%d.tag == %d", id, strcmp(vname, "Ok") == 0 ? 1 : 0);
                else if (is_enum) {
                    int tag = -1;
                    for (size_t v = 0; v < decl->kids.len; v++) {
                        HgNode *var = hg_node_kid(decl, v);
                        if (var->kind == ND_VARIANT && strcmp(var->name, vname) == 0) tag = (int)v;
                    }
                    emit(g, "__scrut%d.tag == %d", id, tag);
                } else emit(g, "1");
            }
            emit(g, ") {\n");
            /* bindings */
            if (pat->aux && strcmp(pat->aux, "binding") == 0)
                emit(g, "%s %s = __scrut%d;\n", c_type(g, scrut->ty), pat->name, id);
            for (size_t j = 0; j < pat->kids.len; j++) {
                HgNode *sub = hg_node_kid(pat, j);
                if (sub->aux && strcmp(sub->aux, "field") == 0) {
                    const char *vname = strrchr(pat->name, '.');
                    vname = vname ? vname + 1 : pat->name;
                    const char *bind_name = sub->kids.len && hg_node_kid(sub, 0)->name
                        ? hg_node_kid(sub, 0)->name : sub->name;
                    if (strcmp(bind_name, "..") == 0) continue;
                    /* field type via checker annotation on sub pattern if present */
                    emit(g, "/* bind %s */\n", bind_name);
                    /* type: look up in decl */
                    const char *fty = "int64_t";
                    HgNode *d2 = hg_decl_lookup(base);
                    if (d2) for (size_t v = 0; v < d2->kids.len; v++) {
                        HgNode *var = hg_node_kid(d2, v);
                        if (var->kind != ND_VARIANT || strcmp(var->name, vname) != 0) continue;
                        for (size_t f = 0; f < var->kids.len; f++) {
                            HgNode *fld = hg_node_kid(var, f);
                            if (fld->kind == ND_FIELD && strcmp(fld->name, sub->name) == 0)
                                fty = c_type(g, hg_type_string(g->arena, hg_node_kid(fld, 0)));
                        }
                    }
                    emit(g, "%s %s = __scrut%d.u.%s.%s;\n", fty, bind_name, id, vname, sub->name);
                } else if (sub->aux && strcmp(sub->aux, "binding") == 0) {
                    if (is_option) emit(g, "%s %s = __scrut%d.val;\n",
                                        c_type(g, sub->ty ? sub->ty : "?"), sub->name, id);
                    else if (is_result) {
                        const char *vname = strrchr(pat->name, '.');
                        vname = vname ? vname + 1 : pat->name;
                        emit(g, "%s %s = __scrut%d.%s;\n", c_type(g, sub->ty ? sub->ty : "?"),
                             sub->name, id, strcmp(vname, "Ok") == 0 ? "ok" : "err");
                    } else if (is_enum) {
                        const char *vname = strrchr(pat->name, '.');
                        vname = vname ? vname + 1 : pat->name;
                        emit(g, "%s %s = __scrut%d.u.%s.v%zu;\n",
                             c_type(g, sub->ty ? sub->ty : "?"), sub->name, id, vname, j);
                    }
                }
            }
            if (guard) { emit(g, "if ("); gen_expr(g, guard, NULL); emit(g, ") {\n"); }
            if (target) {
                if (body->kind == ND_BLOCK) gen_block(g, body, target);
                else { emit(g, "%s = ", target); gen_expr(g, body, expected); emit(g, ";\n"); }
            } else {
                if (body->kind == ND_BLOCK) gen_block(g, body, NULL);
                else { gen_expr(g, body, NULL); emit(g, ";\n"); }
            }
            if (guard) emit(g, "}\n");
            emit(g, "}\n");
            (void)target_ty;
        }
        return;
    }
    if (n->kind == ND_IF) {
        HgNode *cond = hg_node_kid(n, 0);
        if (cond->kind == ND_LET) { unsupported(g, n, "if-let 表达式"); return; }
        emit(g, "if ("); gen_expr(g, cond, NULL); emit(g, ") {\n");
        gen_block(g, hg_node_kid(n, 1), target);
        emit(g, "}");
        if (n->kids.len > 2) {
            emit(g, " else {\n");
            HgNode *els = hg_node_kid(n, 2);
            if (els->kind == ND_BLOCK) gen_block(g, els, target);
            else if (target) gen_assign_expr(g, target, target_ty, els, expected);
            else gen_expr(g, els, NULL);
            emit(g, "}");
        }
        emit(g, "\n");
        return;
    }
    if (n->kind == ND_BLOCK) { gen_block(g, n, target); return; }
    if (target) { emit(g, "%s = ", target); gen_expr(g, n, expected); emit(g, ";\n"); }
    else { gen_expr(g, n, expected); emit(g, ";\n"); }
}

static bool is_place(HgNode *n) {
    return n->kind == ND_PATH || n->kind == ND_FIELD_ACCESS || n->kind == ND_INDEX;
}

static void gen_call(Gen *g, HgNode *n, const char *expected) {
    HgNode *callee = hg_node_kid(n, 0);
    if (callee->kind == ND_FIELD_ACCESS) {
        HgNode *obj = hg_node_kid(callee, 0);
        const char *method = callee->name;
        bool is_module = obj->kind == ND_PATH &&
            (strcmp(obj->name, "io") == 0 || strcmp(obj->name, "fs") == 0 ||
             strcmp(obj->name, "task") == 0 || strcmp(obj->name, "chan") == 0 ||
             strcmp(obj->name, "Shared") == 0 || strcmp(obj->name, "SyncShared") == 0 ||
             strcmp(obj->name, "String") == 0 || strcmp(obj->name, "BufWriter") == 0 ||
             strcmp(obj->name, "Channel") == 0);
        if (is_module) {
            if (strcmp(obj->name, "io") == 0 && strcmp(method, "println") == 0) {
                HgNode *arg = hg_node_kid(n, 1);
                bool temp = arg->kind == ND_STRING || arg->kind == ND_CALL;
                emit(g, "hg_println_owned("); gen_expr(g, arg, "String");
                emit(g, ", %s)", temp ? "true" : "false");
                return;
            }
            if (strcmp(obj->name, "io") == 0 && strcmp(method, "print") == 0) {
                emit(g, "hg_print("); gen_expr(g, hg_node_kid(n, 1), "String"); emit(g, ")");
                return;
            }
            if (strcmp(obj->name, "io") == 0 && strcmp(method, "eprintln") == 0) {
                emit(g, "hg_eprintln("); gen_expr(g, hg_node_kid(n, 1), "String"); emit(g, ")");
                return;
            }
            if ((strcmp(obj->name, "Shared") == 0 || strcmp(obj->name, "SyncShared") == 0) &&
                strcmp(method, "new") == 0) {
                HgNode *arg = hg_node_kid(n, 1);
                int id = g->tmp_counter++;
                emit(g, "({ %s __t%d = ", c_type(g, arg->ty), id);
                gen_expr(g, arg, NULL);
                emit(g, "; hg_shared_new(&__t%d, sizeof __t%d); })", id, id);
                return;
            }
            if (strcmp(obj->name, "String") == 0 && strcmp(method, "from_char") == 0) {
                emit(g, "hg_string_from_char("); gen_expr(g, hg_node_kid(n, 1), NULL); emit(g, ")");
                return;
            }
            /* associated function Type.new(...) */
            HgNode *m = hg_method_lookup(obj->name, method);
            if (m) {
                emit(g, "hg_%s_%s(", obj->name, method);
                for (size_t i = 1; i < n->kids.len; i++) {
                    if (i > 1) emit(g, ", ");
                    gen_expr(g, hg_node_kid(n, i), NULL);
                }
                emit(g, ")");
                return;
            }
            unsupported(g, n, "std 模块函数（fs/task/chan 等，S3/S7）");
            emit(g, "0");
            return;
        }
        /* method call on value */
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        if (strcmp(method, "len") == 0) {
            if (strcmp(base, "String") == 0 || strcmp(base, "Bytes") == 0) {
                emit(g, "hg_string_len("); gen_expr(g, obj, NULL); emit(g, ")");
            } else { emit(g, "hg_list_len("); gen_expr(g, obj, NULL); emit(g, ")"); }
            return;
        }
        if (strcmp(method, "is_empty") == 0) {
            emit(g, "hg_string_is_empty("); gen_expr(g, obj, NULL); emit(g, ")"); return;
        }
        if (strcmp(method, "parse_f64") == 0) {
            int id = g->tmp_counter++;
            emit(g, "({ double __v%d; bool __ok%d = hg_parse_f64(", id, id);
            gen_expr(g, obj, NULL);
            emit(g, ", &__v%d); (%s){ .tag = __ok%d ? 1 : 0, .val = __v%d }; })",
                 id, c_type(g, "Option[f64]"), id, id);
            return;
        }
        if (strcmp(method, "unwrap") == 0) {
            char obase[128]; hg_type_base(obj->ty ? obj->ty : "?", obase, sizeof obase);
            emit(g, "("); gen_expr(g, obj, NULL);
            emit(g, "%s)", strcmp(obase, "Result") == 0 ? ".ok" : ".val");
            return;
        }
        if (strcmp(method, "is_some") == 0) {
            emit(g, "("); gen_expr(g, obj, NULL); emit(g, ".tag == 1)"); return;
        }
        if (strcmp(method, "push") == 0) {
            HgNode *arg = hg_node_kid(n, 1);
            int id = g->tmp_counter++;
            emit(g, "({ %s __t%d = ", c_type(g, arg->ty), id);
            gen_expr(g, arg, NULL);
            emit(g, "; hg_list_push_copy(");
            /* receiver place: mut param is already a pointer */
            if (obj->kind == ND_PATH && g->mut_params && hg_hash_get(g->mut_params, obj->name))
                emit(g, "%s", obj->name);
            else { emit(g, "&"); gen_expr(g, obj, NULL); }
            emit(g, ", &__t%d, sizeof __t%d); })", id, id);
            return;
        }
        if (strcmp(method, "cmp") == 0) {
            int id = g->tmp_counter++;
            emit(g, "({ int64_t __a%d = ", id); gen_expr(g, obj, NULL);
            emit(g, "; int64_t __b%d = ", id); gen_expr(g, hg_node_kid(n, 1), NULL);
            emit(g, "; __a%d < __b%d ? 0 : (__a%d > __b%d ? 2 : 1); })", id, id, id, id);
            return;
        }
        HgNode *m = hg_method_lookup(base, method);
        if (m) {
            emit(g, "hg_%s_%s(", base, method);
            bool mut_self = (m->flags & HG_FLAG_MUT) != 0;
            if (mut_self) emit(g, "&");
            gen_expr(g, obj, NULL);
            for (size_t i = 1; i < n->kids.len; i++) {
                emit(g, ", ");
                gen_expr(g, hg_node_kid(n, i), NULL);
            }
            emit(g, ")");
            return;
        }
        unsupported(g, n, "方法调用（std 方法面，S3）");
        emit(g, "0");
        return;
    }
    if (callee->kind == ND_PATH) {
        const char *path = callee->name;
        const char *last = strrchr(path, '.');
        if (strcmp(path, "Some") == 0 || strcmp(path, "Ok") == 0 || strcmp(path, "Err") == 0) {
            const char *ty = expected && !strstr(expected, "?") ? expected : n->ty;
            emit(g, "(%s){ .tag = %d", c_type(g, ty), strcmp(path, "Err") == 0 ? 0 : 1);
            if (n->kids.len > 1) {
                emit(g, ", .%s = ", strcmp(path, "Some") == 0 ? "val"
                                     : strcmp(path, "Ok") == 0 ? "ok" : "err");
                gen_expr(g, hg_node_kid(n, 1), NULL);
            }
            emit(g, " }");
            return;
        }
        if (last) { /* enum variant constructor */
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - path), path);
            HgNode *decl = hg_decl_lookup(root);
            int tag = 0;
            if (decl) for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind == ND_VARIANT && strcmp(var->name, last + 1) == 0) tag = (int)v;
            }
            emit(g, "(%s){ .tag = %d, .u.%s = {", root, tag, last + 1);
            for (size_t i = 1; i < n->kids.len; i++) {
                if (i > 1) emit(g, ", ");
                emit(g, ".v%zu = ", i - 1);
                gen_expr(g, hg_node_kid(n, i), NULL);
            }
            emit(g, "} }");
            return;
        }
        HgNode *fn = hg_decl_lookup(path);
        if (fn && fn->kind == ND_FN) {
            if (fn->kids.len && hg_node_kid(fn, 0)->kind == ND_GENERIC) {
                unsupported(g, n, "泛型函数调用（擦除+字典，S4）");
                emit(g, "0");
                return;
            }
            emit(g, "hg_%s(", path);
            int ai = 0;
            for (size_t i = 0; i < fn->kids.len; i++) {
                HgNode *k = hg_node_kid(fn, i);
                if (k->kind != ND_PARAM) continue;
                if (ai) emit(g, ", ");
                HgNode *arg = hg_node_kid(n, ai + 1);
                if ((k->flags & HG_FLAG_MUT) && arg && is_place(arg)) emit(g, "&");
                if (arg) gen_expr(g, arg, k->kids.len ? hg_type_string(g->arena, hg_node_kid(k, 0)) : NULL);
                ai++;
            }
            emit(g, ")");
            return;
        }
        /* closure variable call */
        emit(g, "%s(", path);
        for (size_t i = 1; i < n->kids.len; i++) {
            if (i > 1) emit(g, ", ");
            gen_expr(g, hg_node_kid(n, i), NULL);
        }
        emit(g, ")");
        return;
    }
    unsupported(g, n, "间接调用");
    emit(g, "0");
    (void)expected;
}


static void gen_string_part(Gen *g, HgNode *part) {
    if (part->kids.len) {
        HgNode *e = hg_node_kid(part, 0);
        const char *ety = e->ty ? e->ty : "?";
        if (strcmp(ety, "String") == 0) gen_expr(g, e, NULL);
        else if (strcmp(ety, "f64") == 0 || strcmp(ety, "f32") == 0) {
            emit(g, "hg_string_from_f64("); gen_expr(g, e, NULL);
            emit(g, ", "); if (part->aux) c_escape(g, part->aux); else emit(g, "NULL");
            emit(g, ")");
        } else if (strcmp(ety, "bool") == 0) {
            emit(g, "hg_string_from_bool("); gen_expr(g, e, NULL); emit(g, ")");
        } else if (strcmp(ety, "char") == 0) {
            emit(g, "hg_string_from_char("); gen_expr(g, e, NULL); emit(g, ")");
        } else if (strcmp(ety, "usize") == 0 || strcmp(ety, "u64") == 0 || strcmp(ety, "u32") == 0) {
            emit(g, "hg_string_from_u64("); gen_expr(g, e, NULL); emit(g, ")");
        } else {
            emit(g, "hg_string_from_i64("); gen_expr(g, e, NULL); emit(g, ")");
        }
    } else {
        emit(g, "hg_string_from_cstr("); c_escape(g, part->name); emit(g, ")");
    }
}
static bool part_is_temp(HgNode *part) {
    if (!part->kids.len) return true; /* literal chunk */
    HgNode *e = hg_node_kid(part, 0);
    /* formatted scalars and calls produce owned temporaries; places are borrowed */
    return !(e->kind == ND_PATH || e->kind == ND_FIELD_ACCESS || e->kind == ND_INDEX) ||
           !(e->ty && strcmp(e->ty, "String") == 0);
}
static void gen_string_from(Gen *g, HgNode *n, size_t idx) {
    if (idx + 1 >= n->kids.len) { gen_string_part(g, hg_node_kid(n, idx)); return; }
    emit(g, "hg_string_concat2(");
    gen_string_part(g, hg_node_kid(n, idx));
    emit(g, ", ");
    gen_string_from(g, n, idx + 1);
    emit(g, ", %s, true)", part_is_temp(hg_node_kid(n, idx)) ? "true" : "false");
}

static void gen_expr(Gen *g, HgNode *n, const char *expected) {
    if (!n) { emit(g, "0"); return; }
    switch (n->kind) {
    case ND_INT: emit(g, "%s", n->name); break;
    case ND_FLOAT: emit(g, "%s", n->name); break;
    case ND_BOOL: emit(g, "%s", n->name); break;
    case ND_CHAR: emit(g, "%d", utf8_first_cp(n->name)); break;
    case ND_BYTES: emit(g, "hg_string_from_cstr("); c_escape(g, n->name); emit(g, ")"); break;
    case ND_STRING:
        if (n->kids.len == 0) emit(g, "hg_string_from_cstr(\"\")");
        else gen_string_from(g, n, 0);
        break;
    case ND_PATH: {
        if (strcmp(n->name, "None") == 0) {
            const char *ty = expected && !strstr(expected, "?") ? expected : n->ty;
            emit(g, "(%s){ .tag = 0 }", c_type(g, ty));
            break;
        }
        const char *last = strrchr(n->name, '.');
        if (last) {
            char root[128]; snprintf(root, sizeof root, "%.*s", (int)(last - n->name), n->name);
            HgNode *decl = hg_decl_lookup(root);
            if (decl && decl->kind == ND_ENUM) {
                int tag = 0;
                for (size_t v = 0; v < decl->kids.len; v++) {
                    HgNode *var = hg_node_kid(decl, v);
                    if (var->kind == ND_VARIANT && strcmp(var->name, last + 1) == 0) tag = (int)v;
                }
                /* Ordering is prelude enum represented as int */
                if (strcmp(root, "Ordering") == 0) emit(g, "%d", tag);
                else emit(g, "(%s){ .tag = %d }", root, tag);
                break;
            }
        }
        if (g->mut_params && hg_hash_get(g->mut_params, n->name))
            emit(g, "(*%s)", n->name);
        else emit(g, "%s", n->name);
        break;
    }
    case ND_CALL: gen_call(g, n, expected); break;
    case ND_FIELD_ACCESS: {
        HgNode *obj = hg_node_kid(n, 0);
        char base[128]; hg_type_base(obj->ty ? obj->ty : "?", base, sizeof base);
        if (strcmp(base, "Shared") == 0 || strcmp(base, "SyncShared") == 0) {
            char inner[256] = "?";
            /* extract inner type name */
            const char *lb = strchr(obj->ty, '[');
            if (lb) snprintf(inner, sizeof inner, "%.*s", (int)(strlen(lb + 1) - 1), lb + 1);
            emit(g, "((%s *)", inner);
            gen_expr(g, obj, NULL);
            emit(g, ")->%s", n->name);
        } else {
            emit(g, "("); gen_expr(g, obj, NULL); emit(g, ").%s", n->name);
        }
        break;
    }
    case ND_INDEX: {
        HgNode *obj = hg_node_kid(n, 0);
        emit(g, "(*(%s *)hg_list_get(", c_type(g, n->ty));
        gen_expr(g, obj, NULL);
        emit(g, ", (size_t)("); gen_expr(g, hg_node_kid(n, 1), NULL); emit(g, ")))");
        break;
    }
    case ND_QUESTION: {
        /* only supported in let/statement position via gen_stmt; here unwrap */
        HgNode *inner = hg_node_kid(n, 0);
        char base[128]; hg_type_base(inner->ty ? inner->ty : "?", base, sizeof base);
        emit(g, "("); gen_expr(g, inner, NULL);
        emit(g, "%s)", strcmp(base, "Result") == 0 ? ".ok" : ".val");
        break;
    }
    case ND_AS:
        emit(g, "(%s)(", c_type(g, n->ty));
        gen_expr(g, hg_node_kid(n, 0), NULL);
        emit(g, ")");
        break;
    case ND_UNARY:
        emit(g, "(%s", n->name); gen_expr(g, hg_node_kid(n, 0), NULL); emit(g, ")");
        break;
    case ND_BINARY: {
        HgNode *l = hg_node_kid(n, 0), *r = hg_node_kid(n, 1);
        if ((strcmp(n->name, "==") == 0 || strcmp(n->name, "!=") == 0) &&
            l->ty && strcmp(l->ty, "String") == 0) {
            emit(g, "%shg_string_eq(", strcmp(n->name, "!=") == 0 ? "!" : "");
            gen_expr(g, l, NULL); emit(g, ", "); gen_expr(g, r, NULL); emit(g, ")");
            break;
        }
        emit(g, "("); gen_expr(g, l, NULL);
        emit(g, " %s ", strcmp(n->name, "===") == 0 ? "==" :
                        strcmp(n->name, "!==") == 0 ? "!=" : n->name);
        gen_expr(g, r, NULL); emit(g, ")");
        break;
    }
    case ND_STRUCT_LIT: {
        char root[128]; snprintf(root, sizeof root, "%s", n->name);
        char *dot = strchr(root, '.');
        if (dot) { /* enum variant named-field literal */
            *dot = 0;
            const char *vname = dot + 1;
            HgNode *decl = hg_decl_lookup(root);
            int tag = 0;
            if (decl) for (size_t v = 0; v < decl->kids.len; v++) {
                HgNode *var = hg_node_kid(decl, v);
                if (var->kind == ND_VARIANT && strcmp(var->name, vname) == 0) tag = (int)v;
            }
            emit(g, "(%s){ .tag = %d, .u.%s = {", root, tag, vname);
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (i) emit(g, ", ");
                emit(g, ".%s = ", fi->name);
                gen_expr(g, hg_node_kid(fi, 0), hg_node_kid(fi, 0)->ty);
            }
            emit(g, "} }");
        } else {
            emit(g, "(%s){", root);
            for (size_t i = 0; i < n->kids.len; i++) {
                HgNode *fi = hg_node_kid(n, i);
                if (i) emit(g, ", ");
                emit(g, ".%s = ", fi->name);
                gen_expr(g, hg_node_kid(fi, 0), hg_node_kid(fi, 0)->ty);
            }
            emit(g, "}");
        }
        break;
    }
    case ND_LIST_LIT: {
        int id = g->tmp_counter++;
        emit(g, "({ HgList __l%d = hg_list_new();", id);
        for (size_t i = 0; i < n->kids.len; i++) {
            HgNode *e = hg_node_kid(n, i);
            if (n->aux && strcmp(n->aux, "repeat") == 0) { unsupported(g, n, "重复列表字面量"); break; }
            emit(g, " { %s __e%d_%zu = ", c_type(g, e->ty), id, i);
            gen_expr(g, e, NULL);
            emit(g, "; hg_list_push_copy(&__l%d, &__e%d_%zu, sizeof __e%d_%zu); }", id, id, i, id, i);
        }
        emit(g, " __l%d; })", id);
        break;
    }
    case ND_TUPLE_LIT:
        if (n->kids.len == 0) emit(g, "0");
        else { unsupported(g, n, "元组值"); emit(g, "0"); }
        break;
    case ND_IF: case ND_MATCH: case ND_BLOCK: {
        /* value position: temp + assign (GNU statement expression) */
        int id = g->tmp_counter++;
        char target[32]; snprintf(target, sizeof target, "__v%d", id);
        emit(g, "({ %s %s; ", c_type(g, n->ty), target);
        gen_assign_expr(g, target, n->ty, n, expected);
        emit(g, "%s; })", target);
        break;
    }
    case ND_RETURN:
        emit(g, "({ ");
        if (n->kids.len) { emit(g, "return "); gen_expr(g, hg_node_kid(n, 0), g->ret_ty); emit(g, ";"); }
        else emit(g, "return;");
        emit(g, " 0; })");
        break;
    case ND_BREAK: emit(g, "({ break; 0; })"); break;
    case ND_CONTINUE: emit(g, "({ continue; 0; })"); break;
    case ND_CLOSURE: unsupported(g, n, "闭包"); emit(g, "0"); break;
    case ND_RANGE: unsupported(g, n, "范围值（仅 for 迭代）"); emit(g, "0"); break;
    default: unsupported(g, n, hg_node_kind_name(n->kind)); emit(g, "0"); break;
    }
}

/* string interpolation needs nested concat: handled by rewriting ND_STRING above
   is insufficient for >1 parts; gen_string_expr is used via wrapper below. */

static void gen_stmt(Gen *g, HgNode *n) {
    switch (n->kind) {
    case ND_LET: {
        HgNode *pat = hg_node_kid(n, 0);
        const char *annot = NULL; HgNode *init = NULL;
        for (size_t i = 1; i < n->kids.len; i++) {
            HgNode *k = hg_node_kid(n, i);
            if (k->kind == ND_TYPE) annot = hg_type_string(g->arena, k);
            else init = k;
        }
        if (!pat->aux || strcmp(pat->aux, "binding") != 0) {
            unsupported(g, n, "解构绑定");
            return;
        }
        const char *ty = annot ? annot : (init ? init->ty : "?");
        if (init && init->kind == ND_QUESTION) {
            HgNode *inner = hg_node_kid(init, 0);
            int id = g->tmp_counter++;
            emit(g, "%s __q%d = ", c_type(g, inner->ty), id);
            gen_expr(g, inner, NULL);
            emit(g, ";\n");
            char base[128]; hg_type_base(inner->ty ? inner->ty : "?", base, sizeof base);
            if (strcmp(base, "Result") == 0)
                emit(g, "if (__q%d.tag == 0) return (%s){ .tag = 0, .err = __q%d.err };\n",
                     id, c_type(g, g->ret_ty), id);
            else
                emit(g, "if (__q%d.tag == 0) return (%s){ .tag = 0 };\n", id, c_type(g, g->ret_ty));
            emit(g, "%s %s = __q%d.%s;\n", c_type(g, ty), pat->name, id,
                 strcmp(base, "Result") == 0 ? "ok" : "val");
        } else if (init && (init->kind == ND_MATCH || init->kind == ND_IF || init->kind == ND_BLOCK)) {
            emit(g, "%s %s;\n", c_type(g, ty), pat->name);
            gen_assign_expr(g, pat->name, ty, init, ty);
        } else {
            emit(g, "%s %s = ", c_type(g, ty), pat->name);
            if (init) gen_expr(g, init, ty); else emit(g, "0");
            emit(g, ";\n");
        }
        /* drop owned String/List locals at fn exit (only owning initializers) */
        if (init && (init->kind == ND_STRING || init->kind == ND_CALL ||
                     init->kind == ND_LIST_LIT || init->kind == ND_STRUCT_LIT)) {
            char buf[256];
            if (strcmp(ty, "String") == 0 || strcmp(ty, "Bytes") == 0) {
                snprintf(buf, sizeof buf, "hg_string_drop(%s);\n", pat->name);
                hg_vec_push(&g->drops, hg_arena_strdup(g->arena, buf));
            } else if (strncmp(ty, "List[", 5) == 0) {
                snprintf(buf, sizeof buf, "hg_list_drop(%s);\n", pat->name);
                hg_vec_push(&g->drops, hg_arena_strdup(g->arena, buf));
            }
        }
        break;
    }
    case ND_ASSIGN: {
        HgNode *place = hg_node_kid(n, 0);
        gen_expr(g, place, NULL);
        emit(g, " %s ", n->name);
        gen_expr(g, hg_node_kid(n, 1), place->ty);
        emit(g, ";\n");
        break;
    }
    case ND_DEFER:
        emit(g, "/* defer (S3: LIFO at block exit; emitted inline at block end) */\n");
        /* stored by block handler via node list scan */
        break;
    case ND_EXPR_STMT: {
        HgNode *e = hg_node_kid(n, 0);
        if (e->kind == ND_RETURN) {
            if (e->kids.len) {
                HgNode *v = hg_node_kid(e, 0);
                if (v->kind == ND_MATCH || v->kind == ND_IF || v->kind == ND_BLOCK) {
                    int id = g->tmp_counter++;
                    char target[32]; snprintf(target, sizeof target, "__r%d", id);
                    emit(g, "%s %s;\n", c_type(g, g->ret_ty), target);
                    gen_assign_expr(g, target, g->ret_ty, v, g->ret_ty);
                    emit(g, "return %s;\n", target);
                } else {
                    emit(g, "return ");
                    gen_expr(g, v, g->ret_ty);
                    emit(g, ";\n");
                }
            } else emit(g, "return;\n");
        } else if (e->kind == ND_BREAK) emit(g, "break;\n");
        else if (e->kind == ND_CONTINUE) emit(g, "continue;\n");
        else if (e->kind == ND_QUESTION) {
            HgNode *inner = hg_node_kid(e, 0);
            int id = g->tmp_counter++;
            emit(g, "%s __q%d = ", c_type(g, inner->ty), id);
            gen_expr(g, inner, NULL);
            emit(g, ";\nif (__q%d.tag == 0) return (%s){ .tag = 0, .err = __q%d.err };\n",
                 id, c_type(g, g->ret_ty), id);
        } else if (e->kind == ND_IF || e->kind == ND_MATCH || e->kind == ND_WHILE ||
                   e->kind == ND_FOR || e->kind == ND_LOOP || e->kind == ND_BLOCK) {
            gen_assign_expr(g, NULL, NULL, e, NULL);
            if (e->kind == ND_WHILE || e->kind == ND_FOR || e->kind == ND_LOOP) { /* handled below */ }
        } else {
            gen_expr(g, e, NULL);
            emit(g, ";\n");
        }
        break;
    }
    default:
        gen_expr(g, n, NULL);
        emit(g, ";\n");
        break;
    }
}

static void gen_block(Gen *g, HgNode *block, const char *tail_target) {
    if (!block) return;
    HgVec defers = {0};
    for (size_t i = 0; i < block->kids.len; i++) {
        HgNode *s = hg_node_kid(block, i);
        if (s->kind == ND_DEFER) { hg_vec_push(&defers, s); continue; }
        bool is_tail = s->kind == ND_EXPR_STMT && (s->flags & HG_FLAG_TAIL);
        if (is_tail && tail_target) {
            gen_assign_expr(g, tail_target, NULL, hg_node_kid(s, 0), g->ret_ty);
        } else if (is_tail && !tail_target) {
            /* tail in statement position: evaluate for side effects */
            gen_stmt(g, s);
        } else {
            /* loops as statements */
            HgNode *e = s->kind == ND_EXPR_STMT ? hg_node_kid(s, 0) : NULL;
            if (e && e->kind == ND_WHILE) {
                HgNode *cond = hg_node_kid(e, 0);
                if (cond->kind == ND_LET) {
                    HgNode *pat = hg_node_kid(cond, 0);
                    int id = g->tmp_counter++;
                    emit(g, "while (1) {\n%s __w%d = ", c_type(g, hg_node_kid(cond, 1)->ty), id);
                    gen_expr(g, hg_node_kid(cond, 1), NULL);
                    emit(g, ";\nif (__w%d.tag == 0) break;\n", id);
                    if (pat->kids.len && hg_node_kid(pat, 0)->name)
                        emit(g, "%s %s = __w%d.val;\n",
                             c_type(g, hg_node_kid(pat, 0)->ty ? hg_node_kid(pat, 0)->ty : "?"),
                             hg_node_kid(pat, 0)->name, id);
                    gen_block(g, hg_node_kid(e, 1), NULL);
                    emit(g, "}\n");
                } else {
                    emit(g, "while ("); gen_expr(g, cond, NULL); emit(g, ") {\n");
                    gen_block(g, hg_node_kid(e, 1), NULL);
                    emit(g, "}\n");
                }
            } else if (e && e->kind == ND_FOR) {
                HgNode *pat = hg_node_kid(e, 0);
                HgNode *iter = hg_node_kid(e, 1);
                int id = g->tmp_counter++;
                if (iter->kind == ND_RANGE) {
                    emit(g, "for (int64_t %s = ", pat->name);
                    gen_expr(g, hg_node_kid(iter, 0), NULL);
                    emit(g, "; %s %s ", pat->name, strcmp(iter->name, "..=") == 0 ? "<=" : "<");
                    gen_expr(g, hg_node_kid(iter, 1), NULL);
                    emit(g, "; %s++) {\n", pat->name);
                } else {
                    emit(g, "{ HgList __it%d = ", id);
                    gen_expr(g, iter, NULL);
                    emit(g, ";\nfor (size_t __i%d = 0; __i%d < __it%d.len; __i%d++) {\n", id, id, id, id);
                    emit(g, "%s %s = *(%s *)__it%d.items[__i%d];\n",
                         c_type(g, pat->ty ? pat->ty : "?"), pat->name,
                         c_type(g, pat->ty ? pat->ty : "?"), id, id);
                }
                gen_block(g, hg_node_kid(e, 2), NULL);
                emit(g, "}\n");
                if (iter->kind != ND_RANGE) emit(g, "}\n");
            } else if (e && e->kind == ND_LOOP) {
                emit(g, "while (1) {\n");
                gen_block(g, hg_node_kid(e, 0), NULL);
                emit(g, "}\n");
            } else {
                gen_stmt(g, s);
            }
        }
    }
    for (size_t i = defers.len; i-- > 0;) {
        HgNode *d = defers.items[i];
        gen_expr(g, hg_node_kid(d, 0), NULL);
        emit(g, ";\n");
    }
    hg_vec_free(&defers);
}

/* collect Option/Result instantiations from type strings in AST */
static void collect_inst(Gen *g, HgHash *seen, HgVec *out, const char *ty) {
    if (!ty) return;
    char base[128]; hg_type_base(ty, base, sizeof base);
    if ((strcmp(base, "Option") == 0 || strcmp(base, "Result") == 0) &&
        !strstr(ty, "?") && !hg_hash_get(seen, ty)) {
        hg_hash_put(seen, hg_arena_strdup(g->arena, ty), (void *)1);
        hg_vec_push(out, hg_arena_strdup(g->arena, ty));
    }
    /* nested: Option[Shared[Node]] handled by outer; Result[Option[T],E] rare */
}
static void collect_from_node(Gen *g, HgHash *seen, HgVec *out, HgNode *n) {
    if (!n) return;
    collect_inst(g, seen, out, n->ty);
    if (n->kind == ND_TYPE) collect_inst(g, seen, out, hg_type_string(g->arena, n));
    for (size_t i = 0; i < n->kids.len; i++) collect_from_node(g, seen, out, hg_node_kid(n, i));
}

static const char *fn_ret_ty(Gen *g, HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "return") == 0)
            return hg_type_string(g->arena, k);
    }
    return "()";
}
static void gen_fn_signature(Gen *g, HgNode *fn, const char *self_ty, bool proto) {
    const char *ret = fn_ret_ty(g, fn);
    if (self_ty) emit(g, "%s hg_%s_%s(", c_type(g, ret), self_ty, fn->name);
    else emit(g, "%s hg_%s(", c_type(g, ret), fn->name);
    bool first = true;
    for (size_t i = 0; i < fn->kids.len; i++) {
        HgNode *k = hg_node_kid(fn, i);
        if (k->kind != ND_PARAM) continue;
        if (!first) emit(g, ", ");
        first = false;
        if (k->name && strcmp(k->name, "self") == 0) {
            emit(g, "%s%s self", c_type(g, self_ty ? self_ty : "?"),
                 (fn->flags & HG_FLAG_MUT) ? " *" : "");
        } else {
            const char *pty = k->kids.len ? hg_type_string(g->arena, hg_node_kid(k, 0)) : "?";
            emit(g, "%s%s %s", c_type(g, pty), (k->flags & HG_FLAG_MUT) ? " *" : "", k->name);
        }
    }
    if (first) emit(g, "void");
    emit(g, ")%s", proto ? ";\n" : " {\n");
}

char *hg_codegen_c(HgArena *arena, HgNode *mod, HgDiags *diags) {
    Gen g = { .arena = arena, .diags = diags, .mod = mod };
    HgMirModule *mir = hg_lower(arena, mod);
    if (getenv("HENG_EMIT_MIR")) hg_mir_dump(mir, stderr);

    emit(&g, "/* generated by heng stage0 (transpile C) */\n");
    emit(&g, "#include \"heng_rt.h\"\n#include <string.h>\n#include <stdlib.h>\n\n");

    /* forward typedefs */
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_STRUCT || item->kind == ND_ENUM)
            emit(&g, "typedef struct %s %s;\n", item->name, item->name);
    }
    /* Option/Result instantiations with scalar/pointer args first
       (struct fields like Option[Shared[Node]] need them); rest after type defs. */
    HgHash *seen = hg_hash_new(); HgVec insts = {0};
    collect_from_node(&g, seen, &insts, mod);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
        /* struct/enum definitions */
        for (size_t i = 0; i < mod->kids.len; i++) {
            HgNode *item = hg_node_kid(mod, i);
            if (item->kind == ND_STRUCT) {
                emit(&g, "struct %s {\n", item->name);
                bool any = false;
                for (size_t j = 0; j < item->kids.len; j++) {
                    HgNode *f = hg_node_kid(item, j);
                    if (f->kind != ND_FIELD) continue;
                    any = true;
                    const char *fty = hg_type_string(arena, hg_node_kid(f, 0));
                    if (item->aux && strcmp(item->aux, "tuple") == 0)
                        emit(&g, "  %s v%s;\n", c_type(&g, fty), f->name);
                    else
                        emit(&g, "  %s %s;\n", c_type(&g, fty), f->name);
                }
                if (!any) emit(&g, "  char _empty;\n");
                emit(&g, "};\n");
            } else if (item->kind == ND_ENUM) {
                emit(&g, "struct %s {\n  int tag;\n  union {\n", item->name);
                for (size_t j = 0; j < item->kids.len; j++) {
                    HgNode *v = hg_node_kid(item, j);
                    if (v->kind != ND_VARIANT) continue;
                    emit(&g, "    struct {");
                    if (v->kids.len == 0) emit(&g, " char _empty;");
                    for (size_t f = 0; f < v->kids.len; f++) {
                        HgNode *fld = hg_node_kid(v, f);
                        const char *fty = hg_type_string(arena, hg_node_kid(fld, 0));
                        if (v->aux && strcmp(v->aux, "named") == 0)
                            emit(&g, " %s %s;", c_type(&g, fty), fld->name);
                        else
                            emit(&g, " %s v%s;", c_type(&g, fty), fld->name);
                    }
                    emit(&g, " } %s;\n", v->name);
                }
                emit(&g, "  } u;\n};\n");
            }
        }
        }
        /* Option/Result instantiations */
        for (size_t i = 0; i < insts.len; i++) {
            const char *ty = insts.items[i];
            char base[128]; hg_type_base(ty, base, sizeof base);
            /* extract args */
            char a0[256] = "int64_t", a1[256] = "int64_t";
            const char *lb = strchr(ty, '[');
            if (lb) {
                /* split top-level comma */
                int depth = 0; const char *comma = NULL;
                for (const char *p = lb + 1; *p; p++) {
                    if (*p == '[') depth++;
                    else if (*p == ']') { if (!depth) break; depth--; }
                    else if (*p == ',' && !depth) comma = p;
                }
                if (comma) {
                    snprintf(a0, sizeof a0, "%.*s", (int)(comma - lb - 1), lb + 1);
                    snprintf(a1, sizeof a1, "%.*s", (int)(strlen(comma + 1) - 1), comma + 1);
                } else {
                    snprintf(a0, sizeof a0, "%.*s", (int)(strlen(lb + 1) - 1), lb + 1);
                }
            }
            {
                char b0[128], b1[128];
                hg_type_base(a0, b0, sizeof b0); hg_type_base(a1, b1, sizeof b1);
                bool simple = (hg_is_primitive(b0) || strcmp(b0,"String")==0 || strcmp(b0,"Shared")==0 ||
                               strcmp(b0,"SyncShared")==0 || strcmp(b0,"List")==0 || strcmp(a0,"()")==0) &&
                              (hg_is_primitive(b1) || strcmp(b1,"String")==0 || strcmp(b1,"Shared")==0 ||
                               strcmp(b1,"SyncShared")==0 || strcmp(b1,"List")==0 || strcmp(a1,"()")==0 || strcmp(a1,"int64_t")==0);
                if ((pass == 0) != simple) continue;
            }
            if (strcmp(base, "Option") == 0)
                emit(&g, "typedef struct { int tag; %s val; } %s;\n",
                     c_type(&g, a0), c_type(&g, ty));
            else
                emit(&g, "typedef struct { int tag; %s ok; %s err; } %s;\n",
                     strcmp(a0, "()") == 0 ? "int" : c_type(&g, a0),
                     strcmp(a1, "()") == 0 ? "int" : c_type(&g, a1), c_type(&g, ty));
        }
    
    }
    hg_hash_free(seen); hg_vec_free(&insts);

    /* prototypes */
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        if (mf->fn->kids.len && hg_node_kid(mf->fn, 0)->kind == ND_GENERIC) continue;
        gen_fn_signature(&g, mf->fn, mf->self_ty, true);
    }
    emit(&g, "\n");

    /* definitions */
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        HgNode *fn = mf->fn;
        if (fn->kids.len && hg_node_kid(fn, 0)->kind == ND_GENERIC) continue;
        g.ret_ty = fn_ret_ty(&g, fn);
        g.self_ty = mf->self_ty;
        g.mut_params = hg_hash_new();
        g.drops = (HgVec){0};
        for (size_t j = 0; j < fn->kids.len; j++) {
            HgNode *k = hg_node_kid(fn, j);
            if (k->kind == ND_PARAM && (k->flags & HG_FLAG_MUT) && k->name &&
                strcmp(k->name, "self") != 0)
                hg_hash_put(g.mut_params, k->name, (void *)1);
        }
        gen_fn_signature(&g, fn, mf->self_ty, false);
        HgNode *body = NULL;
        for (size_t j = 0; j < fn->kids.len; j++)
            if (hg_node_kid(fn, j)->kind == ND_BLOCK) body = hg_node_kid(fn, j);
        if (strcmp(g.ret_ty, "()") == 0) {
            gen_block(&g, body, NULL);
        } else {
            emit(&g, "%s __ret = {0};\n", c_type(&g, g.ret_ty));
            /* tail handled via gen_block target; early returns bypass drops (leak, not UB) */
            gen_block(&g, body, "__ret");
            for (size_t d = g.drops.len; d-- > 0;) emit(&g, "%s", (char *)g.drops.items[d]);
            emit(&g, "return __ret;\n");
        }
        if (strcmp(g.ret_ty, "()") == 0)
            for (size_t d = g.drops.len; d-- > 0;) emit(&g, "%s", (char *)g.drops.items[d]);
        emit(&g, "}\n\n");
        hg_hash_free(g.mut_params);
        hg_vec_free(&g.drops);
    }

    /* main wrapper */
    HgNode *main_fn = hg_decl_lookup("main");
    if (!main_fn) {
        hg_diag_add(diags, "E0302", mod->span, "缺少 main 函数");
        free(g.buf);
        return NULL;
    }
    const char *mret = fn_ret_ty(&g, main_fn);
    emit(&g, "int main(void) {\n");
    if (strcmp(mret, "()") == 0) {
        emit(&g, "  hg_main();\n  return 0;\n");
    } else {
        emit(&g, "  %s __r = hg_main();\n  return __r.tag == 1 ? 0 : 1;\n", c_type(&g, mret));
    }
    emit(&g, "}\n");

    if (g.failed) { free(g.buf); return NULL; }
    char *out = hg_arena_strdup(arena, g.buf ? g.buf : "");
    free(g.buf);
    return out;
}

int hg_build_native(const char *heng_file, const char *c_src, const char *out, bool run) {
    (void)heng_file;
    const char *rt_dir = getenv("HENG_RUNTIME_DIR");
    char rt_c[1024], rt_h_dir[1024];
    const char *candidates[] = { rt_dir, "seed/runtime", "../seed/runtime", NULL };
    bool found = false;
    for (int i = 0; i < 3; i++) {
        if (!candidates[i]) continue;
        snprintf(rt_c, sizeof rt_c, "%s/heng_rt.c", candidates[i]);
        if (access(rt_c, R_OK) == 0) {
            snprintf(rt_h_dir, sizeof rt_h_dir, "%s", candidates[i]);
            found = true; break;
        }
    }
    if (!found) {
        fprintf(stderr, "heng: runtime not found (set HENG_RUNTIME_DIR)\n");
        return 2;
    }
    char tmpl[] = "/tmp/heng-gen-XXXXXX.c";
    int fd = mkstemps(tmpl, 2);
    if (fd < 0) { perror("mkstemps"); return 2; }
    FILE *f = fdopen(fd, "w");
    fputs(c_src, f);
    fclose(f);

    char exe_tmpl[] = "/tmp/heng-exe-XXXXXX";
    const char *exe = out;
    if (run || !out) {
        int efd = mkstemp(exe_tmpl);
        if (efd < 0) { perror("mkstemp"); return 2; }
        close(efd);
        exe = exe_tmpl;
    }
    const char *cc = getenv("CC");
    if (!cc) cc = "cc";
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "%s -std=c11 -O2 -Wall -I%s %s %s -lm -o %s",
             cc, rt_h_dir, tmpl, rt_c, exe);
    int rc = system(cmd);
    unlink(tmpl);
    if (rc != 0) {
        fprintf(stderr, "heng: C compiler failed\n");
        if (run || !out) unlink(exe_tmpl);
        return 1;
    }
    if (!run) return 0;
    rc = system(exe);
    unlink(exe_tmpl);
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    return 1;
}
