# Conformance 测试语料骨架（M0 冻结）

规范可执行形式（SPEC §14）。M1 语料运行器按本格式执行；M0 阶段为静态核对。

## 用例格式
每个用例一个 `.heng` 文件，文件头注释声明元数据，正文为完整程序：

```heng
// case: run | run-panic | check-error | autofix | test
// spec: §x.y（可带场景号，如 §7.2-A1）
// expect: stdout: <预期标准输出一行> | panic: <类别> | diagnostic: <错误码> | autofix: <类别> tier<1|2>[; stdout: ...]
// s0: yes | no
```

- `run`：编译运行，stdout 与 expect 一致、退出码 0。
- `run-panic`：运行 panic，类别与 SPEC §12.2 清单对应、退出码 101。
- `check-error`：`heng check` 报错，首个错误码与 expect 一致（诊断快照 M1 起入仓比对）。
- `autofix`：编译运行成功且 `--report-autofix` 含 expect 的插入类别与成本档；严格模式下档②用例应转报错（三件套，SPEC §14）。
- `test`：`heng test` 运行，退出码 0 且 stdout 含 expect 子串。
- `s0: yes` 为 stage0 验收集（S0-SUBSET §5）；本批 52 例全为 S0 内。

## 覆盖分布（本批 52 例）
| 组 | 数量 | 覆盖 |
|---|---|---|
| `syn-*` | 8 | 词法、注释、字面量、保留字、语法反例（§2–§3） |
| `type-*` | 8 | 推断、类型错误、转换、穷尽性、泛型、孤儿规则、`?`（§4–§5） |
| `own-*` | 7 | 参数约定、take 资源、Shared、Span 字段、引用类型、递归（§6） |
| `fix-*` | 7 | 自动化解 A1/A4/A7/A2/A5/A8 与严格模式（§7） |
| `eff-*` | 2 | 效应缺失报错、pure（§8） |
| `conc-*` | 5 | channel 正常、非 Send 报错、RwLock/Atomic、守卫非 Send、Atomic 溢出（§6.8/§9） |
| `unsafe-*` / `ffi-*` / `panic-*` | 10 | unsafe 边界、extern 调用、裸指针、repr(C)、pub extern、溢出/越界 panic（§11–§12） |
| `test-*` | 1 | test 声明运行（§13） |
| `std-*` | 4 | Map/Set、Option/Result.map、time/process、static E0402（§12.3/§5.9） |

## 扩展规则
新特性必须带用例（DECISIONS §7）；自动化解每场景补齐三件套（通过+报告快照+严格报错）后才算覆盖完成——本批 fix-* 为通过件，报告快照与严格件在 M1 S5/S6 步补齐。诊断快照文件命名 `<case>.diag.json`，与用例同目录。
