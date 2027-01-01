# FFI / unsafe 实现口径（S8，SPEC §11）

SPEC §11 为冻结规范；本文记录 stage0 种子的实现口径与未做项，
与 SPEC 冲突时以 SPEC 为准。

## 调用 C

```heng
#[link("m")]
extern "C" {
    fn sqrt(x: f64) -> f64;
    fn puts(s: *u8) -> i32;
}
fn main() !io !alloc {
    unsafe {
        io.println("{sqrt(144.0)}");
        let cs = CString.from_string("hello").unwrap();
        puts(cs.as_ptr());
    }
}
```

- extern 声明调用点必须在 `unsafe { ... }` 内，否则 E0701（带声明点
  label 与修复建议）。`#[link("z")]` 可标在 extern 块或单个声明上，
  也支持 `#[link(name="z")]`；库名只允许 `[A-Za-z0-9_.-]` 且不以
  `-` 开头，链接时追加 `-l<lib>`。
- FFI-safe 签名：标量（bool/char/i8..i64/isize/u8..u64/usize/f32/f64）、
  `()`（仅返回或 `*()`）、`*T`、`#[repr(C)]` struct、无捕获 `fn`
  指针参数。String/List/Option/Result/enum/i128/闭包/泛型等进签名
  报 E0704（S8 新增诊断码：FFI 签名/布局/ABI/link 不合法）。
  `#[repr(C, packed)]` 生成 `__attribute__((packed))`（GCC/Clang；
  MSVC 未验证）。repr(C) enum 暂拒绝 E0704。
- 参数约定全为借用；C 侧可变性用 `*T` 表达，`mut`/`take` 参数
  进 extern 签名报 E0704。

## 被 C 调用

```sh
heng build --lib -o libpoint.a --emit-header=point.h lib.heng
cc main.c libpoint.a -lm -pthread -o app
```

- `pub extern "C" fn` 导出原名 C 符号；`--emit-header=path` 生成
  头文件（include guard、stdint/stdbool、签名传递用到的 repr(C)
  struct 定义、C++ `extern "C"` 守卫）。只导出 pub extern fn。
- `--lib` 不要求 main，生成静态归档（生成 C + runtime 两个目标文件
  `ar rcs`）；链接方仍需 `-lm -pthread` 与用户 `#[link]` 库。
  单独 `--emit-header`（无 `-o`/`--lib`/`--emit-c`）只生成头文件。
- panic 不跨 FFI 展开：导出包装捕获 panic 后打印并 `abort()`。
  Heng 内部调用 extern 定义走内部实现，不经 abort 包装。
- 回调：无捕获 `fn(...)` 参数即 C 函数指针；Heng 普通函数可直接
  传给 extern 回调参数。C 返回函数指针后在 Heng 侧调用暂不支持。

## unsafe 面

- `unsafe fn` 调用点须在 unsafe 块内（E0701）；缺含 `# Safety`
  小节的 `///` 文档注释报 W0702（lint 升错误未做，无 lint 子命令）。
- 裸指针：`*p` 解引用（S8 语法补齐）、`p[i]`、`p.field`、
  `(*p).field`、指针算术/比较、int↔ptr 与 ptr↔ptr `as` 转换、
  `get_unchecked`、`mem.alloc<T>(n)`/`mem.free(p)` 均须 unsafe，
  否则 E0701。`0 as *T` 为 null（unsafe 内）。
- 持有指针值本身不要求 unsafe（签名/局部传递），但 safe struct
  字段声明 `*T` 报 E0703（repr(C) 除外）；unsafe 外 `let p: *T`
  标注报 E0701。`mem.alloc` 分配未初始化内存，`mem.free(null)`
  合法。
- `CString.from_string(s) -> Option<CString>`（内含 NUL 时 None）、
  `as_ptr() -> *u8`（CString 存活期间有效；经指针写入是调用方
  unsafe 责任，COW 别名会观察到）、`len()`、`to_string()`；
  `CStr.from_ptr(p)` 须 unsafe，复制到 NUL 为止（null 得空串）。
- `CBox.from_ptr(p, deleter)` 须 unsafe，接管 C 内存；`as_ptr()`、
  `get()`（须 unsafe，只适合 Copy/repr 值）。CBox 克隆是引用计数
  共享句柄，deleter 只在最后引用释放时执行一次，不是深拷贝。
- `#[owned]`/`#[borrowed]` 目前仅接受属性存在，无专门语义。

## test 子命令

```sh
heng test [--filter=子串] file.heng
```

`test "name" { ... }` 声明按序运行，单测 panic 被捕获后继续；
输出 `test name... ok/FAILED: panic: ...` 与汇总
`N tests: X passed, Y failed`；任一失败退出码 1，无 test 退出 0。
`#[test] fn` 属性版未实现（S0 只实现声明版）。

## 诊断 JSON（SPEC §12.4）

`--diagnostics=json` 每条诊断一个 JSON 对象（JSON Lines），字段
`code/severity/message/span{file,start{line,col},end{line,col}}/
labels[{span,text}]/fixes[{title,edits[{span,replacement}]}]/autofix`；
autofix 记录需另加 `--report-autofix` 才输出。

## 未做 / 未验证

- 不透明句柄与 `heng_release` 未做（C 长期持有 Heng 值无 API）。
- bindgen 完整版已落地（M3-c 批4，seed；见 TOOLCHAIN.md）：
  变参/extern 变量/函数指针/union/位域/嵌套匿名/宏求值/条件编译。
- repr(C) 布局全覆盖未做：enum/union/bitfield/long double/i128、
  复杂对齐与嵌套组合未逐项验证；droppable 指向类型的解引用与
  `CBox.get()` 所有权边界未全覆盖。
- Windows 真机/MSVC 未验证（packed 属性、`ar`、shell 路径、`-lm`）。
- unsafe 面积 lint、W0702 升错误未做；长跑/压力与跨平台 ABI
  差异未验证。
