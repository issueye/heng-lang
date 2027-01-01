# 「衡 / Heng」语言规范 v0.1（M0 冻结版）

> 状态：**冻结**（2026-12-31，M0）。决策依据见 [DECISIONS.md](DECISIONS.md)。
> 本规范是 stage0 种子与 stage1 自举的共同契约。条款编号（§x.y）在 conformance 用例中引用。
> 规范用语：「必须」= 实现强制；「应」= 推荐，偏离须记录；「可」= 允许。
> 性能数字均为**设计目标，非实测**（§13）。
> 实验特性（细化类型、声明式宏、内联汇编、wasm32 目标）不在本规范内，见 DESIGN.md 路线图。

---

## §1 总则

### §1.1 语言定位
系统 + 应用后端 + 工具的通用编译语言。静态强类型、内存安全、无 GC、确定性析构、结构化并发、C 双向 FFI。

### §1.2 安全承诺
safe 代码（不含 `unsafe` 块）中不可能出现：空指针解引用、悬垂引用、重复释放、缓冲区越界读写、数据竞争、未初始化读取、使用已移动值。违反此承诺必是编译器或标准库的 bug。

### §1.3 编译模型
源码 `.heng` → 前端（词法/语法/类型/所有权分析+自动化解）→ MIR → 后端（开发快速后端 / 发布转译 C99）。模块为编译单位；模块接口文件 `.hengi` 承载公开签名、效应与所有权约定摘要。

### §1.4 术语
主人（owner）、借用（borrow）、参数约定（in/mut/take）、自动化解（autofix）、成本档（①②③）、COW（写时复制）、S0 子集、fixpoint。定义见 DESIGN.md 附录 B 与本规范 §6–§7。

---

## §2 词法

### §2.1 源文件
- UTF-8 编码；非法 UTF-8 是词法错误 E0101。行尾 `\n` 或 `\r\n` 均可，规范化为 `\n`。
- 文件即模块（§10）。文件可为空（空模块合法）。
- 语句终止：换行或 `;` 均可；`;` 为可选终止符，连续 `;` 合法（空语句）。块 `{}` 后不需终止符。表达式跨行规则：行尾为运算符、`,`、`.`、`(`、`[` 未闭合时续行；行首为 `.` 时续行（链式调用）。

### §2.2 关键字（冻结，共 34 个）
```
fn let var struct enum trait impl match if else while for in loop
break continue return import pub const static type unsafe defer dyn
mut take self Self true false as extern test
```
- 上下文关键字（仅特定位置为关键字，别处可作标识符）：`init`、`deinit`（impl 块内）、`where` 不存在（约束写参数位）。
- 保留字（v0.1 不可用作标识符，为未来预留）：`async await yield macro comptime`。使用保留字作标识符报 E0102 并说明预留原因。
- 无生命周期语法、无引用类型关键字：源码中出现 `&` 仅为按位与/逻辑与的组成部分（`&&`），`&T` 不是类型（§6.3）。

### §2.3 标识符
- 形式：`[A-Za-z_][A-Za-z0-9_]*`，或 Unicode XID_Start/XID_Continue 序列（中文标识符合法）。
- 约定（lint 警告，不报错）：函数/变量/字段蛇形 `snake_case`，类型/trait/枚举变体帕斯卡 `PascalCase`，常量 `SCREAMING_SNAKE`。
- `_` 为通配/丢弃绑定；`_name` 为有意未用绑定（不触发未用警告）。

### §2.4 字面量
| 类别 | 形式 | 类型/说明 |
|---|---|---|
| 整数 | `42`、`0x2A`、`0b1010`、`0o52`、`1_000_000`、后缀 `42u32`/`42i64`/`42usize` | 无后缀默认 `i64`，按上下文推断为目标整数类型（§5.2）；超出目标范围 E0203 |
| 浮点 | `1.5`、`1e10`、`1.5e-3`、后缀 `1.5f32` | 默认 `f64` |
| 布尔 | `true` / `false` | `bool` |
| 字符 | `'a'`、`'\n'`、`'\u{4E2D}'` | `char`（Unicode 标量值）；多字符/空 E0103 |
| 字符串 | `"..."`，转义 `\" \\ \n \r \t \0 \u{...}`；插值 `"x = {expr}"`、`{{`/`}}` 为字面花括号 | `String`（UTF-8 保证）；插值表达式须实现 `Display` |
| 原始字符串 | `r"..."`、`r#"..."#`（`#` 数量任意配对） | `String`，无转义、无插值 |
| 字节串 | `b"..."`（仅 ASCII 与 `\xNN` 转义） | `Bytes` |
| 列表 | `[1, 2, 3]`、`[]`（须上下文定型）、`[0; 16]`（重复） | `List<T>`；`[v; n]` 中 `n` 为常量表达式 |
| 元组 | `(1, "a")`、单元素 `(1,)`、`()` | `(T1, T2)` / `()` 单元 |

### §2.5 注释与文档注释
- `//` 行注释；`/* ... */` 块注释可嵌套；未闭合 E0104。
- `///` 文档注释附着于其后声明；`//!` 为模块文档。`unsafe fn` 必须有含 `# Safety` 小节的文档注释（lint 强制，§11.2）。

### §2.6 运算符与优先级（高→低）
| 级 | 运算符 | 结合 |
|---|---|---|
| 1 | 后缀：调用 `()`、索引 `[]`、字段 `.`、`?`、`as` 转换 | 左 |
| 2 | 前缀：`-`、`!`（逻辑非） | 右 |
| 3 | `*` `/` `%` | 左 |
| 4 | `+` `-` | 左 |
| 5 | `<<` `>>` | 左 |
| 6 | `&`（按位与） | 左 |
| 7 | `^`（按位异或） | 左 |
| 8 | `\|`（按位或） | 左 |
| 9 | 比较 `== != < <= > >=`、范围 `..` `..=`（不可链式比较） | 无 |
| 10 | `&&` | 左 |
| 11 | `\|\|` | 左 |
| 12 | 赋值 `= += -= *= /= %= &= \|= ^= <<= >>=`（语句，非表达式） | 右 |

无三元运算符、无 `++`/`--`、赋值不返回值。`!` 在签名尾为效应标注（§8），与逻辑非靠位置区分。

---

## §3 语法（EBNF）

记号：`{ x }` 零或多次，`[ x ]` 可选，`|` 选择，终结符用引号。`ident`/`TypeIdent`/`literal` 见 §2。

