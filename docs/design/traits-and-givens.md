# trait / `given` / trait object

> **Status**：Implemented
> **范围**：trait 身份、conformance 与 witness、`given` 的分工、trait object、`Any` 的两个位
> **用法**见 [`../guide/document.md`](../guide/document.md)「Traits and `given` Blocks / Trait
> Objects / Extension Methods / Object Safety」；**本文只记为什么**。
> **共同前提**（身份是声明的 `DefId`）见 [`README.md`](README.md)。

## 摘要

trait 的身份是**声明**，含类型实参，永远不是名字。conformance 与 witness 都按身份记录。
`given` 是「把能力接到已有类型上」的机制，与 trait 声明分开。
需求与工具块成员的**可见性随 trait**（接口件随容器）：省略即继承，写了修饰符必须相等。
`Any` 在两个位置上是两件不同的东西：约束位是**无约束**，trait 位是**普通 trait 名**。

**工具块体的解析**（2026-11-29 定案，双编译器一致）：`self` 上可以调
**兄弟扩展方法**（`self.write_all`）——曾有两处 bug 已修：koralc 的查找链
在工具物化期漏掉工具声明注册表（补 `resolve_conformance_trait_tool_decl_
signature` 回退，处理序无关）；种子 mono 的陈旧快照恢复按接收者 owner 找
registry（改按方法声明 DefId 全表扫描 + 元数守卫）。钉子：
`tool_block_sibling_call_test`（工具块先于 conformer）、
`tool_block_sibling_order_pin`（conformance 先于工具块——io.koral 的
import 序地形）、`io_extension_dispatch_pin`（具体接收者直调）。
仍存的边界：**非 public 自由函数在工具块体内不可见**（`private`/
`protected` 报 Undefined variable，`public` 可见；普通 `given` 块体无此
限制）；`given[W: T] W`（属主=裸类型形参）语法不合法，跨型扩展只有工具块
一条路。

**特殊化接收者**（2026-11-29 定案）：`given` 的接收者实参可以是绑定名的
**任意模式**——复合形（`given[K: Hash, V: Any, R: Iterator[Pair[K, V]]]
LazyView[Pair[K, V], R] { to_dict … }`）或具体形（`given Box[Int] { … }`，
无绑定名即既有支持面）——与 `Box[Int]` 同等待遇，实例化按模式合一绑定
（`Pair[K, V]` ⊹ `Pair[String, Int]` 得 `K=String, V=Int`）。三条限制：
**①特殊化 given 不得实现 trait**（`given[...] X[...]: Trait` 的 conformance
形仍走恒等规则——实现 trait 的限制保持原样）；**②裸形参目标照旧拒绝**
（`given[T: Any] T`）；**③同根类型的方法名不得重名**（method-namespace
冲突代数照旧管）。恒等接收者（`given[T, R] LazyView[T, R]`）走旧注册路径
（空 owner_args=通用），行为不变。首个用例：`LazyView` 的
`to_dict`/`to_frozen_dict`（`stream_to_dict_test`）。

**与 Rust/Swift 的对照（2026-11-29 实现优化）**：同一问题在业界的两个参照。
Rust 的 `impl<K: Hash, V> Trait for Vec<(K, V)>`——impl 自型即模式，求解器
拿 `TraitRef` 合一出自型实参得 `GenericArgs`，**全系统只有一处**实参派生
（`Instance::resolve`）；实例身份恒为 `(DefId, GenericArgs)`，代码生成按
Instance **惰性取名**，MIR 从不改写调用符号。Swift 走 `extension Array
where Element == (K, V)` 的约束从句——扩展选择=扩展类型+where 过滤，特化
名把具体实参编进 mangling。据此落了两件：①**合一收点**——接收者模式→
代入表的派生只住 `unify_owner_pattern_types`（三形感知：具体/模式/旧通用；
物化实例按模板声明递归分解；绑定捕获原形），选择/注册/约束/推断各闸只准
调它，禁字面比较（曾四处字面比各坏一种）；②**L2 物化按属主实参形定元**
（模式/实例形看 owner_args，旧通用形才看 type_params 对位）。
未落的结构性方向：调用符号改携 `(DefId, 实参)`、**代码生成期惰性取名**——
可整族消灭「实例晚于调用铸造」的改名/重绑段（本次 to_dict 一里即此族）；
此为大改（动 MIR 调用形与代码生成名表），留待专门批次。

## 背景

trait 系统要回答「这个类型有没有这个能力」。回答的方式有两种：

- 按名字比（写法一样就算有）
- 按声明比（同一个声明才算有）

按名字比会在别名、限定路径、跨模块同名这三种情况下错判。所以全系统按声明比。

## 非目标

