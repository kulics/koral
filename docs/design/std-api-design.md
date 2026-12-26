# 标准库 API 设计约定

> **Status**：Implemented
> **范围**：`std` 的接收者形态、消耗语义、命名契约、trait 设计约定
> **用法**见 [`../guide/document.md`](../guide/document.md) 与 [`../api/std/`](../api/std/)；
> **本文只记为什么这样设计 API**。
> **`type` / `type mutable` 的语义**见 [`type-semantics.md`](type-semantics.md)。

## 摘要

`std` 的方法只有一种接收者形态：`self`。它是不可变还是可变接收者，**完全由类型声明决定**——
没有 `*self`、没有 auto-ref、没有 auto-deref。方法消耗不消耗接收者，是**公开契约**的一部分，
由方法名与签名表达，不由实现便利决定。

## 背景

设计标准库时每天要回答：这个方法该不该消耗 `self`？该返回新值还是就地改？
这些问题的答案如果跟着实现走，同一类类型会做出互相矛盾的 API。

所以把答案定成规则，让 API 由**类型语义**和**调用点的 ownership** 驱动。

## 非目标

- **`type` / `type mutable` 的语义本身** → [`type-semantics.md`](type-semantics.md)。
- **每个 API 的签名** → [`../api/std/`](../api/std/)（生成物）。
- **具体容器的实现** → `std/` 源码。

## 方案

原文出处：`../implementation/developer-guide.md`「Standard Library Receiver Design」（已迁出）。
When designing standard-library APIs, `self` is the only receiver form. Whether `self` acts as an immutable or mutable receiver depends entirely on the type declaration:

- For `type` (immutable types), `self` is an immutable receiver. Fields are all immutable and there is no shared-object identity.
- For `type mutable` (mutable types), `self` is a mutable receiver on the shared object. Fields can be mutated in place if declared `mutable`.

There is no `*self` or `*mutable self`. There is no auto-ref or auto-deref. The type declaration determines the receiver behavior.

> 📎 **接收者形态这一条在 `../guide/document.md` / `document-zh.md` 的「Method Receiver Forms」
> 与 `../guide/grammar.bnf` 的 `<method-first-param>` 注记里各有一处同义表述。改要四处同批改。**

Primary rule:

- On `type`, `self` is naturally suited for observation, derivation, and transformation that returns new values, since the receiver is immutable and there is no shared-object aliasing concern.
- On `type mutable`, `self` provides shared access to the mutable object. Methods that modify in place (such as `push` on `List`) and methods that observe (such as `count` on `List`) both use `self`; the difference is in what the method body does, not the receiver form.
- On either kind, `self` may semantically consume the receiver when the method is a terminal extraction, ownership conversion, or linear builder step.

### Default Receiver Choices

Use `self` on `type` when the call should leave the original value logically usable by the caller. Since `type` is immutable, all methods naturally preserve the caller's value.

Common cases on `type`:

- predicates such as `is_empty`, `contains`, `starts_with`
- accessors and getters such as `count`, `name`, `pattern`
- formatting and display such as `to_string`, `message`
- pure derived values such as `dir_name`, `base_name`, `components`
- view-producing methods that do not consume the source
- transformation methods that return new values, such as `trim`, `normalize`, `to_ascii_uppercase`

Use `self` on `type mutable` for both mutation and observation.

Common mutation cases on `type mutable`:

- container updates such as `push`, `insert`, `remove`, `clear`
- stateful cursor updates
- mutation APIs returning removed values, such as `pop` or `remove_at`

Common observation cases on `type mutable`:

- accessors and getters such as `count`, `peek`, `is_empty`
- predicates and display methods

Use `self` on either kind of type when consuming the receiver is part of the API contract.

Common consumption cases:

- terminal extraction such as `unwrap`, `expect`
- transforming combinators on ownership-carrying enums such as `Option.map` and `Result.map`
- linear builders such as `Task.with_name(...).with_stack_size(...).spawn()`
- explicit ownership-conversion methods with `into_*` naming

Lazy pipeline adapters and terminals are NOT in this list. A `LazyView` is a
value describing a pipeline; every terminal builds a fresh cursor, walks it and
drops it, so `count`, `to_list` and `is_empty` on one all leave it usable.
Consume the receiver only for a one-shot cursor (`Iterator.next`), which is the
one thing in the iteration API that genuinely advances state.

Builder-style APIs need one extra distinction:

- keep `self` when the builder is intentionally modeled as a linear fluent pipeline whose chained calls conceptually move from one configuration stage to the next
- on `type mutable`, builders naturally support chaining via the shared handle, so methods that configure and return the same handle are idiomatic
- on `type`, a builder that needs repeated configuration should use a consuming `self` pipeline if the chaining behavior is part of the public contract

Configuration verbs follow the receiver's semantic category:

- immutable configuration values and fluent builders use `with_*` when the
  operation returns a replacement/configured value (`HttpClientConfig`, `Task`,
  `Command`, `UrlBuilder`);