```ebnf
module      = { item } ;
item        = { attribute } [ visibility ] item-body ;
visibility  = "pub" [ "(" "crate" ")" ] ;
attribute   = "#" "[" attr-body "]" ;
attr-body   = ident [ "(" attr-args ")" ] ;              (* derive/strict/specialize/repr/link/deprecated/overflow/owned/borrowed/must_use *)
item-body   = import | fn-decl | struct-decl | enum-decl | trait-decl
            | impl-decl | const-decl | static-decl | type-alias
            | extern-block | test-decl ;

import      = "import" path [ "as" ident ] ;
path        = ident { "." ident } ;

fn-decl     = [ "mut" ] [ "unsafe" ] [ "extern" string-lit ] "fn" ident [ generics ]
              "(" [ params ] ")" [ "->" type ] { effect } [ block | ";" ] ;
              (* 无函数体仅限 extern 块内；extern "C" fn 须有函数体 *)
generics    = "<" generic-param { "," generic-param } ">" ;
generic-param = TypeIdent [ ":" bounds ] ;
bounds      = type { "+" type } ;                        (* trait 名，可带 <args> *)
params      = param { "," param } ;
param       = [ "mut" | "take" ] ident ":" type
            | [ "mut" | "take" ] "self" ;                (* 仅 impl/trait 内 *)
effect      = "!" ident ;                                (* io/alloc/panic/unsafe/time/rand *)

struct-decl = "struct" TypeIdent [ generics ] struct-body ;
struct-body = "{" { visibility ident ":" type "," } "}"
            | "(" type { "," type } ")"                  (* 元组结构体 *)
            | ";" ;                                      (* 单元结构体 *)
enum-decl   = "enum" TypeIdent [ generics ] "{"
              { variant "," } "}" ;
variant     = TypeIdent [ "{" { ident ":" type "," } "}"
                        | "(" type { "," type } ")"
                        | "=" int-lit ] ;                (* 判别值仅无数据枚举 *)
trait-decl  = "trait" TypeIdent [ generics ] [ ":" bounds ] "{"
              { assoc-type | fn-decl } "}" ;
assoc-type  = "type" TypeIdent [ ":" bounds ] ";" ;
impl-decl   = "impl" [ generics ] type [ "for" type ] "{"
              { init-decl | deinit-decl | fn-decl } "}" ;
              (* impl Type { } 固有方法；impl Trait for Type { } *)
init-decl   = "init" "(" [ params ] ")" block ;
deinit-decl = "deinit" "(" "self" ")" block ;
const-decl  = "const" ident ":" type "=" const-expr ;
static-decl = "static" ident ":" type "=" const-expr ;
type-alias  = "type" TypeIdent [ generics ] "=" type ;
extern-block= "extern" string-lit "{" { fn-decl } "}" ; (* string-lit 须为 "C" *)
test-decl   = "test" string-lit block ;

type        = path [ "<" type-args ">" ]                (* String, List<i64>, Shared<Node> *)
            | "(" type { "," type } ")"                  (* 元组；单元素须尾逗号 *)
            | "[" type ";" const-expr "]"                (* 固定数组 [T; N] *)
            | "fn" "(" [ type { "," type } ] ")" [ "->" type ] { effect }
            | "dyn" TypeIdent [ "<" type-args ">" ]
            | "*" type                                   (* 裸指针，仅 unsafe/extern 上下文，§11 *)
            | "Self" | "!" | "(" ")" ;
type-args   = type { "," type } ;

block       = "{" { stmt } [ expr ] "}" ;               (* 尾表达式为块值 *)
stmt        = let-stmt | assign-stmt | expr-stmt | defer-stmt | ";" ;
let-stmt    = ( "let" | "var" ) pattern [ ":" type ] "=" expr ;
assign-stmt = place assign-op expr ;
place       = ident { "." ident | "[" expr "]" } ;
assign-op   = "=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" ;
expr-stmt   = expr ;
defer-stmt  = "defer" expr ;

expr        = if-expr | match-expr | while-expr | for-expr | loop-expr
            | closure | return-expr | break-expr | continue-expr
            | unsafe-expr | binary-expr ;
if-expr     = "if" ( expr | "let" pattern "=" expr ) block
              [ "else" ( if-expr | block ) ] ;
match-expr  = "match" expr "{" { pattern [ "if" expr ] "=>" expr "," } "}" ;
while-expr  = "while" ( expr | "let" pattern "=" expr ) block ;
for-expr    = "for" pattern "in" expr block ;
loop-expr   = "loop" block ;
closure     = "|" [ closure-params ] "|" ( expr | block ) ;
closure-params = ident [ ":" type ] { "," ident [ ":" type ] } ;
return-expr = "return" [ expr ] ;
break-expr  = "break" [ expr ] ;
continue-expr = "continue" ;
unsafe-expr = "unsafe" block ;
binary-expr = unary-expr { bin-op unary-expr } ;        (* 优先级见 §2.6 *)
unary-expr  = [ "-" | "!" ] postfix-expr ;
postfix-expr= primary { call | index | field | "?" | "as" type } ;
call        = "(" [ expr { "," expr } ] ")" ;
index       = "[" expr "]" ;
field       = "." ( ident | int-lit ) ;                  (* 元组字段 .0 *)
primary     = literal | path-expr | "(" expr ")" | list-lit
            | struct-lit | block ;
path-expr   = ident { "." ident } [ "<" type-args ">" ] ;
              (* 含枚举构造 Shape.Circle、关联函数 List.new、泛型显式 Channel.bounded<i64> *)
struct-lit  = path-expr "{" { ident ":" expr "," } "}" ;  (* 含枚举变体 Shape.Circle { ... } *)
list-lit    = "[" [ expr { "," expr } ] "]" | "[" expr ";" const-expr "]" ;

pattern     = "_" | ident | literal | range-pat
            | path-expr [ "(" pattern { "," pattern } ")"
                        | "{" { ident [ ":" pattern ] "," } [ ".." ] "}" ]
            | "(" pattern { "," pattern } ")" ;
range-pat   = literal ( ".." | "..=" ) literal ;
const-expr  = expr ;  (* 语义限制：常量求值子集，§5.8 *)
```

