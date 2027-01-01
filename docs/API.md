# 衡 / Heng API 参考

> 命令行与标准库签名面。语言语义见 [MANUAL.md](MANUAL.md) 与
> [SPEC.md](SPEC.md)（规范性）；std 冻结面逐签名实现状态见
> [STD-AUDIT.md](STD-AUDIT.md)；工具链细节与未验证边界见
> [TOOLCHAIN.md](TOOLCHAIN.md)。当前版本 `heng 0.1.0`（pre-1.0）。

## 1. 命令行

```
heng <check|build|run|test> [flags] <file.heng>
heng fmt [--check] [-w|--write] <file.heng>...
heng lint [flags] <file.heng>...
heng doc [--format=md|html|json] [--private] [-o out|--out-dir=dir] <file.heng>...
heng new <name> [--lib] [--path=dir]
heng pkg <init|add|remove|list|tree|verify|fetch|vendor|update|
          build|run|test|check|lint|doc|fmt> [args]
heng bindgen <header.h> [-o out] [-I dir] [-DNAME[=v]]
             [--allowlist=n] [--blocklist=n] [--link=lib] [--follow-system]
heng lsp
heng explain [E0501|A1]
heng --version
```

通用标志（check/build/run/test）：

| 标志 | 含义 |
|---|---|
| `--diagnostics=json` | 诊断 JSON Lines（§12.4 形状） |
| `--report-autofix` | 逐条列自动化解插入点（默认只打汇总行） |
| `--strict-ownership` | 严格模式：档②自动修转报错 |
| `--autofix-budget=N` | 档②处数上限（超限 E0508） |
| `--backend=fast\|c` | 开发快速后端 / 发布转译 C（默认 c） |
| `--target=x86_64\|aarch64` | 快速后端目标（aarch64 仅交叉链接） |
| `--lib` / `--emit-header=path` | 静态库 + C 头文件（FFI 被调用面） |
| `--emit-c` / `--emit-ssa` / `--dump-ast` | 打印生成 C / SSA / AST |
| `--watch`（check） | 轮询 mtime+size 重检 |
| `--filter=substr`（test） | 只跑名字含子串的 test |
| `-o out` | 输出路径 |

环境变量：`CC`（发布后端 C 编译器，默认 `cc`）、`HENG_CFLAGS`
（追加 C 标志）、`HENG_LIB_DIR`（std 源码层目录）、
`HENG_RUNTIME_DIR`（运行时目录）、`HENG_FAST_RT_DIR`（快速后端
运行时对象目录）、`HENG_NO_GC_SECTIONS=1`（关死段消除）。

退出码：成功 0；检查/构建失败非零；程序 panic 101；
`main -> Result` 的 Err 为 1。

lint 标志：`--deny=CODE|warnings`、`--allow=CODE`、`--fmt-check`、
`--max-unsafe=N`（E0705）、`--effects`、`--deny-effect=io`
（E0602），及通用 `--strict-ownership/--report-autofix/
--autofix-budget/--diagnostics=json`。规则 W0201–W0205、W0501、
W0702、W0703（见 §4 诊断码）。

pkg：`heng.toml` 的 `[package] name/version/edition("0.1")/
strict-ownership`、`[dependencies]`（`{path=}` /
`{git=, rev|branch|tag=}`，可带 `version=` 要求：`^`/裸=兼容、
`=x.y.z` 精确、`>=` 下限）、`[target] entry/kind`。`heng.lock`
确定性生成（版本/source/SHA-256 内容校验和）；`--locked` 锁不
匹配报错；`--offline` 禁止 clone（vendor/cache 缺失明示报错）。
纯版本依赖无注册表（v1）明示报错。

## 2. 标准库签名（SPEC §12.3 冻结面）

分层 `core`（无分配无 OS）/`alloc`（需堆）/`std`（完整 OS）/
`extra`（独立节奏）。效应标注从略处按 §8 补齐。

### core

```heng
enum Option<T> { Some(T), None }
enum Result<T, E> { Ok(T), Err(E) }
enum Ordering { Less, Equal, Greater }
trait Iterator { type Item; fn next(mut self) -> Option<Self.Item>; }
trait Ord { fn cmp(self, other: Self) -> Ordering; }
trait Display { fn fmt(self, mut f: Formatter) -> Result<(), FmtError>; }
trait Error: Display { fn source(self) -> Option<dyn Error>; }
fn panic(msg: String) -> ! !panic
fn assert(cond: bool) !panic
impl<T> Option<T> { fn unwrap(take self) -> T !panic;
                    fn map<U>(take self, f: fn(T) -> U) -> Option<U>;
                    fn is_some(self) -> bool }
impl<T, E> Result<T, E> { fn unwrap(take self) -> T !panic;
                          fn map<U>(take self, f: fn(T) -> U) -> Result<U, E> }
```

