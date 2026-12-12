# design/ — 设计文档

某个子系统**为什么这样设计**：决定了什么、放弃了什么、当时的取舍。
读者是想理解或评审一个决策的人。

**设计文档记「决定」，不记「执行过程」。** 怎么落地、落到哪了，写进
[`../implementation/`](../implementation/)。两者通过同名词干 + 状态登记表 + 互相链接配对。

## 共同前提

> **身份是声明的 `DefId`。名字只在三个地方合法：解析边界、显示、C 改编（mangling）。**
> 解析完成后只比身份，不比名字。
> 出处：[`../implementation/identity-matching-tracking.md`](../implementation/identity-matching-tracking.md) §1 / §7.2 / §9.2

这条贯穿本目录所有文档。**各文档只写「它在本主题上意味着什么」，不要复述前提本身。**

本目录的取舍还受 [`design-axioms.md`](design-axioms.md) 的**复杂度预算与设计公理**约束
（拒绝清单、冲突时的优先序、新提案的过闸顺序）。同样只写「它在本主题上意味着什么」。

## 分工边界（防重复的关键）

一条事实只有一个家。要引用就链过去，**不复制**——复制出来的第二份迟早会漂移。
下面这张表是**主题归属**：某个话题的正本在哪一份，以及它**不该**写什么。
⚠️ 归属 ≠ 已写全——某条理由如果原文没有取舍记录，正本里会明写「材料不足」，
不因为「归属这里」就等于有内容（见上面「材料不足就如实记」）。