- already-live resources and mutable domain objects use `set_*` when the call
  immediately changes observable state (`TcpSocket.set_read_timeout`,
  `HttpRequest.set_header`);
- additive/list/DSL builder operations keep action verbs (`arg`, `args`,
  `add`, `remove`, `clear`); cardinality configuration on already-typed config
  values uses `with_required` / `with_repeatable`.

`with_*` therefore signals configuration, not mutability by itself. It may
mutate a linear builder handle or return an immutable replacement value.

### Returned New Values Do Not Consume the Receiver

Returning a new value is not, by itself, a reason to consume the receiver.

On `type`, all methods naturally leave the original value usable because `type` is immutable. Transformation methods such as path manipulation, string trimming, and structural projections return new values while the original remains unchanged.

On `type mutable`, methods that return new values while preserving the shared object (such as `pop` returning a removed element) also do not consume the receiver.

Consume the receiver only when the API is intentionally framed as consuming or forwarding ownership, such as `into_*` methods or terminal combinators.

### Small Pure Value Types

For compact immutable value types, receiver design may prioritize value-style ergonomics over strict borrow minimality.

Examples include:

- `Duration`
- `Date`
- `ClockTime`
- `MonoTime`
- sometimes `DateTime` when treated as a compact timestamp value rather than a heavy handle
- compact address or identifier values such as `Ipv4Addr`, `Ipv6Addr`, `IpAddr`, and `SocketAddr`

For such types, it is acceptable to keep observation and pure derivation methods on `self` when all of the following are true:

- the type is cheap to copy relative to the surrounding API
- the methods conceptually behave like arithmetic or scalar queries
- the family already uses value receivers consistently
- borrowing would add signature noise without unlocking important mutation or aliasing guarantees

Do not apply this exception to heap-owning value types such as `String`, `Path`, containers, or other APIs where shared-object semantics materially improve reuse expectations for callers.

This exception can also cover "sum-of-small-values" enums and tiny wrappers whose payloads are still plain value data rather than handles or heap ownership. Network address values and regex flag bitmasks fit this category; JSON values, strings, paths, and collections generally do not.

### Handle Types and Interior Mutation

Some standard-library types are handles around shared mutable state, for example buffered readers, files, sockets, processes, or timers backed by OS resources. These are `type mutable` types.

For such handle types, `self` provides shared access to the handle, and methods that change underlying state (such as advancing a file cursor or buffering new data) model shared handle mutation, not direct value mutation of the outer type.

This pattern is inherent to `type mutable`. Do not generalize interior-mutation reasoning to `type` types such as containers, strings, or path values, which must remain semantically immutable.

Two follow-on rules for handle types:

- **A type implementing `Reader`, `Writer`, `Seeker`, `Iterator`, or `RandomSource`
  must be declared `type mutable`** (or be an explicitly one-shot consuming type).
  Those trait methods change shared underlying state — a file cursor, a socket
  stream, a cursor position, a PRNG's progression. Putting them on a `type` claims
  the sharing is unobservable while every call is observable through it. The traits
  themselves carry no mutability constraint, so nothing stops the mistake at
  compile time; this rule is what stops it.
- **A method taking a parameter of its own `type mutable` type must tolerate that
  parameter being `self`.** After the mutability migration a parameter is a shared
  handle, not an independent copy, so `self.insert_list_at(i, self)` is legal and
  the body must not assume `other` is disjoint from `self`. Snapshot what you need
  before mutating, or state in a comment why the aliasing is harmless (appends
  read strictly behind the write cursor).

### Borrowed Methods Implemented via Iteration

Do not let an iterator implementation detail force a method to appear consuming.

If a method is semantically observational or purely derived, its public API should reflect that, even when the easiest implementation strategy is to iterate.

Prefer the following order:

1. Implement the method directly with traversal over storage or fields.
2. If the type can cheaply create an iterator snapshot without semantically consuming the value, construct that iterator internally and keep the method observational.
3. Only expose a consuming method when iteration truly consumes unique state as part of the API contract.

This distinction matters because many iterators are consuming in the iterator sense while their source container is not consuming in the API sense. On `type mutable` containers, creating an iterator passes the shared handle and does not consume the container.

Examples:

- a `List` or `String` method may remain observational even if it creates an owned iterator object internally, because the iterator only snapshots shared storage plus cursor state
- a stream, generator, or one-shot parser should not expose observation methods that secretly consume its progression state

### Cursors Are Consuming, Pipelines Are Not

Iteration splits into two roles, and the split is the whole rule.

`Iterator` is a **cursor**: one-shot, only `next(self)`. It advances the
cursor's own position and may exhaust the iteration. There is nothing else on
it — no `count`, no `is_empty`, no adapter — so no call can quietly spend the
cursor while pretending to ask a question. A one-shot source (a generator, a
socket, a parser whose progression lives in the value) is a cursor and stays
one; it has no `lazy()`.

`Iterable` is something that can hand out a **fresh cursor on every call**.
Creating an iterator is an observation of the source, not a change to it.

