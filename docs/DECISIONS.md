# 「衡 / Heng」决策定版记录（M0）

> 状态：已定版。用户于 **2026-12-31** 批准「按 v0.3 推荐组合定版，开工 M0 设计冻结」。
> 依据：[DESIGN.md](DESIGN.md) v0.3 §12 待拍板决策 D-A～D-F。
> 本文件记录六项决策的选项、选定、理由与否决项。冻结规范见 [SPEC.md](SPEC.md) v0.1；与 DESIGN.md 不一致处以本文件与 SPEC.md 为准，修正记录见 §8。

---

## D-A 语言名

| 项 | 内容 |
|---|---|
| 选项 | 衡 Heng / 铸 Zhu / 言 Yan / 墨 Mo / 澜 Lan |
| **选定** | **衡 / Heng**；命令 `heng`，源文件扩展名 `.heng`，接口文件 `.hengi`，清单 `heng.toml` |
| 理由 | 「衡」= 平衡安全与简单、权衡取舍，与设计哲学（所有权安全 × 学习曲线 × 编译速度三方平衡）贴合；亦通「恒」（长期稳定）；英文拼写简单、发音可读 |
| 否决 | 铸（发音对英文用户难）、言（同名项目概率高）、墨（搜索区分度低）、澜（与定位关联弱） |

### D-A.1 初步重名核查（2026-12-31，M0 执行）

核查方式：`browser.search` 公开网页搜索，查询词：`Heng programming language`、`衡 编程语言`、`github heng language compiler repository`、`crates.io heng package`、`npm package heng`、`PyPI heng package`。**范围声明：这是搜索引擎层面的初步核查，不是注册表全量查询，更不是商标核查；「未发现」不等于「不存在/可注册」。**

| 核查面 | 结果 |
|---|---|
| 同名编程语言（英文） | **未发现**名为 Heng 的编程语言。近名项目：**Hen**（系统语言，`.hen`，闭源编译器+LLVM 后端，VS Code 插件与手册公开）、**Henk**（纯类型系统中间语言，Meijer & Peyton Jones 1997 提出，groupoid/henk 实现）、**Hence**（0.1 版实验语言，hencelang.dev）。三者与 Heng 拼写/读音接近但不同名，搜索区分度需注意（尤其 Hen：同为系统语言定位） |
| 同名编程语言（中文） | **未发现**名为「衡」的编程语言；中文结果均为衡水机床编程、衡军山 C 教材等无关项 |
| GitHub 同名语言项目 | **未发现**名为 heng 的语言/编译器仓库；`heng30` 等为用户账号名 |
| crates.io 包名 `heng` | 搜索**未发现**精确同名 crate（有 `heng_rs` 0.1.0，2019 年的 tokio 任务运行器）。未做 crates.io API 全量确认，占用状态**未坐实** |
| npm 包名 `heng` | **已被占用**：npm 包 `heng` 存在，约 10 年未发新版、周下载约 2 次、维护状态 inactive（Snyk 记录）。若将来需要 npm 分发（如 LSP/编辑器插件），须用作用域包名（如 `@heng-lang/...`）或申请转让 |
| PyPI 包名 `heng` | **已被占用**：`heng` 0.1.0（2025-03-03 上传，无项目描述，维护者 ZhongZiHeng）。影响小（本语言不以 PyPI 为分发渠道），仅记录 |

**结论**：语言名「衡 / Heng」无同名语言冲突，定版成立。已知代价：npm/PyPI 裸包名已被占用（分发用作用域/前缀名规避）；与 Hen/Henk/ Hence 近名，宣传与搜索关键词需带全称（如 "Heng language 衡"）。

**未做项（正式发布前必须补）**：① 商标核查（中国商标网第 9/42 类、USPTO、EUIPO）；② 域名可用性（heng-lang.* 等）；③ GitHub 组织名、crates.io 精确占用（API 查询）、VS Code Marketplace 发布者名；④ `.heng` 扩展名与既有文件类型冲突核查。