| 文档 | 主题归属（这些归它讲） | **不记**（另有家） |
|---|---|---|
| `type-semantics.md` | managed ref 语法整体删除的决策；可变性为何是声明处；`Clone` 为何浅；`Drop` 语义契约；weak 为何是 `mutable`+`Weak[T]` | 对象**布局** → `thin-pointer-design.md`；用法 → `guide/document.md` |
| `control-flow.md` | 为何表达式化；`while`/`for` 为何产出 `Void`；`break`/`continue` 绑定到最内层循环、函数边界拦截 | 语法 → `guide/grammar.bnf`、`guide/document.md` §2 |
| `flow-logical-layers.md` | 流程层与逻辑层的分组规则、为何禁止隐式跨层混用、括号是唯一跨层形式 | 求值顺序/短路 → `control-flow.md`；运算符文法 → `guide/grammar.bnf` |
| `flow-operator-forms.md` | 流程算子的操作数形态（链式/绑定/裸）；`it` 为何删除；`and then` / `and let` 为何 map-only、同族嵌套为何显式 `flatten` | 分组规则 → `flow-logical-layers.md`；求值顺序/短路 → `control-flow.md`；文法与写法 → `guide/` |
| `generics-and-monomorphization.md` | 为何单态化；模板身份是声明；实例键为何带 `owner_args`；类型身份为何不得依赖声明顺序 | 泛型写法 → `guide/document.md` |
| `traits-and-givens.md` | trait 身份是 DefId 且含实参；witness 按实例记；`given` 为何独立；`Any` 两个位的区别 | trait 写法 → `guide/document.md` §5 |
| `method-namespace.md` | 方法声明的适用范围（整族/单实例）与出处（inherent/要求见证/工具）模型；声明期冲突代数（重叠 = 接收者集合相交）；查找为何与来源顺序无关 | 方法面（可调性）→ `module-design.md` §3.4；witness 身份与 conformance 形态 → `traits-and-givens.md`；实例键与模板身份 → `generics-and-monomorphization.md`；用户向规则 → `guide/document.md`；施工 → `../implementation/method-namespace-implementation.md` |
| `name-resolution.md` | 符号是 `(module, name)`；解析顺序；裸名不是解析；禁止名字兜底；可见性默认值 | 模块/包设计 → `module-design.md` |
| `std-api-design.md` | `self` 接收者规则；消耗语义；命名契约；登记在案的遗留例外 | std 具体 API → `../api/std/` |
| `std-capability-design.md` | 标准库能力边界、成熟度闸门与 P0–P2 演进顺序 | API 形态 → `std-api-design.md`；具体 API → `../api/std/`；实现过程 → `../implementation/` |
| `testing-design.md` | `#test` / `#if test` / `#expect`、`std/testing`、测试 runner 与 CLI 契约 | 能力顺序 → `std-capability-design.md`；API 形态 → `std-api-design.md`；实现过程 → `../implementation/` |
| `task-lifecycle-design.md` | 泛型 Task/Thread 与 `run_task_scope`；result replay、scope state 与 when-any/all 边界 | 调度模型 → `virtual-thread-design.md`；API 约定 → `std-api-design.md` |
| `unsafe-design.md` | `unsafe {}` 词法上下文、`let unsafe` 调用契约、不安全操作集合与 foreign 安全位 | 内存语义 → `type-semantics.md`；CFFI 声明面 → `cffi-design.md`；用户向规则 → `guide/document.md` |
| `design-axioms.md` | 复杂度预算与拒绝清单；设计公理本身；提案过闸顺序 | 技术前提（身份）→ 本 README「共同前提」；子系统取舍 → 各子系统文档 |
| `module-design.md` | 模块与导入的命名、语法、manifest | 导入写法 → `guide/document.md` |
| `thin-pointer-design.md` | 对象/头布局、借用表示、trait object 布局、niche | 语言可见的内存语义 → `type-semantics.md` |
| `slice-design.md` | **切片与统一存储块**：`[]T`/`[]mutable T` 规则、统一块布局与析构、借出/逃逸与转换矩阵、修改版本号、BufReader 帧、io 切片化、性能开销账 | 值/内存语义契约 → `type-semantics.md`；RcBox 头与协议 → `thin-pointer-design.md`；命名契约 → `std-api-design.md`；用户向写法 → `guide/`；施工 → `../implementation/slice-design-implementation.md` |
| `numeric-families-design.md` | 整数家族（常规/回绕/预留饱和）如何划分、为何是内建类型而非包装；转换为何由目标类型决定；字面量为何一律编译期受检；浮点为何不设家族 | 具体写法与规则表 → `guide/document.md` §Numeric Casting；被替换的 `wrapping_*` 方法族 → `git log`；sealed trait → 另行独立交付 |
| `cffi-design.md` | **CFFI 全集**：过界封闭集合、`type foreign` / `[N]T` / 函数指针、`let foreign` 引用/定义、C 名槽位、`#if`、原生构建集成——规则与取舍 | 用户向镜像 → `guide/document.md` §6（中英两份，改规则三处同批改）；manifest 通用 schema 与模块身份 → `module-design.md`；C mangling 前提 → `name-resolution.md` |
| `concurrency-design.md` | **并发安全全集**：`sendable` 族声明形态与派生规则、跨界检查、对象锁语义、`unsafe` 契约、全原子 RC、Drop 线程亲和、推荐并发模式 | 内存语义契约（`type`/`type mutable`/`Clone`/`Drop`）→ `type-semantics.md`；RC 头与对象布局 → `thin-pointer-design.md`；std 具体 API → `../api/std/`；用户向写法 → `guide/document.md` |
| `virtual-thread-design.md` | **虚拟线程执行模型**：栈足式执行体、两种创建（`Task.parallel`/`Task.concurrent`，函数类型门）、平铺线程组（组内封闭、不迁移）、调度与阻塞点挂起、执行身份统一（四入口）、CFFI 契约、与并发安全及五级分层的接口 | sendable 规则与锁语义 → `concurrency-design.md`；对象布局与 RC → `thin-pointer-design.md`；std 具体 API → `../api/std/`；用户向写法 → `guide/`；施工 → `../implementation/virtual-thread-implementation.md` |

## 去重铁律

1. **一条事实只有一个家。** 写之前先 `grep` 看有没有别处已经写了。
2. **迁移是「搬」不是「抄」**：源处必须失去该块（留一行指针），目标处必须逐字得到它。
3. **同义多处时删拷贝**，不是三份都留着。留下的那一份是正本，其余改指针。
4. **代码注释里的规则归位后**，注释只加一行指针，**内容不删**——注释解释「这条规则在此处咬合」，
   设计文档解释「这条规则为何存在」，两者不是重复。

## 材料不足就如实记

盘点确认有些裁定**只有结论句、没有取舍记录**（例：为何选 declaration-site mutability 而非
field-level；为何 `Clone` 浅不深；weak 为何不用 marker trait）。这类只记结论，并注明
**「替代方案原文未记载」**。