Lazy pipelines enter through `lazy()` and stay on `LazyView`. A `LazyView[T, R]`
holds a cursor FACTORY — `make () -> R` — not a source: two type parameters no
matter how long the chain gets, and no per-stage view type to declare. Nothing
in it mutates, so it is repeatable and safe to share. Adapters return another
`LazyView` wrapping the factory they already had (so chains never nest), and
every terminal builds a cursor, walks it and drops it. That makes the whole
pipeline surface observational: `count`, `to_list`, `is_empty`, `fold` and
friends all leave the pipeline and the source untouched.

Reaching for a factory rather than a source is deliberate. Holding the source
directly would drag a third type parameter (the source's own type) into every
signature, and it would need a per-stage view type just to describe "this
configuration applied to that source". The factory erases both. The cost is one
closure allocation per adapter when the chain is built and one indirect call
per terminal when the cursor is made — never per element: the cursor that comes
out is an ordinary monomorphized `Iterator`, and `next` on it is a direct call.
An existential cursor (`any Iterator`) would buy the last type parameter at the
price of an indirect call per element, which is not a trade this library makes
on the default path; that belongs behind an explicit `any_iter()` escape hatch.

This also settles where the names live. Nothing lazy is spelled on a container:
`dict.take(key)`, `string.find(pat)`, `list.first()` and `d.count()` keep the
container's own meaning. Names like `map`, `filter`, `flat_map`, `to_list` and
`collect` on a container are kept free for a future eager API — do not spend
them on a lazy combinator.

A stream, generator, or one-shot parser must not expose observation methods
that secretly consume its progression state.

For `type mutable` containers, `iterator(self)` naturally models this: the call passes the shared handle to the container, creates an iterator that snapshots the container's storage and cursor state, and the container itself remains reusable. The `type mutable` declaration ensures the container has shared-object identity, and the iterator is an independent cursor over that shared storage.

For `type` values (such as range-like values), `iterator(self)` is equally appropriate since `type` is inherently non-consuming.

Typical `Iterable` cases where the source remains reusable:

- containers such as `List`, `Set`, `Dict`, `Deque`, `Queue`, `Stack`, and `PriorityQueue` (all `type mutable`)
- range-like values where the range is a reusable description and the iterator carries the advancing cursor (typically `type`)

One-shot sources such as generators, streams, or parsers whose progression
state lives in the source value itself are NOT `Iterable`: they cannot hand out
a fresh cursor, so they are plain cursors and get no `lazy()`.

A producer that names a WALK rather than a position returns a named `Iterable`
view, not a cursor: `string.split` / `lines` / `bytes` / `runes` /
`split_ascii_whitespace`, `dict.keys` / `values`, and `regex.find_all` /
`captures_all` / `split` hand back `StringSplitView`, `DictKeysView`,
`RegexFindView` and friends. The view holds the source and the walk's parameters,
hands out a fresh cursor per `iterator()`, and is never spent; `lazy()` stays
the one door into pipelines, so a view carries no lazy names of its own.
One-shot producers keep cursors: `read_dir` / `walk_dir` advance an OS
directory handle and are not `Iterable`.

This design also means observational methods such as set algebra should not be treated as consuming merely because they happen to call `iterator()`. If the source collection is `type mutable`, the public API naturally preserves the shared handle.

### Arithmetic Traits and Arithmetic-Like APIs

Do not equate "returns a new value" or "looks like an operator" with consuming ownership.

Core arithmetic traits such as `Add`, `Sub`, `Mul`, `Div`, `Rem`, and `Neg` describe pure value algebra and should generally stay value-based. They primarily model scalar algebra over small immutable values, and redesigning them would impose broad signature churn across numeric APIs for little semantic gain.

Use this distinction:

- arithmetic traits describe pure value algebra and may remain `self` / value-parameter based
- non-trait methods that merely resemble algebra should still choose receivers by the actual source type's ownership semantics

Apply that rule to API design as follows:

- for the small pure value types listed in「Small Pure Value Types」, arithmetic-style methods and nearby derived operations may stay on `self`
- for heavier values or handle-adjacent types such as `DateTime`, follow the type's own `type` or `type mutable` semantics when the method is observational or derived
- for heap-owning containers (typically `type mutable`), set algebra operations such as `union`, `intersection`, `difference`, and `symmetric_difference` follow the container's own semantics even though they are mathematically operator-like

`since` and `until` should be classified by type semantics, not by name alone:

- on scalar-like time values (typically `type`), `since(self, other)` and `until(self, other)` are naturally value-style
- on heavier timestamp-like types, follow the type's own declaration semantics

Likewise, predicates such as `is_subset_of` and `is_superset_of` are observational set queries, not arithmetic consumption. They should follow the normal observation semantics for containers.

For non-receiver operands, stay pragmatic. Ordinary parameters do not get receiver adjustment, so the current language design naturally supports `self + value operand` as the right balance for APIs like set algebra and random generation helpers.

If implementing an observation method requires a local value copy to feed an iterator, that is acceptable when the copied value is just a cheap outer handle or immutable small value. Treat that as an implementation artifact, not as evidence that the method should be consuming.

If the implementation would require copying a large value or heap-owning structure solely to satisfy a consuming iterator API, prefer one of these instead:

- add a helper that traverses storage directly
- add a dedicated borrowed-view iterator type or borrowed-producing helper
- keep the method consuming only if the operation is genuinely consumption-oriented

The public API design should be driven by ownership semantics at the call site, not by the convenience of a specific iterator implementation.

### Trait Design Guidance

For new traits, the receiver semantics are determined by the implementing type's declaration:

- for `type` implementors, `self` provides immutable access suitable for observation traits
- for `type mutable` implementors, `self` provides shared mutable access suitable for mutation traits
- consuming traits use `self` on either kind of type when the method semantically consumes the receiver
- trait-object upcasting uses direct trait names and object safety instead of an `Object` marker trait
- weak capability is opt-in via `mutable` constraints and `Weak[T]`

Existing core traits are not fully uniform today. In particular, observation traits such as `ToString` and `Error` already follow borrow-oriented design, while `Eq`, `Ord`, and `Hash` remain value-receiver traits for historical reasons. Treat those core traits as legacy constraints unless the task is explicitly a wider trait redesign.

`Formattable` should currently be treated the same way: it remains rooted in scalar formatting and inherited widely across numeric types. Do not use its scalar-value design as evidence that unrelated derived or observational APIs should follow the same pattern.

### Naming Guidance

Receiver choice and method naming should reinforce each other:

- prefer `into_*` for consuming conversions and ownership-moving adapters
- prefer `to_*`, `as_*`, `with_*`, and predicate/getter names for observation or derivation
- avoid naming a borrowed method in a way that suggests linear consumption
- `LazyView`'s collecting terminals are `to_*` (`to_list`, `to_set`,
  `to_frozen_list`, `to_frozen_set`): a pipeline is observational and never
  spent, so `into_*` would promise a consumption that does not happen
  (`into_frozen_*` on the mutable containers stays `into_*` -- it hands the
  storage over)

