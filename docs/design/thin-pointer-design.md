# 薄指针对象表示（Thin Object Pointer）

> **Status**：Implemented · 2026-10
> **范围**：值表示 / 堆布局 / ARC 头 / 引用与借用 / trait object
> **体裁**：设计文档 —— 记决定与取舍，不记执行过程。

## 摘要

托管对象是一个 `[Control | payload]` 块，句柄是**一个字**，存 payload 地址；
control 由 `payload - sizeof(Control)` 反推。ARC 头是 8 B、两个引用计数；
`dtor` 不在头里，在释放调用点单态化。`Option[T]` 在 `T` 是单个可空指针字（托管句柄 /
弱句柄这类 NULL 不是活值）时用 niche、不设 tag；其余保留显式 tag。

## 背景

托管值一度是 `{ void* ptr; void* control; }` 双字句柄（`shared_ptr` 形状）。三条实测
让这个形状站不住：

1. **`control` 字在系统里没有任何一处是必需的** —— 要么是 `NULL` 死字，要么可由 `ptr` 推出。
2. 唯一能证明双字合理的形态是 `shared_ptr` 的 aliasing 构造（借 payload 内部、记宿主
   control）。**它在 110 MB 生成 C 与 325 个测试用例里出现 0 次**，而且表层语法根本
   产生不了它——托管对象永远整体借、整体持有。
3. **ARC 头占托管堆字节的 49.7%**，占全部堆字节的 28.2%。

## 非目标

- **语言语法**（表层无可见变化）。
- **编译性能优化**。
- **小容器 / 指针打标**（步骤 4c）——见「风险与未决」。

语言可见的内存语义契约（`type` / `type mutable`、`Clone` 浅拷贝、`Drop`、
managed ref 语法删除）的正本是 [`type-semantics.md`](type-semantics.md)。
本文只写**对象/头布局与值表示**。

## 方案

### 托管对象

```c
struct __koral_Control {
    _Atomic int strong_count;
    _Atomic int weak_count;
};

#define __koral_control_of(p) \
    ((struct __koral_Control*)((char*)(p) - sizeof(struct __koral_Control)))
#define __koral_payload_of(c) \
    ((void*)((char*)(c) + sizeof(struct __koral_Control)))
```

- 头是 **8 B**，两个引用计数。`ptr` 与 `dtor` 都不在头里。
- **`dtor` 在释放调用点单态化**，由调用方作为 `__koral_Dtor` 传进
  `__koral_release_value(payload, dtor)`——同 Rust 的 `RcBox { strong, weak, value }`。
  类型擦除的析构走 vtable 的首个成员：
  `struct __koral_VTableHeader { __koral_Dtor destroy; };`
- `[Control | payload]` **一次 malloc**，强弱计数都归零才整块释放。
  弱引用靠 control 存活，不靠 payload。

### 值 / 句柄

托管值、owning 引用、借用，**统一是 `void*`（payload 地址）**。值形名义类型不带对象句柄，
按字段展开，托管字段占一个句柄字：

```c
struct Koralc_Type { void* ptr; };             // 8 B 托管句柄
struct Std_String  { struct Std_Bytes bytes;   // 句柄字（Bytes 块的 payload 地址）
                     uintptr_t len; };         // 16 B 值形：句柄字 + len 字
```

`String` 的字节是 `Bytes` 托管块，**一次分配** `[Control | payload {data, len} | bytes(len + 1)]`，
`data` 指向块内字节尾部（`__koral_string_alloc`，`alloc_bytes` intrinsic 的运行时侧，
见 `std/koral_runtime.h`）。

| 操作 | 发什么 |
|---|---|
| 拷贝 | `__koral_retain_value((src).ptr);` |
| 析构 | `__koral_release_value((x).ptr, dtor);` |
| 字段访问 | `((Payload*)x.ptr)->f` |
| 建对象 | `x.ptr = __koral_payload_of(malloc(sizeof(struct __koral_Control) + sizeof(struct Payload)));` |

`__koral_release_value` 收**两个参数**：`dtor` 在释放调用点传入，不由头读取。
`x.ptr` 是 payload 地址，control 块在 `ptr - sizeof(Control)`。

### trait object

**采用 Swift 的瘦对象指针约定**：对象句柄一个字，引用计数在 payload 之前的固定偏移处。
**不采用 Swift 的扁平 existentials 布局**
（`{ 3-word inline buffer | value metadata | witness tables }`）。

```c
struct __koral_TraitRef {
    void* ptr;             // payload 地址
    const void* vtable;    // 静态 vtable 实例
    void* identity;        // erased handle identity
};                          // 24 B
```

