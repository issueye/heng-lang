# 衡 / Heng

内存安全、极简所有权、编译器自动化解的编译语言。设计见 [docs/DESIGN.md](docs/DESIGN.md)，
规范冻结版见 [docs/SPEC.md](docs/SPEC.md)，stage0 子集见 [docs/S0-SUBSET.md](docs/S0-SUBSET.md)。

当前阶段：M1 stage0 C 种子编译器（`seed/`），转译 C 后端。S1–S9 已完成（S7 并发运行时、S8 FFI/unsafe/extern/emit-header/test 子命令/诊断 JSON，口径见 [docs/FFI.md](docs/FFI.md)；泛型统一 `<>`；S9 速度校准见 [docs/BENCH.md](docs/BENCH.md)）；M1 收口四批已完成（S7 残留 RwLock/Atomic/守卫、Windows 运行时垫片、std §12.3 补齐见 [docs/STD-AUDIT.md](docs/STD-AUDIT.md)、`heng fmt` 定版），conformance 52/52。M2-a 已完成：以 Heng 重写编译器前端（lexer/parser/check，`stage1/`，8857 行）由 stage0 严格模式编译，stage1 check examples 全集通过、examples+conformance 60 例诊断码与 stage0 双模式一致（见 [docs/STAGE1.md](docs/STAGE1.md)）。下一阶段 M2-b：own/autofix/codegen-C 移植、接口文件+增量缓存、bindgen 子集、`select`。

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
