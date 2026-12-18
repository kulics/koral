# 切片与统一存储块：`[]T` / `[]mutable T`

> **Status**：Implemented · 2026-11-28 · 对应实现 [`../implementation/slice-design-implementation.md`](../implementation/slice-design-implementation.md)
> **范围**：统一存储块表示、切片类型、借出与逃逸、修改锁、BufReader 帧、io 切片化、性能开销账
> **前置**：[`type-semantics.md`](type-semantics.md)（`type`/`type mutable`/`Clone`/`Drop`）、
> [`thin-pointer-design.md`](thin-pointer-design.md)（RcBox 头与协议）、
> [`std-api-design.md`](std-api-design.md)（接收者与消耗契约）；
> **用法**见 [`../guide/document.md`](../guide/document.md)。**本文记规则正本与为什么。**

## 摘要

一块**定长内联存储块**统一 List / FrozenList / ByteBuffer / String 的缓冲表示；用户面新增
两个窗口类型 `[]T`（只读）与 `[]mutable T`（可写），**零拷贝只进不出**——可变 owner 零拷贝
以 `borrow_slice` 借出（禁逃逸，块 RC 检查兜底）或 `into_slice` 消费转移（owner 消灭后窗即
属主，可逃逸），写死块 owner 以 `as_slice` 放出可逃逸窗口，出切片一律拷贝。借出/回调期间的修改由 **owner 上的修改锁**（flag，预防式）在修改入口立刻 panic；
帧走 Go 静默过期。安全地板 = 修改锁 + 跨用户代码保留形 + 修改纪律 + 定长块，panic 直接终止。

## 背景

三件事汇到同一个设计点：

1. **两个真实 UAF 族**（2026-11-26 记录在案）：①带回调的容器方法（`map`/`sort_by`/`retain`）
   一边回调一边修改——算法把元素区指针缓存跨闭包调用，回调里 `push` 换块即悬垂；②元素释放
   重入（`clear`/析构里再动容器）——释放半途的容器被重入修改，二次释放或泄漏。
2. **变换拷贝开销**：String 已窗口化（Go 式 `{bytes, off, len}`，fa415386），但 List/ByteBuffer
   的区域操作仍全拷贝（`sublist` 复制、io 用 `span: Range[Int]` 选区后拷贝）。
3. **无借用系统**：Koral 没有生命周期标注，业界"活背衬可逃逸裸窗"被全员压制（C# `Span` 禁存
   字段、Swift "Don't store substrings"、Go #45038 反面事故）；**保留式窗口**（窗口 retain 背衬）
   是唯一被验证的视图安全形（WebKit 结论：保留 owner 比拷字节便宜）。

落点：**定长内联块 + 保留式窗口 + 短命借出 + 修改锁（flag）**。不引入借用系统、不引入第二种
区域表达（[`design-axioms.md`](design-axioms.md) 公理 6/7）。

## 非目标

- **借用/生命周期系统**——切片是无借用语言下的必要让步，不发展成引用模型。寿命政策分两档：
  **借出窗短命**（作用域 + 逃逸检查）；`into_slice`/`as_slice` 窗可长持（单线程，`[]mutable T`
  的可变块已无 owner，写死块无竞态）。
- **切片跨线程**——`[]T`/`[]mutable T` 一律非 `sendable`，永不放宽（String 能 sendable 是内容
  契约不可变，切片没有这个契约）。
- **Dict/Set/Deque 的块化**——本次只覆盖 List / FrozenList / ByteBuffer / String；其余容器留观。
- **String 语义变化**——值语义、`type sendable`、16B 窗口表示、2^31-1 内容上限全部不变。
- **小对象内联（SSO 类）**——块形统一优先；见「替代方案」。
- **自动拷贝阈值**（小窗自动解钉）——沿用 clone 阀政策，见「替代方案」。

## 方案

### 统一存储块

所有元素缓冲收敛为一种块（[`thin-pointer-design.md`](thin-pointer-design.md) 的 RcBox
`[Control | payload]` 一次 malloc，协议不变：强弱双计数、隐式 weak +1、free 唯一判定点 =
weak 零穿越、immortal -1 / 析构窗口 -2 哨兵）：

```text
[ Control 8B | len: Int | cap: Int | transient_depth: Int | 元素区… ]
 32B 头；元素区基址 = 块地址 + align_up(32, alignof(T))；步长 sizeof(T)
```

- **len/cap 是平台字宽 Int**——表示迁移不得缩水容量（与今日 List 的 `len: Int, cap: Int`
  同级，无 4G 元素上限）。
- **transient_depth 是内部正交状态**：它只保护结构稳定性，不参与 `len`/`cap`
  的任何位运算，也不改变可观察容量；完整平台字宽范围保留。所有共享同一 Block
  的 List/FrozenList/Slice/MutSlice/iterator 别名从同一个 payload 字读取。
- **元素内联**：块地址 + 编译期常量 = 元素区基址，没有第二个可变指针（比今日 `Bytes` 的
  `data` 字段还少一跳）。`alignof(T) ≤ 8` 的类型（句柄、String 值、`UInt8`）零填充。
- **块自描述析构**：块 RC-0 按块内 `len` 跑逐元素释放 glue（T 单态化，dtor 由释放点传入，
  仍是 `__koral_Dtor` 协议——**块头不存 dtor**）。窗口可以比 owner 活得久，析构不问 owner。
- **两种生命形态，同一种头**：写死块（String/FrozenList/CString 的块）`cap == len`，构造期写完
  永不再写；可增长块（List/ByteBuffer）按摊还翻倍。
- **空 owner 不持 null 句柄**：持 **immortal 空块**
  （strong = weak = -1、len = cap = transient_depth = 0 的静态常量，不分配），
  count 为 0。合成释放走既有负数早退，不会算 `NULL - sizeof(Control)`。
- **增长 = 换块**：新块分配 → 按位搬移元素句柄（不动 RC）→ **旧块 len 归零**（防旧块 RC-0
  把搬走的元素再析构——纯账目条款）→ 释放旧块。**增长时不可能有窗在场**：借出锁禁改、
  `into_slice` 后无 owner、写死块不增长——窗与换块结构性不相遇。归零写**对负数哨兵跳过**
  （immortal 空块的 len 本来就是 0，且常量可能落只读段——写它会在空列表首次 push 时
  segfault）。

### 切片 `[]T` / `[]mutable T`

