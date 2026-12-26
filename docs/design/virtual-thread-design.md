# 虚拟线程：栈足式执行体 · 两种创建 · 平铺线程组

> **Status**：Implemented · 2026-12-04（模型决议 S1–S4 全部落地，见实现记录「落地记录」）——创建面定为 **`Task.parallel` / `Task.concurrent` 两种**（函数类型区分 sendable / 普通闭包），执行面定为**平铺线程组**（无树、组内封闭、全员线程稳定）。2026-12-02 定稿并已落地 P0–P3 的迁移式模型在本决议下**重塑语义面**：Q1 唤醒即迁移反转、`pin` / `set_os_thread` / `run_blocking` 退役（见「决议记录」）；栈、平台后端、park 型等待层、身份统一等落地机制全部沿用。
> **范围**：虚拟线程执行模型（栈足式栈、两种创建、调度与阻塞点挂起）、执行身份统一（main / parallel / concurrent / foreign 四入口）、CFFI 契约、与并发安全与同步五级分层的接口；**平台面：Windows / Linux / macOS 三平台同为一等目标**。
> **体裁**：设计文档 —— 记决定与取舍，不记执行过程。
> **用法**（用户向）见 [`../guide/document.md`](../guide/document.md) 与 [`../guide/document-zh.md`](../guide/document-zh.md)；std 具体 API → [`../api/std/modules/async/index.html`](../api/std/modules/async/index.html)。
> **术语**：本文「线程」若无限定词，指**虚拟线程**；「OS 线程 / 承载线程」指内核线程。

## 摘要

Koral 的执行体统一为**虚拟线程**：栈足式（与 OS 线程同一套栈策略，默认 8MB）、每条独占一条完整真栈、在阻塞点由运行时挂起与让出。**一切 Koral 代码都跑在虚拟线程上**——`main` 体、`Task.parallel` / `Task.concurrent` 创建的执行体、C 线程回调进来的导出函数，无一例外。创建只有两种：

- **`Task.parallel(sendable fn)`**：开一条**新 OS 线程**，执行体跑在上面——与调用者**真并行**、独占线程、线程亲和能力合法（亲和值体内创建）。捕获必须 sendable（闭包跨线程）。
- **`Task.concurrent(fn)`**：在**本线程组**内再放一个执行体——与同组兄弟**串行交错**（并发不并行）、普通闭包即可（捕获可非 sendable，封闭在组内）。

两者同权重：都是虚拟线程、同样式栈、同一套句柄/身份/挂起机制。区别只在**有没有自己的线程**。执行体不出自己的线程（组内封闭）——TLS 因此稳定（兄弟共享一块），`pin` 之类的绕坑 API 失去存在理由而退役。语言语义零改动：不引入 async/await 染色，`sendable` 并发安全规则原样适用，编译器改动收敛到创建 intrinsic 的落点。

## 背景

**动机**（2026-12-02 三条裁定，全部保留）：① **栈不缩小**——与线程同一套栈策略，CFFI 零配合（C 在真栈上递归、取址、回调、longjmp 全部无感）；② **执行体统一**——身份、名字、溢出报告、析构归属、初始化链一套逻辑；③ **规模化阻塞并发**——万级任务/连接不占万级内核线程。

**模型演进（2026-12-03）**：迁移式模型（Q1 唤醒即迁移）落地 P0–P3 后的设计复盘暴露两个结构性问题——`pin_current_thread` 是命令式补丁（承诺不可见、时机性、可组合性差），迁移换来调度自由却让 TLS/线程身份永久失稳。对七种线程模型流派（Go LockOSThread 命令式钉、Swift 隔离标注、Erlang 无亲和建模、Rust 值限定、Java ScopedValue/Loom 教训、Crystal 执行上下文、BEAM 减量计数）逐条评估后的结论：**亲和承诺的正确位置是执行体创建处，不是函数签名（否决函数级染色），也不该是运行时调用（pin）**；迁移可以整体退役，换来全员线程稳定。命名裁定 `Task.parallel` / `Task.concurrent`：取教科书本义（真并行 vs 并发交错）、对称同权重（两者的执行体同为足栈虚拟线程）；曾议 `Task.thread` / `Task.isolated` 因不在同一对称框架被否。