vtable 是**每个（trait, 具体类型, 类型实参）一份静态结构体**，成员为函数指针，
首成员是 `__koral_VTableHeader`（`destroy`）。

`identity` 是与 payload equality 和 `vtable` 正交的稳定 erased-handle token：
trait object copy、parameter/return、Result replay 原样复制它；同一个
`type mutable` object 多次转换到同一 trait 时取该 managed payload ptr；
plain `type` 每次值 boxing 取得独立 box payload token。`ptr` 仍只负责调用与
析构，`vtable` 仍只负责派发，三者不可互换。

### 弱引用

```c
struct __koral_WeakRef { void* control; };   // 1 字，存 control 地址
```

**弱引用不与强句柄同形。** 强句柄存 payload 地址，弱引用存 **control 地址**。
理由：**payload 可能已经销毁**，而 weak 仍要能查 `strong_count` 判断能否 upgrade。
这也与 niche 表里的 `__koral_WeakRef | control == NULL` 一致。

（用户 API 是 `Weak[T].downgrade(x)` / `Weak[T].empty()` 构造、
`weak.upgrade()` 升级；下面两个名字是 **C 运行时内部**
`__koral_downgrade_ref` / `__koral_upgrade_ref`，不是用户可调函数。）

- `__koral_downgrade_ref(p)` → `w.control = __koral_control_of(r.ptr); __koral_weak_retain(w.control);`
- `__koral_upgrade_ref(w)` → CAS `strong_count`（要求 `>0`）到 `+1`，成功则
  `r.ptr = __koral_payload_of(control)`——从 control **反推** payload。

### 借用（本设计的关键裁定）

> **方法借用者同样传瘦指针，只是不触发 retain / release。**

```c
void* r = &local;                 // 或 &local 的 payload 地址
```

依据（实测）：形态 A（借栈局部，1,747 处）与形态 F（user `Drop` 前奏，209 处）
的 `control` **本来就是 `NULL`**，从来没有 retain/release。借用的寿命由**栈作用域**
保证（局部活过借用），不靠引用计数；类型系统已禁止借用逃逸——不能进 struct 字段、
enum payload、返回类型、全局变量、lambda 捕获。

因此借用就是「非拥有的瘦指针」，与 `*T` 同宽，只是不可解引用到裸内存之外、
不可 `free`。

| 场景 | 传什么 | retain/release |
|---|---|---|
| 方法接收者按引用传参 | `void*`（payload 地址） | 无 |
| `Drop.drop(self)` 前奏 | `void* raw_payload` | 无 |
| owning 参数 / 返回 | `void*`（payload 地址） | 有 |
| trait 方法接收者 | `void*` | 调用点按 ownership 决定 |

**双字句柄唯一能立论的形态（内部借用：借 payload 内部、记宿主 control）在整个系统里
从未出现。** 这是删掉 `control` 字的直接依据。

### 静态值 / 字面量：immortal 头

`retain(p)` 读的是 `p - sizeof(Control)`，**不能再用 `control == NULL` 当哨兵**。
改用 immortal 头（Swift 的做法）：字面量在 `.rodata` 里前置一个真 `Control`，
control 与 payload 合在一个常量结构体里发：

```c
static const struct {
    struct __koral_Control ctrl;
    struct <Payload> payload;
} <name>_block = { { -1, -1 }, { ... } };
/* 值 = { .ptr = &<name>_block.payload } */
```

`retain`/`release` 读到 `strong_count == -1` 直接返回。成本是每个静态字面量多 8 B
常量数据；收益是 `control == NULL` 这个「静态 / 非拥有」双重哨兵消失，表示统一。

字符串字面量已按此发出（`compiler/koralc/codegen/codegen_expressions_literals.koral`
的 `generate_string_literal`）。

**析构期间用的是另一个哨兵，不与 immortal 共享**：`__koral_release_slow` 在跑析构函数体
前后把 `strong_count` 置 **-2**（`KORAL_DESTROYING_REFCOUNT`）/ 恢复 0，让 `drop` 里的
`self.m()`（按值接收者会 retain）不复活对象、不重入析构——析构窗口里 retain/release
不改符号、只朝 -2 记账，析构体结束后计数若不再是 -2 就是 `self` 净逃出 drop 体，运行时
报错。两个哨兵不共享的理由：weak 操作只对 -1 早退，**-2 析构窗口里 weak 递减必须照常
进行**；内存的释放判定点是隐式 weak 的零穿越。理由见
[`type-semantics.md`](type-semantics.md)「析构期间对象不可复活」。

