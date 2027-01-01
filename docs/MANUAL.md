# 衡 / Heng 语言手册

> 面向使用者：怎么用这门语言写程序。规范性文本是 [SPEC.md](SPEC.md)
> v0.1（冻结版），本手册与 SPEC 冲突时以 SPEC 为准；标准库与命令行
> 签名见 [API.md](API.md)；可运行示例在 `docs/examples/`（8 例），
> 一致性语料在 `docs/conformance/`（92 例，含自动化解三件套）。
> 当前版本 `heng 0.1.0`（pre-1.0，破坏性变更规则见
> [RELEASE.md](RELEASE.md)）。

## 1. 定位与安全承诺

衡是静态强类型、内存安全、无 GC、确定性析构、结构化并发、C 双向
FFI 的编译语言（SPEC §1）。safe 代码（不含 `unsafe` 块）中不可能
出现空指针解引用、悬垂引用、重复释放、缓冲区越界、数据竞争、
未初始化读取、使用已移动值；违反即编译器或标准库的 bug。

三条硬指标：学习曲线小（所有权三规则封顶，无生命周期标注）、
编译器自动化解大多数所有权冲突（§7）、编译速度量化目标（§13，
目标值非实测，实测见 BENCH.md）。

## 2. 快速开始

```sh
make                                   # 构建 build/heng（seed 编译器）
./build/heng run docs/examples/01-hello.heng
./build/heng check <file.heng>         # 只检查不运行
./build/heng build -o app <file.heng>  # 发布后端（转译 C）
./build/heng run --backend=fast <file.heng>  # 开发快速后端（Linux x86-64）
./build/heng new myapp                 # 脚手架包（heng.toml + src/main.heng）
./build/heng pkg run                   # 包内运行
```

```heng
import std.io;

fn greet(name: String) -> String {
    "你好，{name}！"
}

fn main() !io !alloc {
    let who = "衡";
    io.println(greet(who));
    io.println("再打一次招呼：{greet(who)}");
}
```

要点：`import std.io;` 后以 `io.println` 使用；字符串插值
`"{expr}"`（格式说明 `{expr:.2}`/`{:04}`/`{:x}`/`{:?}`，§4.6）；
函数签名尾 `!io !alloc` 是效应标注（§8）；参数默认借用，`who`
调用后仍归调用方。

入口：`fn main()`、`fn main() -> Result<(), E>`（Err 打印并以
退出码 1 结束）或带 `args: List<String>`（当前实现有缺口，见
§12 已知限制；可用 `std.process.args()`）。退出码：正常 0、
panic 未捕获 101、`std.process.exit(code)` 显式（§12.1）。

## 3. 词法与语法要点

- UTF-8 源文件；`//` 行注释、`/* */` 可嵌套块注释、`///` 文档注释。
- 关键字 34 个冻结（§2.2）；`async/await/yield/macro/comptime`
  为保留字，作标识符报 E0102。标识符支持 Unicode（中文合法）。
- 语句以换行或 `;` 终止，`;` 可选；块后不需终止符。
- 字面量：整数 `42`/`0x2A`/`1_000`/`42u32`（默认 `i64`，按上下文
  定型，超范围 E0203）；浮点默认 `f64`；字符 `'a'`/`'\u{4E2D}'`；
  字符串插值与转义；原始串 `r"..."`（无转义无插值）；字节串
  `b"..."`（`Bytes`）；列表 `[1, 2, 3]`；元组 `(1, "a")`/`()`。
- 泛型一律尖括号：`List<Shape>`、`fn sort<T: Ord>(...)`、
  `Channel.bounded<i64>(16)`。`[]` 只用于固定数组 `[T; N]`、索引、
  切片、属性；旧 `Name[T]` 写法报 E0300 并给改 `<>` 的建议。
- 无三元运算符、无 `++`/`--`、赋值不返回值、无引用类型语法
  （`&T` 不是类型，E0403）。

## 4. 表达式与控制流

