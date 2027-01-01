# fixpoint 自举字节一致（M3-a）

发布后端（转译 C）下 stage1 自编译两代字节一致的门禁与确定性审计。

## 门禁：`make fixpoint`

`tools/fixpoint.py`（先 `make stage1` 产出 `build/heng1` 与拼接源码
`build/stage1.heng`）：

| 步 | 产物 | 方式 |
|---|---|---|
| gen2.c | heng1 发射的 C | `build/heng1 build --strict-ownership --emit-c build/stage1.heng` |
| hengc2 | 第二代编译器 | `cc -O1` 编译 gen2.c + `seed/runtime/heng_rt.c` |
| gen3.c | hengc2 发射的 C | `build/fixpoint/hengc2 build --strict-ownership --emit-c build/stage1.heng` |
| hengc3 | 第三代编译器 | `cc -O1` 编译 gen3.c + `seed/runtime/heng_rt.c` |

判定：`gen2.c == gen3.c` 且 `hengc2 == hengc3`（逐字节，脚本打印
大小与 sha256）；随后 conformance 全集在 hengc2 下跑
（`tools/conformance.py` 的 `HENG` 环境覆盖；stage1-only 的
conc-06 在该 runner 中仍 skip，由 `make stage1-compare` 覆盖）。
不一致时脚本报告首个差异字节偏移：生成 C 给行号与上下文，
二进制给十六进制上下文与所在 ELF section（有 readelf 时）。

耗时主要在两次 cc 编译约 14MB（27 万行）生成 C 与 heng1
（-O0 构建）的首次发射，属 CI 式慢门禁，不进 `make test`。
优化级默认 `-O1`：实测 GCC 13 以驱动默认的 `-O2` 编译该生成 C
单代超过 11 分钟未完成（IPA 对巨型 TU 病态慢），`-O1` 约
1.5 分钟；字节一致的判定逻辑与优化级无关，hengc2 跑 conformance
时其驱动仍以 `-O2` 编译语料程序。需要字面 `-O2` 自举时
`HENG_FIXPOINT_OPT=-O2 make fixpoint`（本机未跑完，见未验证）。

## 确定性审计（M3-a）

逐项核查生成 C 与二进制的非确定性来源：

### 生成顺序
- codegen 全部按 `List` 顺序发射：AST 子节点序、decls 列表、
  类型收集的 seen/all_types 插入序、trait 方法表序；临时名/守卫名
  计数器每编译从 0 起（`gen_new`）。
- stage1 内部 `Map` 只做 get/insert，从不迭代键（无 `.keys()`），
  subst 展开按泛型声明序查表；Heng `Map` 运行时表示为插入序
  列表。seed 哈希表（FNV-1a 固定种子）同样只查不迭代。
- 拼接顺序由 `tools/stage1.py` 的固定 `PARTS` 列表决定；
  std 合并顺序固定（fs/io/time/process）。

### 哈希
- 运行时 `hg_hash_string`/`hg_hash_mix`、seed `hg_hash_bytes`、
  接口文件哈希均为固定种子/固定多项式，无随机种子
  （无 getrandom/urandom/srand）；哈希值不进生成 C 的顺序决策。

### 时间戳
- 生成 C 头为固定注释，无 `__DATE__`/`__TIME__`/`__TIMESTAMP__`；
  codegen/driver 路径不读时钟（std time API 不被编译器自身调用）；
  `.hengi` 接口文件只有签名与哈希，无时间。
- 脚本子进程环境固定 `LC_ALL=C`、`TZ=UTC`、`SOURCE_DATE_EPOCH=0`、
  `ZERO_AR_DATE=1`。

### 路径（审计发现的主要泄漏面）
- 生成 C 把**输入路径原样**写进 `#line` 与 `hg_panic_at`，
  std 合并文件写 `lib/std/*.heng` 相对路径。因此两代必须以相同
  cwd、相同相对路径字符串调用（脚本固定 `build/stage1.heng`）；
  换路径调用同一编译器，生成 C 合理地不同（panic 定位需要）。
- C 输入文件名进 ELF symtab 的 STT_FILE 条目，`__FILE__` 与调试
  信息同理。脚本两代共用同一 C 路径与同一 `-o` 路径（编译后
  改名），并加 `-g0 -fno-ident -ffile-prefix-map=<root>=.` 与
  运行时路径重映射；`--build-id=sha1` 显式指定（部分 ld 默认
  uuid 随机，单此一项即可破坏字节一致）。
- 驱动侧修复（同批）：stage0 原用 `mkstemps` 随机临时 C 名，
  随机名直达 symtab，同一程序两次 `heng build` 字节不同。现改为
  随机临时**目录** + 固定文件名（gen.c/obj1.o/obj2.o，ar 成员名
  亦固定）+ `-ffile-prefix-map` 重映射 + `-g0 -fno-ident` +
  ELF 下显式 `--build-id=sha1`，并行构建仍安全。stage1 驱动原
  已固定临时名（并行互踩为既有已知限制，S0 无 mkdtemp API），
  同批补齐上述确定性标志。`HENG_CFLAGS` 中的 `-g` 会被其后的
  `-g0` 覆盖——确定性优先，需要调试信息时用 `--emit-c` 自行编译。

### 环境
- stage1 驱动不读环境变量（S0 无 API），cc 固定为 `cc`、标志
  写死；stage0 的 `CC`/`HENG_CFLAGS`/`HENG_RUNTIME_DIR` 是显式
  输入，改变它们即改变构建输入，不在字节一致承诺内。
- 增量缓存默认关；fixpoint 不使用 `--incremental`，
  `.hengi` 旁路产物不参与判定。

## 未验证边界

- 字节一致只在**同一工具链、同一架构、同一 OS** 下成立并实测；
  跨 cc 版本/架构/OS（Windows/macOS 真机）未验，`.comment` 已去
  但代码生成与链接布局仍随工具链变。
- `--lib` 静态库字节一致依赖 GNU ar 确定性模式（成员名已固定，
  时间戳/uid 由 ar 确定性模式清零）；非 GNU ar 未验，fixpoint
  门禁本身不覆盖 lib 模式。
- stage1 驱动并行构建互踩（固定 `/tmp/heng1-*`）未修；
  fixpoint 脚本串行执行，不受影响。
- hengc2/hengc3 未做长跑/压力与并发语料之外的运行验证；
  conformance 在 hengc2 下全过为运行面证据。
- `-O2` 优化级下的两代字节一致未跑完验证（单代 cc 超 11 分钟
  未完成而中止）；已验证为默认 `-O1` 门禁。
