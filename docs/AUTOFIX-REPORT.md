# 自动化解审计格式（S5 定版，SPEC §7/§12.4 落地）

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

## strict 模式开关面（S5 预留接口，S6 补全三件套）

- CLI：`--strict-ownership`（check/build/run 均可）；函数级 `#[strict]` 属性。
- 语义（SPEC §7.1）：档①仍自动；档②转报错（E05xx，带修复建议）；档③恒报错。
- 包级 `strict-ownership = true`（heng.toml）待 S8 包配置解析落地后接线，本批不解析。
- 已知矛盾：conformance fix-07 期望 `#[strict]` 下档① COW 克隆报 E0501，与 SPEC §7.1「档①严格模式仍自动」冲突；S5 按 SPEC 实现，fix-07 保持 skip，待规范裁决（S6）。

## 预算（预留）

`--autofix-budget=N`：档②自动修处数超过 N 时报 E0508（列出超限处数）。
`heng lint --autofix-budget` 子命令形态待工具链批次，本批先在 check/build/run 上提供同名开关。

## 判定与记录原则

- 判定顺序按 SPEC §7.2：改借用别名 → COW 克隆 → 深克隆 → 装箱/Shared → 报错；报告记录所选。
- 同一冲突点只记一条；同一变量多次再用只在首次记（克隆插入点在交出点，一处覆盖全部再用）。
- std 源码层（lib/std 合并编译）不产生报告与所有权诊断，只分析用户模块文件。
