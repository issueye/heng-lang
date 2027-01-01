# Conformance 测试语料（SPEC §14 全集）

规范可执行形式（SPEC §14）。运行器 `tools/conformance.py`（`make conformance`）；
双后端双跑 `tools/dual_run.py`（`make dual-run`）覆盖本目录全部用例 + examples。

## 用例格式
每个用例一个 `.heng` 文件，文件头注释声明元数据，正文为完整程序：

```heng
// case: run | run-panic | run-exit | check-error | autofix | test
// spec: §x.y（可带场景号，如 §7.2-A1）
// expect: stdout: <预期标准输出，行间以 " / " 分隔> | panic: <类别>
//         | exit: <码>[; stderr: <子串>] | diagnostic: <错误码>
//         | autofix: <类别> tier<1|2>[; stdout: ...]
// s0: yes | no
```

- `run`：编译运行，stdout 与 expect 一致、退出码 0。
- `run-panic`：运行 panic，类别与 SPEC §12.2 清单对应、退出码 101。
- `run-exit`：运行以指定非零码退出（如 `main -> Result` 的 Err，§12.1），stderr 含子串。
- `check-error`：`heng check` 报错，首个错误码与 expect 一致。
- `autofix`：三件套（见下）。
- `test`：`heng test` 运行，退出码 0 且 stdout 含 expect 子串。
- `s0: yes` 为 stage0 验收集（S0-SUBSET §5）；本批 92 例全为 S0 内。

## 自动化解三件套（SPEC §14）
每个 `autofix` 用例由运行器自动做三件，缺一即失败：

1. **通过件**：`heng run --report-autofix` 成功、stdout 一致、报告含期望的
   规则（§7.2 场景号）/类别/成本档。
2. **报告快照件**：`heng check --diagnostics=json --report-autofix` 的
   autofix 记录（规则/类别/档/消息/文件/行/列归一化）与同目录
   `<case>.autofix.json` 逐项一致。报告有意变更时
   `python3 tools/conformance.py --update-snapshots` 重新生成并审 diff。
3. **严格件**：`heng check --strict-ownership`——档②用例必须以该规则的
   严格错误码报错（A1/A10→E0501、A2→E0502、A3→E0503、A4→E0504、
   A5→E0505、A6→E0506、A7→E0507、A8→E0406、A9→E0509）；档①用例在
   严格模式仍自动修、必须通过（SPEC §7.1，档①严格仍自动，故严格件对
   档①断言「仍通过」而非报错——§14「严格报错」按 §7.1 档位语义解读）。

运行器另有覆盖门：§7.2 的 A1–A10 每行至少一个 autofix 用例，缺行即
整跑失败。档③报错件以 `check-error` 用例覆盖（如 fix-09 A3 同位置
双 mut → E0503、own-03 A1 资源再用 → E0501、own-07 A6 直接自包含
→ E0405、conc-02/04 A8 非 Send → E0406）。

## 覆盖分布（本批 92 例）
| 组 | 数量 | 覆盖 |
|---|---|---|
| `syn-*` | 11 | 词法、注释、字面量、保留字、原始串/字节串、Unicode 标识符、`main -> Result` 退出码（§2–§3、§12.1） |
| `type-*` | 15 | 推断、类型错误、转换、穷尽性、泛型、孤儿规则、`?`、dyn、Iterator、元组/范围、缺失返回（§4–§5） |
| `ctl-*` | 5 | defer、短路、求值顺序左到右、loop、NaN 比较（§4） |
| `own-*` | 10 | 参数约定、take 资源、Shared/Weak、Span 字段、引用类型、递归、遮蔽、deinit 顺序（§6） |
| `fix-*` | 17 | 自动化解 A1–A10 全行三件套 + 档③报错 + 严格模式（§7） |
| `eff-*` | 3 | 效应缺失报错、pure、pub 必须标注（§8） |
| `conc-*` | 8 | channel、非 Send 报错、RwLock/Atomic、守卫非 Send、Atomic 溢出、select、scope（§6.8/§9） |
| `unsafe-*` / `ffi-*` / `panic-*` | 13 | unsafe 边界、extern、裸指针、repr(C)、pub extern、溢出/越界/除零/unwrap/assert/移位 panic（§11–§12） |
| `test-*` | 1 | test 声明运行（§13） |
| `std-*` | 8 | Map/Set、Option/Result.map、time/process、static、String/List/char/const、插值格式（§12.3/§4.6/§5.8） |

## 扩展规则
新特性必须带用例（DECISIONS §7）；自动化解新场景必须补齐三件套
（通过+报告快照+严格件）才算覆盖完成。双后端双跑自动纳入新用例：
C 后端与快速后端 stdout/退出码（check-error 诊断码、run-panic 类别）
必须一致。

## 双跑 c-only（明示跳过，非双跑通过）
3 例标 `// dual: c-only <原因>`：快速后端未覆盖 dyn Trait
（此前段错误，现以 E0902 明示拒绝）、if-let、用户 Iterator collect。`make dual-run` 逐例打印 SKIP 并计数；
§14 双跑一致性对这 3 例尚未满足，待快速后端补齐后摘标。

## 已知未覆盖（明示，非通过）
探针中发现但未入集、也未在本批修复的规范面缺口（入集即红，修复需
单独一轮）：`while let` 运行失败、`fn main(args: List<String>)`
（§12.1）双后端均异常、固定数组字面量 `[0; 3]` 定型、类型别名
标注等价（`type Name = String` 后标注不认）、无数据枚举判别值
`as` 转换生成 C 失败、`let` 绑定赋值未报 E0301。手册
（docs/MANUAL.md）已知限制一节同步列出。