---

## D-B 内存模型

| 项 | 内容 |
|---|---|
| 选项 | A 极简所有权+编译器自动化解（A1 默认自动修+提示+报告 / A2 默认报错仅建议修复）；B 自动 RC 为主（v0.2）；C 纯 Rust 式所有权 |
| **选定** | **A1**：极简所有权（三条规则，SPEC §6）+ 自动化解三档（SPEC §7），默认自动修+lint 提示+报告，严格模式可选 |
| 理由 | 用户三条硬指标：学习曲线小、编译器处理大多数潜在问题、编译速度快。A1 是唯一同时满足三条的选项；保留确定性析构与零计数流量性能上限 |
| 否决 | A2（接近 Rust 拒绝优先姿态，试错成本回升，与硬指标相悖）；B（用户已于 2026-12-31 明确撤销自动 RC 为主，RC 仅作 `Shared` 兜底内部机制）；C（生命周期标注+拒绝优先，学习曲线与编译速度双输） |

## D-C 后端路线

| 项 | 内容 |
|---|---|
| 选项 | A 双后端（开发快速后端+发布转译 C）；B 仅转译 C；C LLVM 单后端；D 自研原生优化后端 |
| **选定** | **A 双后端**：开发模式 QBE 式自研 SSA 直出机器码（M3 落地，此前转译 C + tcc/`cc -O0` 过渡）；发布模式转译 C99 走系统 C 编译器。共享 MIR，conformance 双跑，fixpoint 固定用发布后端 |
| 理由 | 编译速度目标（SPEC §13）与优化质量/可移植/FFI 不再二选一；转译 C 使 C 种子与 FFI 成本最低 |
| 否决 | B（开发冷编译受 C 编译器制约，速度目标须下调）；C（自举依赖最重、编译慢）；D（周期翻倍） |

## D-D 语法风格

| 项 | 内容 |
|---|---|
| 选项 | A 类 Rust 骨架+Go 克制；B 类 Go；C 类 Zig |
| **选定** | **A**：`fn/let/var/struct/enum/trait/impl/match` 骨架，泛型 `<>`（2027-01-01 修订，见 §10；原定 `[]`）、无分号强制、关键字封顶、效应签名尾标注（SPEC §2–§3） |
| 理由 | 目标用户（Rust/Go 背景）熟悉；泛型括号形式经 §10 修订为 `<>`（直觉优先，消歧成本由解析器前瞻扫描承担） |
| 否决 | B（大写导出与接口式约束与所有权参数约定不合）；C（显式一切与「编译器处理大多数问题」相悖） |

## D-E 效应系统

| 项 | 内容 |
|---|---|
| 选项 | A 轻量标签版；B 全量代数效应；C 不做 |
| **选定** | **A 轻量标签**：`!io !alloc !panic !unsafe !time !rand`，公开签名标注、私有推断，只审计不做处理器（SPEC §8）；M4 复评深化 |
| 理由 | 借 Blood 的可测试性与 agent 可读性，避开效应处理器实现复杂度与自举负担 |
| 否决 | B（实现与学习成本高，S0 子集膨胀）；C（放弃可测试性审计这一低成本收益） |

## D-F 并发模型

| 项 | 内容 |
|---|---|
| 选项 | A 结构化任务+channel；B async/await；C actor 原语；D 仅线程+锁 |
| **选定** | **A**：`task.scope` 结构化作用域 + `Channel<T>` 所有权转移通信 + `Mutex`/`Atomic` 共享状态（SPEC §9） |
| 理由 | 借 Go 易用性；所有权隔离天然防数据竞争；无 async 着色 |
| 否决 | B（函数着色、借用跨 await 复杂化自动化解）；C（库层封装即可）；D（易用性不足） |

---

## 7. 定版附带约束（随六项一并冻结）