语法要点（规范性）：
1. 泛型形参/实参一律用尖括号：声明 `fn sort<T: Ord>(...)`、`struct Pair<T>`、`impl<T> Pair<T>`；实参 `List<Shape>`、`Result<(), E>`、`Option<Shared<Node>>`（嵌套 `>>` 在类型位置拆为两个 `>`）。`[]` 只用于固定数组 `[T; N]`、索引 `xs[i]`、切片 `xs[a..b]` 与属性 `#[...]`；旧 `Name[T]` 写法报 E0300 并给出改 `<>` 的修复建议，不保留双语法。表达式位置显式泛型调用 `Channel.bounded<i64>(16)`、`mem.alloc<T>(n)`、`sort<i64>(xs)`：解析器前瞻扫描，`<...>` 内须全为类型形 token（大写/原语类型名、嵌套 `<>`、元组/数组/`fn`/`dyn`、模块路径、效应）且紧跟 `(`（或结构体字面量 `{`）才按泛型实参解析；`a < b > c`（小写值名）仍是比较，`a << b`/`a >> b` 仍是移位。大写值名参与的 `a < B > (c)` 按泛型调用解析，比较读法须写 `(a < B) > c`。
2. `struct-lit` 与块的歧义：`if`/`while`/`match`/`for` 的条件位置禁止裸 `struct-lit`（须加括号），与 Rust 同策，保证无回溯解析。
3. 闭包参数可省略类型（由上下文推断，§5.2）；无参闭包 `||`。
4. 方法调用 `x.m(args)` 中接收者约定由 `m` 签名决定，调用点无标注（§6.2）。
5. `match` 臂以 `,` 分隔；臂体为块时逗号可省。
6. 属性 `#[...]` 仅出现在 item 与语句前；属性名集合冻结：`derive strict specialize repr link deprecated overflow must_use owned borrowed test`（`test` 属性版与 `test` 声明等价，S0 只实现声明版）。

---

## §4 表达式与语句语义

### §4.1 求值顺序
函数参数、结构体字段、列表元素严格左到右求值。`&&`/`||` 短路。自动化解的重排（§7）仅限可证明无副作用的求值，不改变可观察顺序。

### §4.2 块与尾表达式
块值为尾表达式值；无尾表达式时为 `()`。`if` 作表达式时两分支类型须一致且必须有 `else`；作语句时可无 `else`。`match` 必须穷尽（§5.5），作表达式时各臂类型一致。`loop` 可 `break expr` 带值；`while`/`for` 值为 `()`。

### §4.3 变量与赋值
- `let` 不可变绑定，`var` 可变绑定；遮蔽（shadowing）合法，新绑定遮蔽旧绑定（旧值析构时机为其作用域退出，不因遮蔽提前）。
- 赋值目标须为 `var` 绑定、其字段/元素，或 `mut` 参数的字段/元素；给 `let` 赋值 E0301。
- 复合赋值 `a += b` 等价 `a = a + b`（`a` 只求值一次）。
- 变量必须初始化后使用（流分析）；`let x: T;` 无初始化语法不存在。

### §4.4 控制流
- `return [expr]` 从当前函数返回；返回类型非 `()` 时必须带值且所有路径有返回值（E0302）。
- `break`/`continue` 作用于最内层循环；无标签（v0.1 不支持标签，嵌套跳出用函数拆分或标志变量）。
- `defer expr`：`expr` 在当前块退出时（正常/return/panic 展开）按 LIFO 执行；`defer` 表达式在注册时捕获借用，退出时求值（捕获语义同闭包，§6.5）。
- `for pat in iter`：`iter` 须实现 `Iterator` 或为范围/列表/映射/集合/字符串；迭代语义为快照迭代（§7.2 档①/②）。

### §4.5 运算符语义
- 算术：整数溢出检查（§12.2）；浮点遵循 IEEE 754，NaN 比较为假、`!=` 为真。
- 比较：`==`/`!=` 要求 `Eq`（标量/String/List 等自动具备，struct/enum 字段全 `Eq` 时自动）；`<` 等要求 `Ord`。`Shared<T>` 的 `==` 比较所指值（`T: Eq` 时），身份比较用 `===`（`!==` 否定）。
- `as` 转换：数值间显式转换（截断/符号扩展按目标类型，浮点转整数饱和到目标范围、NaN 转 0）；无数据枚举转整数；`char` 转整数；其余 `as` 非法 E0303。无任何隐式数值转换。
- `?` 运算符：`expr?` 中 `expr: Result<T, E>`，成功得 `T`，失败从当前函数返回 `Err(e)`（`e` 经 `From` 转换到函数错误类型）；`Option<T>?` 同理返回 `None`（函数返回 `Option` 时）。`?` 只能在返回类型匹配的函数内（E0304）。
- 索引 `xs[i]`：`List`/`Span`/固定数组/String（按字节索引非法，String 索引须用 `chars()` 或切片方法）；越界 panic（§12.2），`get(i) -> Option<T>` 为安全版。
- 范围 `a..b`（右开）/`a..=b`（右闭）为 `Range<T>` 值，可迭代、可作切片参数。

### §4.6 字符串插值
`"x = {expr}"` 等价 `format` 拼接，`expr` 须实现 `Display`；格式说明 `{expr:spec}` 中 `spec` 为 std 格式化微语法（对齐/宽度/精度/进制），v0.1 冻结子集：`{:>10}` `{:04}` `{:.2}` `{:x}` `{:?}`（Debug）。

---

## §5 类型系统

### §5.1 类型分类
| 类别 | 类型 |
|---|---|
| 标量 | `bool`、`i8 i16 i32 i64 i128 isize`、`u8 u16 u32 u64 u128 usize`、`f32 f64`、`char` |
| 单元/底 | `()`、`!`（永不返回：`return`/`break`/`panic` 表达式类型） |
| 复合值 | `struct`、`enum`（ADT）、元组 `(A, B)`、固定数组 `[T; N]` |
| 容器（COW） | `String`、`Bytes`、`List<T>`、`Map<K, V>`、`Set<T>`、`Deque<T>` |
| 共享 | `Shared<T>`、`SyncShared<T>`、`Weak<T>`（进阶） |
| 视图（借用型） | `Span<T>`（含字符串视图以 `Span<char>`/切片方法表达） |
| 函数 | `fn(A) -> B !effects`、闭包（匿名类型，实现 `Fn` trait 族） |
| 动态 | `dyn Trait`（字典分发） |
| 裸指针 | `*T`（仅 unsafe/extern，§11） |

`Option<T>`、`Result<T, E>` 为 std 枚举（§12.3 核心 API），语言仅给 `?` 与模式语法糖（`Some/None/Ok/Err` 为预导入构造器）。