**判据**（[`design-axioms.md`](design-axioms.md)）：阻塞 API 保持一种拼写（公理 6）、局部可推理（公理 9：调用点看不出「会不会跳执行体」——两种创建都是显式声明，无隐式 hop）、复杂度收在运行时与库作者侧（公理 4）。

## 非目标

- **不缩小栈、不做栈拷贝 / 分段栈 / 栈迁移拷贝**。栈是真栈，指针进出栈稳定；这就是选它不选 Loom 式续体的原因。
- **不引入 async/await / 协程语法**，不做 actor 模型（actor 的底座是 `Task.concurrent` 组，形态仍是「线程内私有状态 + sendable 消息」，[`concurrency-design.md`](concurrency-design.md)）。
- **不改变 `sendable` 语义**。跨界四条路、对象锁、五级分层、Drop 契约全部原样；创建面新增的只是「普通闭包捕获 = 封闭在组内」这一条既有精神的执行体版。
- **不做执行体迁移**（2026-12-03 决议）。执行体终生在自己的线程组内——这是 TLS 稳定与组内封闭的来源。
- **不做时间片抢占**（首期）。切换只发生在阻塞点挂起/唤醒与显式 `yield_thread()`；公平性（safepoint/减量计数预算）留独立轨道。
- **不透明挂起 foreign 调用**。C 调用阻塞就是阻塞整个线程组（出路见「CFFI 契约」）。
- **不做百万级并发**。同栈大小的内存代价是每条虚拟线程几十 KB 实驻。
- 不改 panic 契约（打印 + `abort()`、无栈展开、跨导出边界同形，[`cffi-design.md`](cffi-design.md)）；不改 RC / Drop / weak 语义。

## 方案

### 两种创建（核心）

| | `Task.parallel(sendable fn)` | `Task.concurrent(fn)` |
|---|---|---|
| 承载 | **新 OS 线程**（独占；本线程组的第一个执行体） | **本线程组**（当前执行体所在线程的组） |
| 函数类型 | **sendable 闭包**（捕获跨线程，必须 sendable） | **普通闭包**（捕获可非 sendable） |
| 捕获规则 | 非 sendable / 线程亲和值**体内创建**（GL context、COM 对象本来就要求在目标线程创建；v1 不提供「把现成可变对象送进新线程」的通道，搬移检查留 v2） | 非 sendable 捕获**封闭在组内**：`Task` builder 自身非 sendable，值与 builder 都不得离开线程组 |
| 并行性承诺 | 与调用者**真并行**（不同硬件级同时执行） | 与同组兄弟**并发不并行**（串行交错，挂起点互让） |
| 线程亲和 | ✅（TLS 稳定、亲和 FFI 合法） | ⚠️ 线程稳定但**与兄弟共享**（见 TLS 契约） |
| 成本 | **一条命令 = 一条 OS 线程**（线程创建 + 足栈；文档写死成本，海量轻活不走这里） | 足栈虚拟线程一条（微秒级创建） |

两者的执行体**同权重**：都是足栈虚拟线程、同一套句柄（`Thread`：wait/try_wait/detach）、同一套身份（id/名字）、同一套挂起机制。`Task` 是未提交闭包的 builder，不能进入 Channel、sendable closure 或共享对象；`spawn()` 后的 `Thread` 已绑定目标线程组并且可以跨线程 wait/cancel/replay。`Task.concurrent` 就是「往本组再放一体」，`Task.parallel` 就是「开条线程放一体」——创建点一眼辨 kind，零运行时旗标、零函数级染色。

