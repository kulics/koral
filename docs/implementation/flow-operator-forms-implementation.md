# `../design/flow-operator-forms.md` —— 实施记录

> **状态**：map-only 语义、链式/绑定形态、显式 `flatten()` 与 `it` 删除均已落地。
> 设计正本是 [`../design/flow-operator-forms.md`](../design/flow-operator-forms.md)。
> 验证走 [`developer-guide.md`](developer-guide.md) 的验证链。

## 0. 范围裁定

| 块 | 状态 |
|---|---|
| `and then` / `and let` map-only（无条件包一层） | 已落地 |
| `Option[Option[T]]` / `Result[Result[T]]` 的 `flatten()` | 已落地 |
| 链式 `.成员链` 与绑定 `let name in { body }` | 已落地 |
| `or let e in { body }`（仅 Result） | 已落地 |
| 隐式 `it` 与 `and then` 的裸表达式形态 | 已删除 |
| `or else` 的裸兜底形态 | 保留（兜底值天然不需要名字） |
| 第二次尝试语义（`or_else(f: () -> Option[T])`） | **不做**，见设计「替代方案」 |

## 1. 为什么分四期

不是按难度分，是按**自举约束**分：`compiler/` 与 `tests/compiler-runner/` 都是 Koral 程序，
改语法必须先让旧编译器认识新语法，才能迁它们的源码。所以顺序固定为
**形态（新旧并存）→ 迁源码 → 收形态删 `it` → 语义收口为 map-only + 显式 flatten**。

阶段 2 **收不得** `and then` 的裸形态：std 每次构建都要编译，而 `map` 当时还写着
`self and then f(it)`。收形态放在最后一期，等所有源码都不再用它。

## 2. map-only 与显式 flatten

flow operator 不再检查变换返回类型是否与左操作数同族。成功分支始终构造一个
`Some(v)` / `Ok(v)`；因此 `Option[T] + U -> Option[U]`、
`Result[T] + U -> Result[U]`，`U` 本身也可以是 `Option[V]` / `Result[V]`。

- koralc：`type_checker_methods.koral` 的 `compute_and_then_result_type` 只构造
  左族的一层；`type_checker_expressions_dispatch.koral` 的成功 arm 总发 `Some` / `Ok`。
- Swift：`TypeCheckerExpressions.swift` 的 `computeAndThenResultType` 与 lowering 同形。

同族 continuation 由 std specialized given 收口：

- `given[T: Any] Option[Option[T]] { flatten(self): Option[T] }`
- `given[T: Any] Result[Result[T]] { flatten(self): Result[T] }`

`flatten()` 只消一层；更深结果必须再调用一次或逐层 `when`。这里没有自动 adopt，
也没有单态化阶段重判。

## 3. 形态的 AST 承载

两个节点承载形态，缺一不可：

- `FlowChainExpr`（链式，包装后缀链）
- `FlowBindExpr`（`let name in { body }`）
- `FlowReceiver`（链式的省略接收者，**打印为空**，于是 `FieldAccess` 在它上面读作 `.field`）

`FlowChainExpr` 这层包装是必要的：它让 printer 与 sema 把**链式与 implicit member 分开**
——同串记号，两种所指（见设计「前导点是上下文接收者的成员」）。链式复用整条后缀循环，
所以 `.f(x).g`、`.f()[0]` 都自然支持。

**形态是载荷**：koralfmt 的往返断言盯住前导点与绑定名不丢。

## 4. 载荷的命名与作用域

三种来源的载荷各有一个名字：

| 来源 | 载荷名 |
|---|---|
| `let name in { body }` | 源码里的 `name` |
| `.成员链` | 保留内部名 `__flow_payload`（`FlowReceiver` 解析到它） |
| `or else` 的裸兜底 | **不绑定**；降级用的模式变量只把载荷从匹配臂送到结果，源码里引用不到 |

**`or else` 的裸兜底不注入任何名字。** 旧设计在这里注入 `it`，而它只在 `Some` 分支的
模式上被绑；兜底体跑在 `None` 分支，读到的是未初始化的局部量。**为什么删 `it`** 见
设计的「`it` 不复存在」，这里只记机制：注入点去掉了，未绑定路径就不存在。

`or return` 的脱糖是 `or let err in { return .Error(err); }` / `or else { return .None(); }`，
不用任何隐式名字。

Swift MIR 里曾有一处按名字 `"it"` 声明临时量的特判——那正是垃圾值的来源。已删。
绑定名现在都由模式注册，与普通模式变量同路。

## 5. 边界（明确不做）

- **`and then` 的裸表达式形态**——隐式名字的后门，已删，报错指路。
- **丢值变换的专用形态**（`as _ in`）——极少用，命名绑定、名字不写进体即可。
- **`or else` 的链式**——只在 Result 且成员类型恰好是 `T` 时可用。
- **符号别名**（`?.` / `??`）——双拼写违反公理 6。
- **`or else` 的同族 adopt**——翻转 happy path，见设计。

## 6. 看护

