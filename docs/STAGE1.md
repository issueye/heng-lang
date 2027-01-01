# stage1 前端（M2-a）

以 S0 Heng 重写编译器前端 lexer/parser/check，由 stage0 编译产出，
严格模式（`--strict-ownership`）开启。

进度：批1 lexer、批2 parser 已落地（check 批次进行中）。验收：stage1 `check` examples
全集通过，且 examples+conformance 诊断码（退出码 + error 码序列）
与 stage0 一致（`tools/stage1.py compare`）。

## 结构

stage0 只编译单文件（跨模块 import 报 E0901），故模块为源码文件、
构建时按序拼接为一个编译单元（`build/stage1.heng`，生成物不入仓）：

| 模块 | 内容 |
|---|---|
| `stage1/src/common.heng` | 诊断（人类/JSON）、字符串工具 |
| `stage1/src/lexer.heng` | 词法（SPEC §2，对齐 seed lexer 诊断 E0101–E0104） |
| `stage1/src/parser.heng` | AST arena（`List<Node>` + 子节点下标）+ 递归下降（SPEC §3） |
| `stage1/src/check.heng` | 名称解析 + 类型/泛型/效应/所有权核心检查 |
| `stage1/src/main.heng` | 驱动：`check [--strict-ownership] [--diagnostics=json] [--dump-ast] [--dump-tokens]` |

```sh
make stage1          # 拼接 + stage0 严格检查 + 构建 build/heng1
make stage1-compare  # stage0 vs stage1 诊断对比（examples+conformance）
./build/heng1 check docs/examples/01-hello.heng
```

AST 与类型表示刻意与 stage0 同口径：节点 kind/name/aux/flags/kids、
类型为规范字符串（`List<Shape>`），使诊断顺序与代码可逐条对照
seed 的 lexer.c/parser.c/check.c/own.c。std 源码层合并与 stage0
同口径：import std.io/fs/time/process 时合并 `lib/std/*.heng`
（候选目录 `lib/std`、`../lib/std`、`seed/../lib/std`，找不到 E0901）。

## 覆盖与未覆盖（明示）

覆盖：词法全集、语法全集（EBNF 产生式与泛型 `<>` 消歧、旧 `[]`
泛型 E0300、条件位 struct-lit E0300）、名称解析 E0202、类型检查
核心（推断/兼容/泛型统一与约束 E0206/孤儿 E0207/穷尽 E0205）、
效应（pub 标注与 io/pure E0601）、unsafe/FFI 边界（E0701/E0703/
E0704、W0702）、所有权核心（资源 use-after-take E0501、非 Send
跨任务/channel E0406、Span 字段 E0401、引用类型 E0403、直接自包含
E0405、static E0402）。

未覆盖（M2-b own/autofix/codegen 移植时补）：
- 自动化解报告（`--report-autofix`、autofix 记录、W0501 档②警告）
  与严格模式档②转报错的完整场景表；stage1 check 只保证档③报错码。
- own 全量流分析（别名/借用冲突/部分移动等档①②判定不影响
  check 通过与否的部分）。
- `\u{...}`/`\xNN`（≥128）解码值近似为 `�`：stage0 无
  i64→char 转换（E0303）、Bytes.push 代码生成损坏，S0 内无
  码点构造 char 的路径；不影响诊断码，影响字符串字面量内容保真。
- 诊断 labels/fixes 的机器可读 edits（JSON 中 labels 为空、
  fixes 仅标题）；人类格式含 span/源码行/修复建议文本。
- `build/run/test/fmt` 子命令（M2-b/M3）；stage1 本批只有 check。

## stage0 限制（写 stage1 时实测，代码中已规避）

- 字符串插值内嵌套字符串字面量（`"{f(\"x\")}"`）词法损坏：避开。
- 块尾 expr-stmt 即使带 `;` 也作尾值：值返回调用作末语句用
  `let _ = ...;`。
- mut 方法把借用 String push 进 self 的 `List<String>` 运行期 OOM：
  存储参数用 `take` 或 `.copy()`。
- 元组返回结构体类型代码生成不完整类型：用结果结构体。
- 字符串字面量含 `\0` 被截断：ASCII 表 1..127 + 0 特判。