**海量并发的形态 = 库层池**（原三档里「池化 Parallel」降级为库模式）：N 个 `Task.parallel` 工位 + 各自组内的 detached concurrent 子体 + 全局工作队列（sendable 闭包 = 数据）——工作项旅行而非执行体迁移。公开 `Task` 是待绑定 builder，不参与池工作项的组内提交：工位收到 sendable work item 后，直接通过内部 low-level detached `spawn_concurrent` 创建同组执行体，避免每项额外 `Thread` / `ThreadCompletion` / `CancellationState` / `AtomicInt`。`PoolThread[T]` 的完成与取消状态仍是提交者需要的那一份，不是 joinable task execution handle。`TaskPool.spawn` 返回可 wait/cancel 的 `PoolThread[T]`，`try_spawn` 区分队满与 pool closed，`run` 是 spawn + wait。公开 `capacity` 仍是有界队列深度；Drop 后 detached 不取消。`item_stack_size` 是并发密度旋钮（小栈 + 诚实溢出 panic）。

### 平铺线程组（无树）

- **一条 OS 线程 = 一个组**：其上一组虚拟线程 + 一个协作调度循环（挂起/让出即换下一个跑）；执行体之间**平铺**——谁创建的只是出生记录，不产生生命周期义务。
- **调度是组内协作的**：parallel 体 yield/挂起 = 给同组兄弟让路；全组挂起时线程睡在事件循环/等待点上；唤醒回**本组**（不迁移）。
- **生命周期两条规则**：① 执行体 = 句柄管——join 等**本人**返回（parallel 体跑完只是本人结束，兄弟继续跑），detach 放手；② 线程/组 = **组内执行体归零即回收**——没有「根退出带走子体」的问题，因为没有根。进程退出仍是硬截止（main 返回 = 全灭）。
- **挂起不占线程**：执行体在阻塞点挂起，线程跑兄弟——规模化阻塞并发的机制不变（足栈 + 挂起，不占内核线程数的是执行体而非承载）。

### 执行体形态

一条虚拟线程 = **完整策略栈** + **寄存器上下文** + **身份**（id、名字、状态字）。栈按统一策略分配（[`std/koral_runtime.h`](../../std/koral_runtime.h) 的 8MB 默认 / 64KB 下限 / 页取整）。同组内默认大小的 concurrent 体走尺寸分桶 slab：每块一次预留四个固定槽。Windows 槽首用只提交顶端可写页与其下三页 `PAGE_GUARD`，之后和独立栈走同一套 TEB StackLimit 增长；槽归还时保留 live StackLimit，复用只串空闲链，不做 `VirtualFree(MEM_DECOMMIT)`。POSIX 槽同样保留预留区，只在底页建 `PROT_NONE` guard，归还/再取零 VM 调用；组注销时整 slab 释放。自定义栈大小以及 `main`/parallel 入口仍走独立映射。**parallel 体的栈即其线程上第一个执行体的栈**，组内默认 concurrent 槽共享每组 slab，同组仍共享一条 OS 线程。

同组高水位按「并发峰值 × 一个槽尺寸」记账，组在峰值后保留这些槽；POSIX 仍由 OS 按触页计费，Windows 槽首租时一次提交整个固定槽，`StackLimit` 固定在槽底。**栈溢出**沿用 guard 页 + altstack（POSIX）/ SEH 过滤器（Windows），报告 `Panic: stack overflow (thread: NAME)`、NAME 即虚拟线程名。

### 执行身份统一（四个人口，一个模型）

| 入口 | 形态 | 承载 |
|---|---|---|
| 程序入口 | main 虚拟线程跑全局初始化 + 用户 `main` 体；main 体所在线程组即根组 | 进程主线程；栈不足策略时的 hop 保留 |
| parallel 入口 | `Task.parallel` = 新 OS 线程 + 其上第一个虚拟线程 | 独占该线程 |
| concurrent 入口 | `Task.concurrent` = 本线程组加一个虚拟线程 | 与兄弟共线程 |
| foreign 入口 | C 线程调用导出的 Koral 函数 = 该 OS 线程上懒创建一条虚拟线程（其组即该线程的组） | 绑定该 OS 线程 |

身份语义统一：`current_thread_id()` 返回虚拟线程 id；线程名、溢出报告、`Lazy.init_owner` 自依赖判定、全局初始化链随虚拟线程走。OS 线程 id 的查询留给 FFI 层。