两个内建窗口类型，`type` 值语义（拷贝 = 合成 retain 块字段，同 String 的值形 + 内部 ARC）：

```text
[]T / []mutable T = { 块句柄, off: Int, len: Int }   // 24B
```

- **off/len 用 Int**——能寻址整个 Int 容量区间，`s[a..<b]` 的 Int 边界直通，无窄化检查。
- **单向转换**：`[]mutable T` 隐式转 `[]T`（能力收窄）；反向不存在；元素类型不变型。
- **非 `sendable`**（见「非目标」）。
- **无结构修改**：没有 push/remove/clear/resize——结构修改只能走 owner 句柄。元素读写在窗内：
  `s[i]`（越界 panic，返回元素按保留形实参约定）、`s[i] = v`（存新→释旧）。
- **继续切片**：`s[a..<b]` O(1) 折叠到根块（`{块, off+a, b-a}`），越界 panic；`off+a`/`b-a`
  用防溢出形（先判 `0 ≤ a ≤ b ≤ len` 再做减法）。派生窗继承窗界（自身 `len` 是唯一界限）。只有切片有
  区间下标形；owner 类型暂不加（String 有 `substring`、List 有 `sublist`，语义见「来源与转换」）。
  `s[a..<b]` 不是新语法——`a..<b` 是 `Range[Int]` 表达式实参，走既有下标形，只增类型规则；
  五面负担只落在 `[]T`/`[]mutable T` 类型拼写上。全部调用按仓库拼写：闭包是位置 lambda 实参
  （`xs.borrow_slice((s) => ...)`，同 `dret.retain((x) => x % 2 == 0)`），标签实参是
  `label = value`（`f.read(into = s)`）。
- **空窗持 immortal 空块**（同上，strong = weak = -1），无 RC 流量（负数早退），不参与逃逸
  检查记账。空窗指**从空 owner 取出的窗**；`s[a..<a]` 一类**零长派生窗照折叠式持根块**——
  保留根块引用，存出零长窗也会被逃逸检查抓到。
- **无切片字面量**——只能从 owner 类型取得（来源可追溯）。
- **std 方法面**（读侧拼写对齐 List）：`count(self): Int`、`is_empty(self): Bool`、
  `get(self, index: Int): Option[T]`、`first(self): Option[T]`、`last(self): Option[T]`、
  `contains(self, value: T): Bool`、`iterator(self)`（进迭代管道），加 `to_list(self): List[T]`、
  `to_frozen_list(self): FrozenList[T]` 两个拷贝出口；`[]mutable T` 另有元素写（下标）。
  越界策略照 std-api-design 三条：`get` 全函数归 `None`，下标 panic。窗口方法只读写窗内
  区间，不动结构。

### 来源与转换：`as_` / `to_` / `into_` 与借出

命名契约经全库清点核验（对照 [`std-api-design.md`](std-api-design.md) 的 into_/to_/as_ 规则
与撞名扫描）：**`as_` = 零拷贝视图、`to_` = 拷贝、`into_` = 消费转移**——into_ 族 8 个先例
全部清空接收者，`into_frozen_list`（O(1) 移交、self 置空）就是 `into_slice` 的同契约先例；
进 String 走 `String.from_*` 家族（`from_bytes` 先例，checked/unchecked 成对）；`to_*` 的
全局契约是"非消耗派生"（`CString.to_string` 零拷贝是登记在案的既有例外），**切片族内
`to_*` 一律拷贝**。借出拼写 `borrow_slice` 归统一 `borrow_ptr` 的非持有访问族。
命名契约已并入 [`std-api-design.md`](std-api-design.md)。

| 方向 | 形态 | 语义 |
|---|---|---|
| String / FrozenList / CString → `[]T` | `as_slice()` | 零拷贝、**可逃逸**（写死块生而不可变，窗口天然安全） |
| List / ByteBuffer → `[]T` / `[]mutable T` | `borrow_slice((s) => ...)` | 零拷贝**借出**，闭包作用域，**禁逃逸** |
| List / ByteBuffer → `[]mutable T` | `into_slice()` | **消费转移**：掏空先于转移，owner 消灭，窗**可逃逸**（此后结构修改永不可能） |
| `[]T` → `s[a..<b]` | 下标 | 零拷贝折叠 |
| `[]UInt8` → String | `String.from_bytes` / `from_bytes_unchecked` / `from_bytes_lossy` | 拷贝 + UTF-8 校验（`from_slice` 族已并入；「bytes」= `[]UInt8` 内容位） |
| `[]T` → List / FrozenList | `to_list` / `to_frozen_list` | 拷贝（既有拼写复用，切片不加 `to_bytes`——公理 6） |
| List → FrozenList、ByteBuffer/StringBuilder → String | `into_*` | 消费转移：**掏空先于转移**（owner 字段归零再交块），无需唯一性检查¹ |
| 迭代器/惰性序列 → 切片 | `to_*` | 物化拷贝（唯一形态） |

> ¹ 托管别名（`let saved = xs`）共享**同一对象**而非两份块句柄，且切片不从可变 owner 逃逸，
> 「两 owner 共享一块缓冲」不可能发生——掏空对所有别名一致可见。若将来出现 owner 值拷贝
> 语义或可变块逃逸窗，唯一性检查（RC==1）才回来。

写死块 owner 之间还有零拷贝互转（如 `CString.to_string()` 共享块回 String）——同为写死块，
共享安全，不在上表口径内（表管的是**出切片**与可变 owner）。

**可变块窗口的两条出路**：逃逸禁令的根源是"存在能结构修改的 owner"。因此可变块的零拷贝
窗口只有两种合法形态——**借出**（`borrow_slice`，作用域内活视图，禁逃逸，下述检查兜底）与
**消费转移**（`into_slice`：owner 掏空消灭后，窗即这块内存的唯一属主，固定长度、可长持、
无逃逸限制——这是创建可变切片的常规手段；短命政策只约束借出窗）。

**借出（`borrow_slice`）**：`list.borrow_slice((s) => ...)` 把 `[]mutable T` 窗口借给闭包
（隐式降级覆盖只读用法），返回值透传。**闭包执行全程持修改锁**（见下节）：任何经 list 的
修改在入口立刻 panic。闭包结束时做**逃逸检查**：块的 strong_count == 入口值（**窗口建立后**
读到的那份，含窗自己的一份），不符 panic。打在**块**上才能抓全——拷贝、`s[a..<b]` 派生窗、
存入容器、闭包捕获都 retain 块。嵌套借出组合成立（锁是深度计数，各层自查入口值）。
`borrow_ptr` 交出的裸指针不被任何检查看见——维持现有调用方保活契约（FFI 边界自担）。