1. **三条硬指标**为规范级约束：学习曲线（三条规则封顶）、自动化解默认开启、编译速度量化目标（SPEC §13，目标值非实测）。
2. **自举纪律**：stage0 只实现 S0 子集（[S0-SUBSET.md](S0-SUBSET.md)）；新特性滞后一版才许编译器自身使用；fixpoint 字节一致。
3. **兼容**：1.0 前破坏性变更附迁移工具；自动化解策略变更视为破坏性变更，走 edition。
4. **安全承诺**：safe 代码的内存错误必是编译器或 std 的 bug，按安全漏洞流程处理。

## 8. DESIGN.md 与 SPEC.md 的修正记录

M0 冻结时发现并已按定版决策修正的不一致（SPEC 为准）：

| # | DESIGN.md 原表述 | SPEC.md 冻结表述 | 原因 |
|---|---|---|---|
| 1 | §4.1 关键字「~30 个」含 `init/deinit`，未列 `as`/`test`/`extern`/`where` | SPEC §2.2 冻结关键字表共 34 个，含 `as/extern/test`，`init/deinit` 为上下文关键字（仅 impl 内），无 `where`（约束写参数位） | 语法完整性：`as` 转换、`extern` FFI、`test` 内嵌测试在 DESIGN 正文均已使用，须入表；`where` 与参数位约束重复，删除 |
| 2 | §4.2 示例 `fn main() -> Result<(), io.Error> !io !alloc`，§4.3 `pipeline() -> i64 !alloc` 中含 channel 操作未标 `!io` | SPEC §8 规定 channel/任务同步不计 `io`（仅外部世界 IO 计 `io`），示例合法；`main` 可返回 `()` 或 `Result<(), E>` | 消除效应标注歧义 |
| 3 | §4.3 并发示例在 `task.scope` 外 `rx.recv()`，发送端 `tx` 被闭包捕获后的关闭时机未定义 | SPEC §9.2 定义 Sender 句柄语义（可克隆、全部 Sender 释放后 channel 关闭、`recv` 返回 `None`）；示例改写为 scope 内接收（examples/06） | 原示例在 scope 退出（join）后才接收会死锁（有界 channel 16 < 100 条），属设计稿示例错误，冻结时修正 |
| 4 | §3.2 `Span<T>`/`Bytes` 并列为视图，`Bytes` 又在 §2.5 作字节串 | SPEC §5.4：`Bytes` 为拥有的 COW 字节串，`Span<T>` 为借用视图（含 `Span<u8>`） | 消除一词二义 |
| 5 | §2.2 局部赋值借用别名与 §2.4 use-after-move 自动克隆的触发边界未形式化 | SPEC §6.4/§7.2 给出判定顺序：先改借用别名、再 COW 克隆、再深克隆、资源报错 | 规范须可判定 |
| 6 | §7.3 速度目标未给度量方法 | SPEC §13.2 冻结度量方法（基准语料、冷/增量口径、机器规格记录） | 目标须可验收 |

## 9. 遗留事项（不阻塞 M1）

- 商标/域名/组织名正式核查（D-A.1 未做项），M3 公开发布前完成。
- npm/PyPI 裸名占用：分发命名规避方案在 M3 工具链发布时定。
- 与 Hen 语言近名：对外材料统一用「衡 Heng」全称。

## 10. 泛型括号修订（2027-01-01，用户定版）