### §5.2 推断规则
- 函数签名必须全标注（参数与返回值；返回值省略即 `()`）。局部变量、闭包参数、泛型实参可推断。
- 整数字面量默认 `i64`、浮点默认 `f64`；有期望类型时按期望定型（须在范围内）。
- 推断失败（类型不定，如空列表无上下文）E0201，诊断要求标注；推断不跨函数边界（保增量/并行编译）。

### §5.3 struct / enum
- struct 字段默认私有（模块内可见），`pub` 公开；构造须全字段赋值（无默认字段值 v0.1，`..Default::default()` 展开语法不存在）。
- enum 变体可带命名字段/位置数据/无数据；递归变体自动装箱（§6.6）；无数据枚举可标判别值并 `as` 转整数，反向转换用 `from_int` 生成方法（derive）。
- 布局：默认布局编译器可重排字段；`#[repr(C)]` 按声明顺序 C 布局；`#[repr(packed)]` 紧凑（字段访问可能非对齐，编译器生成安全访问）。
- 方法：`impl Type` 固有方法与 `impl Trait for Type`；方法名冲突时固有方法优先，`Trait.method(x)` 消歧。
- `init` 为构造器约定（`Type.new(...)` 关联函数为 std 惯例，`init` 仅用于须保证字段不变量的类型，字段全赋值由编译器检查）；`deinit` 析构（§6.7），每类型至多一个，`deinit(self)` 只读借（不可复活 `self`、不可存出）。

### §5.4 容器与视图
- `List<T>`/`Map<K, V>`/`Set<T>`/`String`/`Bytes` 为 COW 值类型：克隆共享缓冲区，任一主人写入时若缓冲区被共享则先复制。`Map` 键须 `Hash + Eq`，哈希抗 DoS（随机种子，种子不入产物确定性范围）。
- `Span<T>` 借用视图：只能作参数与局部变量类型；作字段/返回值/容器元素类型 E0401，诊断建议改 `List<T>`（自动化解可提升局部使用，§7）。`Span` 由 `xs.span()`、切片 `xs[a..b]`（返回 `Span`）产生。
- 固定数组 `[T; N]` 为值类型，`N` 为常量表达式；数组字面量 `[v; n]` 要求 `T: Copy` 或 `v` 为常量。

### §5.5 模式匹配
- 模式：通配、绑定、字面量、范围、枚举变体（位置/命名，`..` 忽略余字段）、元组、结构体。绑定默认借用被匹配值；需要拥有时自动化解提升（§7）。
- `match` 穷尽性检查 E0205（诊断列出未覆盖变体）；不可达臂警告 W0206。守卫 `if expr` 不计入穷尽性。
- `if let` / `while let` 为单模式匹配语法糖。

### §5.6 泛型与 trait
- `fn f<T: Ord + Hash>(...)`；约束为 trait 名合取（可带实参，如 `T: From<E>`）；关联类型 `type Item;` 在 impl 中指定，使用 `T.Item`。声明位（fn/struct/enum/trait/impl/type）与实参位（`List<Shape>`、`Channel.bounded<i64>(...)`）统一 `<>`，消歧规则见 §3 要点 1；诊断中的类型名同样以 `<>` 呈现。
- trait 可带默认方法；实现显式 `impl Trait for Type`；孤儿规则：impl 须位于 trait 或类型所在模块（E0207）。
- 实现策略：类型擦除 + 字典传递为默认；`#[specialize]` 标注或热点清单触发选择性特化，特化份数上限与报告见 §13.3。语义上擦除与特化必须等价。
- `dyn Trait` 为拥有的动态分发值（内部装箱+字典）；`dyn` 只能作拥有值（字段/参数/返回值均可），不存在借用型 `dyn` 表面语法。
- 否决项（v0.1 不存在）：继承、HKT、泛型特化全集、const 泛型（仅 `[T; N]`）、默认类型参数。

### §5.7 Copy / Clone / Eq / Hash / Ord / Debug / Display
- `Copy` 自动推导：标量；字段全 `Copy` 且体积 ≤ 32 字节的 struct/enum/元组/固定数组。含 `Shared`/资源/容器者非 Copy。`#[derive(Copy)]` 不存在（自动），`#[no_copy]` 可禁用自动 Copy。
- `Clone` 自动派生：字段全 `Clone` 的 struct/enum；容器/String/Bytes 恒 Clone（COW）；资源类型（File/socket/锁守卫）与 `dyn` 非 Clone。`x.copy()` 显式深拷贝（COW 类型为共享缓冲区克隆）。
- `Eq/Hash/Ord/Debug` 经 `#[derive(...)]` 或字段全具备时自动（Eq/Debug 自动，Hash/Ord 须 derive 显式以免误用）；`Display` 须手写 impl（标量/String 由 std 提供）。

### §5.8 常量求值
`const`/`static` 初始化、`[T; N]` 的 N、枚举判别值须为常量表达式：字面量、常量引用、算术/位运算、`const fn` 调用（v0.1 `const fn` 仅限纯标量运算函数，标注 `const fn`）。常量求值无 IO/分配效应（`!alloc` 的 const 容器在编译期构造、运行期 COW 共享）。常量溢出为编译错误 E0208。

### §5.9 全局变量
`static` 必须不可变，或类型为 `Mutex<T>`/`Atomic*`/`SyncShared<T>`（E0402）；初始化为常量表达式，首次访问惰性初始化（线程安全）。`const` 为编译期常量，使用处内联。

---

## §6 所有权（形式化表述）

### §6.1 三条规则（规范性）
1. **唯一主人**：每个值在任一时刻至多一个主人（变量、字段、容器元素、任务）。主人离开作用域，值立即析构（§6.7）。`Shared<T>` 是唯一例外：多主人计数共享（规则 3）。
2. **借用临时**：借用是对值的临时只读/可改访问，不能存入字段/容器、不能返回、不能跨任务。借用由参数约定与局部别名产生（§6.2、§6.4），无引用类型表面语法；逃逸需求由自动化解提升（§7），不由用户标注。
3. **共享显式**：长期多主人持有必须写 `Shared<T>`（或由自动化解包装并报告，§7 档②）。`SyncShared<T>` 为跨任务原子计数版，编译器可自动升级并报告。

