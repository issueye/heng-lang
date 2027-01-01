# std 冻结面审计（SPEC §12.3，M1 收口批 3，2027-01-01）

逐签名核对结果。每项：实现 / 明示缺口。验证：e2e `std *` 组 +
conformance `std-01`–`std-04` + 既有 conc/eff 组。

## core

| 签名 | 状态 |
|---|---|
| `Option<T>` / `Result<T,E>` / `Ordering` | 实现（unwrap/map/is_some/is_ok/is_err/is_none/expect/`?`） |
| `Option.map` / `Result.map` | 实现（take 接收者，None/Err 原样转移） |
| `Iterator { type Item; next(mut self) }` | 实现：impl 内 `type Item = T;` 关联类型绑定已解析；用户 Iterator 的 `next`/`collect() -> List<Item>`/`for x in it` 均接通。缺口：泛型 `T: Iterator` 约束下 `next` 返回 `Option<T.Item>` 的关联类型投影未解析（dyn Iterator 同），M2 处理 |
| `Ord.cmp` | 实现（标量/String/用户 impl，`Ordering`） |
| `Display.fmt(self, mut f: Formatter)` | 实现：插值 `{x}` 分发用户 impl；`Formatter.write_str/write_char` 接通 |
| `Error: Display { source() -> Option<dyn Error> }` | 实现（用户 impl + `source()` 调用；dyn Error 载荷的进一步 downcast 无 API，属 v0.1 外） |
| `panic` / `assert` | 实现 |
| `char.is_digit/is_alphabetic/to_digit` | 实现；`to_digit()` 无 radix 参数、返回 `i64`、非数字 panic（与 Rust `Option<u32>` 不同，SPEC §12.3 注已明示） |

## alloc

| 签名 | 状态 |
|---|---|
| `String.new/len/push_str/chars/copy/is_empty/parse_f64/from_char/push_char` | 实现 |
| `Chars.next/collect` | 实现；`Chars.len/is_empty` 为剩余**字节**数；`collect` 只收集剩余部分 -> `List<char>` |
| `List.new/len/push/get/span/sort` | 实现。`List.new()` 元素类型来自期望标注（`var xs: List<i64> = List.new();`）；无标注时为 `List<?>`，后续 push 不能反向精化，须标注（明示限制） |
| `Map.new/get/insert/contains`（+remove/len/is_empty） | 实现。表示为插入序 `(K,V)` 列表线性 Eq 扫描（v0.1 不用 Hash，键的 Hash 约束不强制）；Eq/Debug 插入序敏感；COW 别名隔离。`Map.new()` 同 List 需标注 |
| `Set.new/insert/remove/contains/len/is_empty` | 实现（§12.3 未冻结 Set 签名，按 Map 同口径补齐）；insert/remove 返回集合是否变化。`Set.new()` 需标注 |
| `Shared.new/downgrade/get`、`Weak.upgrade` | 实现 |
| `Span.len/get`（+索引） | 实现；`String/Bytes.span()` 为 `Span<u8>` |

## std

| 签名 | 状态 |
|---|---|
| `io.print/println/eprintln`、`io.Error`、`BufWriter.new/write_line/flush` | 实现（既有） |
| `fs.File.open/create/read_to_string/write/sync/close`、`fs.read_to_string/write_string`（+exists） | 实现（既有） |
| `task.spawn/scope`、`chan.bounded` / `Channel.bounded<T>` | 实现（既有，S7） |
| `sync.Mutex.new/with_lock` + `Mutex.lock` 守卫、`RwLock`、`AtomicI64/U64/Bool` | 实现（批 1，SPEC §9.3 全面） |
| `time.now/sleep`、`Instant.elapsed`、`Duration.nanos/micros/millis/secs/as_*` | 实现（本批）：单调时钟；Duration 构造器饱和截断到 u64 上限；`sleep` 效应 `!time` |
| `process.args/exit/run` | 实现（本批）：`args()[0]` 为程序名；`exit(code)` flush 后退出；`run` POSIX fork/execvp+双 pipe 并发读，`Output { status: i64, out: String, err: String }`（字段名 out/err，避 C 宏），信号终止 status=128+signal，exec 失败 status=127。**Windows `process.run` 未实现**，返回 io.Error 明示（见 WINDOWS.md） |

## const/static（SPEC §5.8/§5.9，本批补齐）

- `const` 使用处内联（标量/String/算术/const 引用）；非常量初始化 codegen 明示不支持 E0901。
- `static` 不可变标量为全局常量；`static String` 每用新鲜克隆；
  `static Mutex/RwLock/Atomic*/SyncShared` 首次访问惰性初始化
  （`hg_static_get` 全局锁线程安全 once）。
- `static` 其他类型（如 `List`）check 报 E0402；给 const/static 赋值 E0402。
- 缺口：`const fn` 调用作 const 初始化未接（§5.8 子集未全覆盖）；
  常量溢出 E0208 未做编译期求值检查（运行期溢出 panic 口径不变）。