**容器视图/转换族**（slice-design「来源与转换」的命名契约，2026-11-27 并入；
全库撞名扫描核验过）：

- `as_` = **零拷贝视图**（非消耗）：字节专属型说 `as_bytes`（`String`/`CString`），
  泛型位说 `as_slice`（`FrozenList[T]`）——2026-11-28 字节面税则（见
  slice-design §F）。
- `to_` = **拷贝出口**（非消耗派生，**结果必是 owner 形**）：`to_list`/
  `to_frozen_list` 既有拼写直接复用；String/ByteBuffer 的字节拷出是
  `to_list(): List[UInt8]`（拷贝返回窗口是窗不像窗、拷不像拷的误用源，
  `to_bytes` 已废）；切片族内 `to_*` 一律拷贝（`CString.to_string` 的零拷贝
  是登记在案的既有例外）。
- `into_` = **消费转移**：into_ 族先例全部清空接收者（`into_frozen_list` 的
  「O(1) 移交、self 置空」就是 `into_slice` 的同契约先例）；转移目标可为
  owner（`into_list`/`into_inner`/`into_frozen_list`）或窗（`into_slice` →
  `[]mutable T`，窗即属主）；名字报结果形（`into_bytes` 已改 `into_list`——
  bytes 专指 `[]UInt8` 窗）。
- `from_*` = **拷贝/校验进口**：进 String 走 `from_bytes` 家族三件套
  （checked/unchecked/lossy；`from_slice` 族已并入），入参一律 `[]UInt8`
  内容位；`let unsafe` 调用契约同先例。
- **工厂窗**（2026-11-28）：`make_bytes`/`make_uninitialized_bytes` 返回
  `[]mutable UInt8`（暂存常形；owner 构建走包内 `make_byte_list`）。
- **内容位 vs owner 位**（2026-11-28）：「bytes」的类型定义 = `[]UInt8`；
  输入收内容（`[]UInt8`），拷贝出口报 owner（`to_list`），看内容用视图
  （`as_bytes`），搬家用转移（`into_*`）。`push_*` 追加族同则：内容名
  `push_bytes`（StringBuilder），窗口机制名 `push_slice`/`insert_slice_at`
  （泛型 List[T]）。
- **泛型只读输入一律取窗**（2026-12-01）：泛型只读参数形取窗 `[]T`——
  `find_slice(pat: []T)`/`push_slice(other: []T)` 先例，`choose(list: []T)`/
  `sample(list: []T, k)`/`choose_weighted(list: []T, weights: []Float64 =)`
  （并行数组同生共死同形态，撞名法要求第二位带标签）、`from_utf16(units:
  []UInt16)` 全面对齐。来源三门：Frozen 表 `as_slice()` 零拷贝直通（跨线程
  唯一形态）、新产物 `into_slice()` 消费交接、保活列表 `borrow_slice` 借出。
  fs 便利函数的整缓冲 owner 形（`read_file` 等）维持登记例外。
