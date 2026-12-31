#ifndef HG_CHECK_H
#define HG_CHECK_H
#include "ast.h"

void hg_resolve(HgArena *arena, HgNode *mod, HgDiags *diags);
void hg_check(HgArena *arena, HgNode *mod, HgDiags *diags);

/* Registry built by hg_resolve, used by checker and codegen (single module). */
HgNode *hg_decl_lookup(const char *name);            /* struct/enum/fn/trait/const */
HgNode *hg_method_lookup(const char *type, const char *method);
bool hg_is_prelude_type(const char *name);
bool hg_is_primitive(const char *name);
char *hg_type_string(HgArena *arena, HgNode *type_node);
void hg_type_base(const char *ty, char *buf, size_t cap); /* List[Shape] -> List */

#endif