- 求值顺序：函数参数、结构体字段、列表元素严格左到右；`&&`/`||`
  短路（§4.1，conformance ctl-02/03）。
- 块值为尾表达式值；`if` 作表达式须有 `else` 且分支同型；
  `match` 必须穷尽（E0205），守卫 `if expr` 不计入穷尽性；
  `loop` 可 `break expr` 带值；`while`/`for` 值为 `()`。
- `let` 不可变、`var` 可变；遮蔽合法，`let x = x + 1;` 读外层
  `x`（§4.3）。复合赋值 `a += b` 中 `a` 只求值一次。
- `defer expr`：块退出时（正常/return/panic 展开）LIFO 执行。
- `for pat in iter`：迭代器/范围 `a..b`、`a..=b`/列表/映射/集合/
  字符串；迭代为快照语义（§7.2-A7）。
- 运算符：整数溢出检查 panic；浮点 IEEE 754（NaN 比较为假）；
  `==` 要求 `Eq`，`<` 等要求 `Ord`，`Shared` 身份比较 `===`；
  `as` 显式数值转换（浮点转整数饱和、NaN 转 0），无隐式转换；
  `expr?` 在返回 `Result`/`Option` 的函数内传播错误；
  索引越界 panic，`get(i) -> Option<T>` 为安全版。

## 5. 类型系统

标量 `bool`、整数 `i8..i128/isize`、`u8..u128/usize`、`f32/f64`、
`char`；复合 struct/enum（ADT）/元组/固定数组；COW 容器
`String/Bytes/List<T>/Map<K,V>/Set<T>/Deque<T>`；共享
`Shared<T>/SyncShared<T>/Weak<T>`；视图 `Span<T>`（只能作参数与
局部，存字段 E0401）；函数 `fn(A) -> B !effects`；动态
`dyn Trait`（拥有的装箱+字典）；裸指针 `*T` 仅 unsafe/extern。

- 签名必须全标注；局部/闭包参数/泛型实参可推断；推断失败 E0201
  要求标注；推断不跨函数边界。
- struct 字段默认私有，`pub`/`pub(crate)` 三档可见性；构造须全
  字段赋值。enum 变体可带命名字段/位置数据/判别值；递归变体
  自动装箱。`#[repr(C)]` C 布局，`#[repr(packed)]` 紧凑。
- 方法：`impl Type` 固有方法、`impl Trait for Type`；孤儿规则
  E0207；trait 可带默认方法与关联类型 `type Item;`。
- `Copy` 自动推导（标量及字段全 Copy 且 ≤32 字节的复合值）；
  `Clone` 自动派生，`x.copy()` 显式克隆；资源与 `dyn` 非 Clone。
  `Eq/Debug` 自动，`Hash/Ord` 须 `#[derive(...)]`，`Display` 手写。
- `const` 编译期常量使用处内联；`static` 必须不可变或
  `Mutex/Atomic/SyncShared`（E0402），惰性线程安全初始化。

## 6. 所有权三规则

1. **唯一主人**：每个值至多一个主人；主人离开作用域立即析构
   （声明逆序，字段逆序，List 元素索引逆序；`deinit` 在字段
   析构前运行）。
2. **借用临时**：借用不能存字段/容器、不能返回、不能跨任务；
   由参数约定与局部别名产生，无引用类型表面语法。
3. **共享显式**：长期多主人写 `Shared<T>`（跨任务
   `SyncShared<T>`），或由自动化解包装并报告。

参数约定（签名的一部分，调用点无标注）：

| 约定 | 写法 | 语义 |
|---|---|---|
| 借（默认） | `fn f(x: T)` | 调用期间只读借用，调用后仍归调用方 |
| 改借 | `fn f(mut x: T)` | 独占可改借用，改动对调用方可见 |
| 拿走 | `fn f(take x: T)` | 所有权转移，实参失效（再用触发自动化解） |

方法接收者同理：`fn m(self)` 借、`mut fn m(self)` 改借、
`fn m(take self)` 拿走。返回值一律为拥有的值。