### 平台矩阵（Windows / Linux / macOS 三平台一等）

| 关注点 | Windows | Linux | macOS |
|---|---|---|---|
| 上下文切换 | **Windows asm**：x64 用 Microsoft ABI 非易失集 rbx/rbp/rdi/rsi/r12–r15/xmm6–15 + MXCSR + x87 CW；ARM64 用 AAPCS64 callee-saved 集与 x18 TEB；两者都手工维护 TEB StackBase/StackLimit/DeallocationStack（Go 同款） | per-arch asm（x86_64 SysV / arm64 AAPCS64） | **同一份 per-arch asm**（Darwin 与 Linux 的 callee-saved 约定同形） |
| 栈分配 | slab 与独立/自定义统一：`VirtualAlloc` 预留 + 仅顶页和 3 页 `PAGE_GUARD` 提交，TEB StackLimit 按页增长 | 同组默认：slab + `PROT_NONE` guard；其它：独立 `mmap` | 同组默认：slab + `mprotect` guard；其它：独立 `mmap` |
| 页粒度 | 64KB 分配粒度 | 4KB（arm64 可能 16/64KB） | **Apple Silicon 16KB**——取整一律 `sysconf(_SC_PAGESIZE)` |
| 溢出检测 | 内核栈增长给 `EXCEPTION_STACK_OVERFLOW`；入口 trampoline 的 SEH 帧解卷到栈顶跑报告 | SIGSEGV + sigaltstack + 栈界登记 | SIGSEGV **与 SIGBUS** + altstack + 栈界登记 |
| 栈界判定 | TEB 三字段随上下文手工存取（StackLimit 为活值） | 查虚拟线程栈界登记 | 同 Linux |
| main 栈策略 | PE 头 1MB → hop | `ulimit -s` → hop | 同 Linux |

跨平台推论照旧：POSIX 双平台共用一份 per-arch asm（共三份 asm 覆盖三平台）；altstack 是 OS 线程的（每条线程装一份）；main-hop 逻辑保留。

### 调度（2026-12-03 重塑：每线程组，不迁移）

> 换出协议与无隙等待两条协议原样沿用（P1 实现期定死，实现记录有其来历）：
>
> 1. **换出协议**：上下文只有在寄存器状态**完整保存后**才可入队——`park_state` 三值（running / parking / parked），park 置 parking 后换出，收尾器观察 permit 决定入队或标 parked；unpark 对 parked 直接入队、否则置 permit。yield = 「permit 自置 + park」。
> 2. **无隙等待**：「读 outcome → 置 parking」与唤醒方 claim+unpark 同锁串行，不留丢失唤醒窗口。

- **每线程组队列**（替换全局运行队列 + 唤醒即迁移）：执行体的 runqueue 属于它的线程组；unpark 唤醒回**本组**并踢醒该线程。协作式调度：组内执行体让出/挂起即换下一个。
- **唤醒源**：定时器线程（最小堆 + unpark）仍为独立服务；网络/进程 I/O 改为每组惰性 poller。组线程空队列时自行等待 epoll/kqueue/IOCP，外组唤醒只向目标组投 kick。就绪与定时器都落到目标执行体的本组队列。
- **线程回收**：组空（执行体全部结束）即回收线程；挂起中的执行体计为活体，线程睡在等待点不回收。
- **阻塞的分档契约**（替换 run_blocking 补偿）：parallel 体阻塞 = 只占自己的线程（合法，这正是它的用途）；concurrent 体做不可挂起的阻塞（同步文件 IO、DNS、foreign 长调用）= **拖住整组**（契约写明：重活/长阻塞走 `Task.parallel`，或库层卸载）；可挂起等待（socket/pipe/eventfd/inotify/pidfd/进程退出/Channel/定时器/锁）照常让线程跑兄弟。原 P3 对 getaddrinfo 的自动补偿改为契约；waitpid 与 read_all_pipes 已进 poller，不再是不可挂起长尾。
- **协作式公平性**：不挂起的计算独占本线程（组内兄弟停摆）——与「不做时间片抢占」同一条代价；CPU 重活的正宅是 `Task.parallel`。