| 项 | 内容 |
|---|---|
| 背景 | D-D 原定泛型 `[]`（借 Go，解析无歧义）。用户 2027-01-01 明确：泛型使用更加符合直觉的 `<>`，整仓替换不保留双语法 |
| **选定** | 声明 `fn sort<T: Ord>`、`struct/enum/trait/impl/type` 同理；实参 `List<Shape>`、`Result<(), E>`、`Option<Shared<Node>>`、`Channel.bounded<i64>(...)`。数组 `[T; N]`/索引/切片/属性不动。旧 `[]` 泛型写法报 E0300 并给改 `<>` 的修复建议 |
| 消歧 | 类型位置无歧义；表达式位置前瞻扫描：`<...>` 内全为类型形 token 且紧跟 `(`（或结构体字面量 `{`）才按泛型实参，`a < b > c` 仍比较、`<<`/`>>` 仍移位，嵌套 `>>` 拆分（SPEC §3 要点 1） |
| 代价 | 解析器复杂度上升（前瞻扫描、`>>`/`>=` token 拆分）；`a < B > (c)` 大写值名比较须加括号。内部规范类型串同步改 `Base<args>`，诊断呈现一致 |

## 11. S7 残留定版：RwLock / Atomic / 守卫（2027-01-01，M1 收口批 1）

| 项 | 内容 |
|---|---|
| 背景 | SPEC §9.3 冻结了 `Mutex.lock() -> MutexGuard`、`RwLock<T>`、`AtomicI64/U64/Bool`，S7 只落地了 Mutex.with_lock；§12.3 的 `mod sync` 签名表只列 Mutex，口径不一致 |
| **选定** | 按 §9.3 全量实现，方法面见 SPEC §9.3 修订：守卫 `get/set/with/drop`（读守卫无 set）；Atomic `load/store/swap/compare_exchange/fetch_*`，fetch 返回旧值、溢出 panic 且不先改值 |
| Ordering | 不暴露参数：`Ordering` 名已被比较结果枚举（Less/Equal/Greater）占用且在 prelude；全部 seq_cst，弱序走 FFI。§9.3「Ordering 参数可选」据此收窄，§12.3 同步 |
| 守卫语义 | 非 Send/Sync/Clone 资源（E0406 跨任务/channel）；引用计数句柄，最后一份析构恰好解锁一次，故可进 struct/List/Option/同任务闭包，panic 清理亦解锁 |
| 附带修复 | ① codegen 生成的 `hg_hash_u64` 与 runtime 同名冲突（用 u64 即 C 编译失败），改用 runtime splitmix 版；② setjmp/longjmp 后 panic 清理引用非 volatile 临时量在 -O2 下值不确定（持锁 panic 后复用死锁），hoisted 绑定与临时量改 volatile |

## 12. std 冻结面补齐定版（2027-01-01，M1 收口批 3）

- Map/Set 表示为插入序列表线性 Eq 扫描，不引入哈希表：v0.1 语义
  先行，Hash 约束不强制；Eq/Debug 插入序敏感已写入 SPEC §12.3 注。
  哈希实现留 M2 性能轮，届时须保持插入序迭代。
- `List/Map/Set.new()` 不做跨语句反向推断，元素类型来自期望标注；
  无标注保持 `<?>` 并在审计文档明示，避免引入全局推断。
- `process.Output` 字段名 `out/err`（避 C `stdout/stderr` 宏），
  `status: i64`（信号 128+signal、exec 失败 127）；`process.exit`
  参数 `i64` 与语言整数默认一致（SPEC 原 `i32` 修订）。
- Duration 构造器饱和截断而非 panic：时长构造是配置面，截断比
  崩溃更符合 sleep/超时语义。
- const 内联、static 同步句柄惰性 once（§5.9 落地）；static 非
  标量/String/同步句柄 E0402。`const fn` 常量求值与 E0208 编译期
  溢出检查明示未做（STD-AUDIT）。
- 用户 Display/Error/Iterator 全接线（插值分发、source、next/
  collect/for）；泛型/dyn Iterator 的 `Self.Item` 投影明示缺口。

## 13. fmt 定版（2027-01-01，M1 收口批 4）

- 形态：`heng fmt [--check] [-w|--write] <file>...`，默认 stdout
  （单文件），`-w` 写回，`--check` 未格式化退出 1。
