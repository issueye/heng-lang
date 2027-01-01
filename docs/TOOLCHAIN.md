# 工具链（M3-c，DESIGN §9）

`heng` 单命令全子命令。实现位于 seed（`seed/src/tools.c` + driver
管线）；stage1 暂只有 check/build/run/test/fmt/bindgen 子集（与快速
后端同为 seed 先行，stage1 滞后一版，见 STAGE1.md）。

## 子命令总览

| 命令 | 说明 |
|---|---|
| `check/build/run/test` | 既有；`check --watch [--watch-max=N] [--watch-interval-ms=N]` 轮询 mtime+size 重检 |
| `fmt [--check] [-w] files...` | M1 定版 |
| `lint [flags] files...` | 见下 |
| `doc [--format=md|html|json] [--private] [-o out|--out-dir=dir] files...` | 见下 |
| `new <name> [--lib] [--path=dir]` | 脚手架 heng.toml + src/main.heng（或 lib.heng）+ .gitignore；重名拒绝 |
| `pkg` | 批3（§10.2） |
| `bindgen` | 批4（完整版，seed） |
| `lsp` | 批5 |
| `explain [CODE]` | 诊断码/A1–A10 自动化解场景说明；无参列全部 |

## lint

全流水线（parse→resolve→check→own）后对主文件声明跑 lint 规则；
合并的 std 层不计入。诊断走 stderr（`--diagnostics=json` 时 JSON
Lines），汇总行 `lint: <file>: errors= warnings= autofix=t1+t2
unsafe_blocks= unsafe_fns= extern= unsafe_lines= effects=`（JSON 模式
汇总为 stdout 的 `{"lint":{...}}` 对象）。警告默认不失败；
`--deny=CODE|warnings` 升失败，`--allow=CODE` 静默。

规则：W0201 unwrap/expect 可能 panic；W0202 未用 import；W0203 未用
私有声明（自递归引用不计用）；W0204 命名（fn/变量 snake_case、类型
PascalCase，extern C 名除外）；W0205 `--fmt-check` 未格式化；W0501
档②自动修（own 产生）；W0702 unsafe fn 缺 `# Safety`（checker 产生，
`--deny=W0702` 即 CI 升错误）；W0703 extern 声明未标
`#[owned]/#[borrowed]`。

预算/审计：`--autofix-budget=N` 档②处数上限（E0508）；
`--max-unsafe=N` unsafe 面积（块+unsafe fn+extern 声明）上限
（E0705）；`--effects` 报告主文件声明效应集；`--deny-effect=io`
断言无某效应（E0602，按声明标注审计；私有函数推断效应不入集，
unsafe 块/unsafe fn 计 `unsafe`）。`--strict-ownership`、
`--report-autofix` 与 check 同义。

新诊断码：E0602（效应 lint 拒绝）、E0705（unsafe 预算）、
W0201–W0205、W0703，均在 `heng explain` 表内。

## doc

只 parse（不要求 check 通过，parse 错误 exit 1）。默认只出 `pub`
声明（`pub(crate)` 与私有需 `--private`）；struct 公开文档不泄漏
私有字段（签名只出头、字段表只列 pub 字段）。`//!` 模块文档、
`///` 声明文档；impl 方法挂在所属类型下，trait 方法挂 trait 下，
extern 声明单列。md 直出文档注释；html 为独立页（段落/`#` 标题/
代码围栏/行内 code 的最小转换，全部转义）；json 为
`{module, doc, items:[{kind,name,signature,doc,visibility,unsafe,
effects,span,children}]}`。`--out-dir` 逐文件出 + index。

## 未验证边界（批1–2）

- lint 未用判定为名字引用扫描：同名遮蔽/方法名巧合可误判；
  效应审计只看声明标注，不做调用图推断。
- doc html 不是完整 Markdown（无链接/表格/列表转换），
  文档注释按纯文本段落处理。
- watch 为轮询（非 inotify），同秒同尺寸改动可能漏检
  （mtime 秒粒度+size）。
