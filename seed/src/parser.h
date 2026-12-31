#ifndef HG_PARSER_H
#define HG_PARSER_H
#include "ast.h"

HgNode *hg_parse(HgArena *arena, const char *file, const char *src, size_t len, HgDiags *diags);

#endif