局部别名：`let t = s;` 非 Copy 时 `t` 为只读借用别名（零成本）；
`var t = s;` 后修改 `t` 时首次写入 COW 克隆，`s` 不受影响
（值语义）；`let t = take s;` 显式转移；`s.copy()` 显式克隆。
部分移动后其余字段可用，整体使用按 A10 补齐或报错。

闭包捕获自动推断：不逃逸借捕获；逃逸克隆捕获或共享单元；
资源逃逸捕获 E0404。递归类型自动装箱（A6），直接自包含 E0405。
`Send/Sync` 自动推导、用户不书写；违反在 spawn/channel 边界
报 E0406 并给改法。

## 7. 自动化解（autofix）

借用/所有权冲突默认由编译器自动化解，优先于报错（§7）。三档：

- **档①零/近零成本**：借用缩短、两阶段借用、字段拆分、求值
  重排、COW 克隆、自动装箱、快照迭代。静默+报告；严格模式仍自动。
- **档②有成本**：深克隆、`Shared/SyncShared` 包装、锁包装、
  逃逸闭包克隆捕获。自动修+lint 警告 W0501+报告；严格模式报错。
- **档③语义无法自动决定**：报错 E05xx+一键修复建议，任何模式都报。

场景表 A1–A10（use-after-take、借用冲突、可变别名、返回局部、
闭包捕获、自引用/图、迭代时修改、跨任务共享、借用逃逸、部分
移动）判定顺序固定：改借用别名 → COW 克隆 → 深克隆 → 装箱/
`Shared` 包装 → 报错。每次自动修入构建报告：

```sh
heng run --report-autofix file.heng        # 逐条列插入点
heng check --diagnostics=json --report-autofix file.heng  # JSON Lines
heng check --strict-ownership file.heng    # 档②转报错
heng lint --autofix-budget=3 file.heng     # 限制每模块档②处数
heng explain A1                            # 场景说明
```

严格模式：包级 `strict-ownership = true`（heng.toml）、函数
`#[strict]` 或 `--strict-ownership`。自动克隆仅对 `Clone` 类型，
资源/身份类型永不自动克隆、默认不自动 `Shared` 包装。自动化解
策略变更视为破坏性变更、走 edition。

## 8. 效应标签

标签集冻结：`!io !alloc !panic !unsafe !time !rand`，`pure` 为
无标签显式写法。公开函数必须标注（可 `pure`），私有推断、标注
则校验；调用方效应须覆盖被调用方（E0601）；trait 方法效应在
声明处标注，impl 不得扩大。channel/锁/原子不计 `io`。
`heng lint --effects` 报告效应集，`--deny-effect=io` 可断言模块
无某效应（可测试性审计）。

## 9. 并发

- `task.spawn(closure) -> JoinHandle<T>`：OS 线程级任务；
  `task.scope(|s| { s.spawn(...); })` 结构化作用域，退出 join
  全部子任务，子任务 panic 在 scope 退出传播（首个）。
  `JoinHandle.join() -> Result<T, PanicError>`；无取消原语。
- `Channel.bounded<T>(cap) -> (Sender<T>, Receiver<T>)`、
  `Channel.unbounded<T>()`；`Sender` 可克隆，全部 Sender 释放后
  关闭，`recv() -> Option<T>` 排空后 `None`；`try_send/try_recv`
  非阻塞；`chan.select([...])` 多路等待。
- `Mutex<T>`：`with_lock(|mut g| ...)` 为主，另有 `lock()` 守卫
  （`get/set/with/drop`）；`RwLock<T>` 读/写守卫；
  `AtomicI64/U64/Bool` 全部 seq_cst（`load/store/swap/
  compare_exchange/fetch_*`，fetch 返回旧值、溢出 panic 不先改值）。
- 守卫非 Send/Sync/Clone，跨任务报 E0406。锁中毒不设状态：
  panic 传播、解锁、锁恢复可用。

## 10. 模块与包

