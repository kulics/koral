# 流程算子的形态与一次映射

> **Status**：Implemented · 2026-10-24 · 2026-12-06 `and then` / `and let` 统一为 map-only，嵌套经 `flatten()` 显式消层
> **范围**：`and then` / `and let` / `or else` / `or let` / `or return` 的操作数形态、`it` 的存废、成功续接的 map 语义与显式 `flatten`
> **分组规则**（流程层/逻辑层怎么分开）见 [`flow-logical-layers.md`](flow-logical-layers.md)；
> **求值顺序与短路**见 [`control-flow.md`](control-flow.md)；
> **文法产生式**见 [`../guide/grammar.bnf`](../guide/grammar.bnf)；**用法**见 [`../guide/document.md`](../guide/document.md)。
> **取舍判据**（复杂度预算、设计公理）见 [`design-axioms.md`](design-axioms.md)。
> **本文只记为什么**；怎么落地见 [`../implementation/flow-operator-forms-implementation.md`](../implementation/flow-operator-forms-implementation.md)。

## 摘要

三个角色各按自己的方向取形态；命名路径用一组共享的 `let ... in` 绑定：

- 成功续接：链式用 `and then .f()`，任意计算用 `and let v in { … }`；
- 失败兜底：普通值用 `or else expr`，需要读取 Result 的 `Error` 时用 `or let e in { … }`；
- 失败传播：`or return`；
- **没有隐式 `it`**，`it` 不是关键字，是普通标识符。

`and then` / `and let` 都是 **map**：成功路径计算一次变换结果，并在左操作数的
`Option` / `Result` 族里恰好包一层。变换自身也返回同族时保留嵌套；
调用方若要继续同族接续，在整个 flow 表达式外显式写 `flatten()`。
`or else` / `or return` 只做退流，不包装。

## 背景

要定的三件事：

1. **操作数的形态。** 旧设计里 `and then` / `or else` 的操作数是普通表达式，靠隐式关键字
   `it` 指代解包值（`and then it * 2`）。形态的问题是：要不要把绑定显式化，显式化之后
   常见路径会不会变长。
2. **`it` 的存废。** `it` 是硬关键字，占死一个标识符；嵌套时会遮蔽；且它是全语言唯一的
   隐式绑定名——lambda 参数必须具名（`(x) => …`），唯独流程算子例外。
3. **`and then` 是 map 还是 bind。** 变换体返回 `Option[V]` 时，可选链语义会直接采用
   它，而普通 map 会包成 `Option[Option[V]]`。Koral 不引入 `?.` / `??`；因此这里要单独
   决定 `and then` / `and let` 属于哪一类，而不能沿用外来的符号约定。

三件事互相牵连：形态决定 `it` 能不能删；map-only 让链式与绑定形态天然等价，
而显式 `flatten()` 负责留下来的同族嵌套。

## 非目标

- **流程层与逻辑层怎么分组、为什么禁止隐式跨层混用** → [`flow-logical-layers.md`](flow-logical-layers.md)。
- **求值顺序、短路、`break`/`continue` 的绑定** → [`control-flow.md`](control-flow.md)。
- **运算符的文法产生式、层内优先级** → [`../guide/grammar.bnf`](../guide/grammar.bnf)。
- **三个算子的写法与示例** → [`../guide/document.md`](../guide/document.md) §2「Option and Result Flow」。
- **符号化（`?.` / `??`）** 不在方案内，作为替代方案记在文末。

## 方案

### 形态：各按角色，共享一条绑定通道

| 形态 | 干什么 | 操作数角色 | 语法 |
|---|---|---|---|
| `and then` | 对解包值做成员链续接 | 有接收者 | `.成员链`（前导点 + 完整后缀链） |
| `and let` | 对解包值做任意计算 | 有命名载荷 | `and let v in { <statements>; <tail-expression>? }` |
| `or else` | 提供替代值 | 没有接收者 | `<flow-operand>` |
| `or let` | 从 Result 的 `Error` 计算替代值 | 有命名错误 | `or let e in { <statements>; <tail-expression>? }` |
| `or return` | 传播 | — | 无操作数（语法糖） |

**不对称是角色决定的**，不是不一致。`and then` 后面接成员访问
（链在解包值上继续），`or else` 后面接表达式（一个替代值）。两边共享的是
**绑定结构** `let n in { body }`：需要名字时同形，不需要名字时各按角色走短形态。

