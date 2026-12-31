#include "mir.h"
#include "check.h"
#include <string.h>

static void lower_block(HgArena *a, HgMirBlock *blk, HgNode *block) {
    if (!block) return;
    for (size_t i = 0; i < block->kids.len; i++) {
        HgNode *s = hg_node_kid(block, i);
        HgMirInstr *ins = hg_arena_alloc(a, sizeof *ins);
        ins->node = s;
        switch (s->kind) {
        case ND_LET: ins->op = "let"; break;
        case ND_ASSIGN: ins->op = "assign"; break;
        case ND_DEFER: ins->op = "defer"; break;
        case ND_EXPR_STMT: {
            HgNode *e = hg_node_kid(s, 0);
            ins->op = e->kind == ND_RETURN ? "return"
                    : (e->kind == ND_IF || e->kind == ND_MATCH ||
                       e->kind == ND_WHILE || e->kind == ND_FOR || e->kind == ND_LOOP)
                        ? "branch" : "expr";
            break;
        }
        default: ins->op = "expr"; break;
        }
        hg_vec_push(&blk->instrs, ins);
    }
}
static HgNode *find_body(HgNode *fn) {
    for (size_t i = 0; i < fn->kids.len; i++)
        if (hg_node_kid(fn, i)->kind == ND_BLOCK) return hg_node_kid(fn, i);
    return NULL;
}
static void add_fn(HgArena *a, HgMirModule *mir, HgNode *fn, const char *self_ty, HgNode *impl) {
    HgNode *body = find_body(fn);
    if (!body) return;
    HgMirFn *mf = hg_arena_alloc(a, sizeof *mf);
    mf->fn = fn; mf->self_ty = self_ty; mf->impl = impl;
    HgMirBlock *blk = hg_arena_alloc(a, sizeof *blk);
    lower_block(a, blk, body);
    /* destructor insertion point (S2 basic): drop owned locals at exit */
    HgMirInstr *drop = hg_arena_alloc(a, sizeof *drop);
    drop->op = "drop-locals"; drop->node = body;
    hg_vec_push(&blk->instrs, drop);
    hg_vec_push(&mf->blocks, blk);
    hg_vec_push(&mir->fns, mf);
}
HgMirModule *hg_lower(HgArena *arena, HgNode *mod) {
    HgMirModule *mir = hg_arena_alloc(arena, sizeof *mir);
    mir->mod = mod;
    for (size_t i = 0; i < mod->kids.len; i++) {
        HgNode *item = hg_node_kid(mod, i);
        if (item->kind == ND_FN) add_fn(arena, mir, item, NULL, NULL);
        else if (item->kind == ND_IMPL) {
            const char *target = "?";
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_TYPE && k->aux && strcmp(k->aux, "target") == 0)
                    target = hg_type_string(arena, k);
            }
            for (size_t j = 0; j < item->kids.len; j++) {
                HgNode *k = hg_node_kid(item, j);
                if (k->kind == ND_FN) add_fn(arena, mir, k, target, item);
            }
        }
    }
    return mir;
}
void hg_mir_dump(HgMirModule *mir, FILE *out) {
    for (size_t i = 0; i < mir->fns.len; i++) {
        HgMirFn *mf = mir->fns.items[i];
        fprintf(out, "fn %s%s%s:\n", mf->self_ty ? mf->self_ty : "",
                mf->self_ty ? "." : "", mf->fn->name);
        for (size_t b = 0; b < mf->blocks.len; b++) {
            HgMirBlock *blk = mf->blocks.items[b];
            fprintf(out, "  bb%zu:\n", b);
            for (size_t j = 0; j < blk->instrs.len; j++) {
                HgMirInstr *ins = blk->instrs.items[j];
                fprintf(out, "    %s (line %d)\n", ins->op, ins->node->span.line);
            }
        }
    }
}
