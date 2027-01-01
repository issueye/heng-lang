#ifndef HG_CHECK_H
#define HG_CHECK_H
#include "ast.h"

void hg_resolve(HgArena *arena, HgNode *mod, HgDiags *diags);
void hg_check(HgArena *arena, HgNode *mod, HgDiags *diags);

/* Registry built by hg_resolve, used by checker and codegen (single module). */
HgNode *hg_decl_lookup(const char *name);            /* struct/enum/fn/trait/const */
HgNode *hg_method_lookup(const char *type, const char *method);
HgNode *hg_impl_lookup(const char *trait, const char *type); /* impl Trait for Type */
HgNode *hg_method_impl_lookup(const char *type, const char *method);
bool hg_is_prelude_type(const char *name);
bool hg_is_primitive(const char *name);
char *hg_type_string(HgArena *arena, HgNode *type_node);
void hg_type_base(const char *ty, char *buf, size_t cap); /* List<Shape> -> List */

/* Core trait method table (SPEC §12.3), shared by checker and codegen.
   Returns method count; hg_core_trait_method fills name/return/param types
   (type strings may mention Self). -1/NULL for non-core traits. */
int hg_core_trait_method_count(const char *trait);
const char *hg_core_trait_method(const char *trait, int idx,
                                 const char **ret_ty, const char **param_tys,
                                 int *nparams, int *self_conv); /* conv 0 borrow 1 mut 2 take */
bool hg_is_core_trait(const char *trait);
/* Concrete-type trait satisfaction (core auto/derive/impl + user impl).
   Generic variables are the caller's concern (bounds). */
bool hg_type_has_trait(const char *trait, const char *ty);

/* S8 FFI helpers shared with codegen/driver. */
HgNode *hg_node_attr(HgNode *n, const char *name); /* ND_ATTR kid or NULL */
/* First meaningful token of #[name(...)] aux ("m" from link("m")/link(name="m")). */
const char *hg_attr_arg(HgArena *arena, HgNode *attr);
bool hg_is_repr_c(HgNode *decl, bool *packed_out);
bool hg_link_lib_valid(const char *lib);
bool hg_ffi_safe_ty(const char *ty, bool is_return);

#endif