`and then` 链是 `<flow-operand>` 尾部的**后缀续**（`<and-then-link>*`）；`or else` 收一个
完整 `<flow-operand>`，所以它可以自己带一条 `and then` 链——`x or else y and then z` 是
`x or else (y and then z)`。

`and then` **没有裸表达式形态**。变换体天然要对解包值做计算，忽略值的变换不为它留形态
（见「替代方案」）。

`and let` / `or let` 的 body 是**显式块**。块内尾表达式可包含任意完整
flow / 逻辑表达式，但右花括号就是 binder 的边界。于是
`x and let v in { v > 0 or else 0 }` 把 `or else` 留在块内；外层写作
`(x and let v in { v > 0 }) or else 0`。

这里只引入普通块，不建立 lambda 的捕获或控制边界：flow binder 是内联分支，
不是闭包；`return` / `break` / `continue` 仍绑定外层函数或循环。

### 链式：前导点是上下文接收者的成员

**前导点永远是「上下文接收者的成员」，上下文有两种。**

- **值上下文**：紧跟 `and then`，接收者是刚被解包的值 → `and then .f()` = `and let v in { v.f() }`。
- **类型上下文**：期望类型已知处（`or else` 的默认值、`let x: T = .foo()`、有类型的实参位），
  接收者是那个类型 → implicit member，规则原样不动。

一个机制，两个上下文。`and then` 之后的 implicit member 读法不可达（`and then` 不把期望
类型下推到变换体），所以这是把一个死槽位改活，不是抢一个在用的槽位。

链式是**绑定形态的纯语法糖**，没有链式才有的语义——对**后缀链形的体**逐字等价：

```koral
config and then .title                    // 糖
config and let v in { v.title }           // 展开
```

糖可以随时消掉（链形体总能展开成绑定），因此它骗不了人——观感上被挑的只是糖，
语言是绑定形态。**反向不成立**：`and let v in { v.port + 1 }` 这类算在值上的体没有链式写法，
糖只覆盖「点链」那一侧。

链式是**完整后缀链**（`.f(x).g.h`、`.f()[0]`），接收者省略在链首。
`x and then .f().g()` 对解包值做一次 postfix 续接，最后把整个结果包一层；
若要分两次 map，要写 `x and then .f() and then .g()`。中间返回同族时，结果是嵌套值，
可在整个表达式外调用 `flatten()`。

### `it` 不复存在

`it` 不是关键字，是普通标识符（`let it = 5`、`for it in xs`、字段名 `it` 全部合法）。
流程算子不再注入任何隐式名字：要名字就写 `let ... in` 绑定，链式不需要名字。

三条理由各自独立成立：

- `it` 是硬关键字，永久锁死一个短名字（iterator / item 的自然命名）。
- 它是全语言唯一的隐式绑定名，与 lambda 必须具名不对称；嵌套时还会遮蔽
  （`outer and then (inner or else it + 1)` 里 `it` 换了所指）。
- 旧 `or else` 在 Option 上的 `it` 是**未定义的**：绑定落在 `Some` 分支的模式变量上，
  而兜底体跑在 `None` 分支——那条路径上 `it` 从未被绑定，类型检查却放行。

未绑定名诊断对 `it` 特判给迁移指路，但不为它保留关键字。

### 一次映射与显式 flatten

`operand and then transform` 的结果类型**恒为左操作数的同族**（`Option` → `Option`，
`Result` → `Result`）。变换结果总是这一族的一个载荷：

```text
Option[T]  and let v in { U }  -> Option[U]
Result[T]  and let v in { U }  -> Result[U]
```

所以 `Option[T]` 上返回 `Option[U]` 的变换得到 `Option[Option[U]]`，跨族返回 `Result[U]`
得到 `Option[Result[U]]`。不会按函数声明类型、单态化结果或泛型实参另走分支。

`flatten()` 只挂在恰好嵌套了一族的具体类型上：

```text
Option[Option[T]].flatten() -> Option[T]
Result[Result[T]].flatten() -> Result[T]
```

它只消一层。更深的嵌套必须显式调用多次或逐层解构；`flatten` 不递归扫类型。

```koral
let nested = opt and let v in { parse(v) };  // Option[Option[Int]]
let parsed = nested.flatten();            // Option[Int]

let parsed_chain = (opt and then .parse()).flatten();
```

