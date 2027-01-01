# 字典布局设计注记（S4，M1-PLAN §5 风险节纸面验证）

> 状态：S4 实现依据，S6 增补。布局写入 `seed/runtime/heng_rt.h` ABI 契约并版本化
> （`HG_DICT_ABI_VERSION = 2`，S6 末尾追加 `trace` 槽）；stage1 必须同步。特化（S0 外）不改变语义，
> 只允许绕过本布局。

## 1. 纸面验证场景

### 1.1 examples/03-generics

```heng
impl Ord for Score { fn cmp(self, other: Self) -> Ordering { ... } }
fn max<T: Ord>(a: T, b: T) -> T { if a.cmp(b) == Ordering.Less { b } else { a } }
fn sort_in_place<T: Ord>(mut xs: List<T>) { xs.sort(); }
max(Score{3}, Score{7});  var xs = [3,1,2];  sort_in_place(xs);
```

擦除后（C 形态示意）：

```c
void *hg_max(const HgDict *dict_T_Ord, void *a, void *b);   // a/b 为 Box
void hg_sort_in_place(const HgDict *dict_T_Ord, HgList *xs); // xs 元素为 Box
// 调用点：
//   hg_max(&hg_dict_Score_Ord, hg_box_new(&hg_dict_Score, &score3), ...)
//   临时 List<Box> 转换 -> hg_sort_in_place(&hg_dict_i64_Ord, &tmp) -> 写回 xs
```

验证点：`max` 只编译一份；`a.cmp(b)` 经 `dict_T_Ord->methods[0]` 跳板
（thunk）解箱后调用 `hg_Score_cmp`；返回 `b` 是 Box 所有权转移（retain，
不深拷贝）；`sort_in_place` 的 `mut List<T>` 与具体 `List<i64>` 元素表示
不同（Box vs i64），调用点做转换+写回，排序本身在 Box 列表上用
Box 自带类型字典的 `cmp` 槽完成，不需要元素类型静态已知。

### 1.2 编译器符号表场景（stage1 自举需求）

```heng
struct Symbol { name: String, ty: Shared<Type>, span: Span2 }
fn lookup<T>(table: Map<String, T>, key: String) -> Option<T>
fn intern<T: Hash + Eq>(pool: mut List<T>, take v: T) -> usize  // 去重驻留
let diags: List<dyn Diagnostic> = [TypeError{...}, BorrowError{...}];
for d in diags { io.eprintln(d.render()); }  // dyn 分发，drop 各自 deinit
```

验证点：多约束 `T: Hash + Eq` 传两份字典（每约束一份，顺序=声明顺序）；
`Option<T>` 擦除为 `Option<Box>`（tag + void*），与 `Option<Symbol>`
在调用点互转；`dyn Diagnostic` 是胖指针（Box + trait 字典），存
`List<dyn Diagnostic>` 时元素即胖指针值，drop 经字典 `drop` 槽走具体
类型的 deinit+字段析构；符号表值含 `Shared` 字段，Box 的 clone/drop
槽必须递归处理字段（retain Shared / release），不能只 memcpy。

## 2. 表示（冻结）

| 表面类型 | C 表示 | 所有权 |
|---|---|---|
| 类型参数 `T`（任意位置的裸 `T`） | `void *`（Box 指针） | 拥有；clone=retain，drop=release |
| `List<T>`/`Option<T>`/`Result<T,E>` 等容器内 `T` | 元素/payload 为 Box | 同上，容器 clone/drop 回调走 Box retain/release |
| 泛型 struct/enum 的字段 `T` | 字段为 Box（具体实例化亦然，如 `Pair<i64>.first`） | 同上；字段访问按目标类型解箱克隆 |
| `dyn Trait` | `HgDyn { void *data; const HgDict *dict; }`，data 为 Box | 拥有；drop 经 dict；表面非 Clone（内部借→拥提升深克隆 Box 内容，见 §5 偏差） |
| 具体类型 | 既有表示不变（标量/String COW/List COW/struct 值） | 既有清理栈语义不变 |

Box 为引用计数堆块（与 COW 容器同一哲学）：

```c
typedef struct { size_t rc; const HgDict *dict; char data[]; } HgBox; // 运行时内部
```

选引用计数而非裸堆拷贝的理由：擦除代码里 clone/drop `T` 不需要字典
参数在手（清理栈、COW 容器回调、match 绑定都只拿到值）；`mut T`
原地修改走 COW unique-ify（rc>1 先深拷贝），与 String/List 值语义一致；
代价是每次 Box clone/drop 一次非原子计数增减（单任务内；跨任务
`SyncShared` 另行处理，S7）。

## 3. 字典布局（冻结 v1）

```c
typedef struct HgDict {
    size_t size;                              // 具体值字节数
    void (*clone)(void *v);                   // 原地克隆（retain 嵌套拥有字段）
    void (*drop)(void *v);                    // 原地析构（deinit + 字段 drop；不释放 v 本身）
    int  (*cmp)(const void *a, const void *b);   // -1/0/1；无 Ord 时 NULL
    bool (*eq)(const void *a, const void *b);    // 无 Eq 时 NULL
    uint64_t (*hash)(const void *v);             // 无 Hash 时 NULL
    HgString (*display)(const void *v);          // 拥有型字符串；无 Display 时 NULL
    const void *const *methods;               // trait 方法跳板表（声明顺序）；类型字典为 NULL
    size_t method_count;
    const char *type_name;
    const char *trait_name;                   // 类型字典为 NULL
} HgDict;
```

