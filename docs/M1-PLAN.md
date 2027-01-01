# M1 计划：stage0 C 种子编译器 — M0 冻结

> 依据：[SPEC.md](SPEC.md) v0.1、[S0-SUBSET.md](S0-SUBSET.md)。量级 3–5 人月（DESIGN §10）。
> 目标：C11 种子 `hengc0` 编译 S0 程序（转译 C 后端），过 conformance S0 子集，`check` 吞吐达目标量级并实测校准。

## 1. 工程约定（C11）
- **零第三方依赖**，单仓库 `seed/`，构建：`cc -std=c11 -O2 -Wall -Wextra -Werror`；CI 三平台（Linux/macOS/Windows）矩阵。
- **arena 分配**：AST/HIR/MIR 节点按模块 arena 分配、整模块一次释放；禁止逐节点 free。诊断/字符串驻留表为长寿命 arena。
- **字符串驻留**：标识符与字符串字面量驻留为 `InternId`（u32），比较为整数比较；开放寻址哈希表。
- **无回溯解析**：递归下降 + Pratt 表达式；条件位置禁裸 struct-lit（SPEC §3 要点 2）；错误恢复：同步到语句边界，一次报多错。
- **数据结构**：动态数组宏（`Vec(T)`）、开放寻址哈希表、位集；不用链表作主结构（缓存友好，编译速度）。
- **确定性**：哈希种子固定、遍历顺序稳定、无时间戳入产物、自动化解插入顺序确定（fixpoint 前提）。
- **诊断延迟格式化**：先存结构化诊断（码/span/参数），输出时格式化（人类/JSON 双路，SPEC §12.4）。
- 命名：模块前缀 `hg_`；头文件只暴露接口；每模块配单元测试（C 侧 `seed/tests/`）。
- 生成 C 代码带 `#line` 映射回 .heng 源码；生成代码过 ASan/LSan 的 CI 任务。

## 2. 模块划分、接口与规模估计
| 模块 | 文件 | 接口（输入→输出） | 规模估计（行） |
|---|---|---|---|
| 基础 | `arena.c/h`、`vec.h`、`hash.c/h`、`intern.c/h`、`diag.c/h` | 分配/容器/驻留/诊断收集与双格式输出 | 1,500 |
| 词法 | `lexer.c/h` | 源码字节 → Token 流（含 span、插值分段） | 900 |
| 语法 | `ast.h`、`parser.c/h` | Token 流 → AST（arena 节点，span 全覆盖） | 2,200 |
| 名称/类型 | `resolve.c`、`check.c/h`、`types.c/h` | AST → HIR（定型、泛型擦除字典表、trait impl 索引） | 3,500 |
| 所有权 | `borrow.c/h`、`autofix.c/h` | HIR → MIR 前标注：借用区间、自动化解插入点（三档、报告） | 2,500 |
| MIR | `mir.h`、`lower.c` | HIR → MIR CFG 基本块（显式克隆/装箱/计数/析构操作） | 1,800 |
| 代码生成 | `codegen_c.c/h` | MIR → C99 源码（#line、字典传递、COW/Shared 运行时调用） | 2,500 |
| 运行时 | `runtime/heng_rt.c/h` | 分配、String/List/Map COW、Shared 计数、环收集、panic、任务/channel/Mutex、文件 IO 垫片 | 3,000 |
| 标准库（Heng 写） | `lib/core.heng`、`lib/alloc.heng`、`lib/std/*.heng` | SPEC §12.3 冻结面；core 少量 intrinsic 由种子识别 | 2,500 |
| 驱动 | `main.c`、`driver.c` | 子命令 check/build/run/test/fmt（fmt 为 AST 打印器）；调 tcc/cc | 1,200 |
| 合计 | | | **~21,600**（含测试另计 ~4,000） |

关键接口冻结：
- `hg_parse(arena, intern, source, diag) -> AstModule*`
- `hg_check(...) -> HirModule*`（含效应标注检查、Send/Sync 推导结果）
- `hg_analyze_ownership(hir, strict, diag, autofix_report) -> MirModule*`
- `hg_emit_c(mir, out) -> void`；运行时 ABI 头 `heng_rt.h` 为种子与生成代码的唯一契约，变更须同步 stage1。