### §6.2 参数约定
| 约定 | 写法 | 语义 |
|---|---|---|
| 借（in，默认） | `fn f(x: T)` | 调用期间只读借用；调用后实参仍归调用方；被调用方不得存出/返回该借用（需要时自动化解克隆） |
| 改借（mut） | `fn f(mut x: T)` | 调用期间独占可改借用；改动对调用方可见；调用期间调用方不得别名访问（冲突自动化解，§7） |
| 拿走（take） | `fn f(take x: T)` | 所有权转移；调用后实参变量失效（再用触发 §7 处理） |

- 方法接收者：`fn m(self)` 借、`mut fn m(self)` 改借、`fn m(take self)` 拿走。
- 调用点无标注；约定是签名的一部分，计入接口文件与效应同级审计。
- `Copy` 类型参数约定无可观察区别（恒复制）。
- 返回值一律为拥有的值；返回借用在语法上不可表达。

### §6.3 引用二等公民
不存在可命名的引用类型：`&T`/`&mut T` 不是类型（出现即 E0403，诊断解释参数约定）。借用只能存在于：参数约定、局部别名（§6.4）、`Span<T>` 视图、模式绑定、闭包借捕获（§6.5）、迭代变量。借用时长由编译器按最后使用点推断（函数内局部流分析），无跨函数约束求解。

### §6.4 局部赋值与别名
- `let t = s;`：`s: Copy` 时复制；否则 `t` 为 `s` 的只读借用别名（零成本）。`var t = s;` 且后续修改 `t` 时，自动化解在首次写入点克隆（COW 优先）使 `s` 不受影响（值语义保证）。
- `let t = take s;` 显式转移，`s` 失效。`let t = s.copy();` 显式克隆，`t` 为新主人。
- 别名逃逸（存字段、返回、跨任务、存容器）时自动化解提升为克隆/转移/装箱/`Shared`（§7 判定顺序）。
- 部分移动：`take` 结构体字段后，其余字段照常可用；整体使用时已移动字段按 §7 补齐或报错。

### §6.5 闭包捕获
闭包捕获方式自动推断，无标注：不逃逸闭包借捕获；逃逸闭包对 `Clone` 值克隆捕获、对 `var` 捕获共享单元（闭包内改动外部可见）、对资源要求显式 `take` 捕获写法 `|take f| ...` 不存在——资源逃逸捕获报 E0404 并给出改写建议（先 `let g = Shared.new(f)` 或改参数传入）。捕获环自动 `Shared` 包装（§7 档②）。

### §6.6 装箱与递归
递归 enum 变体、经 `Option`/容器自引用的 struct，编译器自动堆装箱（用户不可见，析构随主人）。直接自包含（尺寸无限）E0405，建议改经容器/`Shared`。`Shared<T>` 构造 `Shared.new(v)`；解引用为借用访问（字段/方法直达），`===` 判身份；`Weak<T>` 由 `shared.downgrade()` 得，`weak.upgrade() -> Option<Shared<T>>`。

### §6.7 析构顺序
- 作用域退出时，变量按声明逆序析构；struct 字段按声明逆序；容器元素按索引逆序（List）/不保证顺序（Map/Set，规范禁止依赖）。
- `deinit` 在字段析构前运行；panic 展开时已构造值照常析构，`defer` 照常执行。
- `Shared` 值在最后持有者释放时析构；环内值由环收集器回收（默认开、可关；关则泄漏，非 UB）。资源类型不自动 `Shared` 包装（§7），其析构时机恒为作用域确定。
- 深链级联释放迭代化，实现不得因析构链栈溢出。

### §6.8 Send / Sync（自动推导，用户不书写）
- `Send`：可转移到其他任务。`Copy`/不可变值/唯一主人值/`SyncShared`/`Channel` 端点为 Send；含任务私有资源（裸句柄、非原子 `Shared`）者非 Send。
- `Sync`：可被多任务同时借用。不可变值/`SyncShared`/`Mutex`/`Atomic` 为 Sync；内部可变唯一主人值非 Sync。
- 推导规则：struct/enum 全字段 Send/Sync 则自身 Send/Sync；`Shared<T>` 非 Send 非 Sync（自动升级路径见 §7）；`Mutex<T>` 在 `T: Send` 时 Sync。
- 违反在 spawn/channel 边界报错 E0406 并给改法（改 channel 传值/不可变快照/`SyncShared`）。

---

## §7 自动化解（autofix）

### §7.1 原则与三档
借用/所有权冲突默认由编译器自动化解，优先于报错。每次自动修记入构建报告（§12.4），档②附 lint 提示。
- **档①零/近零成本**：借用缩短、两阶段借用、字段拆分、求值重排、COW 共享克隆、自动装箱、快照迭代（缓冲区共享）。默认静默+报告；严格模式仍自动。
- **档②有成本**：深克隆、`Shared`/`SyncShared` 包装、锁包装、逃逸闭包克隆捕获。默认自动修+lint 提示（W05xx）+报告；严格模式转报错。
- **档③语义无法自动决定**：别名改动必须互相可见、资源被两处消费、非 Send 跨任务。报错（E05xx）+一键修复建议；任何模式都报错。

严格模式：包级 `strict-ownership = true`（heng.toml）或函数 `#[strict]`。预算：`heng lint --autofix-budget` 可限制每模块档②处数。

### §7.2 场景清单与触发条件（冻结）
判定顺序固定：能改借用别名 → COW 克隆 → 深克隆 → 装箱/`Shared` 包装 → 报错。实现必须按序尝试并在报告中记录所选。

| # | 场景 | 触发条件 | 自动处理（档） | 报错条件（档③） |
|---|---|---|---|---|
| A1 | use-after-take | `take` 后再用原变量 | 只读再用改借用别名①；需拥有则克隆（COW①/深②） | 资源/身份类型不可克隆 E0501 |
| A2 | 借用冲突 | `mut` 借用与只读借用区间重叠 | 缩短/两阶段/字段拆分/重排①；只读侧快照（COW①/深②） | 只读侧须见实时改动 E0502 |
| A3 | 可变别名 | 两个 `mut` 借用同值重叠 | 字段/分区拆分、串行化①；其一快照② | 两处改动须互相可见 E0503 |
| A4 | 返回局部 | 返回表达式为借用别名/局部视图 | 提升为拥有值：转移或 COW 克隆①，深克隆② | 无（资源返回即转移，合法） |
| A5 | 闭包捕获 | 闭包引用外部变量 | 借/克隆/共享单元推断①②；环 `Shared` 包装② | 资源逃逸捕获 E0404 |
| A6 | 自引用/图 | 递归类型、多主人、环 | 自动装箱①；`Shared` 包装+回边弱化② | 直接自包含 E0405 |
| A7 | 迭代时修改 | 迭代借用期间修改容器 | 快照迭代 COW①（改时复制②）；可证明追加优化为索引迭代① | 须边改边见新元素：lint W0507 建议索引循环（不报错） |
| A8 | 跨任务共享 | spawn/channel 捕获或发送 | 不可变/`Shared` 升级 `SyncShared`②；共享可变包装 `SyncShared<Mutex<T>>` 并报告锁点② | 非 Send 资源 E0406 |
| A9 | 借用逃逸 | 借用存字段/容器/跨作用域 | 提升克隆/转移/装箱/`Shared`①② | 资源逃逸且不可转移 E0509 |
| A10 | 部分移动后整体使用 | 字段被 `take` 后用整体 | 已移动字段克隆补齐①② | 字段为资源 E0501 |