- `borrow_` = **非持有访问**：统一裸指针 API `borrow_ptr` + `borrow_slice`
  借出，指针权限只由 `*T` / `*mutable T` 返回类型表达，裸指针调用必须进入
  `unsafe` 上下文。
  借出（闭包作用域 + 修改锁 + 逃逸检查）；借出拼写不入 `with_*`（旧
  `with_capacity` 构造器族曾与之撞意图，现已并入 `new(capacity =)`）。

**查找与裁剪族**（2026-11-29 批次定案；全库撞名扫描核验过）：

- `find` = **按内容找位置，回 `Option[Int]`**：`String.find(pat, from = 0)` 与
  `List`/`FrozenList`/`Slice`/`MutSlice` 的 `find(value, from = 0)`/`find_last`
  同规则（越域 `from` 回 `None` 不 panic）。实参形状决定返回形状——**值参找
  位置**（值已知，要的是位置），**谓词找元素**（`LazyView.find(pred)` 回
  `Option[T]`，迭代器族惯例）；两型实参不同，编译器兜底。按谓词找位置走
  `iterator().position(pred)`，不再另设谓词版。
- `trim_*` = **尽力去除、回 String**（找不到就原样）：`trim`/`trim_start`/
  `trim_end`（Unicode 空白，`Rune.is_whitespace` 集）与 `trim_ascii*`、
  `trim_prefix`/`trim_suffix` 同族；`strip_*` = **严格去除、回 `Option[String]`**
  （找不到回 `None`）：`strip_prefix`/`strip_suffix`。返回形打在名字上，
  两族拼法不可互换（改名 `trim_prefix → strip_prefix` 会撞 Option 版）。
- **宽度填充**不设方法：`pad_start`/`pad_end` 是 `String` 上的宽度域便捷入口
  （字宽计数、fill 单符、负宽 panic），与 `format` spec 的 `[fill]align][width]`
  同一把尺；数值/通用填充仍走 `format`，一族一个入口。
- `split_n(sep, n)` = **段数上限强制位**（Go `SplitN` 语义：末段为未切剩余，
  `n ≥ 1` 否则 panic；全切用 `split`）。`n` 无默认值——同 `push_list` span 的
  强制位先例，防「默认全切」暗角。

**`with` / `set_*` 的当前语义**：`with_*` 用于返回替换值或配置快照的
immutable config/fluent builder，例如 `HttpClientConfig.with_redirect_policy`、
`UrlBuilder.with_host`、`String.with_base_name`。`set_*` 只用于 live resource
或 mutable domain object 的原位状态更新，例如
`TcpSocket.set_read_timeout`、`HttpRequest.set_header`。`with` 也可作
`replace_all(pat, with =)` 这类命名参数标签；不能悬空放在动词尾
（`parse_with` 这种动词+悬空 with 已废）。`*_with_config` / `*_with_options`
则把附加 policy 作为同一动作的明确输入，不改变上面的 receiver 规则。
时间类型与其余值类型统一走 `Formattable.format(spec)`；导入侧相应使用
`parse_formatted(s, with =)`，其中 `with` 是 strftime-style 格式串参数。

**文本面三动词网格**（2026-11-29 主流对照定案）：文本面是一张
**三动词 × 式样语言**的网格，不是多套命名——

|            | 缺省文本形            | 式样语言                                      |
|------------|----------------------|----------------------------------------------|
| 渲染       | `to_string`（`ToString`） | `format(spec)`（`Formattable`） |
| 导入       | `parse(s)`（`Parseable`）  | `parse_radix(s, radix)`；`parse_formatted(s, with = spec)` |

- `to_string`/`parse` = 缺省往返文本形（互逆），名字不带式样词。
- **格式语言的渲染入口统一为 `format(spec)`**；需要显式名称区分默认
  `parse` 的导入入口使用 `parse_formatted(s, with = spec)`。
- `format` 是「带式样渲染」的通用动词，不加后缀（Python `format(x, format_spec)`
  / C# `ToString(format)` 同形；式样文法解释权归类型——Python `__format__`
  文档同语义）。
- `parse_radix` 无渲染侧对偶是**有意的**：进位制渲染已被 spec 微语言
  `b/o/x/X` 覆盖（Rust 同款：`from_str_radix` 而无 `to_string_radix`）。

主流对照里各家的不对称，本族均抚平：C# 渲染 `ToString(format)`、解析
`ParseExact(s, format, provider)` 不配对；Rust 时间侧 `datetime.format(&Rfc3339)`
与 `OffsetDateTime::parse(s, &Rfc3339)` 动词不配对；Go `Parse(layout, value)`
layout 在前（唯一倒挂）且 `layout` 是 Go 独有词；Python `strftime`/`strptime`
是 C 遗产词，与 `str`/`format` 词族断裂。参数序取值在前式样在后
（`parse_formatted(s, with = spec)`）= Python `strptime(date_string, format)` /
C# `ParseExact(s, format)` / Rust `parse_from_str(s, fmt)` 多数派。

