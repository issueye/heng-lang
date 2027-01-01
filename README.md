# 衡 / Heng

内存安全、极简所有权、编译器自动化解的编译语言。设计见 [docs/DESIGN.md](docs/DESIGN.md)，
规范冻结版见 [docs/SPEC.md](docs/SPEC.md)，stage0 子集见 [docs/S0-SUBSET.md](docs/S0-SUBSET.md)。

当前阶段：M3-b 快速后端已完成（QBE 式 SSA 直出 x86-64/aarch64 机器码 + 增量链接，双后端双跑一致，开发冷编译达 §13 量级；aarch64 交叉链接为限未运行，见 [docs/FAST-BACKEND.md](docs/FAST-BACKEND.md)）。M1 stage0 C 种子编译器（`seed/`，S1–S9 与收口四批，conformance 52/52）；M2-a/M2-b 以 Heng 重写全量编译器（`stage1/`，own/autofix/codegen-C/driver/接口文件+增量缓存/bindgen 子集/`select`，见 [docs/STAGE1.md](docs/STAGE1.md)）；M3-a stage1 自编译 hengc2/hengc3 生成 C 与二进制逐字节一致（`make fixpoint`，确定性审计见 [docs/FIXPOINT.md](docs/FIXPOINT.md)），conformance 在自编译 hengc2 下全过。下一阶段 M3-c：工具链（fmt/lint/doc/pkg、LSP、包管理、bindgen 完整）。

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