### 阻塞点（挂起面）

**挂起改造照旧**（Q5 裁定不变）：`Mutex.lock`、`MutexCondvar.wait`、`SharedMutex` 双锁、`Semaphore.acquire`、`Channel.send/recv`、`LatchGate.wait`、`Lazy` 等待发布、`Thread.wait/try_wait`、`Timer/Ticker.wait`、`sleep` 全部 park 型，API 拼写不动。短临界区（容器内部存储锁、L1 对象锁）保持自旋不变。**组内 poller** 负责 socket、pipe、eventfd、inotify、pidfd/进程退出等非阻塞等待，注册按 parked body 的 home group 划分；对象换组时下一次等待才在新组登记。

### CFFI 契约

- **C 在真栈上跑**：递归、回调进 Koral（foreign 入口自动有虚拟线程上下文）、导出函数的 panic=abort 契约，全部无感、零配合。
- **C TLS 是线程组的、稳定不漂移**（2026-12-03 契约换脸）：执行体终生在同一条 OS 线程上，C TLS 对它是稳定的——但**同组兄弟共享同一块 C TLS**（是「每线程命名空间」，不是「每执行体私有」）。要真隔离走 `Task.parallel`（独占线程）；组内的请求/trace 上下文继续显式传参或传消息。
- **阻塞的 foreign 调用阻塞整个线程组**（任何一期都不透明挂起 C 调用）：contract 写明；出路 = `Task.parallel`（独占线程随便阻塞）。
- **线程亲和的 C 库**（COM STA、GL 上下文、OpenSSL 错误队列一类）：`Task.parallel` 体内创建、体内使用——亲和值不出线程（封闭规则）。

### 与并发安全的关系

`sendable` 的「线程内私有状态」读作「**虚拟线程内私有**」——非 `sendable` 状态随执行体走，隔离性不变。跨界四条路（闭包捕获、字段、全局量、通道）与全部检查点不变。创建面的两条新规则是既有精神的执行体版：

1. `Task.parallel` 的闭包**跨线程** → 捕获必须 sendable（跨界四条路之「闭包捕获」）；
2. `Task.concurrent` 的闭包**不跨线程** → 捕获可非 sendable，但**值不得逃出线程组**（经共享或通道传给组外 = 逃逸，照旧查 sendable）——组内兄弟共享非 sendable 免锁（同线程串行，数据竞争构造上不可能），这是 actor 底座的静态版。

[`concurrency-design.md`](concurrency-design.md) 是正本，本设计只加「创建面两规则 + 组内封闭」。

### 与同步语义五级分层的关系

L1–L5 语义与死锁责任表不变。L1 自旋退避的 `yield_thread()` = 让出线程给同组兄弟；L4 `init_owner` 与全局初始化链按虚拟线程 id 判定（同执行体重入才是环）。

### API 面

- **创建**：`Task[T].parallel(sendable fn)` / `Task[T].concurrent(fn)`；T 为
  sendable 的单项完成值（命名、栈配置等旋钮随 builder 链延续）。
- **句柄**：`Thread[T]`；`wait(): Result[T]` 与
  `try_wait(): Result[Option[T]]` 重放完成值；detach/id/name 维持既有语义；
  `cancel` / `cancel_after` 请求 cooperative cancellation。
- **词法 scope**：`run_task_scope` 登记由它创建的异构 Thread，body 返回后进入
  `Open -> Draining -> Sealed` drain；body Result.Error 自动 cancel sibling，但不
  聚合异构 result。公开 TaskScope 只在 body 的 `Open` 阶段授予 authority；内部
  Task wrapper 在 scoped child 执行期间按 virtual-thread id bind 私有 descendant
  token，使 parallel/concurrent child 可继续动态 fan-out。普通 task 或已完成 child
  仅持有逃逸的公开 handle，不能在 Draining 靠其它 pending branch 续生任务。token
  不是 TaskLocal，不改变公开 Task closure API。详见
  [`task-lifecycle-design.md`](task-lifecycle-design.md)。
