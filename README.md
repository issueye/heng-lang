# 衡 / Heng

内存安全、极简所有权、编译器自动化解的编译语言。设计见 [docs/DESIGN.md](docs/DESIGN.md)，
规范冻结版见 [docs/SPEC.md](docs/SPEC.md)，stage0 子集见 [docs/S0-SUBSET.md](docs/S0-SUBSET.md)。

当前阶段：M3-c 工具链已完成（`heng` 全子命令 fmt/lint/doc/pkg/explain/new/bindgen/lsp + check --watch，包管理 §10.2 含 lock/vendor/git 依赖，LSP 诊断/跳转/hover/补全/格式化，bindgen 完整版含变参/extern 变量/union/位域，见 [docs/TOOLCHAIN.md](docs/TOOLCHAIN.md)；工具链先行于 seed，stage1 滞后一版）。M3-b 快速后端已完成（QBE 式 SSA 直出 x86-64/aarch64 机器码 + 增量链接，双后端双跑一致，开发冷编译达 §13 量级；aarch64 交叉链接为限未运行，见 [docs/FAST-BACKEND.md](docs/FAST-BACKEND.md)）。M1 stage0 C 种子编译器（`seed/`，S1–S9 与收口四批，conformance 92 例全集）；M2-a/M2-b 以 Heng 重写全量编译器（`stage1/`，own/autofix/codegen-C/driver/接口文件+增量缓存/bindgen 子集/`select`，见 [docs/STAGE1.md](docs/STAGE1.md)）；M3-a stage1 自编译 hengc2/hengc3 生成 C 与二进制逐字节一致（`make fixpoint`，确定性审计见 [docs/FIXPOINT.md](docs/FIXPOINT.md)），conformance 在自编译 hengc2 下全过。1.0 前阶段已本地完成（未发布）：conformance 全集 92 例（自动化解 A1–A10 三件套、双后端双跑 97 过/3 例 c-only 明示跳过）、三平台 CI 配置、[语言手册](docs/MANUAL.md)/[API 参考](docs/API.md)、发布打包脚本与[版本策略](docs/RELEASE.md)；许可证与 tcc 分发未决、CI 未经 GitHub 实跑、Windows 真机未验，正式发布待拍板（RELEASE.md §5）。

```sh
make            # 构建 build/heng
make test       # 单元测试
make SAN=1 test # ASan/UBSan 构建跑测试
./build/heng check docs/examples/01-hello.heng
./build/heng run docs/examples/01-hello.heng
./build/heng test docs/conformance/test-01-decl.heng
./build/heng build --lib -o libpoint.a --emit-header=point.h <lib.heng>  # C 调用 Heng
python3 tools/conformance.py
make stage1-compare  # stage0 vs stage1 诊断/运行对比
make fixpoint   # M3-a 自举字节一致（慢门禁，docs/FIXPOINT.md）
make bench      # SPEC §13.2 速度校准（docs/BENCH.md）
```
