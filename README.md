# 衡 / Heng

内存安全、极简所有权、编译器自动化解的编译语言。设计见 [docs/DESIGN.md](docs/DESIGN.md)，
规范冻结版见 [docs/SPEC.md](docs/SPEC.md)，stage0 子集见 [docs/S0-SUBSET.md](docs/S0-SUBSET.md)。

当前阶段：M1 stage0 C 种子编译器（`seed/`），转译 C 后端。S1–S9 已完成（S7 并发运行时、S8 FFI/unsafe/extern/emit-header/test 子命令/诊断 JSON，口径见 [docs/FFI.md](docs/FFI.md)；泛型统一 `<>`；S9 速度校准见 [docs/BENCH.md](docs/BENCH.md)），conformance 52/52。

```sh
make            # 构建 build/heng
make test       # 单元测试
make SAN=1 test # ASan/UBSan 构建跑测试
./build/heng check docs/examples/01-hello.heng
./build/heng run docs/examples/01-hello.heng
./build/heng test docs/conformance/test-01-decl.heng
./build/heng build --lib -o libpoint.a --emit-header=point.h <lib.heng>  # C 调用 Heng
python3 tools/conformance.py
make bench      # SPEC §13.2 速度校准（docs/BENCH.md）
```