- **退役**（2026-12-03）：`pin_current_thread` / `unpin_current_thread`（迁移没了，坑没了）、`Task.set_os_thread()`（= `Task.parallel` 的旧名）、`run_blocking`（补偿对象「共享池」不存在了）、`KORAL_WORKERS`（池配置转库层）。
- **编译器触点**：创建 intrinsic 双镜像（parallel / concurrent），koralc + compiler-reference 两侧同批改——仍是本设计唯一的编译器触点。
- **Cancellation state 是运行时专用字段，不是 TaskLocal**。它只承载取消原因与
  parent link；组内 C TLS 仍不存请求上下文。

## 决议记录（2026-12-03，本轮设计复盘）

真实取舍，按讨论顺序归档：

- **函数级标记否决**：曾议 `thread_bound fn` 签名染色 + 检查型传染——染色经济学与 `sendable` 相反（sendable 是正向普遍属性、例外迁就默认；线程亲和是稀缺属性，函数级传染是稀缺往普遍**反向扩散**，收敛终点 = 全调用链绑定 = 放弃可扩展性），比 async 染色更糟（async 传染收敛方向无害）。hop 型（Swift 跨隔离自动跳）同否：Swift 的 hop 有 actor 串行化红利兜底，纯亲和 hop 零收益。**教训**：函数级承诺的前提是「函数有独立执行位置」——async 有，亲和没有；亲和的自然单位是执行体创建处。
- **三档收口为两种**：参照 Crystal 三执行上下文（Concurrent / Parallel / Isolated）评估后——Isolated（一线程一 fiber 独占）与「新 OS 线程上的 parallel 体」语义重合，独立成档无增量，**并入 parallel**；原「池化 Parallel」（M:N 迁移池）**降级为库模式**（全局工作队列 + N 个 parallel 工位 + 组内 concurrent 子体；拉取式派发替代执行体迁移）。
- **迁移退役（Q1 反转）**：全员线程稳定是组内封闭的直接推论，换来 TLS 稳定、pin 退休、CFFI 亲和免费；代价 = 唤醒级负载均衡消失（唤醒回本组），长驻 IO 体的均衡改由**事件级派发**（工作项旅行）承担。原 Q1(b) 的「绑定不给正确性」论证在「封闭组内共享非 sendable」的新规则下失效——封闭正是正确性来源。
- **命名**：`Task.parallel` / `Task.concurrent`（用户裁定）——教科书本义（真并行 vs 并发交错）、对称同权重（两者的执行体同为足栈虚拟线程、内存占用同级）。曾议 `Task.thread`（成本最诚实）/ `Task.isolated`（Crystal 同款）被否：不在同一对称框架内。成本陷阱由文档契约扛（一条命令一条线程）。
- **平铺无树**：曾议「线程树 + 根退出生命周期」——伪问题，spawn 的来源关系不产生生命周期义务；执行体平铺、句柄各管各的、组空收线程。
- **v1 亲和值体内创建**：`Task.parallel` 只收 sendable 闭包，GL/COM 类亲和值在体内创建（实践常态）；「把现成可变对象送进新线程」需要捕获搬移检查（受限 move），留 v2 备选。
- **组内 Channel 放宽**：封闭规则一条覆盖共享与传递——非 sendable 值不得离开线程组，组内经通道传给兄弟合法。

## 决议记录（2026-12-02 原稿，部分反转）

条目号保留作引用锚；裁定细节见 git 历史。**有效**：Q2 协作式（公平性走独立轨道）、Q5 等待层挂起化、Q6 分期、Q8 `current_thread_id` 语义、Q9 停摆兜底（run_blocking 已退役，改契约后的兜底语义见「调度」）、Q11 栈界登记、Q12 main-hop、Q13 专用计时线程、Q14 fork 契约、Q17 mac 提交后用户验证。**反转/退役**：Q1 (b) 唤醒即迁移 → 退役（见上）；Q7 `set_os_thread` → 退役（并入 `Task.parallel`）；Q10 的 Fiber 退路已触发执行（Win64 asm + 手工 TEB，现行后端，见实现记录）。

