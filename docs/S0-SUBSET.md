# S0 子集划定（stage0 C 种子）— M0 冻结

> 依据：[SPEC.md](SPEC.md) v0.1。stage0 种子编译器 `hengc0`（C11）只实现 S0；stage1 编译器源码只用 S0 编写。
> 纪律：新特性先在 stage1 实现、滞后一版才许编译器自身使用（DECISIONS §7）。

## 1. 划定原则
1. **够写编译器**：以 §3 编译器需求清单逐项验证，缺一不可者入 S0。
2. **不过剩**：编译器用不到的特性不进 S0，降低 C 种子规模与自举风险。
3. **语义不缩水**：S0 内特性的语义与 SPEC 全集一致（所有权/自动化解/效应解析），只是覆盖面小；S0 程序在完整实现上行为相同。
4. **排除须有补齐顺序**：§4 给出 stage1 补齐次序。

## 2. 包含 / 排除清单（对照 SPEC）

### 2.1 包含（S0 必须实现）
| SPEC | 特性 | 备注 |
|---|---|---|
| §2 | 词法全集：关键字、字面量（含插值/原始/字节串）、嵌套块注释、文档注释 | 保留字报错亦须实现 |
| §3 | 语法全集（EBNF 全部产生式） | 解析器一次到位，避免 stage1 改语法 |
| §4 | 表达式/语句语义：块尾值、if/match 表达式、defer、for/while/loop、?、as、索引、范围、插值 | |
| §5.1–5.5 | 标量、struct/enum/元组/固定数组、容器 COW、Shared/Weak、Span、模式匹配穷尽性 | |
| §5.6 | 泛型擦除+字典传递（`<>` 形参/实参，SPEC §3 要点 1 消歧）、trait（含关联类型、默认方法）、孤儿规则、dyn | 特化除外（§2.2） |
| §5.7 | Copy/Clone 自动推导、Eq/Debug 自动、Hash/Ord derive | |
| §5.8–5.9 | 常量求值子集、const/static 规则 | const fn 仅纯标量 |
| §6 | 所有权三规则、参数约定、借用别名、闭包捕获推断、自动装箱、析构顺序、Send/Sync 推导 | 核心，不可裁剪 |
| §7 | 自动化解 A1–A10 全表、档①②自动+报告、档③报错、严格模式开关 | 报告 JSON 格式 §12.4 |
| §8 | 效应标签**解析+公开签名标注检查** | 调用方覆盖检查可延至 stage1（§2.2） |
| §9 | task.spawn/scope、Channel 有界/无界、Mutex/RwLock/Atomic | select 除外 |
| §10 | 模块/可见性/预导入、heng.toml 最小解析（name/edition/strict-ownership/路径依赖） | 接口文件除外（增量 M2） |
| §11 | unsafe 块、unsafe fn、extern "C"、repr(C)、CBox、#[link]、--emit-header | bindgen 除外 |
| §12 | panic/trap 清单、core/alloc/std 核心 API（§12.3 冻结面）、诊断人类+JSON | extra 库除外 |
| §13 | check/build/run/test/fmt 最小子命令；转译 C 后端（tcc/cc -O0 开发、cc -O2 发布） | 快速后端 M3 |

### 2.2 排除（stage0 不实现，遇到报 E0901「S0 子集外」并指明补齐里程碑）
| 特性 | SPEC/DESIGN 出处 | 补齐 |
|---|---|---|
| 效应调用方覆盖全检查 | §8.2 | stage1（M2） |
| 选择性特化 `#[specialize]` | §5.6/§13.3 | M2 基础、M4 热点清单 |
| 接口文件 `.hengi` 与增量缓存、函数级增量 | §10.3/§13 | M2 |
| 快速后端（QBE 式）与增量链接 | D-C | M3 |
| `chan.select` | §9.2 | M2 |
| bindgen | §11.3 | M2 |
| 包管理 git 依赖、锁文件校验、注册表 | §10.2 | M2（git/锁）、M4（注册表） |
| LSP、doc 生成、lint 预算工具 | DESIGN §9 | M3（LSP/doc）、M2（lint 基础） |
| 细化类型、声明式宏、内联汇编、wasm32 | DESIGN 非目标/实验 | M4 评估 |
| `#[overflow(wrap)]` 函数级、PGO | §5/§13 | M2 |
| SortedMap、广播通道、HTTP/JSON/加密/正则（extra） | §12.3 | M4 |
| 属性测试框架 | DESIGN §8.5 | M4（test 声明 S0 含） |

## 3. 「够写编译器」验证：stage1 编译器需求清单
| 编译器部件 | 需要的语言能力 | S0 覆盖 |
|---|---|---|
| 词法器 | String/Bytes 遍历、char 分类、List<Token>、enum Token、文件读入 | §5/§12.3 fs、examples/08 已演示片段 |
| 语法解析器 | 递归下降、enum AST（递归自动装箱）、Option/Result+?、模式匹配、Shared 父指针或索引数组 | §5.3/§6.6；AST 唯一主人树+Shared 回边，自动化解 A6 兜底 |
| 名称解析/符号表 | Map<String, Symbol>、作用域栈 List、字符串驻留（Map 键） | §5.4 Map |
| 类型检查 | enum Type（递归）、泛型擦除字典、trait 约束检查、诊断构造（String 插值） | §5.6 |
| 所有权/自动化解分析 | CFG 基本块 List、位集（List<u64>）、流分析迭代、克隆/Shared 插入标记 | §6/§7；编译器代码默认严格模式 |
| MIR 与代码生成（转译 C） | String 构建（push_str）、格式化插值、文件写出、排序 | §12.3 |
| 驱动/工具链 | 命令行参数、进程调用 C 编译器、退出码、环境变量 | process.args/run（§12.3） |
| 并发（模块并行，M2） | task.scope、Channel、Mutex | §9（stage1 后期启用，S0 已含） |
| 测试 | test 声明、assert、conformance 语料读写 | §3/§12.3 |

结论：S0 覆盖 stage1 全部部件需求；唯一「将就」处：无接口文件时 stage1 初期全量重编（M2 补增量）、无 select 时驱动用阻塞 recv（可接受）、效应只查标注不查覆盖（编译器代码自律+严格模式补偿）。

## 4. stage1 补齐顺序（M2 内）
1. 效应覆盖全检查（前端已有数据，成本最低）；
2. 接口文件+模块增量缓存（迭代速度收益最大）；
3. `chan.select`、bindgen、git 依赖+锁文件；
4. `#[specialize]` 基础版、lint 预算；
5. 其余按 §2.2 里程碑表。
每项补齐须带 conformance 用例；编译器自身使用新特性滞后一版。

## 5. S0 一致性验收
- examples/ 全部示例在 S0 内（08 词法器片段为证明件）；
- conformance/ 中标 `s0: yes` 用例为 stage0 验收集；
- S0 外特性一律 E0901，不静默误编译。
