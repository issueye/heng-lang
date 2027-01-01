# stage1 全量（M2-a 前端 + M2-b 全量）

以 S0 Heng 重写编译器前端 lexer/parser/check，由 stage0 编译产出，
严格模式（`--strict-ownership`）开启。

进度：批1 lexer、批2 parser、批3 check 已落地，M2-a 验收通过：
stage1 `check` examples 全集通过，examples+conformance 共 60 例
诊断（退出码 + error 码序列，默认与 `--strict-ownership` 两模式）
与 stage0 逐例一致，warning 码亦一致（`tools/stage1.py compare`）；
stage1 自检拼接源码 `build/stage1.heng`（8857 行）双模式 rc=0。

M2-b（2027-01-01）五批落地：批1 own/autofix 全量（报告记录/汇总/
预算 E0508/A6 装箱/纯读重排/冲突标注/闭包捕获计划，语料 360 例 +
自检 autofix 逐条与 stage0 一致）；批2 codegen-C 移植（约 9700 行）；
批3 driver（build/run/test/fmt/--emit-c/--lib/--emit-header，
fmt 与 stage0 逐字一致）；批4 接口文件 + 增量缓存
（docs/INCREMENTAL.md）；批5 bindgen 子集（内置解析，非 libclang）
+ `chan.select`（SPEC §9.2，运行时 `hg_chan_select_any` 轮询实现）。
验收：stage0 严格模式编译 stage1 成功（20757 行）；stage1 编译
examples+conformance 可运行例 39 例运行输出/退出码与 stage0 一致
（`make stage1-compare` 含 run-compare 门禁）；stage1 自编译冒烟
（emit C -> cc -> check/run）通过。M3-a fixpoint 已完成：
heng1 自编译 hengc2、hengc2 自编译 hengc3，生成 C 与两代二进制
逐字节一致，conformance 在 hengc2 下全过（`make fixpoint`，
确定性审计见 docs/FIXPOINT.md）。

## 结构

stage0 只编译单文件（跨模块 import 报 E0901），故模块为源码文件、
构建时按序拼接为一个编译单元（`build/stage1.heng`，生成物不入仓）：

| 模块 | 内容 |
|---|---|
| `stage1/src/common.heng` | 诊断（人类/JSON）、字符串工具 |
| `stage1/src/lexer.heng` | 词法（SPEC §2，对齐 seed lexer 诊断 E0101–E0104） |
| `stage1/src/parser.heng` | AST arena（`List<Node>` + 子节点下标）+ 递归下降（SPEC §3） |
| `stage1/src/check.heng` | 名称解析 + 类型/泛型/效应/所有权核心检查 |
| `stage1/src/codegen.heng` | codegen-C 移植（对齐 seed codegen_c.c） |
| `stage1/src/fmt.heng` | fmt token 流格式化（对齐 seed fmt.c） |
| `stage1/src/incr.heng` | 接口文件 `.hengi` + 增量缓存（§10.3/§13） |
| `stage1/src/bindgen.heng` | bindgen 子集（§11.3，默认 borrowed + lint 提醒） |
| `stage1/src/main.heng` | 驱动：check/build/run/test/fmt/bindgen 全子命令 |

```sh
make stage1          # 拼接 + stage0 严格检查 + 构建 build/heng1
make stage1-compare  # stage0 vs stage1 诊断对比（examples+conformance）
make fixpoint        # M3-a 自举字节一致 + hengc2 conformance（慢）
./build/heng1 check docs/examples/01-hello.heng
```

AST 与类型表示刻意与 stage0 同口径：节点 kind/name/aux/flags/kids、
类型为规范字符串（`List<Shape>`），使诊断顺序与代码可逐条对照
seed 的 lexer.c/parser.c/check.c/own.c。std 源码层合并与 stage0
同口径：import std.io/fs/time/process 时合并 `lib/std/*.heng`
（候选目录 `lib/std`、`../lib/std`、`seed/../lib/std`，找不到 E0901）。

## 覆盖与未覆盖（明示）