**`Formattable` 的学派归属**（2026-11-29）：业界两派——**值侧方法+式样参数**
（C# `IFormattable.ToString(format, provider)`、Python `__format__(self, format_spec)`、
Java `java.text.Formattable.formatTo(formatter, flags, width, precision)`）与
**式样对象**（Swift `FormatStyle`、Java `DateTimeFormatter`、Rust time crate——
其 `Formattable`/`Parsable` 是式样描述对象的 trait，`datetime.format(&Rfc3339)`
传的是式样对象；语法主语与我们的同名 trait 相反：它形容式样，我们形容值）。
Koral 走值侧学派：式样是字符串不是对象，与 `to_string`/`parse` 的值侧方法
一致；时间族内部引擎两向共享（一个 pattern 管 format 与 parse，与 Swift
`FormatStyle` 的 format/parse 双口同构），用户面收成字符串参数。

**分层命名：完成件 vs 横切便利**（2026-11-29 io 批次定案）：

- **工具块方法 = trait 契约的完成件**：`read_all`/`read_exact`/`copy_all`/
  `copy_n`/`write_all` 的语义只是「把 trait 自己的契约做完」（Rust
  `read_to_end`/`read_exact`/`write_all` trait 默认方法同位）。不是契约
  完成件的便利不进工具块。
- **横切便利住自由函数**：文本编码层 `read_string`/`write_string`/
  `write_line` 是 std/io 的自由泛型函数（Go `fmt.Fprintln(w, …)` 形），
  不占 trait 的方法面。载体类型的同名固有方法（`BufWriter.write_string`/
  `write_line`、`BufReader.read_string` 等）是**优化覆盖**（Go
  `bufio.Writer.WriteString` 先例；固有×工具=固有优先）。同名撞进方法面
  即界限被模糊的信号。读写对称线：`write_string`↔`read_string`、
  `write_line`↔`read_line`（读行依赖缓冲，住 `BufReader` 不下放裸 Reader）、
  `write_rune` 不设（罕见，StringBuilder 可凑；`BufReader.read_rune` 留在
  缓冲侧）。
- **前瞻/回退住缓冲型**：`peek(n)`（Go Peek，有尺寸）与 `read_frame()`
  （Rust fill_buf，无尺寸帧）共享「下一读前有效」的借出契约；`unread_byte`/
  `unread_rune` 走**一步回信用制**（上一动消费过才可回、回一次即失效、
  bulk 读/seek/缓冲压实清信用）——`consume` 之名被转移语义占用，
  快进仍叫 `skip`/`skip_until`。
- fmt 式格式化通道（`format_to(w, …)`，Go fmt / Rust `write!` 的生态位）
  留下轮格式化电池。

### 计数域与宽度域

签名里的数分两个域，按**这个数是什么**分，不按实现方便分：

- **计数域用 `Int`**：下标、长度、计数、偏移（含 seek 位置、match 起止）、区间位置
  （`Range[Int]`、`resolve_span` 解析出的 `(start, length)`）、查找结果（`find`/`position`/`binary_search`）、字节数
  （读写传输数、`Rune.byte_count`）、match group 索引与 span、容量族（`new(capacity =)`/
  `reserve`/`make_bytes`）、迭代器位置（`enumerate` 的下标）、嵌套深度、格式宽度。
  判据：数的是「第几个 / 多少个 / 在哪里」，天然要与负值检查搭配。
- **宽度域保持 `UInt`**：哈希值与散列种子、位运算（移位量、`count_ones` 族、掩码）、
  `BitSet` 成员、字节值（`UInt8`）、FFI 与内存原语的宽度（`alloc_memory`/`copy_memory`、
  foreign 声明里的 `size_t` 形）、`AtomicUInt`，以及**值域型** API
  （`next_uint`、`JsonValue.UInt`、radix、端口、码点）。
  判据：数的是位模式、宽度或某个数值域里的值，负值无意义且不需要参与计数运算。

**为什么不统一 `UInt`**：计数域的每一次消费——与字面量比、与 `Int` 循环变量比、
传给取 `Int` 的 API——都要付一次转型，而转型掩盖的恰恰是本该显式处理的负值。
**为什么不统一 `Int`**：位模式与宽度没有负值语义，写成 `Int` 只会把「这里不可能是负的」
的不变量从类型里删掉，还让哈希/掩码代码被迫穿 `Int`。

边界行为三条：

1. **Option 型访问器是全函数**：`get(-1)`、`find(…, from = -1)` 之类，任何越域
   （负值或越上界）都归 `None`，不 panic。
2. **下标与修改类 API 越域 panic**（含负值）：`xs[-1]`、`insert_at(-1, …)`、
   `substring(-1..2)` 等与越上界同族的 `out of bounds` panic。
3. **容量/分配类负值 panic**：`List.new(capacity = -1)`、`make_bytes(-1)` 等。

### Panic / Result 边界

公开错误面按「调用者可提供的错误」与「实现不变量/契约违规」分流：