## 方案评估

### 好处

1. **规模化阻塞并发**：万级 parked 执行体不占万级内核线程；创建成本微秒级。
2. **执行体统一**：main / parallel / concurrent / foreign 一个人口逻辑——身份、名字、溢出报告、析构归属、初始化链全收敛。
3. **CFFI 无感且亲和免费**：C 在真大栈上跑零配合；执行体线程稳定 → C TLS 稳定、线程亲和的 C 库正大光明可用（迁移模型里这是坑，现在是契约）。
4. **语言零复杂度**：无染色、无第二种调用纪律（两种创建都是显式声明）；`sendable`/对象锁/五级分层沿用；编译器改动 ≈ 0（创建 intrinsic 例外）。
5. **承诺在声明处**：kind = 创建函数 + 函数类型，一眼可辨；「忘 pin」类静默竞态从模型里消失。

### 代价与风险

1. **迁移退役的调度自由损失**：唤醒回本组，热点执行体困在忙线程上——事件级派发（库层）是补位，但长驻 IO 体的唤醒级均衡没了。万级连接场景的形态从「长命 handler」转「工作项 + 短命体」。
2. **协作式公平性**（不变）：不挂起的计算独占本线程，组内兄弟停摆；无时间片。重活走 `Task.parallel` 是契约不是保险。
3. **同栈大小的内存账**：同组默认槽按并发峰值保留；高水位约为峰值 × 槽尺寸，POSIX 按触页实驻、Windows 首租即提交整槽。万级仍可行不等于该高水位无成本，避免以更长寿的任务池无限抬高峰值。
4. **并发体阻塞拖整组**：同步文件 IO / DNS / foreign 长调用在 concurrent 体里会停摆整组——契约 + `Task.parallel` 出路，消除不了。
5. **运行时改造量**：全局队列/唤醒迁移退役 → 每线程组队列 + 线程回收；创建 intrinsic 双镜像；退役清算。位置符合公理 4（复杂度在运行时侧），但调度器是一次结构性改写。
6. **per-platform 验证面**（不变）：macOS 实测滞后到提交后（Q17）。

### 与替代路线的对比

- **vs async/await**：染色破坏局部可推理（公理 6/9）；已被否决（见决议记录）。
- **vs Go 式小栈 / Loom 式栈拷贝**：与 CFFI 不兼容 / 需 GC 协作——否决理由不变。
- **vs 迁移式 M:N（2026-12-02 原案）**：换调度自由为线程稳定；TLS/亲和从「坑」变「契约」，pin 退休；代价是唤醒级负载均衡移交库层。本轮裁定取后者。
- **vs 1:1 全隔离**：`Task.parallel` 即此形态 + 组内并发的表达力（`Task.concurrent`）是纯增量。

### 与其它语言的横向定位（2026-12-02 组合对比，2026-12-03 修订）