### §7.3 安全边界（规范性）
1. 自动克隆仅对 `Clone` 类型；克隆产生新主人，原值析构时机不变；资源/身份类型永不自动克隆。
2. 自动 `Shared` 包装改变析构时机（最后持有者），故必提示、必入报告、严格模式必报错；资源类型默认不自动包装。
3. 快照克隆仅当可证明只读侧不依赖实时别名时自动执行；证明不了走档③，不猜语义。
4. 自动修在 MIR 上为显式操作，与手写等价代码同路验证；自动化解不引入新不安全面。
5. 自动化解策略变更视为破坏性变更，走 edition（DECISIONS §7）。

---

## §8 效应标签

### §8.1 标签集（冻结 v0.1）
`io`（外部世界读写：文件/网络/终端/进程）、`alloc`（堆分配）、`panic`（可能 panic）、`unsafe`（含 unsafe 操作）、`time`（读时钟/睡眠）、`rand`（随机源）。`pure` 为无标签的显式写法（与省略等价，仅文档用途）。
channel/任务同步、锁、原子操作不计 `io`。分配经容器/`Shared`/装箱/闭包逃逸产生；纯标量计算无 `alloc`。

### §8.2 规则
- 公开（`pub`）函数必须标注效应（可为 `pure`）；私有函数推断，标注则校验。`main` 可标注。
- 调用方效应必须覆盖被调用方（子集关系）；违反 E0601，诊断指出缺失标签与调用链一环。
- trait 方法效应在 trait 声明标注，impl 不得扩大。
- 效应只审计不拦截运行；`heng lint --effects` 可断言模块无某效应（可测试性审计）。

---

## §9 并发

### §9.1 任务
- `task.spawn(closure) -> JoinHandle<T>`：OS 线程级任务；闭包与返回值须 `Send`（自动化解 A8 先行）。
- `task.scope(|s| { s.spawn(...); ... })`：结构化作用域，作用域体执行完后等待全部子任务结束（join）；子任务 panic 在 scope 退出时传播为 panic（首个），其余子任务照常 join。
- 任务无取消原语 v0.1（协作式：channel 关闭/标志位）；`JoinHandle.join() -> Result<T, PanicError>`。

### §9.2 Channel
- `Channel.bounded<T>(cap) -> (Sender<T>, Receiver<T>)`；`Channel.unbounded<T>()`。`T` 必须 `Send`（自动化解 A8 先行升级，仍非 Send 报 E0406）。
- `Sender<T>` 为可克隆句柄（`tx.clone()`）；`send(take v) -> Result<(), SendError<T>>` 转移所有权；全部 Sender 释放后 channel 关闭，`recv() -> Option<T>` 排空后返回 `None`。`Receiver<T>` 唯一（多消费者用 `SyncShared<Mutex<Receiver<T>>>` 或 std 广播通道，extra）。
- 有界 channel 满时 `send` 阻塞；`try_send(take v) -> Result<(), SendError<T>>` 非阻塞（满或已关闭时 `Err` 把值还给调用方）；`try_recv() -> Result<Option<T>, ()>` 非阻塞（`Ok(Some v)` 取到值、`Ok(None)` 已关闭且排空、`Err(())` 暂空）。
- `select` 多路等待：std 宏式 API `chan.select([...])`（M2 交付，S0 不含；语法不新增关键字）。

### §9.3 共享状态
- `Mutex<T>`：`Mutex.new(take v)`、`with_lock(|mut g| ...)` 作用域 API 为主，另有 `lock() -> MutexGuard<T>`；守卫析构（或 `drop()`）解锁。`MutexGuard<T>` 方法：`get() -> T`（克隆）、`set(take v)`、`with(|mut g| ...)`、`drop()`。
- `RwLock<T>`：`RwLock.new(take v)`、`with_read(|g| ...)`、`with_write(|mut g| ...)`、`read() -> RwReadGuard<T>`、`write() -> RwWriteGuard<T>`；读守卫只有 `get/with(|g| ...)/drop`，写守卫同 `MutexGuard`。
- 守卫为非 `Send`、非 `Sync`、非 `Clone` 的资源：必须在持锁任务内析构解锁，跨任务捕获或经 channel 发送报 E0406。守卫可移动进 struct/List/Option 与同任务闭包，最后一份守卫析构时恰好解锁一次。
- `AtomicI64/AtomicU64/AtomicBool`：`new(v)`、`load()`、`store(v)`、`swap(v) -> T`、`compare_exchange(expected, desired) -> Result<T, T>`（Ok/Err 均携带实际旧值）；数值型另有 `fetch_add/fetch_sub(delta) -> T`（返回旧值，溢出按 §12.2 panic 且不先改值），`AtomicBool` 另有 `fetch_and/fetch_or/fetch_xor(v) -> bool`。全部为顺序一致性（seq_cst）；`Ordering` 参数 v0.1 不暴露（名称已被比较结果枚举占用，见 DECISIONS §11），需要弱序时用 FFI。Atomic 为 `Send + Sync`、非 `Clone` 句柄；格式化先 `load()`。
- `SyncShared<Mutex<T>/RwLock<T>/Atomic*>` 的上述方法可直接调用（锁访问计 A8 报告，§7）。
- 锁中毒（持锁 panic）：`with_lock`/`with_read`/`with_write` 与守卫均传播 panic、解锁且锁恢复可用（不设 poisoned 状态，规范选择简单性）；独占闭包 panic 时不写回（值保持进入前状态），守卫 `set` 已写入的值保留。

---

## §10 模块与包