### 修改锁（flag，预防式）

owner 对象（List/ByteBuffer）带一个**修改锁**：std 在用户代码可能执行的窗口期**加锁**，
一切修改操作的入口**查锁**，锁着就 panic（`__koral_panic_*` NORETURN，直接终止——无展开、
无复位义务）。非并发锁：非 `sendable` 容器线程内独占，锁就是一个标志位/深度计数。

**加锁点（锁只在 std 加和解）**：

1. `borrow_slice` 的闭包执行期；
2. **运行用户代码的容器方法/trait 回调**全程：`List.map`/`retain`/`sort`/`sort_by`/`binary_search_by`/
   `binary_search`/`contains`/`equals`/`compare`/`hash`/`dedup`、迭代器终端（`for_each`/收集
   族），以及 Deque 的 `retain`/`contains`、Dict/Set 的 `retain`、探测与集合运算中的
   hash/eq 回调——凡闭包或 trait 实现（`Ord`/`Equal`/`Drop`）可能跑用户代码，锁贯穿；
3. **批量释放的压缩段**（见下节）——`retain`/`dedup` 的在位压缩在锁内跑。

**锁守卫的修改面（入口查锁，命中 panic）**：经 list 的**全部**修改操作——`push`/`push_list`/
`pop`/`insert_at`/`insert_list_at`/`remove_at`/`take_at`/`clear`/`fill`/`reverse`/`dedup`/
下标写（`xs[i] = v`）/`into_slice`/`into_frozen_list` 一族——**含别名**（`let saved = xs`
共享同一对象）。**窗写（`s[i] = v`）不查锁**——它是借出的授权通道（切片无锁，自保靠保留形
与修改纪律，见下两节）。`sort`/`sort_by` 自身的槽位搬移走内部路径，不查锁（它们持锁者）。

公开的 checked mutator 在循环和内部算法开始前一次检查 `lock_depth == 0`。只供持锁算法使用的
unchecked helper 不再检查；锁由其公开入口取得并覆盖整个用户回调/压缩区间。观察回调可以读取
同一容器（嵌套增加深度），但任何经公开 mutator 或 place 写回的修改必须在对应入口 panic。

**嵌套 = 深度计数**：借出里再调带锁方法、回调里再借出，都合法（depth ±1）；锁着期间
`into_slice` 也是一次修改，入口即 panic。**for-in 不上锁、不检查**（`for x in xs` 循环体是
用户代码但不在 std 调用栈内）：期间修改合法，语义是 Go range 式游标语义（可见性不承诺、
缩容即自然终止），内存安全由保留形循环变量 + 每步界检查保证。

### transient 读闸与跨用户代码的元素保留（retain-first）

`lock_depth` 只表达“普通修改入口暂禁”：稳定观察的回调（例如 `contains`、`hash`、
`equals`、稳定排序比较器）可以继续读取容器。与它正交，容器还维护内部
**transient read gate**：只在某个已发布元素槽位被 `take_memory`/`deinit_memory`
暂时腾空，或一组槽位正在 rebuild/压缩、覆盖时开启。进入/退出由 `defer` 集中配对，
热循环不包装 closure。

- `count`/`is_empty` 只读 metadata，transient 期间仍合法；
- public element observer 在一次入口检查 `transient_depth`，包括 `get`、下标读、
  `iterator.next`、`clone`、`sublist`/`concat`、`contains`/`find`、`hash`/`Eq`/`Ord`
  及 slice view/borrow pointer；命中时使用既有
  `collection modified during iteration or borrow: OP` panic；
- stable lock-only callback 仍可读：gate 只覆盖真正存在空槽或陈旧搬迁态的窗口；
- Dict/Set/Deque 有对象侧 `transient_depth`；List/FrozenList/Slice 共享 Block
  payload 的独立 `transient_depth` 字段，因此别名、slice、iterator 看到同一 gate；
- Drop callbacks 在 `clear`、`remove`、`retain`、`index_set`、压缩、重建以及 Block 最终
  析构期间只允许 metadata；再次执行公开 element observer 必须 panic。

List 排序的移动暂态、Deque 压缩、Dict/Set tombstone rebuild 与 retain 删除都使用同一
规则。overwrite 不采用“释放旧值后再恢复即可读”的短暂假设：从 `deinit_memory`
开始直到新值初始化完成，整段由 gate 覆盖。

**规则：任何跨用户代码调用持有的元素引用，一律保留形（+1）。**
用户代码 = 闭包、trait 实现
（`Ord`/`Equal`/`Drop` 析构）。理由：窗写（`s[i] = v`）不查锁，会释放旧元素——用户代码期间
裸持有的元素引用会悬垂；保留形让对象活过整个用户代码窗。具体适用：

- **切片方法凡调用用户代码的，元素先 retain 再调**（如 `contains` 里的 `equals`）——切片
  没有锁，只能靠这样保证安全；
- **回调实参保留形**：`map`/`retain`/`sort_by`/迭代器 `for_each` 传元素进闭包按保留形
  （调用前 +1 进参数槽，退出 -1，就是 `(T) -> U` 的现状约定，**零新增开销**）；
- **List 方法内部暂存同规**：`sort`/`sort_by` 的暂存句柄跨比较器调用必须保留形（嵌套借出窗
  写会释放元素）；在位压缩、批量拷贝等凡跨用户代码的元素引用同规；
- **循环变量保留形**：`for x in xs` / `for x in s` 的 `x` 同约定——这是 for-in 无检查下
  无 UB 的关键一环。

**借用形（+0）留作未来优化**：启用时必须把"回调期间一切释放性修改"升为预防式禁令才安全，
届时另行过闸。

### 修改纪律与析构重入

- **元素赋值 = 存新→释旧**：槽里先落新值再释放旧值；旧值析构重入同槽赋值时账目平（新旧各
  释一次），不二次释放不泄漏。
- **批量释放两形**（第 7 条纪律）：**放块/腾位形**（`clear` 放块、`pop`/`remove_at`/`take_at`
  先腾后释）——每一步状态一致，析构重入合法（自摘模式照常工作），不加锁；**在位压缩形**
  （`retain`/`dedup` 的压缩段）——中间态不一致，**锁内运行**，析构重入修改 panic。
