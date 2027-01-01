# 发布打包与版本策略（pre-1.0）

> 状态：打包脚本可本地构建产物（`tools/package.py`），**尚未发布
> 任何版本**。许可证 Apache-2.0、不随包分发 tcc 已拍板
> （2027-01-01，DECISIONS §15）；其余正式发布前置条件见 §5。

## 1. 版本号

- 编译器版本：仓库根 `VERSION` 文件为单一事实源，当前 `0.1.0`；
  `heng --version` 输出 `heng 0.1.0 (stage0 seed, SPEC v0.1)`，
  打包脚本校验两者一致，不一致拒绝打包。改版本须同步 seed
  （`seed/src/main.c`）与 stage1（`stage1/src/main.heng`）的
  版本串、VERSION、CHANGELOG。
- 语言规范版本：SPEC v0.1 冻结；包 edition `"0.1"`
  （`heng.toml`）。规范变更走 edition 与迁移工具（DECISIONS §7）；
  自动化解策略变更视为破坏性变更、走 edition。
- 语义化版本（pre-1.0 口径）：`0.MINOR.PATCH`——MINOR 可含破坏性
  变更（须在 CHANGELOG 标明并附迁移说明/工具），PATCH 只修 bug
  与文档。1.0 后按 SemVer：破坏性变更升 MAJOR。
- 弃用流程：先标 `#[deprecated]` + lint 警告，至少保留一个
  MINOR 版本，下一 MINOR 才可移除；1.0 前同此口径。

## 2. 变更日志

`CHANGELOG.md` 按版本记录 Added/Changed/Fixed/Removed 与破坏性
变更标记。每个 MINOR/PATCH 发布前把 Unreleased 段落定版；
未发布阶段的批次只进 Unreleased，不预写版本号。

## 3. 打包

```sh
python3 tools/package.py            # 构建 build/heng 后打包到 dist/
python3 tools/package.py --skip-build
```

产物 `dist/heng-<version>-<os>-<arch>.tar.gz`（Windows 目标为
`.zip`，脚本按宿主平台命名）+ 同名 `.sha256`。包内布局：

```
heng-<version>-<os>-<arch>/
  heng / heng.bat        启动包装（设 HENG_LIB_DIR/HENG_RUNTIME_DIR）
  bin/heng               编译器二进制
  bin/fast-rt/x86_64/    快速后端运行时对象（Linux x86-64）
  lib/std/               std 源码层
  seed/runtime/          发布后端运行时源码（生成 C 链接用）
  docs/                  手册/API/SPEC/examples/conformance 等
  VERSION, README.md, CHANGELOG.md, LICENSE
  MANIFEST.json          版本/平台/git commit/文件清单与 SHA-256
```

- 确定性：文件排序、tar mtime 取 `SOURCE_DATE_EPOCH`（缺省固定
  值）、gzip mtime 0、uid/gid 0；同输入同产物字节（编译器二进制
  本身的确定性见 FIXPOINT.md）。
- 打包脚本只写本地 `dist/`，不上传、不打 tag、不建 Release。
  `dist/` 已入 `.gitignore`。
- 包内含 `LICENSE`（Apache-2.0）；`MANIFEST.json` 的 `license`
  字段为 `"Apache-2.0"`，`bundled_c_compiler` 为 `null` 并记录
  系统编译器探测顺序。LICENSE 缺失时脚本拒绝打包。

## 4. 运行时依赖（发布后端）

> 不随工具链分发 tcc（DECISIONS §15）。

发布后端转译 C99 并调用系统 C 编译器：`CC` 环境变量优先
（可带参数，如 `CC="ccache gcc"`），未设时按 `cc` → `gcc` →
`clang` 顺序探测 PATH（seed 与 stage1 同口径）。用户机器需有
C11 编译器才能 `heng build/run` 发布模式；找不到时报错并提示
安装 gcc/clang 或设置 `CC=/path/to/compiler`。快速后端
（`--backend=fast`，Linux x86-64）不依赖 C 编译器。

## 5. 正式发布前置条件（未满足项明示）

1. 商标/域名/组织名核查（DECISIONS D-A.1 未做项）；npm/PyPI
   裸名已被占用，分发命名用作用域/前缀名。
2. 三平台 CI 实跑通过（配置已入仓，未经 GitHub 实跑验证）；
   Windows 真机验收（WINDOWS.md 清单）。
3. 产物签名/公证：未做；未签名产物须在发布说明明示。
4. §14 一致性残余：dual-run 3 例 c-only（dyn/if-let/Iterator
   collect）补齐或在发布说明明示快速后端未覆盖面。

## 6. 发布流程（前置满足后）

1. 定版 CHANGELOG、同步 VERSION 与两处版本串，跑全门禁
   （test/SAN/conformance/dual-run，CI 三平台绿）。
2. `tools/package.py` 出各平台产物 + SHA-256，干净环境解包
   冒烟（`./heng run docs/examples/01-hello.heng`）。
3. 打 tag `v<version>`、建 Release 附产物与校验和、发布说明
   含破坏性变更与未验证边界。tag/Release 须用户指令，不自动执行。