### §10.1 模块
- 文件即模块；模块路径由包内相对路径决定（`src/net/http.heng` → `net.http`）。`import std.io;` 引入，`io.println` 使用；`import std.io as sio;` 别名；`pub use net.http;` 重导出（`pub use` 为 `pub` + `import` 的组合语法，解析器按此处理）。
- 可见性：私有（模块内）、`pub(crate)`（包内）、`pub`（公开）。struct 字段同三档。
- 预导入（prelude）：`Option/Some/None/Result/Ok/Err/Ordering/Ord/String/List/Map/Set/Shared/Span/Channel/BufWriter/Formatter/FmtError` 及标量类型名，无需 import；其余 std 显式 import。

### §10.2 包
`heng.toml`：`name/version/edition`、依赖（git/路径/vendoring）、`strict-ownership` 开关、目标配置。`heng.lock` 锁精确版本+内容哈希。可复现构建：锁文件+确定性生成；离线构建一等支持。中心注册表不在 v0.1 范围。

### §10.3 接口文件
`.hengi` 由编译器生成：公开签名、参数约定、效应、trait impl 索引、内联候选体（小函数）。接口哈希决定下游是否重编（§13）。

---

## §11 unsafe 与 FFI

### §11.1 unsafe 块
`unsafe { ... }` 内允许：裸指针 `*T` 解引用/算术/比较、调用 `unsafe fn` 与 extern 函数、`get_unchecked`、手动分配释放（`mem.alloc/free`）、`repr(C)` 字段直访。unsafe 块外出现上述操作 E0701。unsafe 面积由 `heng lint` 统计。

### §11.2 unsafe fn
签名标 `unsafe fn`；调用点须在 unsafe 块内；必须带含 `# Safety` 小节的文档注释（lint 强制，缺失 W0702 且 CI 可升错误）。

### §11.3 C FFI
- 调用 C：`extern "C" { fn puts(s: *u8) -> i32; }`，调用点 unsafe。`#[link("z")]` 声明链接库。`repr(C)` 布局与 C 一致；`CString`/`CStr` 跨界字符串显式转换。
- 被 C 调用：`pub extern "C" fn f(...)` + `--emit-header` 生成头文件；panic 不得跨 FFI 展开（边界捕获转错误码/中止，规范强制）；回调闭包跨界须为无捕获 `fn` 指针或不透明句柄+蹦床。
- 所有权约定：Heng 值传 C 默认借用（调用期间有效）；C 长期持有须转不透明句柄（内部计数，C 侧调 `heng_release`）；C 内存进 Heng 用 `CBox<T>`（自定义删除器）；extern 声明可标 `#[owned]`/`#[borrowed]`，bindgen 默认 borrowed 并 lint 提醒核对。
- 裸指针 `*T` 仅出现在 unsafe/extern 上下文类型中；safe 代码中声明 `*T` 字段/变量 E0703（`CBox` 除外）。

---

## §12 运行时行为、panic 与标准库

### §12.1 程序入口
`fn main()` 或 `fn main() -> Result<(), E>`（`E: Display`，Err 时打印并以退出码 1 结束）或 `fn main(args: List<String>) ...`。退出码：正常 0；panic 未捕获 101；`std.process.exit(code)` 显式。

### §12.2 panic / trap 清单（冻结）
以下情形 panic（展开析构与 defer；`panic = abort` 配置时直接中止）：
1. 整数溢出（加减乘、取负最小值）、除零、移位量越界；
2. 索引/切片越界；
3. `unwrap()`/`expect()` 于 `None`/`Err`；
4. 显式 `panic(msg)`、`assert(cond)` 失败、`unreachable()`；
5. 分配失败（OOM）：默认 panic，可配置为 abort；
6. 栈溢出：guard page 触发，中止（不可展开），诊断输出。
safe 代码无未定义行为：上表之外不存在 trap；`Shared` 环泄漏、死锁、活锁为逻辑问题，非 UB，规范不保证检出（lint 提示）。

### §12.3 标准库分层与核心 API 签名（冻结面）
分层：`core`（无分配无 OS）/`alloc`（需堆）/`std`（完整 OS）/`extra`（独立节奏）。以下为 v0.1 冻结的核心签名（效应标注从略处按 §8 补齐，实现必须一致）：