### 并发下的内存序（RC 计数与字符串区）

RC 协议的两个计数器是 C11 原子；**每个「释放整块」的判定点都要与此前所有
release 减量同步**，形态照 Rust 的 `Arc` / `Weak`：

- **强路径**：`__koral_release` 的快路径以 `fetch_sub(release)` 递减，
  归零方在进 `__koral_release_slow`（跑析构）之前取 **acquire fence**。
- **弱计数到 0 的 free 判定点有两条**——析构后释放隐式 weak 的强路径
  （`__koral_release_slow` 尾部）与显式 weak 的 `__koral_weak_release`——
  两者都是 `fetch_sub(weak, release) == 1` 后 **acquire fence 再 free**。
  Rust `Weak::drop` 与 `Arc::drop_slow` 同形。**2026-11-12 补齐**：
  `__koral_release_slow` 此前只靠「对方（weak_release）的 fence」同步，
  而赢下 weak 递减的若是强路径自己，就没有对面来 fence——赢的一方同样
  要自己取 fence（`Arc::drop_slow` 的写法），才能看见其它线程更早的
  weak/强释放对块的全部写。
- **字符串区（`__koral_str_region`）是跨线程共享的 bump 区**：区指针与区界
  由一次惰性初始化发布，之后**每个线程在每个块 free 时都会读**
  （`__koral_str_in_region` 的地址区间判定）——这不是一次性读。**2026-11-12
  改原子读写**：`region` / `region_end` 用原子 load/store（发布序不变：
  top/end 先写、region 指针最后 release 发布；读侧先 acquire 读 region、
  再读 end），消除 plain 读写的数据竞争。`top` 的 bump 分配本就是原子。

### 尺寸与设计收益

| | 现在 |
|---|---|
| `__koral_Control` | **8 B** |
| 托管句柄 / `Ref` | **8 B** |
| `__koral_TraitRef` | **24 B** |
| `String` 值 | **16 B**（`bytes` 句柄字 + `len` 字） |
| `String` 字节块（`Bytes`） | **32 B + len + 1**（单块 `[Control | payload{len,cap,transient_depth} | bytes(len + 1)]`：`__koral_string_alloc` 把字节尾随在 payload 之后，一次分配；独立 transient 字段不占用完整 Int 容量位） |
| `List` Block 头 | **32 B + elements** |
| `Option[T]`，`T` = 单个可空指针字（托管句柄 / 弱句柄） | **8 B**（niche，无 tag） |
| `Option[T]`，`T` = 其余（`Int`、值形 `String`、`TraitRef`、闭包……） | 保留显式 tag（布局随载荷增长；例如 `Option[Error]` = **32 B**） |

句柄宽度沿「容器元素 → 结构体字段」传导：托管元素跟着句柄字走（`List[Managed]`），
值形元素按值形展开（`List[String]` 的元素是句柄字 + `len` 字）。

设计层收益（比字节更重要）：

1. **布局权真正交还编译器。** `docs/guide/document.md` 承诺「`type` 无身份、布局是实现细节」，
   双字句柄把一个具体内存模型焊进了 ABI。瘦下来之后 `type` 的内联 / 去箱化才有空间。
2. **与主流 ARC/refcount 语言对齐。** Swift / ObjC / Rust `Rc` / Go 指针都是一个字。
   `shared_ptr` 的双字是 C++ 为 aliasing 做的专门妥协，Koral 不需要 aliasing 却承担了成本。
3. **FFI 自然。** 托管值过 C 边界就是一个指针，与 `*T` 一致。
4. **解锁后续表示优化**：小字符串 / 小容器、指针打标、vtable 进头。

吞吐收益**不是**理由：`_copy`/`_drop` 辅助函数合计只占 self-time 2.7%，上限 1–3%。
本项按**表示层项目**推进。

## 演进

不是一步到位，是四步收敛的。每一步都独立可验，后一步依赖前一步的形状。

1. **控制块与 payload 合并成一次 malloc。** 最初 payload 与 control 各一次 malloc
   （2× malloc）。合成 `[Control | payload]`，control 里的 `ptr` 字段记录 payload 位置。
2. **借用改成瘦指针。** `Type.borrowedReference` 从来没被真正用起来——for 循环的迭代器
   被类型化成 owning 的 `*mutable T`，而它只需要「读写下一项」。借用量不需要 control，
   于是借用变成非拥有的 `void*`。
3. **句柄去胖。** `control` 字要么是死的 `NULL`、要么可由 `ptr` 推出；aliasing 形态
   出现 0 次。句柄只存 payload 地址，`Control.ptr` 字段一并删除。