- **泛型实例化的键**（`owner_args` 等）→ [`generics-and-monomorphization.md`](generics-and-monomorphization.md)。
- **trait / `given` 的语法** → [`../guide/document.md`](../guide/document.md)。
- **weak 引用的运行时表示** → [`thin-pointer-design.md`](thin-pointer-design.md)。

trait object 支持 builtin identity comparison，但它不是新 trait requirement：
`Trait === Trait` 只比较同一 trait declaration/type arguments 的 erased handle
identity，不调用 `Eq`，不经过 boxing/upcast，也不比较 concrete payload 或
vtable。`concrete === Trait`、不同 trait 对象、TypeVar trait bound 均在 sema 拒绝。
同一 mutable object 重复转换保持 identity；plain value 每次转换得到独立
boxing identity。

## 方案

### trait 身份含类型实参

出处：`../implementation/developer-guide.md`「Language Rules That Commonly Drift」（已迁出）。

- Generic trait identity includes trait arguments. Do not compare only the base trait name on conformance, witness, vtable, or generic-bound paths.

`Add[Int]` 与 `Add[String]` 是**两个**约束。只比基名会让它们互相当作对方的实现。

### 缓存键故意不含拼写

出处：`compiler/koralc/sema/type_checker.koral` 的 `CanonicalTraitRef.cache_key`。

