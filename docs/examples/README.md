# 示例集（M0 冻结）

全部示例符合 [SPEC.md](../SPEC.md) v0.1 语法且在 S0 子集内（[S0-SUBSET.md](../S0-SUBSET.md)）。
无编译器阶段为静态核对；M1 各步以本目录为验收件（见 [M1-PLAN.md](../M1-PLAN.md) §3）。
运行方式（M1 后）：`heng run examples/01-hello.heng`。

| 文件 | 演示什么 | SPEC 条款 | 预期输出 |
|---|---|---|---|
| `01-hello.heng` | L1 入门：函数、字符串插值、借用参数下重复使用 | §4、§6.2、§12.1 | `你好，衡！` / `再打一次招呼：你好，衡！` |
| `02-struct-enum-error.heng` | struct/enum ADT、模式匹配、Result+`?`、列表迭代借用 | §5.3、§5.5、§4.5 | `共 2 个图形，总面积 24.57` / `再算一次：24.57` |
| `03-generics.heng` | trait 约束泛型、`mut` 参数原地排序 | §5.6、§6.2 | `最高分 = 7` / `排序后：1 2 3` |
| `04-ownership.heng` | 所有权三规则：借/mut/take/`Shared` 图结构 | §6.1–§6.6 | `衡！` / `msg 还在：衡` / `xs 长度 3` / `b.next = 1`（另生成 `archive.tmp` 空文件） |
| `05-autofix.heng` | 自动化解 A1/A4/A7/A2 触发例，报告插入点 | §7.2 | `衡语言 的字节长度是 9` / `你好` / `xs 最终长度 4` / `快照长度 3，ys 长度 4`；`--report-autofix` 至少列 A1、A4、A7、A2 四处档① |
| `06-concurrency.heng` | 结构化任务+有界 channel 所有权转移 | §9 | `0..100 之和 = 4950` |
| `07-file-io.heng` | 文件写读、BufWriter、defer、错误传播 | §4.4、§12.3 | `读回 19 字节` 后打印三行内容（另生成 `report.txt`） |
| `08-lexer-fragment.heng` | 小型词法器：S0 够写编译器的证明件 | S0-SUBSET §3 | `ident(heng)` / `plus` / `number(42)` / `eof` |

注：02 面积 = π·2² + 3·4 = 12.566 + 12 = 24.566 → `:.2` 显示 24.57。05 中「衡语言」UTF-8 为 9 字节。07 内容 `衡\nHeng\nM0 冻结\n` 为 3+1+4+1+2+1+6+1 = 19 字节。