4. **头砍到 8 B，`dtor` 移出头。** drop glue 改在释放调用点单态化，类型擦除走 vtable
   首成员。随后 `Option[T]` 在 `T` 是单个可空指针字时用 niche（无 tag）。

## 替代方案

### `shared_ptr` 形状的双字句柄

**否掉。** 理由见「背景」：`control` 字无一处必需，aliasing 形态 0 次，且表层语法产生不了。
双字只为 C++ 的 aliasing 构造服务，Koral 不需要。

### Swift 的扁平 existentials 布局

**否掉。** `{ 3-word inline buffer | value metadata | witness tables }` 是为「小值免装箱」
服务的。Koral 的 trait object 来源不止 owning 托管引用：任何符合的值都能转换（`type` 一样
可以 `given String: ToString`），值源在**转换边界装箱**——vtable 包装器把值拷出来、调用、
release（`__koral_wrapper_*`）；托管引用则以 owning 句柄直接过桥。两条路的 payload 都在
`[Control | payload]` 块里，内联缓冲区里能放下的永远只是那个指针，等于白付
value-metadata 与 value-witness-table 的成本。装箱点有两处——**类型层**
（`type mutable` / `Drop` / 递归 → Managed）与**转换边界**（值源）——再叠一套
existential 内联缓冲没有收益。

### `dtor` 留在头里 / 改成 vtable 索引

**留头里否掉**——那是头从 16 B 砍到 8 B 的那一步。改成 vtable 索引（再省 4 B，但每个
托管类型多一张表）**留作未决**。

### weak 存 payload 地址

**否掉。** payload 可能已销毁，而 weak 仍要查 `strong_count` 判断能否 upgrade。
存 control 才不悬垂。原文曾把「weak 与句柄同形」写进目标布局，是自相矛盾的一侧。

### `control == NULL` 当「静态 / 非拥有」哨兵

**否掉。** 瘦指针下 `retain(p)` 读 `p - sizeof(Control)`，这个哨兵读不到。
改成 immortal 头（`strong_count = -1`）。

### 与 Swift 布局的逐项对照

| | Swift | Koral | 采用？ |
|---|---|---|---|
| 对象句柄 | 1 字（指向 payload） | 1 字 | ✅ |
| 引用计数位置 | 对象头固定负偏移 | `Control` 在 `ptr - 1` | ✅ |
| 静态对象 | immortal refcount | `strong_count = -1` 头 | ✅ |
| weak | 侧表 / 头内 weak 计数 | `Control.weak_count` | ✅ |
| 派发信息 | metadata / isa 在对象头 | **独立 vtable 字在 trait object 上** | ❌ 不用 |
| existentials | 3 字内联缓冲 + value metadata + witness tables | `{ptr, vtable, identity}` 三字 | ❌ 不用 |
| 小值免装箱 | value witness / 内联缓冲 | 不做（值源已在转换边界装箱，缓冲区只会装那个指针） | ❌ |

## 风险与未决

| 风险 | 说明 | 对策 |
|---|---|---|
| 析构顺序可观察 | 与 move 优化同一敏感区 | 每步单独跑全量，不叠加未验证改动 |
| 静态字面量体积 | 每个静态字面量多 8 B 常量数据 | 实测字面量数量后评估；必要时按内容去重 |
| 哨兵 refcount 与原子操作 | `atomic_fetch_add` 对 `-1`（immortal）/ `-2`（destroying）的行为要验证；两哨兵语义不同（weak 只对 -1 早退） | 运行时单测；`retain`/`release` 首行已判哨兵（-1 空操作、-2 朝哨兵记账） |
| 借用逃逸 | 靠「借用只是 `void*` 局部量/参数」这条约定 | 保留「不可返回 / 不可存储」的检查，检查目标是传参约定而非类型 |

**未决（不阻塞）**

1. `dtor` 改成 vtable 索引 —— 头再省 4 B，但每个托管类型多一张表。
2. 静态字面量按内容去重 —— 需要先量字面量数量。
3. `Weak[Trait]` 当前为 24B 的 `TraitWeakRef`，保留 control、vtable 与
   identity，使成功 upgrade 精确重建原 erased handle；若要缩回 1 字，需以
   侧表重建 vtable/identity。
4. 小容器 / 指针打标（步骤 4c）。

## 实施

四步（合并分配、借用瘦化、句柄去胖、头砍到 8 B + niche）均已落地，两个编译器同步。
尺寸见「尺寸与设计收益」。步骤 4c 见「风险与未决」。