- **陈旧槽结构性不可达**：窗在场的唯一途径（借出）被锁罩住，锁内不可能有删除/换块/收缩；
  `into_slice` 后无 owner、`as_slice` 是写死块——迁移后旧块重复句柄、删除后尾部陈旧句柄
  （含 `[]mutable String` 内联值形）没有任何窗口读得到。**槽位置空彻底退役**（可留调试
  卫生）：它曾是块界方案的补丁，锁使它失去职责。
- **空块哨兵（定案）**：空 owner/空窗**不持 null 句柄**（`__koral_release(NULL)` 会算出
  `NULL - sizeof(Control)` 的控制地址 = UB），统一持 **immortal 空块**（strong = weak = -1、
  len = cap = transient_depth = 0 的静态常量，与字面量 immortal 同族）——合成释放走既有负数早退，不引入
  release 的 NULL 早退。配套承重条款：**增长/放块路径对负数哨兵跳过 len 写**（常量可能落
  只读段；哨兵块 len 本来就是 0，跳写零损失）。
- **clear = 放块**：owner 换成 immortal 空块，旧块交 RC-0 统一析构元素；重入者见空 owner，
  天然安全（放块/腾位形，不加锁）。
- **析构窗口**：块 RC-0 的元素释放在析构哨兵（-2）保护下进行，弱升级失败，`drop` 不复活。

### BufReader 帧

`read_frame(): []UInt8` 交出内部缓冲的零拷贝窗口（帧 retain 块），**Go 语义**：帧在下一次读取
前有效，过期读到**陈旧字节**（逻辑错误，非 UB）。覆写/搬移/换块一律只是内容陈旧——帧钉块
不悬垂，窗界只打自身 `len`，读到的永远是块内合法字节。不设世代号、不设块界，**字面级 Go
静默过期**。帧是唯一"读取继续、窗口作废"的特例，只读、不进锁视野（读取是 std 内部行为）。

### io 迁移

Reader/Writer 签名换切片，删除 `span: Range[Int] = ...` 参数（`Range.resolve_span` 从 io 面退场）：

```koral
read(self, into: []mutable UInt8 =): Result[Int]
write(self, from: []UInt8 =): Result[Int]
```

覆盖全部 22 个带 `span: Range[Int]` 的 io 签名（trait 2 + impl/扩展 20），逐条清单见下节
「API 变更清单」。**无传参位隐式借出糖**——调用点显式
`list.borrow_slice((s) => file.read(into = s))`。

### API 变更清单

类型名与签名逐字对齐 `std/` 源码；`【span】` = 该参数删除。

**A. 本次迁移——io 面（22 个 span 签名 → 切片）**

| 类型 | 现签名（节选） | 新签名 |
|---|---|---|
| trait `Reader` | `read(self, into: List[UInt8] =, span: Range[Int] = ...): Result[Int]` | `read(self, into: []mutable UInt8 =): Result[Int]` |
| trait `Writer` | `write(self, from: List[UInt8] =, span: Range[Int] = ...): Result[Int]` | `write(self, from: []UInt8 =): Result[Int]` |
| `BufReader[R]` | `read_until(self, delim: UInt8, into: List[UInt8] =, span: Range[Int] = ...): Result[Int]` | `read_until(self, delim: UInt8, into: []mutable UInt8 =): Result[Int]` |
| `BufReader[R]: Reader` | `read(self, into: List[UInt8] =, span: Range[Int] =): Result[Int]` | `read(self, into: []mutable UInt8 =): Result[Int]` |
| `BufWriter[W]: Writer` | `write(self, from: List[UInt8] =, span: Range[Int] =): Result[Int]` | `write(self, from: []UInt8 =): Result[Int]` |
| `ByteBuffer: Reader` / `: Writer` | 同 trait 两形 | 同 trait 两形 |
| `Stdin: Reader`；`Stdout: Writer`；`Stderr: Writer` | 同 trait 两形 | 同 trait 两形 |
| `File: Reader` / `: Writer`（os） | 同 trait 两形 | 同 trait 两形 |
| `TcpSocket: Reader` / `: Writer` | 同 trait 两形 | 同 trait 两形 |
| `UdpSocket` | `send_datagram[T: ToSocketAddr](self, addr: T, from: List[UInt8] =, span: Range[Int] = ...): Result[Int]`；`recv_datagram(self, into: List[UInt8] =, span: Range[Int] = ...): Result[Pair[Int, SocketAddr]]`；`send`/`recv` 同两形 | 【span】；`from: []UInt8 =` / `into: []mutable UInt8 =` |
| `StdinPipe: Writer`；`StdoutPipe: Reader`；`StderrPipe: Reader` | 同 trait 两形 | 同 trait 两形 |
| `Writer` 扩展（utils） | `write_all(self, from: List[UInt8] =, span: Range[Int] = ...): Result[Void]` | `write_all(self, from: []UInt8 =): Result[Void]` |

`Range.resolve_span`（std/range.koral:92）从 io 面退役，保留给 Range 语义本身。

**B. 本次新增——切片面**

| 所在 | 新 API（签名形） | 语义 |
|---|---|---|
| 内建 `[]T`/`[]mutable T` | `s[i]`（`__index_get`）、`s[i] = v`（直接替换走 `__index_set`；`__index_slot` 只供成员写和借用位），`s[a..<b]`（Range 形） | 下标 panic；直接替换先弃旧、区间 O(1) 折叠 |
| `[]T`/`[]mutable T` | `count(self): Int`、`is_empty(self): Bool`、`get(self, index: Int): Option[T]`、`first(self): Option[T]`、`last(self): Option[T]`、`contains(self, value: T): Bool`、`iterator(self)` | 读侧拼写对齐 List |
| `[]T`/`[]mutable T` | `to_list(self): List[T]`、`to_frozen_list(self): FrozenList[T]` | 拷贝出口 |
| `String` / `CString` | `as_bytes(self)` → `[]UInt8` | 零拷贝字节视图（原 `as_slice`，字节专属型改名见 F 节） |
| `FrozenList[T]` | `as_slice(self)` → `[]T` | 零拷贝窗（泛型型保持 `as_slice` 名） |
| `String` / `ByteBuffer` | `to_list(self): List[UInt8]` | 拷贝出口（to_ 拷贝 ⇒ owner 形，见 F 节；原 `to_bytes`） |
| `String`（静态） | `from_bytes(bytes: []UInt8): Result[String]`、`unsafe from_bytes_unchecked(bytes: []UInt8): String`、`from_bytes_lossy(bytes: []UInt8): String` | 拷贝入；`from_slice` 族并入（见 F 节命名税则） |
| `List[T]` | `borrow_slice[U: Any](self, fn: ([]mutable T) -> U): U` | 借出（作用域 + 修改锁 + 逃逸检查） |
| `List[T]` | `into_slice(self): []mutable T` | 消费转移（同 `into_frozen_list` 契约：O(1) 移交、self 置空） |
| `ByteBuffer` | `borrow_slice[U: Any](self, fn: ([]mutable UInt8) -> U): U`、`into_slice(self): []mutable UInt8` | 同上两形 |
| `ByteBuffer` | `count(self): Int` | len 入块后的访问器（内部 `buf.len` 字段调用点迁移） |
| `BufReader[R]` | `read_frame(self): []UInt8` | 帧（Go 语义） |

