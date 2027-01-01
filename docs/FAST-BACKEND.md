# 快速后端（M3-b）：QBE 式 SSA 直出机器码

> 状态：M3-b 已完成（2027-01-01，批1–6 本地提交）。双跑门禁
> `make dual-run`：examples 8 + conformance 53 例（run/test/run-panic/
> autofix/check-error）C vs fast 输出/退出码/诊断码一致。开发冷编译
> mixed 5,005 行中位数 46.0ms ≈ 108,845 行/秒（单核 taskset、中位数
> 5 次、空 blob 缓存；机器与口径见 docs/BENCH.md M3-b 节），达 §13
> 开发量级（≥100k）；改一函数增量重编 49ms（hits=1174/misses=1，
> 目标 <200ms）。aarch64 仅交叉链接验证（无 qemu/交叉 gcc，未运行，
> 见 §8）。目标（LONG-TERM-PLAN）：x86-64/aarch64 直出机器码 +
> 增量链接，双后端 conformance 双跑一致，开发冷编译达 SPEC §13 量级
> （≥100k 行/秒，单核）或如实报告。范围以能跑 examples + conformance
> 可运行例为准，未覆盖构造明示报错（E0902），不静默回退 C 后端。

## 1. 切分面（与 C 后端共用前端）

```
源码 ─ parse ─ std 合并 ─ resolve ─ check ─ own/autofix ─┬─ codegen_c ─ cc（发布后端）
                                                          └─ ssa_lower ─ SSA IR ─┬─ emit x86-64 ─┐
                                                                                 └─ emit aarch64 ─┴─ 自有链接器 ─ ELF 可执行文件
```

- 快速后端位于 seed（C 实现，`seed/src/ssa*.c`）。stage1（Heng 重写版）
  尚未移植快速后端：`heng1` 仍只有 C 后端，fixpoint 不受影响。SSA 文本
  格式（`--emit-ssa`）即未来 stage1 移植的接口面：前端注解契约相同，
  stage1 只需复现 lowering 产出同形 SSA。
- lowering 输入 = own 分析后的 AST，与 codegen_c 同口径，依赖的注解：
  节点 `ty`（规范类型字符串）、`decl`、调用节点 `aux` 的泛型代换表
  （`T=i64;U=String`）与 bound trait（`bound=Ord`）、
  `HG_FLAG_AUTOFIX_CLONE`（take 参数/接收方克隆插入）、闭包节点 `aux`
  的捕获计划（`cap\t名\t模式\t类型`，模式 borrow/clone/move/
  shared-cell/shared-mutex/sync-shared/clone-sync）、
  `HG_FLAG_CELL_CAPTURE/CELL_MUTEX`、`HG_FLAG_SYNC_UPGRADE`。
  lowering 不重做类型推断与所有权判定；注解缺失处按 C 后端同口径兜底
  或报 E0902。

## 2. 值模型与调用约定（word ABI）

每个 Heng 值占一个 64 位 word：

| 类型 | 表示 |
|---|---|
| i8..i64/u8..u64/usize/isize/bool/char | 整数 word（有符号符号扩展、无符号零扩展、bool 0/1、char 码点） |
| f32/f64 | IEEE 位模式存 word（f32 低 32 位） |
| `*T`、句柄类（Shared/Weak/Mutex/RwLock/Atomic*/Sender/Receiver/JoinHandle/Scope/Guard/CBox） | 运行时句柄指针（复用 `heng_rt`） |
| String/Bytes/CString/CStr | 指向堆上 `HgString` 头的指针（COW 语义复用运行时） |
| List/Map/Set | 指向快速运行时 COW 列表头的指针（元素为 word；Map=键值对盒列表，Set=元素列表，同 C 后端） |
| struct/enum/tuple/Option/Result/Ordering/SendError/PanicError | 指向 word 数组盒的指针（enum/Option/Result 首 word 为 tag；Ordering 为标量 tag） |
| 闭包 `fn(..)->R` | 指向环境盒的指针：`[fn 指针, 捕获 word...]` |
| `dyn Trait` | 指向 `[值 word, 字典指针]` 盒 |
| Chars/Span/Formatter | 指向堆上运行时结构体的指针 |
| `()` | 0 |

- 函数调用：全部参数为 word（SysV AMD64 / AAPCS64 整数寄存器序，
  超出走栈），返回 word。`mut` 参数传**place 地址**（调用方槽/字段
  word 地址），被调方读写穿透；`take` 传所有权 word；借用传共享 word
  （不克隆、不释放）。`self` 同理（mut self 传 place 地址）。
