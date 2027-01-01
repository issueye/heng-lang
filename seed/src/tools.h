#ifndef HG_TOOLS_H
#define HG_TOOLS_H
#include "driver.h"

/* M3-c toolchain subcommands (DESIGN §9.1): lint/doc/pkg/bindgen/lsp/
   explain/new. Implemented in tools.c on top of the driver pipeline. */
bool hg_tools_is_cmd(const char *cmd);
int hg_tools_main(int argc, char **argv);

/* Render a declaration signature (fn/struct/enum/trait/const/static/
   type-alias/impl header) as Heng source text; arena-owned. Shared by
   doc generation and LSP hover. parent = enclosing impl/trait target
   name or NULL. */
char *hg_sig_render(HgArena *arena, HgNode *n, const char *parent);

#endif
