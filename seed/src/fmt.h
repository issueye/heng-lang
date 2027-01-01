#ifndef HG_FMT_H
#define HG_FMT_H
#include "base.h"

/* heng fmt 定版（M1 收口批 4）：保注释 token 流规范化。
   保留原有换行位置（换行有语句终止/续行语义，不增删行）；
   规范化 4 空格缩进、运算符/标点间距、连续空行最多 1、
   行尾空白、CRLF->LF、文件末尾单换行。泛型 <> 紧贴排版；
   旧 [] 泛型由 parser 报 E0300，fmt 拒绝输出（driver 先 parse）。
   返回 malloc 的新文本，调用方 free。 */
char *hg_fmt_source(const char *src, size_t len);

#endif