- I/O、网络、解析、解码、编码、超时、关闭/重复关闭和资源状态这类可从合法调用中发生的
  外部或状态错误，公开方法返回 `Result`，不得把可预测状态变成 process panic；
- 容器下标、取修改位、切片越域属于已有约定（负值及越上界 panic）；
- 容量、长度等构造参数为负值，属于构造契约 panic；
- 重复 finalize、重复消费 inner、已 closed 的明确状态是 `Result` API 的可返回错误；
- unreachable、Reader/Writer 违反 0 <= n <= buffer 之类类型契约、内部 invariant 破坏、
  同步锁死锁环等仍可 panic，作为实现 bug 或调用方违反已明确契约。

**FFI 边界**：内存原语与 foreign 声明保持 `UInt`（宽度域）；`std` 对外 API 用 `Int`，
在边界处先校验负值、再受检转换。宽度域的转换（`UInt(WrappingUInt(x))` 惯用法）
只出现在真正的位模式场景，不出现在计数搬运路径上。

数值转换语义（同宽符号互转受检等）见 [`numeric-families-design.md`](numeric-families-design.md)。

### constructor、associated function 与 policy 命名

公开签名统一遵守下面的构造规则：

- **`new` 只保留最小默认构造**。必要输入仍是位置参数；未来增长的容量、栈、
  超时、名称等 policy 不继续堆进 `new` 的默认参数。例如 `TaskPool.new(workers)`
  与 `TaskPool.new_with_config(workers, config)`，compression codec 的
  `new(source)` / `new_with_options(source, options)`。
- **`*_with_config` / `*_with_options` 表示同一操作附加 policy**：一个词先
  表示动作对象，`with` 后面只命名附加 policy。网络绑定/连接采用
  `bind_with_config`、`bind_tls_with_config`、`connect_with_config`。
- **`from_config` 只用于“对象的全部输入就是 config”** 的轻量 conversion，
  例如 `TlsAcceptor.from_config(config)`；它不用于还需要 address/transport/source
  等独立参数的操作。
- immutable builder/config 返回 `Self` 或 `Result[Self]` 时用 `with_*`；
  live resource 的原位 mutation 返回 `Void` / `Result[Void]` 时用 `set_*`。
- fluent DSL 的动作词（CLI 的 `flag` / `option` / `argument` / `subspec`）
  是明确例外；这些名称描述语法动作，不是属性 setter。CLI config 值的
  基数配置仍用 `with_repeatable` / `with_required`。
- listener 类型包含完整 socket 语义名：`TcpSocketListener` /
  `UnixSocketListener` / `WebSocketListener`。API 不用只剩 `Listener` 的歧义名。
- concrete type 的 associated function 通过类型静态调用，例如
  `Sha256.digest(...)`、`CliParser.from_spec(...)`、`WebSocket.connect(...)`。
  `Self.associated()` 只在 generic 或 trait extension body 内表示当前实现类型；
  trait 名本身不能作为 static receiver。

### cancellation-aware errors

每个拥有 wrapped `Error` source 的 domain error，如果底层 source chain 包含
`CancellationError`，其 kind 必须提供 `Cancelled`，并保持原 source：

- domain kind 只负责分类，不复制/拼接 cancellation message；
- `kind` 判定走 `cancellation_reason_from_error(source)`，不解析字符串；
- timeout 不能吞掉 cancellation，cancellation 优先于 `Timeout` / `Io` /
  `ConnectionClosed` / `Other`。

### timeout 双角色词法（2026-11-30）

`timeout` 一词在 API 里有两个语法角色，词形必须分开：

- **配置面**：`timeout` 作**名词**，是对象的「X 的超时时长」属性，get/set 成对
  （`read_timeout`/`set_read_timeout`、`accept_timeout`/`set_accept_timeout`）。
- **动作面**：**`try_` 动词 + `timeout =` 标签**——一次性带界尝试，时长紧跟参数
  绝不进名字（`try_recv(timeout = 50ms)`、`try_connect(addr, timeout = 5s)`、
  `try_wait(timeout = 50ms)`）。

**`try_` 的定义（2026-11-30 修订）**：`try_` 表示**该操作可能不发生**——竞争
失败、资源未就绪、或等到限，都算「未发生」，不是错误；确定性失败（通道关闭、
地址非法、被拒、负时长）才走 Error/panic。结果形状随载荷走：

- 带载荷 → `Result[Option[T]]`，`None` = 未发生（`try_recv`、`try_connect`、
  `Process.try_wait`）；
- 无载荷动作 → `Result[Bool]` / `Bool`，`false` = 未发生（`try_send`、
  `MutexCondvar.try_wait`、`try_lock`——零界的 `try_` 特例，故无需 timeout）。

**`timeout` 缺省政策**：只有当零界轮询本身常见且有意义时才给缺省值
（`try_recv(timeout: Duration = 0ms)` = Java `poll()`）；零界无意义的操作必填
（`try_wait`、`try_connect`：条件等待在零界下恒 false、拨号在零界下几乎必败，
缺省只是噪声）。必填具名写 `timeout: Duration =`，调用点照旧带标签。
带界等待的累计预算是调用方的职责（`MonoTime` 截止时刻 + 每次传余量）；
`try_wait` 返回值只回答「醒没醒」，不携带剩余时长。

