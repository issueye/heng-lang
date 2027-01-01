# Changelog

格式：每版本 Added / Changed / Fixed / Removed；破坏性变更以
**Breaking** 标记。版本口径见 docs/RELEASE.md。

## Unreleased

### Added
- 许可证 Apache-2.0（LICENSE 入仓并随包分发，manifest 记录）。
- conformance 全集扩至 92 例：自动化解 A1–A10 全行三件套
  （通过+报告快照+严格件）、覆盖门、run-exit 类别。
- 三平台 CI：Linux 全门禁、macOS test+conformance、Windows
  MinGW 运行时编译（覆盖差异明示）。
- 语言手册（docs/MANUAL.md）、API 参考（docs/API.md）、
  发布打包与版本策略（docs/RELEASE.md、tools/package.py）。

### Changed
- 不随包分发 tcc：发布后端探测系统 C 编译器（$CC 优先，否则
  cc/gcc/clang），找不到给可操作错误（DECISIONS §15）。

### Fixed
- C 后端：函数实参严格左到右求值（SPEC §4.1）；遮蔽初始化
  `let x = x + 1` 读外层绑定（§4.3）。seed 与 stage1 同步。
- 快速后端：A2 快照克隆语义、defer 表达式执行；dyn Trait
  以 E0902 明示拒绝（此前段错误）。

## 0.1.0（未发布，开发里程碑汇总）

- M0：SPEC v0.1 冻结、决策定版（DECISIONS.md）。
- M1：stage0 C 种子编译器 S1–S9 与收口（FFI/unsafe、并发、
  自动化解、std 冻结面、Windows 运行时垫片、fmt 定版）。
- M2：stage1 以 Heng 重写全量编译器（own/autofix/codegen-C/
  driver/接口文件+增量缓存/bindgen 子集/select）。
- M3：fixpoint 自举字节一致；快速后端 SSA 直出 x86-64/aarch64
  + 增量链接、双后端双跑；工具链全子命令
  （fmt/lint/doc/pkg/explain/new/bindgen/lsp/watch）。