| 维度 | Go | Rust | Swift | Java/Loom | C# | **Koral** |
|---|---|---|---|---|---|---|
| 阻塞拼写（无 async/await 染色） | ✅ | ❌ async 染色 | ⚠️ Task 包装 | ✅ | ❌ async 染色 | ✅ |
| 规模化并发（不占内核线程） | ✅ 小栈 goroutine | ⚠️ 无栈 future（靠 tokio） | ⚠️ | ✅ 虚拟线程 | ✅ | ✅ 足栈虚拟线程 |
| 类型级数据竞争自由 | ❌ 约定 + 检测器 | ✅ Send/Sync | ⚠️ Sendable（严模式渐进） | ❌ | ❌ | ✅ 声明处 sendable |
| 自动同步 | ❌ | ❌ 手写 Arc\<Mutex\> | ❌ | ❌ | ❌ | ✅ safe 锁形态 |
| 线程稳定（TLS / 线程亲和） | ❌ 迁移 + LockOSThread 补丁 | ✅（1:1 / LocalSet） | ❌ executor 跳 | ❌ 迁移 + JEP 491 消钉 | ❌ SynchronizationContext | **✅ 全员线程稳定（组内封闭）** |
| CFFI / 互操作 × 执行体 | ⚠️ cgo 系统栈中转 | ⚠️ async 桥接 | ⚠️ | ⚠️ JNI pin carrier | ⚠️ | ✅ 真栈零配合 + 亲和免费 |
| 负载均衡 | ✅ 抢占 + 偷取 | ✅ 池偷取 | ✅ | ✅ 工作偷取 | ✅ 线程池 | ⚠️ 事件级派发（库层） |
| 公平性 / 抢占 | ✅ 异步抢占 | ⚠️ 协作 | ⚠️ 协作 | ✅ safepoint | ✅ OS 抢占 | ❌ 协作（重活走 parallel） |
| 成本透明度 | ⚠️ goroutine 廉价共识下的阻塞陷阱 | ✅ thread/future 分明 | ⚠️ | ⚠️ | ⚠️ | ✅ kind = 成本（parallel = 线程） |
| 承诺位置 | 运行时调用 | 类型（传染） | 标注（hop） | 透明（隐藏的钉曾烧生态） | 隐式捕获（反面教材） | ✅ 创建处 + 闭包类型门 |
| 栈 / 内存 | 小栈拷贝增长 | 无栈状态机 | 无栈 | 堆帧（GC 世界） | 无栈 | 足栈（CFFI 的价） |

**别家凑不齐的组合**：① 同步拼写 × 类型级竞争自由 × 自动同步 × 线程稳定四件同框——全员线程稳定一列只有 Koral 与 1:1 的 Rust 拿满，而 Rust 没有规模化轻执行体；② CFFI 亲和免费：TLS/线程亲和从各家的坑（cgo 警告、JNI 钉、SynchronizationContext）变成契约；③ kind 即承诺：创建函数 + 闭包类型一眼辨 kind 与成本，Java 的「隐藏的钉」与 C# 的「隐式捕获」两课都被绕开。

诚实的另一面：负载均衡降级为库层派发（唤醒级迁移让给了线程稳定）；协作式无抢占（与 Swift/tokio 同档，重活靠契约分流）；足栈内存效率输 Go 小栈、更输 Rust 无栈；数据竞争自由不含死锁自由与逻辑原子性；生态与成熟度对全部对手处劣势。

## 风险与未决

| 项 | 说明 | 对策 |
|---|---|---|
| 迁移退役的负载均衡 | 长驻 IO 体唤醒回本组，热点困忙线程 | 事件级派发（库层池/工作队列）；重活走 `Task.parallel` |
| 并发体阻塞拖组 | 同步 IO/DNS/foreign 长调用 | 契约 + `Task.parallel` 出路 |
| 协作式公平性 | 不挂起计算独占线程 | 契约（重活走 parallel）；safepoint/减量计数留独立轨道 |
| 调度器改造 | 全局队列 → 每线程组队列 + 线程回收 | 实现记录的协议（换出/无隙等待）沿用，只换队列拓扑 |
| macOS 实测滞后 | 提交后用户验证（Q17） | 验收项照列（arm64 asm / SIGBUS / 16KB 页） |

**未决（不阻塞）**：捕获搬移（v2）；抢占轨道排期；观测面（dump/计数）；栈缓存复用。

## 实施

落地机制盘点（详见 [`../implementation/virtual-thread-implementation.md`](../implementation/virtual-thread-implementation.md)）：**沿用**——P0 足栈核心与三平台后端（Win64 asm+TEB / SysV / arm64）、P1a park 型等待层与两条协议、P1b 身份统一与句柄、延迟 close 篱笆、bug 类 1–9 修复；**退役**——pin API、`set_os_thread`、`run_blocking` 补偿（含 getaddrinfo 自动包装）、单进程 reactor 线程、唤醒即迁移/全局队列/`KORAL_WORKERS`；**改造**——创建 intrinsic 双镜像（parallel/concurrent）、调度器及 poller 每线程组化、`Task.parallel`/`Task.concurrent` API 面、阻塞契约与 TLS 契约文档化。分期见实现记录「模型决议的实现影响」。