## 3. 开发顺序与每步验收
| 步 | 内容 | 验收 |
|---|---|---|
| S1 | 基础+词法+语法+AST 打印（fmt 雏形） | examples/ 全部可解析并往返打印；conformance 语法正例全过、反例报对码 |
| S2 | 名称解析+类型检查（无泛型）+转译 C 直通（标量/struct/enum/match） | examples/01、02 编译运行输出符 README |
| S3 | 容器 COW+String 插值+Option/Result+?+最小 std（io/fs） | examples/03（泛型除外部分）、07 运行通过 |
| S4 | 泛型擦除+trait+字典传递+dyn | examples/03 全过；conformance 类型用例全过 |
| S5 | 所有权分析+自动化解档①（借用缩短/拆分/COW 克隆/装箱/快照迭代）+报告 | examples/04、05 运行通过且报告插入点符预期；A1/A2/A4/A6/A7 用例过 |
| S6 | 自动化解档②③（深克隆/Shared 包装/锁包装/报错）+严格模式 | A3/A5/A8/A9/A10 用例过；严格模式三件套过 |
| S7 | 并发运行时（task/channel/Mutex）+Send/Sync（已完成：真线程 spawn/scope/channel/join、try_send/try_recv、handle move 捕获；RwLock/Atomic 与 Mutex.lock 守卫未做，Windows 运行时未验证） | examples/06 运行通过；A8 用例过；conformance 35/35 |
| S8 | FFI/unsafe/extern/emit-header；test 子命令；诊断 JSON（已完成：双向 FFI e2e、panic 跨界 abort、CBox/CString/CStr、mem/get_unchecked、W0702/E0703/E0704；句柄/heng_release 与 bindgen 未做，Windows 未验证，口径见 FFI.md。同期泛型 `[]`→`<>` 整仓替换） | conformance 45/45；examples/08 输出 ident(heng)/plus/number(42)/eof |
| S9 | 速度校准：check 吞吐基准（合成语料+examples 放大）、hello 体积（已完成，见 docs/BENCH.md） | 达 SPEC §13 目标量级或如实报告差距与原因 |

每步合并门槛：该步验收 + 既有 conformance 不回退 + ASan 任务绿。本地提交、验收报告、批准后推送（沿用用户工作流；仓库建立另行批准）。

## 4. 第一批任务清单（commit 粒度，S1–S2）
1. `seed: 工程骨架` — 目录、构建脚本（cc 探测）、CI 三平台、空 main 与 `--version`。
2. `seed: arena/vec/hash/intern 基础库` — 含单元测试。
3. `seed: diag 诊断收集与人类格式` — span、错误码、JSON Lines 输出骨架。
4. `seed: lexer` — SPEC §2 全集，含插值分段、嵌套块注释、保留字 E0102。
5. `seed: ast 节点定义` — arena 分配、span、打印器（fmt 雏形）。
6. `seed: parser 声明层` — item/类型/泛型/参数约定/效应标注。
7. `seed: parser 表达式层` — Pratt、闭包、match/if/while/for、struct-lit 歧义规则、错误恢复。
8. `seed: 语法 conformance 接入` — 语料运行器（读 conformance 头注释）、语法正反例全过。
9. `seed: 名称解析与模块` — 符号表、可见性、预导入、import 路径。
10. `seed: 类型检查基础` — 标量/struct/enum/match 穷尽性、推断、E02xx 诊断。
11. `seed: MIR 降级与转译 C 直通` — CFG、析构插入（无自动化解版）、#line。
12. `seed: 运行时最小集与驱动 build/run` — panic、println、调 cc；examples/01、02 端到端运行。

## 5. 风险与回退
| 风险 | 回退 |
|---|---|
| 自动化解语义边界打磨超期（最大风险） | 场景表已冻结（SPEC §7.2）；S5/S6 分档交付，档②可先以「报错+建议」临时形态过 S5，M1 内补自动修——但 conformance 验收不降，延期如实报告 |
| 泛型擦除字典设计返工 | S4 前先用 examples/03+编译器符号表场景做纸面验证；字典布局写入 `heng_rt.h` 契约并版本化 |
| 转译 C 调试痛苦 | #line 从 S2 起强制；生成代码可读性 lint（变量名保留源名） |
| 编译速度不达目标 | S9 校准定位热点（预期词法/哈希）；arena+驻留已是主要手段，仍不达则下调目标并记录 DECISIONS 修正，不调度量口径 |
| C 种子规模膨胀 | S0 清单为硬边界；新需求先问「stage1 是否必需」，否决进种子 |
| Windows 任务/channel 运行时差异 | 运行时 OS 垫片隔离（pthread/Win32 双实现），S7 验收含 Windows |

## 6. M1 决策点（实现细节，M0 不冻结）
- tcc 是否随工具链分发 vs 探测系统 cc（已决：不随包、探测系统 cc，DECISIONS §15）；
- 环收集器算法细节（试探删除分片粒度）与默认开关的运行时配置名；
- Map 哈希函数选型（抗 DoS 与速度权衡）；
- 字典传递的 vtable 布局与内联缓存策略；
- fmt 风格细则（换行/尾逗号）——M1 内定版并冻结为唯一格式；
- 合成语料生成器参数（自动化解密度）与基准机器选型。