```koral
/// Keyed on the trait's DECLARATION identity and its type arguments and
/// nothing else. The spelling is deliberately absent: `trait_name` is for
/// diagnostics and C-mangling only, and folding it in would split one
/// declaration into several keys whenever two call sites spell it
/// differently (a source spelling vs. `def_id_spelling`, an import alias,
/// a qualified path) -- so a witness recorded under one spelling would not
/// be found under another. Identity is the DefId (rustc: `Res::Def(..,
/// DefId)`; `trait_name` is the equivalent of a `Symbol` kept for printing).
```

**键里多一个名字，永远只能「把一个声明拆成几个键」。** 同一个 trait 有三种写法（源码拼写、
import 别名、限定路径），拼写进键就等于 witness 记在一个写法下、换个写法就找不到。

### vtable 的身份、去重键与 C 名都按声明

vtable 的身份是 **(具体类型, trait 声明, trait 类型实参)**，三处必须一致：

| 处 | 键 |
|---|---|
| MIR 的 vtable 身份 / 查找 | `MIRTraitVTable.matches`（koralc）· `MIRTraitVTableKey`（Swift） |
| codegen 的请求去重、结构体去重、实例去重 | 同一身份 |
| MIR 校验器的 inventory | 同一身份 |
| 发出的 C 符号 | `<trait 拼写>_d<DefId>[_<类型实参>]_for_<具体类型 C 名>` |

**C 符号必须能区分两个同名 trait。** 只用拼写时，两个模块各声明一个 `Tag`、
又各有同名的具体类型 `Box`，会同时撞三处：去重表只留一条请求、inventory 报假的
`duplicate vtable key`、C 里 `__koral_vtable_Tag_for_Box` 被声明两次。
`_d<DefId>` 是类型名已经用的同一套消歧（`List_I_d58`）。

**方法序号也要按声明查。** vtable 里的 `methodIndex` 来自 trait 的方法序
（父 trait 在前）。按拼写查会取到另一个同名 trait 的序号——从名字反查 trait 一律
不可接受，身份要从接收者的 trait-object 类型或匹配到的 bound 取。

与共同前提一致：名字只在解析边界、显示、C 改编三处合法。

回归用例：`tests/compiler-cases/trait_same_name_cross_module_same_type_test/`、
`tests/compiler-cases/trait_same_name_bound_same_type_test/`。

### 导入别名必须也能命名 trait

`using "m" { Tag as AlphaTag }` 里的 `AlphaTag` 要能当**约束**和**trait object 类型**用。
**导入别名只进名字表、不进类型表**：给 trait 再加一条类型绑定，会让
`Result[T].Error(...)` 里的 `Error` 解析到一个合成的 trait object，`String` 传不进去。
这条只管导入别名；**泛型类型别名**（`type OrdList[T: Ord] = List[T];`）是真模板，进类型表：
元数与约束在实例化点检查，目标随绑定展开。

没改名的 `using` 同样是绑定，键是 (导入方模块, 本地拼写)——正本见
[`name-resolution.md`](name-resolution.md)「trait 的 `using` 也是绑定」。

### 单态化按声明比，不按拼写

`Bound` 的 `def_id` 在**注册进模板注册表时**解析一次，绑定发生在写这个 bound 的模块里。
此后单态化阶段问「这个类型实参满不满足这个约束」，比的是两个 `DefId`
（`trait_identity_matches`），不是两个字符串。

按拼写比的失败模式是**过宽**而不是解析失败：两个同名 trait 的拼写落在同一个声明上，
判定对任意一对都为真。缓存键同样必须带声明（`d<id>`），否则两个同名 trait 共用一个槽。
**身份不拆成拼写下传**——`DefId → 名 → DefId` 往返会铸出第二个身份。

### sema 的满足性链也是身份对身份

`Bound` 的 `def_id` 在注册时解析一次；`satisfies_bound` 往下的整条满足性链都吃
`trait_def_id`，不拆回拼写在**当前模块**重新解析——在另一个模块的上下文里，
两个同名 trait 会换人。conformance 键只比 `(target_type, trait_def_id, trait_arg_types)`：
名字即使留在结构体字段里也不参与身份。

名字只留在两个位置：

- **书写处的解析边界**：运算符的 lang item 拼写（`lang_trait_def_id("Eq")`）、
  `given X: Tag` 的 trait 名。语法不带声明，这里必须读一次名字。
- **打消息**：诊断要拼写，判定不要。

**trait object 的 trait 不必在作用域里。** `make_alpha().value()` 里 `value` 属于
`alpha.Tag`，而 root 从未 `using` 过 `Tag`。所以 `trait_name_from_type` 是 display-only，
身份要走 `trait_def_id_from_type`：拼写在使用方模块查不到，而且就算查得到，那也是
「正在检查的模块」而非「写下期望的模块」。

### lang item 按声明身份记一次

出处：`compiler/koralc/sema/compiler_context.koral`。

```koral
// Every std type the compiler gives built-in behaviour to (`Option` /
// `Result` for `and then`, `String` / `List` / `Deque` / `Dict` for
// subscripting and collection literals, `Range` for `..`, `Pair` for
// destructuring) is recorded here ONCE, by declaration identity, when the
// std module is registered. Later questions compare the identity, so a user
// type with the same spelling is a different type and never inherits the
// built-in behaviour.
```

`Drop` 同理：`set_std_drop_trait_def_id` 在**首次识别时**解析一次声明身份，
之后所有「这是不是 Drop 协议？」都比这个身份——**用户自定义的 `trait Drop` 不得被当成 std 的**
（记录 §16.3、§22.4）。身份铸造点只有一个（`is_std_drop_trait("Drop")`），下游全比 DefId。
用户析构只住 `type mutable`：普通 `type`（含任何 enum）实现 `Drop` 一律拒绝
（`Only a 'type mutable' can implement Drop`），普通 `type` 的清理是合成的逐字段 release。

### `Any` 是两个东西

出处：`compiler/koralc/ast/nodes.koral` 的 `Bound`、`compiler/koralc/sema/type_checker.koral`。

**约束位**（`given[T: Any] One { ... }`）：`Any` 是**无约束**，不是「一种约束」。

```koral
/// Recognise a bound from its source spelling. `Any` produces no bound at all
/// -- it is the absence of a bound, not a bound.
```

`Bound` 有四种：`Trait(def_id, name, args)`、`Mutable()`（`mutable` 约束）、
`Foreign()`（`foreign` 类型种类约束，见 [`type-semantics.md`](type-semantics.md)
「`foreign` 是 FFI 边界」）与 `Sendable()`（`T sendable` 形状要求「可跨线程边界」，
满足性是 `is_sendable_type` 推导，可与 trait bound 及另两个形状约束组合，如
`T Reader and sendable`）。`Any` 与「不是 bound 的形状」
一并返回 `None`——它们以前会退化成 `"?"` 哨兵，每个消费方都要特判。

捕获检查问的就是这个 `Sendable()` bound：`sendable` 闭包只能捕获 `sendable` 值，
裸泛型参数不获免费通行证（`f[T: Any]` 捕获 `x: T` 一律拒绝，只有 `T: sendable` 或
`T: P`（`P` 是 `trait sendable`）放行）。严格形态才保得住「满足 `trait sendable`
bound ⟹ sendable」不被泛型中继或闭包捕获洗白。

**trait 位**（`trait Any { ... }` 或把它当 trait 名引用）：`Any` 是**普通 trait 名**，没有特权：

```koral
// `Any` gets no free pass here: it is an ordinary trait name and, like
// any other, is an error when nothing declares it.
```

### trait object 不设 marker

出处：`../implementation/developer-guide.md`「Language Rules That Commonly Drift」（已迁出）。

- Trait-object exact type patterns use the concrete type name directly and operate on the erased trait-object subject; they do not auto-deref to the concrete value type.
- Trait-object exact type patterns are open-world checks. In `when`, they do not make a match exhaustive; keep a default `_` arm.
- Trait objects are direct trait-name types; no `Object` marker trait is required.

**绑定是被匹配类型的具体值。** `err is io: IoError` 把 `io` 绑成 `IoError`，不是擦除后的
trait object（`guide/document.md`「Exact Type Patterns」）。同一条规则里
*the subject stays a trait object; it is not auto-dereferenced* 说的是**测试**作用在擦除后的
subject 上——判「这个擦除值的具体类型是不是 `IoError`」，不先解引用——不是说绑定物是擦除值。
两条合起来只有一解：**测试看擦除层，绑定给具体值**。

「能不能变成 trait object」由 **object safety** 把关，不由一个空 marker 把关。
精确类型模式是**开放世界**检查——它不能让 `when` 变穷尽。

### weak 是约束不是 marker

weak 能力 = `mutable` 约束 + `Weak[T]`，不设 marker trait。**正本**在
[`type-semantics.md`](type-semantics.md)「弱引用」——本文只在 bound 层面接住它：
`Weak[T]` 的形状要求（被引用类型必须 `type mutable`）写进类型参数约束（`Mutable()`），
与 trait 无关，所以这里没有它的位置。

### `given` 与 trait 声明分开

`trait` 声明能力；`given X { ... }` 把方法接到已有类型上；`given X: Trait { ... }` 声明遵循。
分开的理由：能力的**定义**与能力的**授予**是两件事——一个类型可以被第三方授予能力，
不必改它的声明。出处：记录 §6 的语法备忘（用法见手册）。

### conformance 成员的可见性随需求（接口件随容器）

需求（requirement）**没有自己的可见性槽**：`trait` 声明的档次就是它每条需求的档次
（解析器把 trait 的声明修饰符盖到每条需求上）。实现需求的成员（`given X: Trait { ... }`
里的方法）与工具块成员（`given Trait { ... }` 的实体方法——trait object 同样经它派发）
是同一接口的接口件，档次**随容器**：

- **省略修饰符**＝继承需求的档次（不是常规的 internal 缺省）。显式写出的
  `internal` 与省略同义（Koral 惯例：缺省即 `internal` 不写，修饰符只标偏离），
  同样按省略处理、继承需求档次。
- **写了修饰符**必须**相等**——偏窄（`private` 实现 `public` 需求）或偏宽
  （`public` 实现 `internal` 需求）都是**声明处**错误：

```
Cannot implement requirement '<name>' with a '<actual>' method: the requirement's access level is '<expected>'.
```

- 需求由**声明它的 trait** 定档：override 用最近声明（子 trait 自己声明的 `m` 用子 trait
  的档次）；继承需求在父 trait 自己的 `given X: Parent` 块里实现，用父 trait 的档次。
- `given X { ... }`（无 trait）的固有成员不受影响：照常按自己的注解判。

**否则直调与派发会分家。** 注册面若让手写修饰符偏离需求档次，直接调用 `x.m()` 按
实现的档次判可见性、trait object 派发却按需求的档次通——同一个方法一条路拒绝一条路
放行。实现永远只有一档（需求的档），两条路才必然一致。unsafe 的 R3（标记必须同标）
是同一条原则在另一个轴上的形状（见 [`unsafe-design.md`](unsafe-design.md) §B）。

身份细则不变：`given` 成员的 `DefId` 是成员身份，需求的 `DefId` 是需求身份
（`trait_method_def_id`），名字只在已识别容器内选成员（rustc `associated_items` 同形）。

## 替代方案

**替代方案原文未记载。** 可反推但无取舍记录：

- **按名字（拼写）比 trait**——注释说明了危害（witness 找不到），但没记录为何曾是候选。
- **`Object` marker trait**——只说「不需要」，没记录谁提过、为何否掉。
- **`Weak` marker trait**——同上，只有一行结论。
- **`Any` 作为一种约束**——曾经是（退化成 `"?"` 哨兵），已否掉；理由记在 `Bound` 的注释里
  （每个消费方都要特判），但没记录当初为何那么设计。
- **把精确类型模式的绑定当作擦除后的 subject**——否掉。那要求绑定标成 trait object 类型、
  方法走 trait 派发，写 `io: IoError` 就没有意义了；手册写的绑定物是 `IoError`。

## 风险与未决

- **object safety 的完整判据**：`../guide/document.md` 的「Object Safety」是**规则清单**，
  不是取舍记录——哪些规则是硬性的、哪些是实现权衡，未记。
- **`given` 与 trait 分开的完整论证**：只从语法形状反推，无正面论证。
- **`Eq`/`Ord`/`Hash` 用值接收者**：遗留例外的正本在
  [`std-api-design.md`](std-api-design.md)「Trait Design Guidance」，此处不复述。

## 实施

无单独的实现记录文件。trait 身份从名字键改成 DefId 键的**迁移过程**记在
[`../implementation/identity-matching-tracking.md`](../implementation/identity-matching-tracking.md)
§4–§5、§16.3、§22.4（带日期的记录，只追加不改写）。