| 看护 | 盯什么 |
|---|---|
| `and_then_map_same_kind.koral` | map-only、跨族一层包裹、同族嵌套 + 显式单层 flatten |
| `and_then_generic_opaque.koral` | 泛型 U 与 concrete Option 返回都按 map 同口径嵌套 |
| `flow_chain_form_test.koral` / `flow_bind_form_test.koral` | 链式、绑定、遮蔽、body 边界、糖等价 |
| `flow_payload_scope_test.koral` | 每个算子自己的载荷作用域，互不泄漏 |
| `it_is_ordinary_identifier_test.koral` | `it` 是普通标识符 |
| `and_then_plain_operand_error.koral` / `flow_bind_or_else_option_error.koral` / `flow_chain_member_missing_error.koral` | 三处拒绝 |

koralfmt 侧：链式与绑定的往返断言 + `or let e in { body }` 是**良构语法**的往返断言。

**看护的分界**：`or let e in { body }` 在 Option 上是**语义**拒绝，不是语法拒绝。formatter 必须
照常格式化良构语法，拒绝由编译器做——所以那条断言写成往返接受，拒绝归
`flow_bind_or_else_option_error.koral`。

## 7. 被否掉的实现写法

- **把 `FilterMapIterator.next` 塌成一行 flow map。** 否掉：它要**跳过**映射为 `None`
  的元素继续迭代，单次 map 只走一步。
- **用脚本批量改 `it`。** 形状可以机器改，但有两条约束：块体里的替换会把**注释里的英文
  `it`** 一起改掉（`run from inside it` → `run from inside e`），改完必须扫注释；且
  `or else` 在 Option 上没有载荷可绑，脚本会给返回 Option 的源误加绑定。后一条由
  `Option's 'None' has no payload to bind` 当场拦住——正是这条诊断该干的事。
- **用 `test_error_contains` 让 koralfmt 拒绝语义错误。** 否掉：formatter 只管语法。
- **删关键字时不找断言旧规则的看护。** `it` 变普通标识符后，koralfmt 里
  「`it` as declaration name rejected」翻红——它不在编译器套件里，靠 toolchain 步暴露。
  删规则时要把断言该规则的看护一起找出来。

## 8. 验证

`scripts/verify.sh` 全链：seed 自检、主门、自举两轮 + 固定点、stage2、差分门各 809/809，
`FIXED POINT`，`dangling=0`；koralfmt 220/220。差分门默认开诊断比对，两端错误面逐字相同。

跑链的两条：`scripts/verify.sh` 无 `+x`，用 `bash scripts/verify.sh`；不要把链管道给
`tail` 再读退出码——那是最后一个命令的退出码，`permission denied` 也会报成功。

## 9. `and let` / `or let` 显式块体迁移

- 命名流程体从历史的 `and then as name in body` / `or else as name in body`
  迁为 `and let name in { body }` / `or let name in { body }`。
- `and let` / `or let` 的 body 是必选 `<block-expression>`；右花括号显式结束
  binder，不建立 lambda 的捕获或控制边界。外层流程仍需括号区分层级时加括号。
- `and then .member`、裸 `or else expr`、`or return`、flow/logical 分层和
  当时的 Option/Result 语义不变；它们在下一节统一收口为 map-only。
- Koral 主编译器、`koralc/syntax` 与 formatter CST 同步；旧拼写保留明确的
  parser 迁移诊断，不保留双语法。

## 10. map-only 迁移（2026-12-06）

- `and then` / `and let` 从“同族 adopt、其它 lift”收口为**永远 lift 一层**。
  链式与绑定重新完全等价；审阅者不必查变换函数的声明返回类型。
- `Option.flatten` / `Result.flatten` 作为 exact specialized receiver 收口同族嵌套。
  `flatten()` 作用于整个 flow 表达式：`(x and let v in { f(v) }).flatten()`。
- Swift 参照端的 generic extension lookup 在调用候选分流前先用
  `applies(toTypeArgs:)` 过滤接收者模式；普通 `Option[Int]` / `Result[Int]` 因而
  直接报 member not found，不会误入 `Option[Option[T]]` / `Result[Result[T]]` 模板。
- 生产源码 5 处 `and let` 原本都走 map 分支，迁移无需改；旧的 12 处 flatten
  测试改成显式 `flatten()`，并增加一次-only / None / Error 保真覆盖。
- `and_then_collapses` / `andThenCollapses` 与成功 arm 的二选一下沉删除。

验证记录（2026-12-06）：

- focused differential：flow 桶 37/37、and-then 桶 11/11、
  specialized `given` 桶 18/18，全绿；
- `koralfmt` 321/321，repo corpus 281/281，生成 API 文档 17/17；
- `scripts/verify.sh`：seed / bootstrap / stage2 / differential 各 1777/1777；
- `FIXED POINT (s2 == s3)`、`dangling=0`、self-check peak RSS 254640 KB；
- runtime stress、sanitizer fiber、net reactor、group model、task churn、watchdog、
  dump pins 与全部 samples 通过；最终 `ALL GREEN`。