- 泛型擦除：泛型函数只编译一份，类型参数即 word；每个带约束的
  类型参数在参数表尾追加一个**字典指针**参数（见 §4）。调用点按
  代换表传具体类型字典；泛型函数内再调用泛型函数时转发/重组字典。
- 闭包函数签名：`word fn(word env, word arg0, ...)`，与运行时擦除
  ABI（`HgClosure`）同形，跨 task/channel 边界经适配函数装箱。
- 外部 C 函数（extern 块）：标量参数/返回按 C ABI 传 word 并按
  目标类型截断/扩展；`repr(C)` 结构体按值传递不在快速后端范围
  （E0902），`repr(C)` 指针字段访问按 C 布局计算偏移。
- `pub extern "C" fn` 定义在快速后端按普通内部函数编译（不导出
  符号）；`--lib`/`--emit-header` 仍走 C 后端。

## 3. SSA IR

QBE 式：函数 = 基本块序列，块 = 指令序列 + 终结指令；指令结果为
唯一临时（`%tN`）。变量存显式帧槽（`slot`），控制流汇合经槽传递，
故 IR 无 phi；临时不跨块复用语义由槽承担。寄存器分配为
「临时全落栈槽 + 每指令刮擦寄存器」的开发后端策略：生成代码质量
次要，编译速度与正确性优先（发布优化走 C 后端）。

指令集（全部 word 语义，浮点以位模式进出）：

- 常量/地址：`const`、`addr_sym`（函数/数据符号）、`addr_slot`
- 内存：`load [ptr+off]`、`store [ptr+off], val`（off 为字节立即数）
- 整数：`add sub mul div mod neg and or xor shl shr sar`（div/mod 为
  有符号语义，运行时检查在 lowering 以 checked 辅助调用实现；
  无符号除法用 `udiv umod`）
- 比较（产 0/1）：`eq ne slt sle sgt sge ult ule ugt uge`
- 浮点：`fadd fsub fmul fdiv fneg`、`feq fne flt fle fgt fge`、
  转换 `itof utof ftoi ftou f32tof64 f64tof32`
- 调用：`call sym(args...)` / `call %fn(args...)`（间接）
- 终结：`jmp label`、`jz val, label`、`jnz val, label`、`ret val`

模块级数据：只读数据 blob（字符串字面量、字典表；字典表为 word
数组 + 重定位项）、可写数据/bss（static 槽）。符号表区分
内部函数、合成辅助函数、外部符号（运行时 `hg_*`/`hg_fast_*` 与
libc，如 `abs`）。

合成辅助函数：按类型生成的 `clone_T(word)->word`、`drop_T(word)`、
`cmp_T`、`eq_T`、`hash_T`、`display_T(word)->String盒`，以及字典
适配器（把 word 风格回调适配为运行时 `void(void*)` 回调签名）。
与 C 后端每类型一套 clone/drop 样板同理，但以 SSA 函数形式生成、
按需实例化（只生成被引用的类型）。

## 4. 字典（快速后端版，区别于 DICT-LAYOUT 的 C 后端版）

```c
typedef struct HgFastDict {              /* 11 word，偏移 0..80 */
    int64_t (*clone)(int64_t ctx, int64_t v);
    void    (*drop)(int64_t ctx, int64_t v);
    int64_t (*cmp)(int64_t ctx, int64_t a, int64_t b); /* 可 NULL */
    int64_t (*eq)(int64_t ctx, int64_t a, int64_t b);  /* 可 NULL */
    int64_t (*hash)(int64_t ctx, int64_t v);           /* 可 NULL */
    int64_t (*display)(int64_t ctx, int64_t v);        /* 可 NULL */
    const void *const *methods;           /* trait 方法 thunk 表（声明序） */
    int64_t method_count;
    const char *type_name;
    const char *trait_name;               /* NULL = 类型字典 */
    int64_t ctx;                          /* 泛型实参字典等上下文 */
} HgFastDict;
```

字典是只读数据（word 数组 + 符号重定位），每 (类型) 一份类型字典、
每 (trait, 类型) 一份 trait 字典，按需生成。trait 方法 thunk 签名与
普通函数同形（self 为 word 或 place 地址按约定）。

## 5. 所有权、释放与 panic 模型

- owned 读取克隆：let 初始化、返回、字段初始化、列表元素、模式
  绑定等 owned 上下文读 place 时克隆（与 C 后端同口径）；take
  参数/接收方按 own 注解决定移动（清活标志）或克隆
  （`HG_FLAG_AUTOFIX_CLONE`）。闭包捕获严格按捕获计划模式。
- 每本地槽带活标志 word；块退出逆序释放仍活的 owned 本地
  （含 `deinit`），`return`/`?` 先跑 defer（逆序）再释放。
  赋值覆盖先释放旧值。未消费的 owned 临时在语句末释放。