- 实现路线：保注释 token 流规范化，不走 AST 打印（AST 丢普通
  注释）。行注释/嵌套块注释/doc 注释/字符串与插值原文保留；
  插值表达式内部不递归格式化（明示）。
- 保留原有换行位置：换行有语句终止/续行语义，增删行风险高；
  fmt 不拆行不并行。规范化：4 空格缩进（括号深度）、运算符/
  标点间距、连续空行最多 1、行尾空白、CRLF->LF、末尾单换行。
- 泛型 `<>` 紧贴（`List<List<i64>>`、`Channel.bounded<i64>(16)`），
  比较运算保持空格；启发式判定见 seed/src/fmt.c `generic_lt`。
- 旧 `[]` 泛型不自动转换：先 parse，E0300 等 lex/parse 错误
  拒绝输出并退出 1，保证输出只有 `<>` 形式、诊断码不被掩盖。
- 验收：examples+conformance+lib 全语料往返幂等 e2e
  （parse 错误用例被拒绝属预期）。

## 14. M3-c 工具链（2027-01-01，批1–6）

- 工具链先行于 seed（`seed/src/tools.c` + driver 管线抽取），与
  M3-b 快速后端同为 seed 先行；stage1 滞后一版明示，不把 lint
  警告塞进普通 check 凑对比。
- 新增诊断码：E0602（lint --deny-effect）、E0705（lint
  --max-unsafe）、W0201–W0205（lint 规则）、W0703（extern 未标
  owned/borrowed）；`heng explain` 覆盖全部诊断码 + A1–A10。
- 包管理整程序 AST 合并：模块声明改名进命名空间后走正常管线，
  C/快速双后端均可；`heng.lock` 确定性 + SHA-256 内容校验和；
  无注册表（纯版本依赖明示报错），path/git/vendor 三源。
- bindgen 内置 C 头文件解析（非 libclang，M2 路线定版）：宏求值/
  条件编译/本地 include、union 字节存储、位域 backing+访问器
  （LP64+小端近似注明）、默认 #[borrowed]。
- 语言面扩展：extern 变参、fn 类型变参、extern static 变量
  （写须 unsafe）、`!unsafe` 效应、pub(crate) 与 `//!` 模块文档
  真区分；快速后端对变参/extern 变量明示 E0902。
- LSP：stdio JSON-RPC，full sync，utf-32/utf-16 协商；rename/
  references 为文件内 token 级。

## 15. 许可证与 C 编译器分发（2027-01-01，用户拍板）

| 项 | 内容 |
|---|---|
| 背景 | 1.0 前阶段收口后两项未决：许可证未选定（仓库无 LICENSE、打包 manifest `license: null`）；tcc 随工具链分发 vs 探测系统 cc（M1-PLAN §6、RELEASE.md §5 原列） |
| **许可证** | **Apache-2.0**。标准文本入仓 `LICENSE`（版权行 `Copyright 2026-2027 Heng contributors`，仓内无既有个人署名不臆造）；打包包含 LICENSE，`MANIFEST.json` 的 `license` 为 `"Apache-2.0"`，LICENSE 缺失时打包脚本拒绝打包 |
| **C 编译器** | **不随包分发 tcc**，发布后端探测系统编译器：`CC` 环境变量优先（可带参数），未设时按 `cc` → `gcc` → `clang` 顺序探测 PATH；seed 与 stage1 同口径（stage1 经 shell 探测，绕 S0 无环境变量 API）。包内不含任何 C 编译器，manifest `bundled_c_compiler: null` 并记录探测顺序 |
| 代价 | 发布模式 `heng build/run` 依赖用户机器有 C11 编译器；找不到时报错明示已试 cc/gcc/clang 并提示安装或设 `CC=/path/to/compiler`，不静默降级。快速后端不依赖 C 编译器。开发冷编译速度口径维持系统 cc 实测（BENCH.md），不再以 tcc 为前提 |