```heng
// core
enum Option<T> { Some(T), None }
enum Result<T, E> { Ok(T), Err(E) }
enum Ordering { Less, Equal, Greater }
trait Iterator { type Item; fn next(mut self) -> Option<Self.Item>; }
trait Ord { fn cmp(self, other: Self) -> Ordering; }  // 标量/String 由 std 提供 impl
trait Display { fn fmt(self, mut f: Formatter) -> Result<(), FmtError>; }
trait Error: Display { fn source(self) -> Option<dyn Error>; }
fn panic(msg: String) -> ! !panic
fn assert(cond: bool) !panic
impl<T> Option<T> { fn unwrap(take self) -> T !panic; fn map<U>(take self, f: fn(T) -> U) -> Option<U>; fn is_some(self) -> bool }
impl<T, E> Result<T, E> { fn unwrap(take self) -> T !panic; fn map<U>(take self, f: fn(T) -> U) -> Result<U, E> }

// alloc
struct String;  impl String { fn new() -> String !alloc; fn len(self) -> usize; fn push_str(mut self, s: String) !alloc; fn chars(self) -> Chars; fn copy(self) -> String !alloc; fn is_empty(self) -> bool; fn parse_f64(self) -> Option<f64>; fn from_char(c: char) -> String !alloc; fn push_char(mut self, c: char) !alloc }
struct List<T>; impl<T> List<T> { fn new() -> List<T> !alloc; fn len(self) -> usize; fn push(mut self, take v: T) !alloc; fn get(self, i: usize) -> Option<T>; fn span(self) -> Span<T>; fn sort(mut self) }  // 仅 T: Ord 时可用（约束写在 impl<T: Ord> 块）
struct Map<K, V>; impl<K: Hash + Eq, V> Map<K, V> { fn new() -> Map<K, V> !alloc; fn get(self, k: K) -> Option<V>; fn insert(mut self, take k: K, take v: V) -> Option<V> !alloc; fn contains(self, k: K) -> bool }
struct Shared<T>; impl<T> Shared<T> { fn new(take v: T) -> Shared<T> !alloc; fn downgrade(self) -> Weak<T>; fn get(self) -> T }  // get 克隆所指值（T: Clone）
struct Span<T>; impl<T> Span<T> { fn len(self) -> usize; fn get(self, i: usize) -> Option<T> }

// std.io / std.fs / std.task / std.chan / std.sync / std.time / std.process
mod io { fn print(msg: String) !io; fn println(msg: String) !io; fn eprintln(msg: String) !io; struct Error; struct BufWriter; impl BufWriter { fn new(take f: fs.File) -> BufWriter !alloc; fn write_line(mut self, s: String) -> Result<(), Error> !io; fn flush(mut self) -> Result<(), Error> !io } }
mod fs { struct File; impl File { fn open(path: String) -> Result<File, io.Error> !io !alloc; fn create(path: String) -> Result<File, io.Error> !io !alloc; fn read_to_string(mut self) -> Result<String, io.Error> !io !alloc; fn write(mut self, data: Bytes) -> Result<usize, io.Error> !io; fn sync(mut self) -> Result<(), io.Error> !io; fn close(take self) -> Result<(), io.Error> !io }
         fn read_to_string(path: String) -> Result<String, io.Error> !io !alloc; fn write_string(path: String, data: String) -> Result<(), io.Error> !io }
mod task { fn spawn<T: Send>(take f: fn() -> T) -> JoinHandle<T> !alloc; fn scope<T>(f: fn(Scope) -> T) -> T !alloc }
mod chan { struct Sender<T>; struct Receiver<T>; fn bounded<T>(cap: usize) -> (Sender<T>, Receiver<T>) !alloc }
mod sync { /* 全面见 §9.3：Mutex.new/with_lock/lock 守卫、RwLock.new/with_read/with_write/read/write 守卫、AtomicI64/U64/Bool（seq_cst，无 Ordering 参数） */ }
mod time { struct Instant; struct Duration; fn now() -> Instant !time; fn sleep(d: Duration) !time }
       impl Instant { fn elapsed(self) -> Duration !time }
       impl Duration { fn nanos/micros/millis/secs(n: u64) -> Duration; fn as_nanos/as_micros/as_millis/as_secs(self) -> u64 }  // 构造器饱和截断
mod process { struct Output { status: i64, out: String, err: String }
              fn args() -> List<String> !alloc; fn exit(code: i64) -> !; fn run(cmd: String, args: List<String>) -> Result<Output, io.Error> !io !alloc }
```
注：上表 `mod` 为文档分组简写，非语言语法（模块即文件，§10.1）。`char` 方法：`is_digit/is_alphabetic/to_digit`（core；`to_digit()` 无 radix、返回 `i64`、非数字 panic）；`Iterator.collect() -> List<Item>`（alloc；impl 内 `type Item = T;` 绑定）。`Channel.bounded<T>(cap)` 为 `std.chan` 的预导入别名形式（`Channel` 为模块别名），与 `chan.bounded` 等价。实现状态逐签名审计见 [STD-AUDIT.md](STD-AUDIT.md)：Map/Set v0.1 为插入序线性 Eq 扫描（Eq/Debug 顺序敏感、Hash 不强制）；`List/Map/Set.new()` 元素类型须期望标注；`Chars.len` 为剩余字节数；`process.run` Windows 未实现返回 io.Error。

### §12.4 诊断格式
人类格式三要素：是什么（错误码+一句话）、为什么（ span 标注+说明）、怎么改（一键修复片段）。示例：
```
error[E0501]: f 已交出所有权，不能再使用
  --> src/main.heng:12:5
   | archive(f);
   |         - f 在此处交出（take 参数）
   | f.read();
   | ^^^^^^^^ 此处再用 f；File 不可克隆，无法自动修复
  修复建议: 在 archive(f) 前完成读取，或把 archive 改为借用参数 fn archive(f: File)
```
机器可读 `--diagnostics=json`，每条诊断一个 JSON 对象（JSON Lines）：
```json
{"code":"E0501","severity":"error","message":"f 已交出所有权，不能再使用",
 "span":{"file":"src/main.heng","start":{"line":12,"col":5},"end":{"line":12,"col":13}},
 "labels":[{"span":{},"text":"f 在此处交出（take 参数）"}],
 "fixes":[{"title":"改为借用参数","edits":[{"span":{},"replacement":"fn archive(f: File)"}]}],
 "autofix":null}
```
自动化解报告 `--report-autofix` 同格式，`severity:"autofix"`，`autofix:{"kind":"clone|box|shared|snapshot|borrow-shrink|lock-wrap","tier":1,"reason":"..."}`。错误码段：E01xx 词法、E02xx 类型、E03xx 语义/语法结构、E04xx 所有权结构、E05xx 自动化解档③、E06xx 效应、E07xx unsafe/FFI、E09xx 子集外（S0）；W02xx/W05xx/W07xx 为对应警告。通用码：E0200 类型不匹配、E0300 语法结构错误。无生命周期类错误码。

---

## §13 编译速度目标与度量

### §13.1 目标（目标值，非实测）
| 指标 | 目标 |
|---|---|
| `heng check` 吞吐（单核） | ≥ 300k 行/秒 |
| 开发模式冷编译至可运行二进制（单核） | ≥ 100k 行/秒 |
| 增量重编译（改一函数体，~50k 行项目） | < 200 ms |
| 改公开签名 | 只重编直接依赖模块 |
| 并行编译 | 模块级近线性至 8 核 |
| 发布模式冷编译至优化二进制 | ≥ 20k 行/秒 |
| hello world 体积（静态 strip，Linux x86-64） | < 200 KB |

### §13.2 度量方法（冻结口径）
- 基准语料：编译器自身源码（stage1 后）+ 合成语料（生成器入仓库，含泛型/trait/自动化解密度参数）。
- 冷编译：空缓存、单核（`taskset` 固定）、中位数 5 次；行数计非空非注释行。
- 增量：预热缓存后改一函数体（接口不变）至二进制可运行，p95。
- 每次发布记录机器规格（CPU/内存/存储/OS/C 编译器版本）；未达目标如实报告，不调口径。
- 架构保证：少遍流水线、借用分析函数局部、泛型擦除默认、模块哈希增量、双后端（DECISIONS D-C）。

### §13.3 特化上限
选择性特化每泛型函数每模块至多 8 份（`#[specialize]` 显式标注不受限但入报告）；超限回退擦除版并 lint 提示。

---

## §14 一致性
实现声称符合 SPEC v0.1 须：通过 conformance 全集（M3 起）、自动化解场景表 §7.2 逐行三件套（通过+报告快照+严格报错）、双后端 conformance 双跑结果一致。规范变更走 edition 与迁移工具（DECISIONS §7）。