覆盖：词法全集、语法全集（EBNF 产生式与泛型 `<>` 消歧、旧 `[]`
泛型 E0300、条件位 struct-lit E0300）、名称解析 E0202/E0901、类型
检查核心（推断/兼容/泛型统一与约束 E0206/孤儿 E0207/穷尽 E0205/
`?` E0304/非法 `as` E0303、内置方法与模块函数表、std 合并）、效应
（pub 标注与 io/pure E0601）、unsafe/FFI 边界（E0701/E0703/E0704、
W0702）、所有权核心（资源 use-after-take E0501、逃逸捕获 E0404、
非 Send 跨任务/channel E0406、两 mut 同位 E0503、Span 字段 E0401、
引用类型 E0403、直接/互自包含 E0405、static E0402；档②主要触发点
默认 W0501、严格模式转对应错误码，含函数级 `#[strict]`）。

未覆盖（M2-b 后明示）：
- 环境变量（`HENG_LIB_DIR`/`HENG_RUNTIME_DIR`/`CC`/`HENG_CFLAGS`）
  无 S0 API 不读；临时文件固定名 `/tmp/heng1-*`，并行构建互踩；
  子进程输出捕获后打印，stdout/stderr 交错顺序丢失（流向正确：
  stderr 逐行转 stderr，M3-a fixpoint conformance 暴露并修复；
  末行无换行时补换行）。
- 增量只加速无变更重编；改函数体全量重编（docs/INCREMENTAL.md）。
- bindgen 子集外：函数指针/位域/union/变参/宏展开，跳过并注释。
- M3-c 工具链（lint/doc/pkg/lsp/explain/new/watch + bindgen 完整版
  + 变参/extern static 语法）先行于 seed，stage1 滞后一版未跟进
  （docs/TOOLCHAIN.md）；stage1 不识变参/extern static 源码。
- select 为 100us 轮询（无 condvar fan-in），无超时变体；
  嵌套元组模式 `Some((a, b))` 绑定 codegen 损坏（stage0 同病），
  用 `Some(pair)` + `pair.0`。
- 元组 trait helper：checker `has_trait` 对元组恒 false（与 seed
  一致），codegen 侧补齐 helper 生成（seed 靠 --gc-sections 掩盖
  缺失符号，Map eq 真引用时链接失败）。
- shared-mutex 闭包捕获额外打 `FLAG_CELL_MUTEX`（seed own.c 从不
  设置，跨任务 var 捕获无 mutex 是竞态，视为修复）。
- `HENG_LIB_DIR` 环境变量（S0 无环境变量 API）：std 合并只查
  相对候选目录，异地运行时需在仓库根或其子目录执行。
- `\u{...}`/`\xNN`（≥128）解码值近似为 `�`：stage0 无
  i64→char 转换（E0303）、Bytes.push 代码生成损坏，S0 内无
  码点构造 char 的路径；不影响诊断码，影响字符串字面量内容保真。
- 诊断 labels/fixes 的机器可读 edits（JSON 中 labels 为空、
  fixes 仅标题）；人类格式含 span/源码行/修复建议文本。
- 借用参数/字段直接传 `take` 形参时 codegen 未自动克隆，接收方
  存储后与调用方共享 buf、双重释放（M3-a ASan 实测
  `synth_path` 合成节点触发 conc-03 堆损坏，已源级 `.copy()`
  规避；codegen 根治留后续阶段，写 stage1 时同类传参须显式
  `.copy()`）。

## stage0 限制（写 stage1 时实测，代码中已规避）

- 字符串插值内嵌套字符串字面量（`"{f(\"x\")}"`）词法损坏：避开。
- 块尾 expr-stmt 即使带 `;` 也作尾值：值返回调用作末语句用
  `let _ = ...;`。
- mut 方法把借用 String push 进 self 的 `List<String>` 运行期 OOM：
  存储参数用 `take` 或 `.copy()`。
- 元组返回结构体类型代码生成不完整类型：用结果结构体。
- 字符串字面量含 `\0` 被截断：ASCII 表 1..127 + 0 特判。
- 尾部裸 `-1`/`[]` 会被解析成二元/索引续接：用 `return -1;` 或
  先绑定变量。
- `Map.insert` 返回 Option，作块尾值会污染分支类型：`let _ =`。
- 全量 stage1 生成 C 约 14MB，`-O2` 编译数分钟：`tools/stage1.py build`
  经 `HENG_CFLAGS=-O0` 构建（约 10 秒）。
