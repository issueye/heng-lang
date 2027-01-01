#ifndef HG_CODEGEN_H
#define HG_CODEGEN_H
#include "ast.h"
typedef struct {
    bool require_main;
    bool test_mode;          /* S8: synthesize test harness main */
    const char *test_filter; /* substring filter or NULL */
} HgCodegenOpts;
char *hg_codegen_c(HgArena *arena, HgNode *mod, HgDiags *diags);
char *hg_codegen_c_opts(HgArena *arena, HgNode *mod, HgDiags *diags,
                        const HgCodegenOpts *opts);
/* SPEC §11 --emit-header: C header for pub extern "C" fn + repr(C) types. */
char *hg_emit_header(HgArena *arena, HgNode *mod, HgDiags *diags,
                     const char *header_name);
int hg_build_native(const char *heng_file, const char *c_src, const char *out, bool run);
/* lib_mode: build static archive at out instead of executable.
   link_libs: validated #[link] names appended as -l<lib>. */
int hg_build_native_opts(const char *heng_file, const char *c_src, const char *out,
                         bool run, bool lib_mode,
                         const char **link_libs, int n_link_libs);
#endif