**C. 命名体检结论**（全库撞名扫描 + std-api-design 契约对照）

- `into_slice` ✅ 严丝合缝（into_ 族先例全部清空接收者；`into_frozen_list` 同契约）。
- `as_slice` ✅ 契约相符（as_ = 非消耗观察）；as_ 过往只用于标量提取，本族首例容器视图。
- `to_list`/`to_frozen_list` ✅ 既有拼写直接复用；切片**不加 `to_bytes`**（`to_list` 已覆盖，公理 6）。
- **`with_slice` 改名 `borrow_slice`**：`with_*` 当时被构造器族（`with_capacity` ×14）占据，易误读（该族 2026-12-04 已并入 `new(capacity =)`）；
  `borrow_*` 有统一 `borrow_ptr` 非持有访问族先例。
- **`sub` 弃用**：撞 `Sub` 算术 trait（std/arithmetic.koral:26，全数值族 20+ 实现）；再切片只有
  `s[a..<b]` 下标形。
- 计数方法唯一拼写 `count()`（全库无 `len()`/`size()` 方法）；`get` = Option 全函数、越界
  panic 的下标走私有 `__index_get` 机制；`*_at` 后缀专用于按索引定位的操作。
- 标签方向照旧：读入缓冲 `into`、写出缓冲 `from`；贴标签参数声明尾随 `=`；闭包是位置 lambda。

**D. 后续批次（登记在案，本次不动）**

- ~~`push_list`/`insert_list_at`/`push_string` 的 span 参数~~ ——2026-11-28 批已处理：
  span 删除（部分拷贝走窗 `s[a..<b]` 或 `sublist` 拷贝形），切片源形新增
  `List.push_slice(other: []T)` / `List.insert_slice_at(index, other: []T)` /
  `StringBuilder.push_bytes(other: []UInt8)`（见 F 节）。
- fs 便利函数（`read_file`/`write_file`/`append_file`/`write_text_file`/`append_text_file`/
  `read_text_file`）保持 `List[UInt8]`/String 整缓冲形——函数无重载（公理拒绝清单），换切片形
  伤最常见的整缓冲调用。
- `String.substring`/`List.sublist` 与 private 的 `make_substring`/`make_slice` 语义不变。

**E. 不变面（表示层换块，API 不动）**

- `Bytes`（protected）与 `alloc_bytes` intrinsic：内部表示并入统一块，`Bytes.wrap` 一族照旧。
- `into_string`/`into_string_unchecked`/`into_list`（原 `into_bytes`，ByteBuffer/StringBuilder）、
  `into_frozen_list`/`into_frozen_set`/`into_frozen_dict`：契约不变（清空接收者/移交存储），
  实现走"掏空先于转移"；Dict/Set/Deque 不块化，其 into_ 一族本次不动。
- `to_string`/`to_bytes`/`to_frozen_list` 一族拷贝语义不变；`CString.to_string` 的零拷贝
  例外维持（登记在案）。
- `borrow_ptr`：调用方必须显式进入 `unsafe`，保活契约不变。

### F. 字节面重整（2026-11-28 批：「bytes = `[]UInt8`」）

字节相关的 API 面按一条命名税则重排：

- **「bytes」的类型定义 = `[]UInt8`**：凡「字节内容」位（参数、视图）一律
  `[]UInt8`；`List[UInt8]` 只保留「可增长缓冲 owner」位（`make_bytes`、
  mkstemp 模板、`read_file`/`decode_hex`/`read_all` 的 owner 形返回）；
  长命 sendable 存储保 `FrozenList[UInt8]`（`CommandOutput` 字段、
  `IoRedirect.Bytes`）。
- **名字报形态**：`*_bytes` = 内容名（`as_bytes` 视图、`from_bytes` 拷入、
  `push_bytes` 追加）；`*_slice` = 窗口机制名（`as_slice`/`borrow_slice`/
  `into_slice`/`push_slice`/`insert_slice_at`，多在泛型位）；**to_ 拷贝出口
  报 owner 形**（`to_list(): List[UInt8]`——拷贝返回窗口是窗不像窗、拷不像
  拷，误用源，已废）。窗口只出现在视图/借出/转移位。
- 输入收内容（`[]UInt8`），输出拷贝报 owner，看内容用视图，搬家用转移。
  `from_bytes`/`from_slice` 两族并一（`from_slice` 删除）；`to_bytes` 全废
  （String/ByteBuffer 改 `to_list`）；fs 写入面 `content: []UInt8`（fs::write
  ←slice 同款非对称），读取面保 owner 返回（fs::read → Vec 同款）。
- 借出窗**不得当返回值传出闭包**（逃逸检查正确开火）：动作放闭包内
  `other.borrow_slice((s) => xs.push_slice(s[a..<b]))`。
- **工厂窗**（来源清单第四类，2026-11-28 过闸）：`make_bytes(count)` /
  `make_uninitialized_bytes(count)` 返回 `[]mutable UInt8` 无主窗——出生点
  即来源（可追溯，同 `into_slice` 性质），定长不可增长。读/写暂存由此展平
  （`read(into = chunk)` 直传，借出闭包退场）；owner 需求走包内
  `make_byte_list`（to_/into_ 出口构建器与内部 owner 字段的底座）。
  「切片只从 owner 取得」的原句相应扩为「从 owner 或工厂取得」。

### String 的位置