`char` 方法 `is_digit/is_alphabetic/to_digit`（`to_digit()` 无
radix、返回 `i64`、非数字 panic）。`Iterator.collect() ->
List<Item>`（impl 内 `type Item = T;` 绑定）。

### alloc

```heng
impl String { fn new() -> String !alloc; fn len(self) -> usize;
              fn push_str(mut self, s: String) !alloc;
              fn chars(self) -> Chars; fn copy(self) -> String !alloc;
              fn is_empty(self) -> bool; fn parse_f64(self) -> Option<f64>;
              fn from_char(c: char) -> String !alloc;
              fn push_char(mut self, c: char) !alloc }
impl<T> List<T> { fn new() -> List<T> !alloc; fn len(self) -> usize;
                  fn push(mut self, take v: T) !alloc;
                  fn get(self, i: usize) -> Option<T>;
                  fn span(self) -> Span<T>; fn sort(mut self) }  // sort 仅 T: Ord
impl<K: Hash + Eq, V> Map<K, V> { fn new() -> Map<K, V> !alloc;
                  fn get(self, k: K) -> Option<V>;
                  fn insert(mut self, take k: K, take v: V) -> Option<V> !alloc;
                  fn contains(self, k: K) -> bool }
impl<T> Shared<T> { fn new(take v: T) -> Shared<T> !alloc;
                    fn downgrade(self) -> Weak<T>; fn get(self) -> T }
impl<T> Span<T> { fn len(self) -> usize; fn get(self, i: usize) -> Option<T> }
```

注：Map/Set v0.1 为插入序线性 Eq 扫描（Eq/Debug 顺序敏感、Hash
不强制）；`List/Map/Set.new()` 元素类型须期望标注
（`var xs: List<i64> = List.new();`）；`Chars.len` 为剩余字节数。

### std

```heng
mod io { fn print(msg: String) !io; fn println(msg: String) !io;
         fn eprintln(msg: String) !io; struct Error; struct BufWriter;
         impl BufWriter { fn new(take f: fs.File) -> BufWriter !alloc;
           fn write_line(mut self, s: String) -> Result<(), Error> !io;
           fn flush(mut self) -> Result<(), Error> !io } }
mod fs { struct File;
         impl File { fn open(path: String) -> Result<File, io.Error> !io !alloc;
           fn create(path: String) -> Result<File, io.Error> !io !alloc;
           fn read_to_string(mut self) -> Result<String, io.Error> !io !alloc;
           fn write(mut self, data: Bytes) -> Result<usize, io.Error> !io;
           fn sync(mut self) -> Result<(), io.Error> !io;
           fn close(take self) -> Result<(), io.Error> !io }
         fn read_to_string(path: String) -> Result<String, io.Error> !io !alloc;
         fn write_string(path: String, data: String) -> Result<(), io.Error> !io }
mod task { fn spawn<T: Send>(take f: fn() -> T) -> JoinHandle<T> !alloc;
           fn scope<T>(f: fn(Scope) -> T) -> T !alloc }
mod chan { struct Sender<T>; struct Receiver<T>;
           fn bounded<T>(cap: usize) -> (Sender<T>, Receiver<T>) !alloc }
mod time { struct Instant; struct Duration;
           fn now() -> Instant !time; fn sleep(d: Duration) !time }
         impl Instant { fn elapsed(self) -> Duration !time }
         impl Duration { fn nanos/micros/millis/secs(n: u64) -> Duration;
           fn as_nanos/as_micros/as_millis/as_secs(self) -> u64 }  // 饱和截断
mod process { struct Output { status: i64, out: String, err: String }
              fn args() -> List<String> !alloc; fn exit(code: i64) -> !;
              fn run(cmd: String, args: List<String>) -> Result<Output, io.Error> !io !alloc }
```

`Channel.bounded<T>(cap)` 为 `std.chan` 预导入别名形式。
`process.run` Windows 未实现返回 io.Error；信号终止
`status=128+signal`，exec 失败 127。

### std.sync（SPEC §9.3）

