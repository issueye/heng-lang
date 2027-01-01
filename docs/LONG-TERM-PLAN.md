# 衡 / Heng 长期开发计划

> 依据：SPEC v0.1（M0 冻结）、S0-SUBSET、M1-PLAN、DESIGN §8/§10。
> 起点：S7 完成（`aa3c562`，conformance 35/35）。本计划只排顺序与验收门，
> 不改规范；与 SPEC 冲突时以 SPEC 为准，规范变更走 DECISIONS + edition。
> 工作流：本地分批提交、全量 test + SAN + conformance 为每阶段合并门；
> 推送等用户指令；每阶段检查点汇报（提交清单/HEAD、验收门结果、
> test/SAN/conformance、未验证边界与下一阶段），由用户检查。

## 总路线（对齐 DESIGN §10 里程碑）

| 阶段 | 内容 | 验收门 |
|---|---|---|
| M1-S8 | FFI/unsafe/extern/emit-header；`test` 子命令；诊断 JSON 补齐；examples/08 运行（已完成，含泛型 `<>` 整仓替换；未做项见 FFI.md） | conformance 45/45；08 输出符预期；FFI 双向 e2e |
| M1-S9 | 速度校准：check 吞吐基准（合成语料生成器入仓+examples 放大）、hello 体积（已完成，报告见 docs/BENCH.md：mixed/examples check 与动态 hello 达量级；泛型极端密度、转译 C 冷编译、glibc 静态 hello 未达并记录原因） | 达 SPEC §13 量级或如实报告差距与原因 |
| M1 收口 | 已完成（2027-01-01，四批本地提交）：S7 残留 RwLock/Atomic/守卫；Windows 运行时垫片（hg_os.h 双实现，win-check 语法核对为限、真机未验，见 WINDOWS.md）；std 冻结面 §12.3 逐签名补齐（STD-AUDIT）；fmt 定版（DECISIONS §13） | conformance 52/52；fmt 全语料往返幂等 |
| M2-a stage1 骨架 ✅ | 用 S0 以 Heng 重写编译器前端（lexer/parser/check），stage0 编译产出；严格模式开 | 已验收：stage1 check examples 全集通过，examples+conformance 60 例诊断码与 stage0 默认/严格双模式一致，自检源码双模式 rc=0（docs/STAGE1.md） |
| M2-b stage1 全量 | own/autofix/codegen-C 移植；接口文件（§10.3）+ 增量缓存（模块哈希）；bindgen 子集；`select` | stage0 编译 stage1 成功；stage1 编译 examples+conformance 全过；增量目标实测报告 |（2027-01-01 完成：批1 own/autofix、批2 codegen-C、批3 driver/build/run/test/fmt、批4 接口/增量、批5 bindgen/select；验收与未验证见 docs/STAGE1.md、docs/INCREMENTAL.md）
| M3-a fixpoint ✅ | stage1 自编译 hengc2/hengc3 字节一致（发布后端转译 C、确定性构建） | 已验收：`make fixpoint`（tools/fixpoint.py）生成 C 与两代二进制逐字节一致，conformance 在 hengc2 下全过；确定性审计与未验证边界见 docs/FIXPOINT.md |
| M3-b 快速后端 ✅ | QBE 式 SSA 直出机器码 x86-64/aarch64 + 增量链接；双后端 conformance 双跑（2027-01-01 完成，批1–6；aarch64 交叉链接为限、未运行，见 docs/FAST-BACKEND.md） | 已验收：`make dual-run` examples+conformance 全一致；开发冷编译 mixed 5,005 行 ≈108,845 行/秒达 §13 量级，增量改一函数 49ms（docs/BENCH.md） |
| M3-c 工具链 ✅ | `heng` 全子命令（fmt/lint/doc/pkg/explain/new/bindgen/lsp + check --watch）、LSP、包管理（§10.2）、bindgen 完整（2027-01-01 完成，批1–6；seed 先行、stage1 滞后一版，见 docs/TOOLCHAIN.md） | 已验收：子命令 e2e 全过（lint/doc/pkg/bindgen/lsp/explain/new/watch）；LSP 诊断/跳转/hover/符号 e2e；四门禁 test/SAN/conformance/dual-run 绿 |
| 1.0 前 ✅（本地完成，未发布） | conformance 全集 92 例（§14：A1–A10 三件套+覆盖门、双跑 97 过/3 例 c-only 明示跳过）、三平台 CI 配置、语言手册/API、发布打包脚本与版本策略（2027-01-01 五批本地提交；许可证 Apache-2.0/tcc 不随包已拍板并落地（DECISIONS §15）、CI 未实跑、Windows 真机未验，见 RELEASE.md §5） | §14 除 dual c-only 3 例外满足；正式发布待 §5 其余前置 |

## 每阶段纪律

- 合并门：该阶段验收 + 既有 conformance 不回退 + `make test` + `make SAN=1 test` 全绿。
- 编译器源码只用 S0；新特性滞后一版才许编译器自身使用（DESIGN §8）。
- 确定性：哈希种子固定、无时间戳入产物（fixpoint 前提，M1 起保持）。
- 运行时 ABI（`heng_rt.h`）变更同步记录，stage1 与种子共用同一契约。
- 未验证边界每阶段明示（如 Windows 真机、长跑压力），不以交叉编译冒充真机。

## 风险与回退

| 风险 | 回退 |
|---|---|
| 自动化解语义边界打磨超期 | 场景表冻结（§7.2）+ 三件套封顶；延期如实报告不降验收 |
| 自举链断裂 | S0 纪律+滞后一版；每阶段跑自举链脚本（M2 起） |
| 编译速度落空 | S9/M3 逐里程碑实测校准；目标公开标注、未达如实报告，不调口径 |
| Windows 运行时差异 | OS 垫片隔离双实现；无真机时明示未验证 |
| 种子规模膨胀 | S0 清单硬边界；新需求先问 stage1 是否必需 |

## 未决取舍（需用户拍板才停，其余按规范推进）

- ~~许可证~~ 已决（2027-01-01）：Apache-2.0，LICENSE 入仓入包
  （DECISIONS §15）。
- ~~tcc 随工具链分发 vs 探测系统 cc~~ 已决（2027-01-01）：
  不随包分发，探测系统 cc（$CC → cc/gcc/clang，DECISIONS §15）。
- Map 哈希选型、环收集器配置名（fmt 细则已 M1 收口定版，DECISIONS §13）。
- bindgen 路线：libclang 可选 vs 内置头文件子集解析（M2 定）。
- 目标 libc 头文件子集策略（M2 定，范围封顶）。