**不要事后编造取舍**——补写的「替代方案」会伪装成当时的决策依据，比空白更糟。

## 状态登记表

| 设计 | Status | 对应实现记录 | 最近状态变更 |
|---|---|---|---|
| [`module-design.md`](module-design.md) —— 模块与导入 | Implemented（2026-10-24 形态层重做、2026-10-25 方法面 + 跨包合并 + 孤儿文件归属已落地；身份/命名表两条未做，见实现记录 §7） | [`../implementation/module-design-implementation.md`](../implementation/module-design-implementation.md) | 2026-10-25 |
| [`thin-pointer-design.md`](thin-pointer-design.md) —— 薄指针对象表示 | Implemented | 文内 `## 实施` 一节（未单独拆出） | 2026-10 |
| [`type-semantics.md`](type-semantics.md) —— type / type mutable / Clone / Drop | Implemented | 无单独记录（随 std 与两编译器同批） | 2026-10 |
| [`control-flow.md`](control-flow.md) —— 控制流 | Implemented（**材料不足**） | 无单独记录（回归用例看住） | 2026-10 |
| [`flow-logical-layers.md`](flow-logical-layers.md) —— 流程层与逻辑层 | Implemented（`and let` / `or let` 完整 body） | 文内 `## 实现与看护` 一节（未单独拆出） | 2026-12-05 |
| [`flow-operator-forms.md`](flow-operator-forms.md) —— 流程算子的形态与一次映射 | Implemented（`and let` / `or let` 命名体；`and then` / `and let` map-only + 显式 `flatten`） | [`../implementation/flow-operator-forms-implementation.md`](../implementation/flow-operator-forms-implementation.md) | 2026-12-06 |
| [`generics-and-monomorphization.md`](generics-and-monomorphization.md) —— 泛型与单态化 | Implemented | [`../implementation/identity-matching-tracking.md`](../implementation/identity-matching-tracking.md) §6–§7 | 2026-10 |
| [`traits-and-givens.md`](traits-and-givens.md) —— trait / given / trait object | Implemented | 同上 §6–§7、§14、§21 | 2026-10 |
| [`method-namespace.md`](method-namespace.md) —— 方法声明命名空间 | Implemented（2026-11-24 冲突代数 + 注册漏斗；2026-12-05 拒绝裸泛型 `given`；派生索引写入收拢未尽） | [`../implementation/method-namespace-implementation.md`](../implementation/method-namespace-implementation.md) | 2026-12-05 |
| [`name-resolution.md`](name-resolution.md) —— 名字解析与身份边界 | Implemented | 同上 §15–§24 | 2026-10 |
| [`std-api-design.md`](std-api-design.md) —— 标准库 API 设计约定 | Implemented | 无单独记录（随 `std/` API 落地） | 2026-10 |
| [`std-capability-design.md`](std-capability-design.md) —— 标准库能力规划 | P0 completed；P1/P2 planning | [`../implementation/std-capability-implementation.md`](../implementation/std-capability-implementation.md)（P0 PR-0–PR-6 已收口）；[`../implementation/virtual-thread-implementation.md`](../implementation/virtual-thread-implementation.md)（任务生命周期） | 2026-12-12 |
| [`testing-design.md`](testing-design.md) —— 标准测试声明、断言、fixture 与 runner | Implemented | [`../implementation/testing-implementation.md`](../implementation/testing-implementation.md) | 2026-12-10 |
| [`task-lifecycle-design.md`](task-lifecycle-design.md) —— 任务生命周期 API | Implemented | [`../implementation/virtual-thread-implementation.md`](../implementation/virtual-thread-implementation.md)（API-2） | 2026-12-09 |
| [`design-axioms.md`](design-axioms.md) —— 设计公理与复杂度预算 | Accepted | 无独立记录（贯穿性规则，由各设计文档的取舍看护） | 2026-10-24 |
| [`numeric-families-design.md`](numeric-families-design.md) —— 数值类型家族与转换语义 | Implemented（三期已落地；饱和家族仅预留命名与语义空间，落地须单独过闸） | 无单独记录（随两编译器与 `std` 同批） | 2026-10-27 |
| [`stdio-design.md`](stdio-design.md) —— 标准流句柄 Stdin / Stdout / Stderr | Implemented | 无单独记录（随 `std/io` 落地） | 2026-10-31 |
| [`cffi-design.md`](cffi-design.md) —— CFFI（外部互操作与构建集成） | Implemented（2026-11-06：P1 声明语法、P2 原生构建、P3 条件编译全部落地） | [`cffi-design-implementation.md`](../implementation/cffi-design-implementation.md) | 2026-11-06 |
| [`unsafe-design.md`](unsafe-design.md) —— unsafe 块与声明契约 | Implemented（2026-11-15：P1 机制、P2 std 迁移、P3 双编译器收口全部落地） | 文内 `## 实施` 一节 | 2026-11-15 |
| [`concurrency-design.md`](concurrency-design.md) —— 并发安全（sendable 族与对象锁） | Implemented（P1–P6 全部落地，含对象锁重设计、全原子 RC 与 ARC 优化） | 文内 `## 实施` 一节（未单独拆出） | 2026-11-12 |
| [`slice-design.md`](slice-design.md) —— 切片与统一存储块 | Implemented（2026-11-27/28：P0–P4 全部落地，含双编译器、运行时、std/io 与回归钉） | [`../implementation/slice-design-implementation.md`](../implementation/slice-design-implementation.md) | 2026-11-28 |
| [`virtual-thread-design.md`](virtual-thread-design.md) —— 虚拟线程（栈足式执行体、两种创建、平铺线程组） | Implemented（2026-12-04：S1–S4 全部落地；P0–P3 机制沿用或按模型决议重塑） | [`../implementation/virtual-thread-implementation.md`](../implementation/virtual-thread-implementation.md) | 2026-12-04 |