两类字典：

- **类型字典** `hg_dict_<Type>`：每具体类型一份，`methods=NULL`。
  Box 创建时绑定它；Box 的 clone/drop/eq/hash/cmp/display 全经它。
  核心 trait（Ord/Eq/Hash/Display）的实现直接填入对应槽：标量/String
  由运行时语义生成，struct/enum 由字段递归生成（Eq/Debug 自动、
  Hash/Ord 须 derive 或显式 impl，SPEC §5.7），显式 `impl Ord for T`
  的 `cmp` 填入 `cmp` 槽。
- **trait 字典** `hg_dict_<Type>_<Trait>`：每 (具体类型, trait) 一份，
  核心槽与类型字典相同（共享同一组函数），`methods` 指向该 trait 的
  方法跳板表，顺序为 trait 声明中方法顺序（关联类型不占槽）。
  泛型函数每 (类型参数, 约束) 传一份 trait 字典参数，位于普通参数
  之前，顺序为类型参数声明顺序、约束声明顺序；`dyn Trait` 值携带
  trait 字典。无约束类型参数不传字典（Box 自带类型字典足够 clone/drop）。

方法跳板（thunk）签名擦除规则：`self` 与 `Self`/`T` 型参数、返回值
为 Box（`mut self` 为 `void **`，指向调用方的 Box 槽，跳板内 COW
unique-ify 后解箱传指针）；具体类型参数/返回值保持具体表示；
`dyn Trait` 参数/返回值保持 `HgDyn`。跳板由代码生成器按
(类型, trait, 方法) 生成，解箱→调用具体 impl→装箱。

## 4. 转换点（具体 ↔ 擦除）

转换只发生在表示不同的边界，编译器插入、用户不可见：

- 具体 → `T`：`hg_box_new(类型字典, &v)` 深拷贝入 Box（源值随后按
  原所有权处置：借用参数克隆入箱、take 参数转移后释放源壳）。
- `T` → 具体：解箱克隆 `clone(*(Concrete*)hg_box_data(box))`，
  Box 本身按所有权释放/retain。
- `List<具体>` ↔ `List<T>`、`Option/Result` payload、泛型 struct
  字段：逐元素/逐字段递归转换；`mut` 参数转换后写回调用方 place。
- 具体 → `dyn Trait`：`hg_dyn_new(trait 字典, &v)`（装箱+字典）。
- `T` → `T`、`dyn` → 同 trait `dyn`：retain，不深拷贝。

## 5. 已知偏差（S4 接受，S5/S6 所有权分析收口）

- `dyn` 表面非 Clone，但借用→拥有的内部提升（gen_owned）对 dyn 做
  Box 内容深克隆以保内存安全；用户 `.copy()` 仍报错/不支持。
- 闭包不归 S4（M1-PLAN §3 S4 只含泛型/trait/dyn；闭包捕获推断与
  自动化解 A5 在 S5），保持 E0901。
- 关联类型（`T.Item`）的方法分发、trait 默认方法的擦除分发、
  `impl<T> Trait for Pair<T>` 型泛型 impl 的字典生成：S4 只做具体
  impl 与核心 trait；命中时报 E0901，不静默误编。

## S6 增补：trace 槽、闭包 ABI、递归装箱存储

- `HgDict.trace`（ABI v2 末尾追加）：枚举值内强 Shared 边，供环收集
  （试探删除/可达性）使用；Weak 不算强边。含 Shared 的具体类型由
  codegen 生成 `hg_trace_<repr>` 并写入字典；Box 经字典 trace 转发，
  dyn 经胖指针字典 trace，闭包经 env trace。
- 闭包统一装箱 ABI：每个闭包函数 C 签名为
  `void *fn(void *env, void *arg0, ...)`，参数与返回值均为 Box
  （`()` 为 NULL）；borrow/mut/take 约定由调用方与被调用方转换处理
  （mut 参数 Box 写回），闭包值可跨泛型/dyn/task 边界无需 adaptor。
  闭包值 clone 为 retain 同一闭包对象/env；clone 捕获在每次调用时
  从 env 克隆到本地，shared-cell 捕获共享同一单元。
- 递归装箱存储类型写作内部 `Boxed<Surface>`（C 类型 `void *`）：
  直接递归 enum 变体、经 Option/Result/tuple 自引用 struct 字段自动
  堆装箱；构造 move-in、字段访问/模式绑定解箱克隆、clone 深克隆
  pointee、drop 经运行时队列迭代释放（深链不递归爆栈）。
- Shared/SyncShared 同盒：同一运行时 box 支持 Shared、SyncShared、
  Weak；SyncShared 为原子计数 + 数据 mutex，A8 升级原地 flip sync
  标志保持身份。Weak 指向同一 box，strong 归零 drop data，weak
  归零才 free box，upgrade 返回 None 而非悬垂。