文件即模块：`src/net/http.heng` → `net.http`；`import std.io;`、
`import std.io as sio;`、`pub use net.http;` 重导出。可见性
私有/`pub(crate)`/`pub`。prelude 预导入 `Option/Some/None/
Result/Ok/Err/Ordering/Ord/String/List/Map/Set/Shared/Span/
Channel/BufWriter/Formatter/FmtError` 与标量类型名。

包：`heng.toml`（`name/version/edition`、git/路径/vendor 依赖、
`strict-ownership`、目标配置），`heng.lock` 锁精确版本+内容
哈希；离线构建一等支持（vendor）；中心注册表不在 v0.1 范围。
命令面见 API.md 与 TOOLCHAIN.md。接口文件 `.hengi` 承载公开
签名/效应/所有权约定，接口哈希决定下游是否重编。

## 11. unsafe 与 FFI

`unsafe { ... }` 内允许裸指针解引用/算术、调用 `unsafe fn` 与
extern 函数、`get_unchecked`、手动分配释放、`repr(C)` 字段直访；
块外出现报 E0701。`unsafe fn` 调用点须在 unsafe 块内，必须带
含 `# Safety` 小节的文档注释（lint 强制 W0702）。

调用 C：`extern "C" { fn puts(s: *u8) -> i32; }`，`#[link("z")]`
声明链接库，`CString/CStr` 显式转换。被 C 调用：
`pub extern "C" fn f(...)` + `heng build --lib --emit-header=f.h`；
panic 不跨 FFI 展开。所有权约定：Heng 值传 C 默认借用；长期
持有转不透明句柄（C 侧调 `heng_release`）；C 内存进 Heng 用
`CBox<T>`；extern 声明标 `#[owned]`/`#[borrowed]`（bindgen
默认 borrowed 并 lint 提醒核对）。`heng bindgen header.h`
生成绑定（内置解析，不依赖 libclang）。

## 12. 运行时、panic 与已知限制

panic 清单冻结（§12.2）：整数溢出/除零/移位越界、索引越界、
`unwrap/expect` 于 None/Err、显式 `panic/assert/unreachable`、
OOM（可配置 abort）、栈溢出中止。panic 展开析构与 defer；
退出码 101。safe 代码上表之外不存在 trap。

已知限制（明示，修复前不要依赖；conformance README 同步）：

- `while let` 运行失败；`if let` 与用户 `Iterator` 的
  `collect`/`for` 迭代在快速后端未覆盖（E0902，C 后端可用）。
- `fn main(args: List<String>)` 双后端均异常，用
  `std.process.args()`。
- 固定数组字面量 `[0; 3]` 定型、类型别名标注等价
  （`type Name = String` 后标注）、无数据枚举判别值 `as`
  转换生成 C、`let` 绑定赋值未报 E0301，均有缺口。
- 快速后端未覆盖 `dyn Trait`（E0902 明示拒绝）、变参/extern
  变量、`--lib`、Windows/macOS 目标（ELF/Linux only）；
  aarch64 仅交叉链接、未运行验证。详见 FAST-BACKEND.md §8。
- Windows：运行时 OS 垫片双实现，但 `heng` 本体宿主仍 POSIX，
  Windows 真机未验证；`process.run` Windows 未实现。见 WINDOWS.md。
- Map/Set 为插入序线性扫描（Hash 不强制）；`List/Map/Set.new()`
  元素类型须期望标注。见 STD-AUDIT.md。
- 工具链（lint/doc/pkg/bindgen/lsp 等）seed 先行，stage1 滞后
  一版。见 TOOLCHAIN.md。

## 13. 工具链速览

`heng check/build/run/test`、`fmt`、`lint`、`doc`（md/html/json）、
`new`、`pkg`、`bindgen`、`lsp`（stdio JSON-RPC：诊断/跳转/
hover/引用/重命名/符号/补全/格式化）、`explain [CODE|A1]`。
完整签名与标志见 [API.md](API.md)。