`flatten()` 作用于整个 flow 表达式。需要续接时先 flatten，再开始下一条 map：

```koral
((source and then .parse()).flatten() and let port in { port + 1 });
```

### `or else` 不包装，绑定仅 Result

`or else` 的默认值类型**恒为左操作数的内层类型 `T`**，结果恒为 `T`。它不包装，
因此不参与 map / flatten。

`or let e in { body }` **仅对 Result 合法**，绑的是 `Error`；Option 的 `None` 没有载荷，
写绑定是错误，而不是绑一个只在 `Some` 路径存在的变量。

「没有就再试一次」（第二个可选计算）不是 `or else` 的特殊映射，是另一个操作
（Rust 的 `or_else(f: () -> Option<T>) -> Option[T]`）。它不能挂在 `or else` 上：那会
**翻转 happy path**（`or else d` 在 `Some` 路径交出解包值 `v`，`or else y` 在 `Some` 路径
必须交出 `Some(v)` 才能与 `y` 同型），且结果形状会在 `T` 与 `Option[T]` 之间翻转。
需要它时用 `when`、先 map 后显式 `flatten()`，或将来用专门 std 方法，不压进算子。

### `or return` 不受影响

`or return` 是 `or let e in { return .Error(e); }` / `or else { return .None(); }` 的语法糖
（脱糖用编译器内部的绑定名）。它与 `or else` 同为出口：结果是内层 `T`，不包装。

## 演进

演进经过三次收口：

1. **形态**：操作数从「普通表达式 + 隐式 `it`」变成「短链 / let-in 绑定」两种形态，
   `or else` 保留裸表达式（它的兜底值天然不需要名字）。
2. **`it`**：随形态显式化一并删除，标识符释放。
3. **语义**：最初恒不展平；随后同族返回自动 adopt；2026-12-06 回到统一 map-only，
   同族嵌套由 `flatten()` 显式消层。

`it` 机制整体删除；自动 adopt 被统一 map-only 替换。链式仍是绑定形态的纯糖，
所以两种写法的类型和值不能分叉。

## 替代方案

### 保留 `it`（原样 / 软关键字 / 仅链式位置特殊）

**否掉。** 三条各自独立成立：硬关键字锁死标识符；隐式绑定是全语言唯一一处，嵌套遮蔽要
额外记；Option 上的 `or else it` 是未定义行为（见「方案」）。

「软关键字、只在链式位置特殊」的变体**同样否掉**：`it` 的含义会跟着形态变（链式里是
接收者、绑定体里是普通名字），还要在 `let it = 5` 与 `x and then it.f()` 之间裁定遮蔽。

### 符号化：`x?.f()` / `x ?? 0` / `x?`

**否掉，且不作为后续语法储备。** 优势是纯导航与取默认场景下约 2× 短，且是主流收敛的
形状（Rust 的 `?` 还证明符号能一套通吃 Option + Result，所以「词形才能覆盖两族」不是
决定性理由）。

Weak 现在是 `Weak[T]`，`?` 不再需要为 weakref 留位。
但决定性裁定仍不是“空出的符号必须启用”；Koral 已有一整套词形机制
`and then` / `and let` / `or else` / `or return`，并将继续只保留这套主流表达。
因此 weak 的 `?` 不需要为未来的 `?.` / `??` 腾位。

配套理由：流程/控制词汇通篇是词形，`?.`/`??` 会是仅有的符号型流程算子；`or return` 是可
grep 的传播点；生成器的漂移方向是符号，而 `?` 现在没有其他公开职责；词组仍没有
「从别的语言漂过来」的口子，不能仅因符号空缺就引入第二套流程表达。

**不加符号别名。** 双拼写违反单一拼写纪律（公理 6）。长度问题在词形内部解：把误当
`or else` 的纯传播块清成 `or return`，比换词表实惠。

### `and then` 后裸调用即方法调用（去掉链式的点）

**否掉。** 那会让 `and then f(x)` 成为全语言唯一一处「裸调用当方法调用」的位置，
打破 `x.f()` 与 `f()` 的语言级不变量。点只做一件事：成员运算符，接收者被省略。

### `and then _.f()`（用通配符写出省略的接收者）