String 表示不变：`type sendable String { 块句柄, off: u32, len: u32 }` = 16B——2^31-1 内容
上限政策（在手册）使 u32 精确覆盖，Token/AST/Json 等热点字段不 +8B。String 的块是写死块，
`as_slice()` 是 u32→Int 加宽直通；`to_string()` 拷贝 + 上限检查。`clone` 仍是唯一解钉阀。

### 安全性论证

**内存安全依赖**（缺一即 UB 路径打开，逐条写明各管什么）：

| 依赖 | 管什么 | 缺了会怎样 |
|---|---|---|
| D1 **修改锁**（预防式，全修改面 + 全加锁点） | 窗在场期间一切经 list 的修改在入口 panic——窗不可能看到删除/换块/收缩 | 陈旧槽读写（`[]mutable String` 重复句柄 → 不平衡释放 UAF） |
| D2 **retain-first**（跨用户代码的元素引用保留形） | 窗写/析构释放元素时，用户代码手里的元素对象仍活着 | 切片 `contains`、sort 暂存、回调实参、循环变量的 UAF |
| D3 **修改纪律**（存新→释旧、腾位先于释放、批量释放两形） | 重入与释放期间容器账目逐步一致 | drop 重入的二次释放/泄漏 |
| D4 **窗界**（`i < w.len`，越界 panic） | 窗口自身不越界 | OOB 读写 |
| D5 **窗 retain 块 + 逃逸检查**（块 RC == 入口值） | 块不因窗在场而释放；借出窗不逃逸 | 悬垂块（RC-0 后窗指向已释放内存） |
| D6 **immortal 空块**（-1 哨兵，跳 len 写） | 空 owner/空窗的合成释放不打 NULL/只读段 | release(NULL) UB / 首次 push segfault |
| D7 **panic = abort** | 锁无复位义务；检查失败后逃逸物不可达 | （前提而非机制） |

结构底座：**块定长内联**——块活则元素区永不动，窗口没有第二根会悬垂的指针；块自描述析构
（RC-0 按块内 len 跑元素 glue）。**注意 D1 的完备性是安全前提**：加锁点/修改面清单漏一处
（比如新增一个跑用户代码的方法没加锁），就是无声的洞——实施时以清单对号（见「实施」）。

**帧与 for-in 的无锁安全**（不依赖 D1 的两处）：帧只读且钉块，过期只是陈旧字节；for-in 的
循环变量保留形（D2）+ 迭代器每步经 owner 重取 + 界检查（D4），期间修改合法但无 UB。

对抗核查（每一行落到上表某条依赖）：

| # | 攻击面 | 拦截 | 结局 |
|---|---|---|---|
| 1 | 回调里 `xs.push` 换块 | D1 锁（修改入口立刻 panic，报警点=肇事调用） | panic |
| 2 | 回调里经别名改（`let saved = xs`） | D1（锁在 owner，别名同对象） | panic |
| 3 | 借出闭包里 `xs.push`/`xs[i] = v`/`clear` | D1（锁贯穿闭包） | panic |
| 4 | 借出期间调 `into_slice`（含别名） | D1（into_slice 是修改面一员） | panic |
| 5 | 借出窗口逃逸（存窗/派生子窗/捕获/零长窗） | D5 逃逸检查（派生窗 retain 块，抓全） | panic |
| 6 | 切片 `contains` 的 `equals` 里窗写释放被查元素 | D2 retain-first（先 retain 再调） | 安全 |
| 7 | 嵌套借出窗写释放 sort 暂存元素 | D2（暂存跨比较器保留形） | 安全 |
| 8 | `retain` 压缩中析构重入修改 | D1+D3（压缩段锁内；放块/腾位形不锁但逐步一致） | panic / 安全 |
| 9 | `clear`/`pop`/`remove_at` 的析构重入 clear/push | D3（腾位先于释放，重入见一致状态） | 安全 |
| 10 | 元素赋值旧值析构重入同槽赋值 | D3（存新→释旧） | 安全 |
| 11 | for-in 体里 `xs.remove_at`/`push`/`clear` | 无锁（by design）；D2 循环变量 + D4 每步界检 + 迭代器经 owner 重取 | 安全，游标语义 |
| 12 | 帧过期读取 / 帧持有中填充换块 | D5（帧钉块）+ D4（窗界） | 陈旧字节，非 UB |
| 13 | 迁移后旧块重复句柄 / 删除后尾部陈旧句柄 | D1 使窗与删除/换块结构性不相遇 | 够不到 |
| 14 | 空 owner/空窗释放 | D6 | 安全 |
| 15 | `into_slice` 后经残留别名改 owner | 掏空先于转移（D3）：别名见 immortal 空壳 | 安全 |
| 16 | 泛型擦除位 drop 块 | NULL dtor 已知洞（在案）；可选块头 dtor 封 | 泄漏，非 UB |

### 性能开销账

**内存账**（64 位；A = 旧 `{len,cap}` Block，B = 独立 transient 字段）：

| 对象 | 今天 | 新 | 差 |
|---|---|---|---|
| `List[Int]` cap-8 owner + storage | 24 + 24 + 8×8 = **112B** | 24 + 32 + 8×8 = **120B** | **+8B** |
| `List[UInt8]` cap-8 owner + storage | 24 + 24 + 8 = **56B** | 24 + 32 + 8 = **64B** | **+8B** |
| `ByteBuffer` cap-N owner + storage | 24 + 24 + N = **48+N** | 24 + 32 + N = **56+N** | **+8B** |
| `StringBuilder` cap-8 owner + storage | 32 + 24 + 8 = **64B** | 32 + 32 + 8 = **72B** | **+8B** |
| `FrozenList[T]` len-N owner + storage | 8 + 24 + N·stride = **32+…** | 8 + 32 + N·stride = **40+…** | **+8B** |
| `String` value + byte block | 16 + 24 + len+1 | 16 + 32 + len+1 | **+8B/block** |
| Slice / iterator value | 24B / 16B | 24B / 16B | 0 |

- **本次独立状态的硬价固定为 +8B/非空 Block**。Control/ARC 不增长，owner、slice、
  iterator 和 len/cap 的值语义不变。malloc 尺寸类取整仍可能把某些 +8B 请求落入
  同一档，但账面与对象布局必须按 +8B 记。
- **最坏场景 = 海量小列表**：`grow_to` 从 0 起 cap=8；10⁶ 个 cap-8
  List[Int] 多出至少约 **8MB 账面块头**，allocator class 可能放大到 +8～16MB。
  `benchmarks/regression/footprint` 同时提供 List[Int]、List[UInt8]、StringBuilder
  三个 10⁶ 对象模式。缓解：尺寸已知的小集合用**定长数组
  `[N]T`**（零块开销）；这是 RC 共享性的价格，不为小对象再开第二种块形。