- panic：调用运行时 `hg_panic_at` 等；快速后端不设 setjmp 帧，
  panic 直接打印并以 101 退出（task 线程内由运行时 spawn 帧捕获，
  join 处重抛）。与 C 后端的差异：panic 路径不跑 defer/drop
  （明示；正常/`?`/return 路径全跑）。

## 6. 机器码与链接

- 双后端共用 SSA 与对象模型（代码 blob + 重定位表 + 数据 blob），
  仅指令编码不同：x86-64（SysV）与 aarch64（AAPCS64）。
- 自有链接器直出 ELF64 可执行文件（ET_DYN/PIE）：`_start` 调
  `__libc_start_main`，动态依赖仅 libc.so.6；运行时对象
  （`heng_rt.o` + `heng_fast_rt.o`，构建期预编译、函数级分节）
  静态并入并按符号可达性做节回收（gc-sections 等价物），含
  PT_TLS（运行时线程局部量）。不调用系统 cc/ld。
- 增量链接：每函数代码 blob 以其 SSA 内容哈希为键缓存于
  `~/.cache/heng/fast/<target>/`（`HENG_FAST_CACHE` 可改，
  `HENG_FAST_NO_CACHE=1` 关闭，`HENG_FAST_CACHE_STATS=1` 报
  hits/misses）；存储为 pack 文件（一次构建一个 `pack-*.hgp`，
  逐函数文件在 1k 函数量级 syscall 成本主导冷编译，已弃）。
  重编时未变函数直接复用 blob，链接只做布局、重定位与写出。
  缓存失效键含后端版本与目标。pack 只增不减，压缩/淘汰未做
  （删缓存目录重置）。`HENG_FAST_MAP=1` 时链接器向 stderr 打印
  已标记 item 的地址/大小/名（调试用）。
- 运行时对象定位：`HENG_FAST_RT_DIR` > 编译器可执行文件同目录
  `../build` 与同目录 > `./build`；找不到时报错并提示 `make`
  （不静默回退 C 后端）。aarch64 运行时对象由 clang 交叉编译
  （`make fast-rt-aarch64`；本机无 aarch64 sysroot，用
  `-ffreestanding` + `seed/runtime/arm64-libc/` 最小 glibc-aarch64
  ABI stub 头，pthread/jmp_buf 尺寸按 glibc aarch64），仅作交叉
  链接验证：examples 8/8 + conformance 可运行例交叉链接通过，
  ELF/interp/PLT/`_start` 反汇编抽查；**未运行验证**（无 qemu、
  无 aarch64 交叉 gcc）。TLSLE 重定位按 variant I（TP+16+段内
  偏移）计算，假设 PT_TLS 对齐 ≤16（运行时 TLS 8 对齐）。

## 7. CLI

```
heng build --backend=fast [-o out] [--target=x86_64|aarch64] file.heng
heng run   --backend=fast file.heng        # 仅宿主目标
heng test  --backend=fast [--filter=x] file.heng
heng test  --backend=fast --target=aarch64 -o out file.heng  # 只链接
heng build --emit-ssa file.heng            # 打印 SSA 文本
```

默认后端仍为 C（发布）；快速后端为开发模式。`--lib`/`--emit-header`
与 `--backend=fast` 组合报错。

## 8. 覆盖与未覆盖（随批次更新）

已覆盖：examples 8 例 + conformance 92 例中 89 例在双后端下一致
（`make dual-run`，含原 stage1-only 的 conc-06 select——seed 前端
已补 `chan.select` 识别，C 后端同步支持）；3 例标 `dual: c-only`
明示跳过（dyn Trait、if-let、用户 Iterator collect，
见下未覆盖）。hello fast 二进制
85,856 B（动态链接 libc/libm，未 strip；§13.1 静态 strip <200KB
口径为发布后端，fast 产物不冒充）。

未覆盖（E0902 明示或明示差异，待后续阶段）：stage1 移植；
aarch64 运行验证（无 qemu，见 §6）；`dyn Trait` 方法分发完整面
（此前段错误，现 lowering 前置扫描以 E0902 明示拒绝）；
`if-let`/`while-let`、
用户 `Iterator` 的 `collect`/`for` 迭代（E0902）；
直接递归类型深链 drop 栈深度（word 模型递归释放，C 后端有
recbox 队列）；`repr(C)` 结构体按值 FFI；`--lib` 静态库；
Windows/macOS 目标（ELF/Linux only）；panic 路径 defer/drop；
生成代码优化（寄存器分配/内联，临时全落栈槽）；调试信息；
运行时构造的泛型字典小泄漏（不回收）；多 user-trait bound
完整面；float 字面量模式已按位模式比较（f32/f64）。