新的设计落地后，把状态从 Draft 改成 Implemented，并在「对应实现记录」一栏补上链接。

## Status 取值

| 值 | 含义 |
|---|---|
| `Draft` | 在讨论，还没定 |
| `Accepted` | 已定，尚未实施 |
| `Implemented` | 已落地（注明范围，若有分期） |
| `Superseded` | 被新设计取代，注明取代者 |

## 每份设计文档的骨架

```
# <标题>
> Status: <Draft|Accepted|Implemented|Superseded> · 日期 · 对应实现（链到 ../implementation/）
## 摘要
## 背景
## 非目标          ← 必须存在
## 方案
## 替代方案        ← 必须存在
## 风险与未决
## 实施
```

其余各节（`## 演进`、`## 示例`、`## 附录` …）按内容取舍，有就写，没有不硬凑。

要求：

- **写现在的设计，不写「以前是 A，现在改成 B」。** 只记三件事：现在的设计是什么、
  **怎么演进成这样**（`## 演进`）、**否决了什么及为什么**（`## 替代方案`）。
  「以前的布局表 + 修正块」「迁移施工计划」「阶段状态表」都是过程，不进设计文档。
  需要历史时去 `git log`。
- **Status 头放在正文最前**，一行说清状态、日期、对应的实现记录。
- **`## 摘要`** 是「一句话说清这个设计是什么」，`module-design.md` 的做法是范例。
- **`## 非目标` 与 `## 替代方案` 必须存在**。当时没考虑过别的方案就写「原文未记载」，
  **不要事后编造**——补写的「替代方案」会伪装成当时的决策依据。
- **重排章节时保住引用锚点**：`§N` / `第 N 节` 一类的引用靠节号继续可 grep，
  改号前先 grep 设计文档、实现记录与代码注释。
- **改写时不要丢裁定**：原文的每条裁定要在新结构的某处出现；材料不足就写「原文未记载」，
  不要事后编造取舍。
- 长篇设计若分期实施，把每期的状态放进 `## 实施`，不要新开一份文档。

## 命名

- 一份设计一个文件，按子系统命名：`<subsystem>-design.md`。
  跨主题的章程类（如 `design-axioms.md`）不按子系统词干命名，但同样「一旦定名就别改」。
- 它的执行记录叫 `<subsystem>-implementation.md`，放 `../implementation/`，词干保持一致。
- 一旦定名就别改。名字是 grep 锚点和 `git log --follow` 的抓手。