对照：Rust 的 `recv_timeout`/`read_timeout` 同形后缀分不开两个角色（读者要靠
实参数目硬分）；Python/Java/C#/Swift 把时长做实参（`get(timeout=)`）——Koral 无
重载，`recv()` 与 `recv(timeout = )` 不能同名，故用 `try_` 前缀承担动作面。
Rust 的 `try_` 严格非阻塞且失败即 Err；Koral 的 `try_` 是「可能不发生」伞形
（含竞争失败与到限，Java `poll(timeout)` 语义），未发生走 `None`/`false`，
只有确定性失败才是 Error。

### 介词标签与同型双操作数（2026-11-30）

同类型的两个操作数（两个 String、两个 Path）换位是静默错，第二个一律带
**介词标签**且必填具名：`copy_dir(src, to = dst)`、`read(into = buf)`、
`write(from = buf)`、`glob_matches(name, against = pattern)`。介词紧跟它支配的
参数（`into`/`from`/`to`/`against` 全是介词），命名法「具名参数在位置参数之后」
把带标签的排到末位。收集/判定同族同标签：`glob(against = pattern)` 与
`glob_matches(name, against = pattern)` 的基准参数拼法一致。

### 程序解析同一套（2026-12-01）

`find_program(name)` 必须与 `Command.spawn` 解析出**同一个程序**：同一个
解析器、同一条搜索序，任何一侧多搜/少搜一个位置都是 bug（Windows 上
SearchPath 多搜当前目录、spawn 的首 token 搜索受
`NoDefaultCurrentDirectoryInExePath` 约制；POSIX 上含 `/` 的直连路径不查
存在与可执行——两处都是这么歪的）。裁定：

- **裸名**按平台程序搜索序找：POSIX 是 PATH；Windows 是 PATH 加
  `PATHEXT`（缺失时 `.COM;.EXE;.BAT;.CMD`），并以大小写不敏感方式匹配。
  这与 Python `shutil.which` / Go `os/exec.LookPath` 的主路径一致，不再额外
  搜应用目录、系统目录和 Windows 目录。Option 不能返回 Go 的
  `ErrDot` 旁道，因此空/相对 PATH 项产生的隐式 CWD 命中按“不找到”处理；
  显式 `./name` 仍合法，绝对 PATH 项仍可指向 CWD。
- **含分隔符的名字**是字面路径：必须真实存在、非目录、可执行（POSIX
  X_OK）；Windows 也按 `PATHEXT` 补后缀。相对路径锚定在调用方工作目录——
  spawn 设了工作目录就锚定子进程的工作目录，与 exec 语义一致。
- **找不到就是 None / spawn 失败**，不存在「返回一个 spawn 跑不起来的
  路径」。
- 出口路径一律 `/` 规范形（Path 契约），平台拼法只活在 syscall 边界。

### Review Checklist

Before adding or changing a method in `std/`, ask:

1. After this call, should the caller still expect to use the original receiver value? (Almost always yes; the caller retains the original.)
2. Is the receiver `type` or `type mutable`? (This determines whether `self` is immutable or mutable.)
3. Does the method name match the ownership behavior of the receiver and the method body?
4. If the signature carries a number, is it 计数域 (`Int`) or 宽度域 (`UInt`)? (See 「计数域与宽度域」.)

If the type is `type`, all methods are observation or transformation by nature. If the type is `type mutable`, both mutation and observation methods use `self`; verify that the method body matches the stated intent. If the method semantically consumes the receiver, ensure that consumption is part of the public contract (e.g., `into_*` naming).


## 替代方案

**替代方案原文未记载。** 可反推但无取舍记录：

- **`*self` / `*mutable self` 接收者语法**——原文只说「不存在」，没记录是否考虑过。
- **auto-ref / auto-deref**——同上。
- **按方法名决定消耗**（而非由契约）——命名约定是**契约的表达**，不是判定依据；
  但没记录是否曾以名字为准。
- **`Eq`/`Ord`/`Hash` 用值接收者**是登记在案的遗留例外（见「Trait Design Guidance」），
  具体历史未记。

## 风险与未决

- **小纯值类型的豁免边界**——原文明令不得把豁免扩到堆持有类型，但没记录这条边界是怎么划的。
- **算术 trait 保持值语义的完整论证**——只有结论与半句理由（signature churn），无替代方案。
- **object safety 的判据**——见 [`traits-and-givens.md`](traits-and-givens.md)。

## 实施

计数域/宽度域分工的实现落地见
[`../implementation/numeric-domains-implementation.md`](../implementation/numeric-domains-implementation.md)；
接收者形态等约定随 `std/` 的 API 一起落地，新增或修改 `std` API 时按
「Review Checklist」一节的四问自检。