- 分配次数、增长换块频率、元素步长、String 全部持平；块 RC 操作是原子的（String 跨线程
  要求），按对象生命期计次（建块/换块/放块/借出各一次），不按元素计次，可忽略。

**计算账**（逐机制）：

| 机制 | 新增成本 | 量级 |
|---|---|---|
| 修改入口（全部 mutator） | 查锁（1 load + 分支，锁常态不占，分支预测准） | 纯 push 微循环 ≲3% 上限，实负载 ≲1% |
| 加锁/解锁（借出闭包、带用户代码方法） | 每窗口 2 次字段写（深度 ±1） | 被闭包/回调成本掩盖 |
| for-in | **0**（不查不锁） | 0 |
| `borrow_slice` | 窗口建/销（RC 对）+ 锁 ±1 + RC 读 | ~6 次内存操作/借出，可忽略 |
| `borrow_slice` 调用形态 | 闭包环境 + 间接调用（对比今日直调 `span` 形） | 小块热 io 循环注意批量摊薄；换零拷贝与禁逃逸 |
| 逃逸检查 | 1 次 strong_count 读 | 可忽略 |
| retain-first | 用户代码窗内的元素 +1/-1 对 | 切片 `contains`/sort 暂存按元素计，≲1 对/元素 |
| `s[i]` | 1 次比较 + 1 次定址（vs `xs[i]` 1 检查 + owner 一跳） | 略快 |
| `xs.count()` | owner→块 一跳（今日直读字段） | 热循环把 count 提出循环即消 |
| 元素实参 | 0（保留形 = 现状约定） | 0 |
| `borrow_ptr` | 无 data 字段可少一跳 | 略快 |
| io read/write | 删 `resolve_span` | 略快 |
| 帧读 | 0 拷贝（新能力） | 面向行解析大胜 |

**预算与验收**（实施时用 `benchmarks/` 微基准核对，量具纪律照旧）：

- 纯 `push` 微基准 ≤ 1.05×（查锁一跳）；for-in **零回归**；带真实体的 map/求和类 ≤ 1.03×；
  `s[i]` 遍历与 `xs[i]` 差距 ≤ 1.03×；string_transform 案例不回归（另有在案预算）。
- 足迹按上表验收；10⁶ 小列表密集场景单独抽查。
- 超预算时的优化位（按 profile 取用）：count 提出循环/切片迭代、借用形回调参数（挂起项）、
  槽位置空全免（卫生措施默认只进调试构建）。

## 与公理的关系

- **公理 6**（一种主流表达）：借出/窗口场景只有一种表达——切片；独立 `ListView`/`Substring`
  类型否决（见「替代方案」）。拷贝性由 `as_`/`to_`/`into_` 命名一种拼写承担。
- **公理 7**（替换而非叠加）：替换两样现行规则——① io 的 `span: Range[Int]` 参数形态整体删除；
  ② 「区域操作一律拷贝」的现状被"借出零拷贝 + 拷贝出口"二分替代。String 的 `Bytes` 专属块
  并入统一存储块。
- **公理 3**（显式优于隐式引用转换）**登记一项例外**：`[]mutable T → []T` 是**单向能力收窄**
  的隐式转换。它不是 managed-ref 式引用转换层级（无反向、无叠加层、不产生新身份），是
  Rust 重借用/C# `Span→ReadOnlySpan` 的同型收窄；显式化会让每个只读调用点多一次噪音换零
  能力。登记为例外，不作为先例外推（今后任何隐式转换仍须逐项过闸）。

## 演进

2026-11-16 切片化分析（String 窗口化可行、List 活视图缺兜底）→ 2026-11-24 变换拷贝深研
（Go 式窗口入表示、clone 解钉）→ 2026-11-26 fa415386 落地 String 窗口化 → 同日九点方案
评估（三 UB 洞：句柄 RC 检查/裸指针缓存/可变零拷贝逃逸）→ 四轮收敛：定长内联块替代
"重导出基址"不变量、零拷贝只进不出（frozen 位删除）、Go 静默帧、块头 Int（u32 容量缩水
否决）→ 2026-11-27 补 `into_slice` 消费转移与 API 变更清单 → 同日终轮定案：**修改锁
（预防式 flag）替代版本号**（panic 直接终止无复位义务、锁域只有闭包调用域——当年否决预防式
的前提失效）、**块界删除**（锁使陈旧槽结构性不可达）、retain-first 全称化、for-in 无检查、
帧回字面 Go 静默。→ 2026-11-28 字节面重整（F 节：bytes = `[]UInt8` 命名税则、span 退场、push_slice/push_bytes 切片源形）。本文即终态。

## 替代方案