```heng
Mutex<T>:  Mutex.new(take v); with_lock(|mut g| ...); lock() -> MutexGuard<T>
RwLock<T>: RwLock.new(take v); with_read(|g| ...); with_write(|mut g| ...);
           read() -> RwReadGuard<T>; write() -> RwWriteGuard<T>
守卫方法:   get() -> T; set(take v); with(|mut g| ...); drop()
           （读守卫只有 get/with(|g| ...)/drop）
AtomicI64/AtomicU64/AtomicBool:
           new(v); load(); store(v); swap(v) -> T;
           compare_exchange(expected, desired) -> Result<T, T>
数值型另有: fetch_add/fetch_sub(delta) -> T（旧值，溢出 panic 不先改值）
AtomicBool 另有: fetch_and/fetch_or/fetch_xor(v) -> bool
```

全部 seq_cst，`Ordering` 参数 v0.1 不暴露。守卫非 Send/Sync/
Clone。`SyncShared<Mutex<T>/RwLock<T>/Atomic*>` 方法可直接调用。

## 3. 诊断与自动化解报告格式

人类格式三要素：错误码+一句话、span 标注、修复建议。
机器格式 `--diagnostics=json` 每条一个 JSON 对象（JSON Lines）：

```json
{"code":"E0501","severity":"error","message":"f 已交出所有权，不能再使用",
 "span":{"file":"src/main.heng","start":{"line":12,"col":5},"end":{"line":12,"col":13}},
 "labels":[],"fixes":[],"autofix":null}
```

自动化解报告 `--report-autofix` 同格式，`severity:"autofix"`，
`autofix:{"rule":"A1","kind":"clone|box|shared|snapshot|borrow-shrink|lock-wrap","tier":1,"reason":"..."}`。
字段冻结见 AUTOFIX-REPORT.md。无生命周期类错误码。

## 4. 诊断码

`heng explain [CODE]` 列全部或查单条。码段：E01xx 词法、E02xx
类型、E03xx 语义/语法结构、E04xx 所有权结构、E05xx 自动化解
档③、E06xx 效应、E07xx unsafe/FFI、E09xx 子集外/后端不支持；
W02xx/W05xx/W07xx 为对应警告。

| 码 | 含义 | 码 | 含义 |
|---|---|---|---|
| E0101 | 非法字符/UTF-8 | E0501 | use-after-take 不可克隆 |
| E0102 | 保留字作标识符 | E0502 | 借用冲突须见实时改动 |
| E0103 | 字面量未闭合/非法转义 | E0503 | 可变别名须互相可见 |
| E0104 | 块注释未闭合 | E0504 | 返回局部不可提升 |
| E0200 | 类型不匹配 | E0505 | 闭包捕获档②严格报错 |
| E0202 | 未定义或重复定义 | E0506 | Shared 包装档②严格报错 |
| E0205 | match 不穷尽 | E0507 | 迭代修改档②严格报错 |
| E0206 | 泛型约束不满足 | E0508 | 自动化解预算超限 |
| E0207 | 孤儿 impl | E0509 | 借用逃逸不可转移 |
| E0300 | 语法结构错误 | E0601 | 效应未覆盖 |
| E0302 | 缺少 main | E0602 | 效应被 lint 拒绝 |
| E0303 | 非法 as 转换 | E0701 | unsafe 操作在 unsafe 外 |
| E0304 | ? 用于非 Result/Option | E0703 | safe struct 含裸指针字段 |
| E0401 | Span 存入字段 | E0704 | FFI 签名/布局不合法 |
| E0402 | static/const 规则违反 | E0705 | unsafe 面积预算超限 |
| E0403 | 引用类型 | E0901 | 子集外/未实现 |
| E0404 | 资源逃逸捕获 | E0902 | 后端不支持 |
| E0405 | 直接自包含 | W0501 | 档②有成本自动修 |
| E0406 | 非 Send 跨任务 | W0702 | unsafe fn 缺 # Safety |
| E0500 | 自动化解档③（通用） | W0703 | extern 未标所有权约定 |

警告另有 W0201 unwrap/expect 可能 panic、W0202 未用 import、
W0203 未用私有声明、W0204 命名风格、W0205 未格式化、
W0507 迭代修改建议索引循环。

## 5. LSP

`heng lsp` stdio JSON-RPC（Content-Length framing）。能力：
initialize（utf-32/utf-16 位置编码协商）、didOpen/didChange
（full sync）/didClose/didSave → publishDiagnostics、definition、
hover、references、rename（文件内 token 级）、documentSymbol、
completion、formatting。未做：增量 sync、跨文件/包级跳转、
semantic tokens、code action、workspace symbol。
