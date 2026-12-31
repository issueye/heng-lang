# 自动化解审计格式（S5 定版、S6 收口，SPEC §7/§12.4 落地）

## 插入点记录字段

每次自动化解产生一条 `severity:"autofix"` 记录，字段冻结如下：

| 字段 | 含义 |
|---|---|
| `rule` | SPEC §7.2 场景编号 `A1`–`A10` |
| `kind` | 动作：`clone` / `box` / `shared` / `snapshot` / `borrow-shrink` / `lock-wrap`（SPEC §12.4 冻结集；借用缩短/两阶段/字段拆分/串行化/重排统一记 `borrow-shrink`，reason 写明具体手法） |
| `tier` | 成本档 1/2（档③不产生 autofix 记录，直接报错 E05xx） |
| `span` | 触发点（再用点/冲突点/逃逸点）文件:行:列；reason 中提及交出点等次要位置 |
| `reason` | 一句话：什么冲突、编译器做了什么 |

## 人类格式（`--report-autofix`）

```
autofix[A1] clone tier1: s 交出后又被使用，已在交出点插入 COW 克隆
  --> src/main.heng:12:5
   | io.println("{s}");
   |             ^
```

默认（无 `--report-autofix`）不逐条刷屏，只在 stderr 打一行汇总：
`autofix: N 处自动修（档① x，档② y）；--report-autofix 查看详情`。
档②另有 W05xx lint 警告逐条可见（SPEC §7.1）。错误与警告恒逐条打印。

## JSON 格式（`--diagnostics=json --report-autofix`）

与诊断同为 JSON Lines，`autofix` 对象在 SPEC §12.4 形状上增加 `rule` 字段：

```json
{"code":"A1","severity":"autofix","message":"s 交出后又被使用，已在交出点插入 COW 克隆",
 "span":{"file":"src/main.heng","start":{"line":12,"col":5},"end":{"line":12,"col":6}},
 "labels":[],"fixes":[],
 "autofix":{"rule":"A1","kind":"clone","tier":1,"reason":"s 交出后又被使用，已在交出点插入 COW 克隆"}}
```

`--diagnostics=json` 单独使用时不输出 autofix 记录与汇总（机器消费面保持干净）。

## strict 三件套（S6 收口）

- CLI：`--strict-ownership`（check/build/run 全路径一致，报错时不生成/不运行程序）；函数级 `#[strict]` 属性；`--autofix-budget=N`（同三路径）。
- 语义（SPEC §7.1）：档①仍自动；档②转报错（E05xx，带场景化修复建议）；档③恒报错。
- 包级 `strict-ownership = true`（heng.toml）待 S8 包配置解析落地后接线，本批不解析。
- 裁决记录（S6）：conformance fix-07 原期望 `#[strict]` 下档① COW 克隆报 E0501，与 SPEC §7.1「档①严格模式仍自动」冲突；以 SPEC 为准，fix-07 用例期望已修正为档①自动修并运行成功，SPEC 原稿未改。

## 预算

`--autofix-budget=N`：档②自动修处数超过 N 时报 E0508（列出超限处数，带修复建议）。
`heng lint --autofix-budget` 子命令形态待工具链批次，本批先在 check/build/run 上提供同名开关。

## S6 报告形态（A5/A6/A8）

- A5 闭包捕获：不逃逸 `borrow-shrink tier1`（借捕获）；逃逸 Clone 值 `clone tier1/2`（Copy/Shared 等 retain 档①，深克隆档②）；逃逸 `var` `shared tier2`（共享单元，闭包内改动外部可见）；资源逃逸捕获 E0404、spawn 非 Send 资源 E0406。
- A6 递归装箱：直接递归 enum、经 Option/Result/tuple 自引用 struct 记 `box tier1`（字段自动堆装箱）；经 List 等容器记 `box tier1`；显式 Shared/Weak 不报告；直接自包含/互包含 E0405。
- A8 跨任务/共享可变：spawn 捕获 Shared 或 channel 发送 Shared 记 `shared tier2`（原地升级 SyncShared，身份保持）；spawn 捕获 `var`/不可变值、SyncShared 字段与 mut 方法、Mutex/SyncShared[Mutex].with_lock 记 `lock-wrap tier2`（reason 写明锁点）。并发运行时（task/chan 真线程）已于 S7 落地，A8 升级在真线程下生效。
- 求值重排：纯标量读与同根 mut 借冲突时记 `borrow-shrink tier1` 并先求值只读侧；证明不了无副作用时保持快照。

## 判定与记录原则

- 判定顺序按 SPEC §7.2：改借用别名 → COW 克隆 → 深克隆 → 装箱/Shared → 报错；报告记录所选。
- 同一冲突点只记一条；同一变量多次再用只在首次记（克隆插入点在交出点，一处覆盖全部再用）。
- std 源码层（lib/std 合并编译）不产生报告与所有权诊断，只分析用户模块文件；std 内闭包仍做捕获标注以便生成代码。