**否掉。** 接收者与点的距离从 8 个字符缩到 1 个，但多两个字符只买视觉；`_` 目前是**模式**
通配符，让它在表达式位当占位符是给它新增第二个含义（Scala 3 就废弃了表达式位 `_` 占位，
理由正是歧义）。

### 绑定形态写成 lambda：`and then (v) => body`

**否掉。** `(...) => ...` 表示真正闭包，带来独立返回边界、
捕获检查与 mutable capture 限制。flow binder 的关键优势正是它不建闭包：外层 `return` /
`break` / `continue` 保持原目标，外层 mutable 局部量可以直接使用。形态相似不代表运行语义相同。

### 绑定分隔词用 `then`：`and let v then body`

**否掉。** `then` 在全语言是「被选中的分支的体」，它前面永远是一道门（条件、模式+守卫），
`and then` 的 `then` 本身就是 when-arm 的 `then` 压缩进去的——写 `and let v in { … }` 时判断已经做完，
剩下的是划作用域，`in` 才是那个词（`when x in { … }` 的 `in` 就是「左边的名字从这里开始
在右边区域可见」）。再写 `then` 会在体里标出第二个分支记号。

### 让 `or else` 也采用同族值（第二次尝试语义）

**否掉。** 它翻转 happy path，结果形状在 `T` 与 `Option[T]` 之间翻转。

### 给 `or else` 加链式（`or else .message()` = `or let e in { e.message() }`）

**否掉。** 只在 Result 且成员类型恰好是 `T` 时可用，一个大部分时候用不了的形态比没有更糟。
`or else` 的兜底体多半是「打日志 + 早退」的块，不是单次成员调用。

### 禁掉 `or else` 默认值里的前导点（消掉点的双义）

**否掉。** 那是在单个槽位禁止一个全语言通用机制（implicit member），换来的只是少一种读法。
现在的 wrinkle 是「点的接收者随上下文变」（一个机制、两个上下文），那个 wrinkle 是
「implicit member 在某处非法」（一个例外）——后者概念上更大。安全网是诊断文案。

### 丢值变换（`let _ in expr` 或裸表达式第三分支）

**否掉专门的形态。** 裸表达式第三分支是隐式名字的后门，也是链式与绑定之间的第三种读法；
专用的 `let _ in` 是为省名字单开一个形态。

忽略值的变换存在但极少（树内只有两处探针变换）。它们用命名绑定、名字不写进体即可，
不为此加语法。

## 风险与未决

- **map 的“恰好一层”必须只在 flow 结果处发生。** 变换体内部可以返回任意类型，
  但 lowering 永远构造一个 `Some(v)` / `Ok(v)`；不得因 `v` 本身是同族就走 adopt。
- **`flatten()` 必须绑定到 exact nested receiver。** 普通 `Option[T]` 没有 `flatten`；
  只有 `Option[Option[T]]` / `Result[Result[T]]` 有，且只消一层。
- **前导点的双义**是链式形态的真实代价（`and then .f()` = 解包值成员，`or else .f()` =
  implicit member），由「上下文接收者」一条规则 + 指路诊断吃掉。若投诉集中，备选是收紧
  `or else` 默认值里的前导点（见替代方案），但默认不做。
- **链式是糖、绑定是正体**，两种拼写并存。它过公理 6（一个问题一种主流表达）的方式是
  「一种语义、两种拼写，糖可随时消掉」，不是两种语义。若将来发现生成器混用，收敛建议是
  只吐绑定形态，而不是删链式。

## 实施

已落地，规则在三端（koralc、Swift 编译器、共享 koralc/syntax）与 koralfmt 里同批实现。
落地顺序、载荷作用域的实现形状、看护清单与被否的实现写法见
[`../implementation/flow-operator-forms-implementation.md`](../implementation/flow-operator-forms-implementation.md)。
验证走 [`../implementation/developer-guide.md`](../implementation/developer-guide.md) 的验证链。

## 参考资料

- [docs/design/flow-logical-layers.md](flow-logical-layers.md) · [control-flow.md](control-flow.md) · [design-axioms.md](design-axioms.md)
- [docs/guide/grammar.bnf](../guide/grammar.bnf) · [document.md](../guide/document.md)
- Swift optional chaining：只作为“bind 自动扁平”对照，不是 Koral 语法或迁移目标
- Rust `Option::map` / `and_then`：map 与显式 bind 分开的 API 先例
- Scala 3 弃用表达式位 `_` 占位（占位符歧义）
