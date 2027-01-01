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
| `pkg <init/add/remove/list/tree/verify/fetch/vendor/update/build/run/test/check/lint/doc/fmt>` | 见下 |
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

## pkg（SPEC §10.2）

`heng.toml`：`[package] name/version/edition("0.1")/strict-ownership`、
`[dependencies]`（`{path=}` / `{git=, rev|branch|tag=}`，可带
`version=` 要求：`^`/裸=兼容、`=x.y.z` 精确、`>=` 下限）、
`[target] entry/kind`。纯版本依赖无注册表（v1）明示报错。
`heng.lock` 确定性生成（按名排序）：每包 version/source
（root/path+/git+url#resolved-sha/vendor+）/内容校验和
（SHA-256 over heng.toml + src 下 .heng 的路径与内容）。
`--locked` 锁不匹配即报错；默认自动重写锁；`verify` 只验不写；
`update` 重解析重锁；`fetch` 物化 git 依赖到
`target/pkg-cache/`；`vendor` 复制全部依赖到 `vendor/` 并按
vendor 源重锁，此后构建优先 vendor（离线一等：`--offline`
禁止 clone，vendor/cache 缺失明示报错）。`add/remove` 编辑
`[dependencies]` 并重锁。

模块（§10.1）：文件即模块，`src/net/http.heng` → `net.http`；
依赖根 `src/lib.heng` → 模块 `<dep>`，其子模块 `<dep>.<sub>`；
入口默认 `src/main.heng` 否则 `src/lib.heng`。整程序合并：
各模块声明改名进命名空间（`__mod_…__/__pkg_…__/__root__`，
`main` 与 extern C 符号不改名），import 改写后走正常管线
（C/快速双后端均可）。跨模块只许 `pub`（`pub(crate)` 限同包），
违反 E0202。`pkg build` 产物默认 `target/<name>`（lib 为
`target/<name>.a`），`run/test/check` 同单文件语义，
`lint/doc/fmt` 作用于根包全部模块（fmt 为 --check 语义）。

## 未验证边界（批1–3）

- lint 未用判定为名字引用扫描：同名遮蔽/方法名巧合可误判；
  效应审计只看声明标注，不做调用图推断。
- pkg：`pub use` 重导出按普通 import 处理（不生成别名模块）；
  诊断中改名后的声明名带命名空间前缀；同名 extern C 符号跨包
  冲突不检测；git 依赖只验本地仓库与 file 路径，远程 https
  未实测；版本要求不支持复合区间。
- doc html 不是完整 Markdown（无链接/表格/列表转换），
  文档注释按纯文本段落处理。
- watch 为轮询（非 inotify），同秒同尺寸改动可能漏检
  （mtime 秒粒度+size）。