| 否决项 | 为什么 |
|---|---|
| 用户面 `StringView`/`ListView` 类型 | 撞公理 6/7 + 悬垂 bug 族 + C# Span 禁存教训（2026-11-16/24 研究）；独立视图类型被 `[]T` 替代 |
| 可逃逸活窗 + 存活期禁改（P2/Go 形） | "存了片切片就再也 push 不了"的永久封锁脚枪；P1（借出 + 拷贝出口）替代 |
| 块内 frozen 位 | 随「零拷贝只进不出」失去职责；写死块生而不可变替代 |
| 帧世代号（Frame 类型 + 块字段） | 两处结构买"过期即 panic"；Go 静默（陈旧字节、永不悬垂）替代，切片短命政策压缩暴露面 |
| 侦测式版本号（modCount，步边界检查） | 2026-11-27 被预防式 flag 锁替代（用户定案）：panic 位置=肇事修改点、口径=全修改面、成本更低；当年否决预防式的"漏 reset 永久锁死"前提已失效——锁域只有 std 闭包调用域（无 break/return 出口），panic = abort 无复位义务。版本号的 for-in 检查一并退役 |
| 双界检查（窗界 + 块界） | 2026-11-27 随锁定案删除：窗在场的唯一途径（借出）被锁罩住，陈旧槽结构性不可达——块界是当年"锁缺席"时代的补丁。帧因此回字面 Go 静默（违约 panic 分支消失） |
| 窗写也查锁（借出降为只读 `[]T`） | 否决——`[]mutable T` 借出会失去意义；窗写的危险面（释放旧元素）已由 D2 retain-first + D3 修改纪律覆盖，窗写即借出的授权通道 |
| 自动小窗拷贝阈值 | 2026-11-24 研究否决（split/lines 共享收益优先）；clone 阀替代 |
| 块头 len/cap 用 u32 | 把 List 容量砍到 4G 元素；表示迁移不得缩水能力。Int 替代 |
| String 窗口统一 24B | 每个 String 值 +8B（Token/AST/Json 热点结构膨胀）；2^31-1 政策使 u32 精确，保持 16B |
| 传参位隐式借出糖 | 用户否决——显式 `borrow_slice` 闭包形，借出点可见 |
| 切片放宽 sendable | 用户否决——`[]mutable T` 可别名可变块（竞态），`[]T` 无内容不可变契约；与寿命无关 |
| 切片字面量构造 | 来源必须可追溯（只能从 owner 取） |
| `into_*` 唯一性检查（RC==1） | 「切片不逃逸 + 别名共享对象」使共享缓冲条件不存在；掏空先于转移替代 |
| owner 镜像 len/cap | 双份真相 = 同步 bug 面；count 一跳可接受 |
| 小对象内联（SSO 类块） | 块形统一优先；string-windowing 研究已列为后置优化候选 |
| 块头存 dtor 指针（+8B） | 可封泛型 TypeVar NULL-dtor 泄漏洞；默认不加（与 `__koral_Dtor` 协议一致），留作独立小项 |
| `with_slice` 拼写 | `with_*` 当时被 `with_capacity` 构造器族占据（×14，2026-12-04 已并入 `new(capacity =)`），易误读成构造器；`borrow_slice` 归 `borrow_ptr` 非持有访问族 |
| `sub` 取子区间拼写 | 撞 `Sub` 算术 trait（全数值族 20+ 实现）；`s[a..<b]` 下标形是唯一切片子区间表达 |

## 风险与未决

- **锁税实测**：纯 push 微循环预算 1.05×（查锁一跳）、for-in 零回归；超差先查锁字段是否与
  owner 同缓存行。
- **小列表足迹**：+16B/非空容器在"海量小列表"负载下可见（+18%@cap 8，取整后可差一档）；
  统一 Block 增加 transient 字段后，本次增量固定为 +8B/Block；std 内部该类负载
  （如语法树邻接）迁移后按 10⁶ 对象 footprint 实测。
- **锁覆盖清单的完备性**（安全前提 D1）：加锁点/修改面是**清单式**的——新增"跑用户代码的
  方法"或"修改操作"而没进清单 = 无声的洞。实施与后续 std 扩展都要对清单对号；建议给
  两类清单各留一个回归钉（清单外方法跑用户代码能改表 = 失败）。
- **实施正确性前提三项**（漏一项即非 UB 级事故）：borrow_slice 的 self 保留跨调用（锁释放
  与逃逸检查读 owner，闭包放走外部引用不得带走它）；空 owner/空窗用 immortal 空块而非
  null 句柄（否则合成释放算 `NULL - sizeof(Control)`）；retain-first 进全部跨用户代码元素
  持有点（切片方法/sort 暂存/回调实参/循环变量）。
- **泛型擦除 NULL-dtor 泄漏**（在案）在统一块下泄的是元素而非块本体；可选块头 dtor 封堵。

## 实施

实现已按 P0–P4 全部落地；下列条目是已生效的实现形态与后续维护看护点，逐期落点与性能实测在
[`../implementation/slice-design-implementation.md`](../implementation/slice-design-implementation.md)。

- **类型拼写 `[]T` / `[]mutable T` 落五面**：koralc 解析器+AST、compiler-reference 解析器+AST、
  `toolchain/koral-syntax`（koralfmt CST/打印/宽度估计与 doc 生成 destructures）、
  `docs/guide/grammar.bnf`、`tests/compiler-cases/`——漏 koral-syntax 会被语料门拒收。
- **运行时**：新增 strong_count 读取助手（逃逸检查用）；块 alloc intrinsic 统一
  （Control+len+cap+transient_depth 初始化，drop glue 复用现有 `__koral_Dtor`
  释放点单态化）；immortal 空块常量
  （**strong = weak = -1**、len = cap = transient_depth = 0）供空 owner/空窗持用——放**可写段**，
  且增长/放块路径对负数哨兵**跳过 len 写**（双保险，跳写是承重条款）；不引入 release 的
  NULL 早退。
- **borrow_slice 的 self 保留形**：调用期间持 owner +1（锁释放与逃逸检查读 owner，闭包里
  放走外部引用不得带走它）——borrowed-self 优化不得覆盖此方法。
- **修改锁的加/解点与查锁点**：加锁只在 std（借出闭包、带用户代码方法全程、批量释放压缩段，
  深度 ±1 配对）；查锁进**全部**修改入口（含别名可达的 mutator、下标写、into_* 一族）——
  两类清单对号入座，各留回归钉。
- **retain-first 发射要求**：切片方法的用户代码调用前 retain 元素；`sort`/`sort_by` 暂存跨
  比较器保留形；回调实参/循环变量保留形（现状约定）。
- **窗口访问只发自身 len 界**（`i < w.len`，越界 panic）——无块界；迭代器每步经 owner 重取。
- **下标规则**：`[]` 是内建规则（[`design-axioms.md`](design-axioms.md) 拒绝清单登记），
  增补切片读写与 `s[a..<b]` 区间形（仅切片有区间下标）；同步更新该行登记。
- **纯度/槽装载消去分析**：窗口写必须判不纯（否则借用实参消去配 UAF）——
  `subscript_sibling_grow_guard` 一族四闸覆盖窗口下标。
- **List/ByteBuffer/FrozenList 表示重构**：裸 ptr → 块句柄 + 修改锁；`Drop`/增长/清理路径
  按本文化解构与修改纪律改写；双编译器镜像 + 六步验证链照走。
- **panic 文案**：锁违规/逃逸/越界三类新 panic 按 panic 锚点规则定锚点（锁违规的锚点 =
  肇事修改调用点）；文案两编译器逐字一致。
- **基准**：`benchmarks/` 增 push/for-in/map/slice 遍历/小列表足迹案，按「性能开销账」预算看护。
- **文档同步**：已完成 [`design-axioms.md`](design-axioms.md) `[]` 覆盖行、
  [`std-api-design.md`](std-api-design.md) as_/to_/into_ 命名契约与
  [`../guide/document.md`](../guide/document.md) 用法节。
