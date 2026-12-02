# 虚拟线程：栈足式执行体 · 统一执行身份 · 阻塞点调度

> **Status**：Accepted · 2026-12-02 · P0/P1a/P1b 已落地（开发侧 Windows + WSL 实测；mac 待提交后用户验证，Q17）——大分叉 Q1/Q5/Q7/Q10/Q17 已逐条裁定，二阶项按各条建议收口（见「实施前待澄清问题」）；Q10 的 Fiber 退路已触发并执行（见该条）
> **范围**：虚拟线程执行模型（栈足式栈、调度、阻塞点挂起）、执行身份统一（main / 任务 / OS 线程 / foreign 入口）、CFFI 契约、与并发安全与同步五级分层的接口；**平台面：Windows / Linux / macOS 三平台同为一等目标**（用户裁定 2026-12-02，见「平台矩阵」）
> **体裁**：设计文档 —— 记决定与取舍，不记执行过程。
> **用法**（用户向）：落地时补 [`../guide/document.md`](../guide/document.md) 与 [`../guide/document-zh.md`](../guide/document-zh.md)；std 具体 API → [`../api/std/`](../api/std/)。
> **术语**：本文「线程」若无限定词，指**虚拟线程**；「承载线程 / OS 线程」指内核线程。

## 摘要

Koral 的执行体统一为**虚拟线程**：栈足式（与 OS 线程同一套栈策略，默认 8MB）、每条独占一条完整真栈、在阻塞点由运行时挂起与换入。**一切 Koral 代码都跑在虚拟线程上**——`main` 体、`Task.spawn` 的任务、显式开出的 OS 线程（其上恰好跑一条绑定虚拟线程）、C 线程回调进来的导出函数，无一例外。C 代码在虚拟线程的真栈上直接运行，对调度器无感（CFFI 零配合成本）。语言语义零改动：不引入 async/await 染色，`sendable` 并发安全规则原样适用，编译器改动收敛到 spawn intrinsic 的落点。

## 背景

**现状**：执行体 = OS 线程（1:1），[`concurrency-design.md`](concurrency-design.md) 背景一节点名的形态；线程层在 `std/koral_runtime.c`（`__koral_spawn_thread` / pthread_create / _beginthreadex + 统一 8MB 栈策略）；std 是纯阻塞面——[`../implementation/samples-capability.md`](../implementation/samples-capability.md) 记着的缺口：「无非阻塞 / poll：`std/net` 是纯阻塞面；线程每连接的网络样本今天能写，事件驱动 / 大规模并发表达不了」。

**三个动机（前两条是用户裁定，2026-12-02）**：

1. **栈不缩小**。虚拟线程不追求 Go 式小栈——与线程同一套栈大小，方便 CFFI：C 在真栈上递归、取址、回调、longjmp 全部无感，不需要 C 配合调度器。
2. **执行体统一**。一切 Koral 代码跑在虚拟线程上；哪怕开 OS 线程，也是 OS 线程上跑恰好一条虚拟线程——身份、名字、溢出报告、析构归属、初始化链一套逻辑。
3. **规模化阻塞并发**。万级任务/连接不占万级内核线程；绕开 OS 线程数上限（pid / 内核对象）与创建成本。

**判据**（[`design-axioms.md`](design-axioms.md)）：阻塞 API 保持一种拼写（公理 6：`channel.recv()` 还是同步写法）、局部可推理（公理 9：调用点看不出「会不会跳执行体」——不引入第二种调用纪律，与 actor/await 否决同向，见 [`concurrency-design.md`](concurrency-design.md) 替代方案）、复杂度收在运行时与库作者侧（公理 4）。**过闸（公理 7）**：本设计替换「执行体 = OS 线程」这条现行规则——main-hop、线程创建、栈策略、线程名四处现状随之收拢成一个模型。

## 非目标

- **不缩小栈、不做栈拷贝 / 分段栈 / 栈迁移拷贝**。栈是真栈，指针进出栈稳定；这就是选它不选 Loom 式续体的原因。
- **不引入 async/await / 协程语法**，不做 actor 模型（推荐模式仍是「线程内私有状态 + sendable 消息」，[`concurrency-design.md`](concurrency-design.md)）。
- **不改变 `sendable` 语义**。跨界四条路、对象锁、五级分层、Drop 契约全部原样；只是「线程内私有」的操作定义从 OS 线程换到虚拟线程（见「与并发安全的关系」）。
- **不做时间片抢占**（首期）。切换只发生在阻塞点挂起/唤醒与显式 `yield_thread()`。
- **不透明挂起 foreign 调用**。C 调用阻塞就是阻塞整个承载线程/worker（出路见「CFFI 契约」）。
- **不做百万级并发**。同栈大小的内存代价是每条虚拟线程几十 KB 实驻（见「方案评估」）。
- 不改 panic 契约（打印 + `abort()`、无栈展开、跨导出边界同形，[`cffi-design.md`](cffi-design.md)）；不改 RC / Drop / weak 语义。

## 方案

> 已定稿（2026-12-02 过闸）。原 ⏳ 条目全部裁定，条目号保留作引用锚（裁定内容见「实施前待澄清问题」）。

### 执行体形态

一条虚拟线程 = **完整策略栈** + **寄存器上下文** + **身份**（id、名字、vthread-local 槽、状态字）。栈按现行统一策略分配（[`std/koral_runtime.h`](../../std/koral_runtime.h) 的 8MB 默认 / 64KB 下限 / 页取整）：Windows `VirtualAlloc` 预留触碰提交、POSIX `mmap` + 底部 guard 页——与 `_beginthreadex` 的 reservation 语义同形，即「栈大小」从 OS 线程属性平移为虚拟线程属性，`Task.set_stack_size` 同义保留。创建成本 ≈ 栈映射 + 上下文初始化（微秒级），不占内核线程。

**栈溢出**沿用 guard 页 + altstack（POSIX）/ SEH 过滤器（Windows），报告仍是 `Panic: stack overflow (thread: NAME)`、NAME 即虚拟线程名。一处必须改造：POSIX 侧 `__koral_fault_is_stack_overflow` 的栈界判定现查 pthread 栈界——切换栈后查到的是**承载线程**的栈；改为查运行时登记的「当前虚拟线程栈界」（Q11）。

**绑定虚拟线程以承载线程的原生栈为自己的栈**（不双份分配）：OS 线程入口的 `set_stack_size` 仍是承载线程的栈属性，与今天完全一致；foreign 入口的栈就是 C 线程带来的栈（大小自担）。只有**池上**虚拟线程才用独立分配的策略栈。挂起时承载线程随栈一起睡等 unpark（它独占、无别的可跑），与池上走**同一条 park 路径**——std/sync 的等待层单路径，不为绑定形态分叉。

### 执行身份统一（四个人口，一个模型）

| 入口 | 形态 | 承载 |
|---|---|---|
| 程序入口 | main 虚拟线程跑全局初始化 + 用户 `main` 体 | 进程主线程；栈不足策略时的 hop 保留，hop 目标改为「策略栈承载线程 + 绑定虚拟线程」 |
| 任务入口 | `Task.spawn` / `run_task` 创建池上虚拟线程（默认） | 调度器 worker |
| OS 线程入口 | 显式开 OS 线程 = 创建承载线程 + 其上**恰好一条绑定虚拟线程**（不入池、不迁移） | 独占 |
| foreign 入口 | C 线程调用导出的 Koral 函数 = 承载线程上懒创建一条绑定虚拟线程 | 绑定该 OS 线程 |

身份语义随之统一：`current_thread_id()` 返回虚拟线程 id；线程名、溢出报告、`Lazy.init_owner` 自依赖判定、全局初始化链记录**随虚拟线程走**（迁移安全）。运行时 TLS 三处现状（`__koral_thread_name`、`g_altstack_mem`、`__koral_global_init_stack`）中只有 altstack 属承载线程（信号处置本来就是 OS 线程的），其余两处改为虚拟线程携带的槽。OS 线程 id 的查询留给 FFI 层（Q8）。

### 平台矩阵（Windows / Linux / macOS 三平台一等）

切换栈、guard 页、溢出判定都是平台 API/ABI 的直接使用者，平台面从 P0 起就是设计的一部分——`scripts/verify.sh` 本就声明三平台可跑，运行时本就按 `_WIN32` / POSIX / `__APPLE__` 三分，虚拟线程层沿同一矩阵落：

| 关注点 | Windows | Linux | macOS |
|---|---|---|---|
| 上下文切换 | **Win64 asm**（Microsoft ABI 非易失集 rbx/rbp/rdi/rsi/r12–r15/xmm6–15 + MXCSR + x87 CW）+ 手工 TEB 维护（Go 同款）；win-arm64 留作未来工作（现 `#error`） | per-arch asm（x86_64 SysV / arm64 AAPCS64） | **同一份 per-arch asm**（Darwin 与 Linux 的 callee-saved 约定同形，两平台共用） |
| 栈分配 | `VirtualAlloc` 预留 + 内核按页增长（3 页 PAGE_GUARD 守卫窗 + 顶页；配方见实现记录） | `mmap` + `PROT_NONE` guard | `mmap` + `mprotect` guard |
| 页粒度 | 64KB 分配粒度 | 4KB（arm64 可能 16/64KB） | **Apple Silicon 16KB**——取整与 guard 尺寸一律 `sysconf(_SC_PAGESIZE)`（现行 `__koral_round_stack_to_page` 先例） |
| 溢出检测 | 内核栈增长给 `EXCEPTION_STACK_OVERFLOW`；入口 trampoline 的 SEH 帧解卷到栈顶跑报告；真线程栈另走进程级过滤器 + `_resetstkoflw` | SIGSEGV + sigaltstack + 栈界登记 | SIGSEGV **与 SIGBUS**（guard 命中常见报 SIGBUS，现行 handler 已分）+ altstack + 栈界登记 |
| 栈界判定 | TEB 三字段随上下文手工存取（StackLimit 为活值） | 现查 pthread 栈界 → **改查虚拟线程栈界登记**（Q11） | 同 Linux（现行走 `pthread_get_stackaddr_np`） |
| 信号 | —（SEH 模型） | 挂起中信号落承载线程；handler 保持 async-signal-safe（现状不变） | 同 Linux |
| main 栈策略 | PE 头 1MB → hop | `ulimit -s` → hop | 同 Linux（现行 `__koral_run_main` 逻辑已覆盖） |

三条跨平台推论：

1. **POSIX 双平台共用一份 per-arch asm**（Linux 与 macOS 的 callee-saved 寄存器约定同形），Windows 走 Win64 ABI 版（非易失集更大 + TEB 手工维护）——asm 共三份（x86_64 SysV、x86_64 Win64、arm64 AAPCS64）覆盖三平台。ucontext 只作 P0 临时后端的历史选项，未被采用。
2. **altstack 是承载线程的**：溢出发生在虚拟线程栈上，handler 在承载线程的 sigaltstack 跑——每条 worker/承载线程装一份（现行 trampoline 已如此），虚拟线程化不改这条。
3. **进程主线程栈不足的 hop 现行逻辑保留**（三平台判定已在 `__koral_current_thread_stack_size`），hop 目标从「8MB 线程」改为「策略栈承载线程 + 绑定虚拟线程」。

### 调度

> 两条协议是 P1 实现期定死的（2026-12-02，实现记录 [`../implementation/virtual-thread-implementation.md`](../implementation/virtual-thread-implementation.md) 记着为什么）：
>
> 1. **换出协议（迁移安全的入队时机）**：上下文只有在寄存器状态**完整保存后**才可入队——`park_state` 三值（running / parking / parked），park 置 parking 后换出，**收尾器**（worker 在 `swap_to(ctx)` 返回后运行）观察到 permit 就消费并入队、否则标 parked；unpark 对 parked 直接入队、对 running/parking 只置 permit。yield = 「permit 自置 + park」，收尾器顺手重新入队，无额外机制。
> 2. **无隙等待（条件检查与挂起同锁）**：等待方在**同一把调度锁内**完成「读 outcome → 置 parking」，唤醒方的 claim+unpark 同锁串行——不留「检查与睡之间」的丢失唤醒窗口（经典的 check-then-sleep 形态）。纸面推演封不住的竞态类，靠形态本身消灭。

- **池**：worker 数 = `available_parallelism()`（Q3 裁定：P1 固定，配置面随 P2 议）。
- **唤醒即迁移**（Q1 裁定 (b)）：挂起保存上下文，唤醒入全局运行队列、任何空闲 worker 接跑；P1 以全局队列一把锁起步，工作窃取留 P2 优化；pin API（LockOSThread）不进 P1——OS 线程入口已覆盖亲和需求。
- **协作式**（Q2 裁定）：切换点 = 阻塞点挂起/唤醒与 `yield_thread()`（语义变为「让出 worker 给其他可运行虚拟线程」，文档原话「提示调度器切换」的调度器实体化）。
- **定时器**：一条专用计时线程做唤醒源（现行 timer 事件机制下沉），到点 unpark。
- **worker 停摆兜底**（Q9 裁定）：全部 worker 阻塞在不可挂起的阻塞（foreign 调用、文件 IO）而池里有可运行虚拟线程 → 长出补偿 worker；全池无可运行且全 park → deadlock panic（Go 同形）。

### 阻塞点（挂起面）与分期

**P1 挂起改造——等待型（condvar 语义）**：`Mutex.lock`、`MutexCondvar.wait`、`SharedMutex` 双锁、`Semaphore.acquire`、`Channel.send/recv`、`LatchGate.wait`、`Lazy` 等待发布、`Thread.wait/try_wait`、`Timer/Ticker.wait`、`sleep`。**用户可见的长持锁必须挂起化**（Q5 裁定）——否则「A 持用户 Mutex 去 park、B 们把全部 worker 堵死」是系统性停摆（见方案评估）。这些等待点现全部落在 `__koral_condvar_wait*` / `__koral_mutex_lock` / `__koral_thread_join` / `__koral_timer_sleep` / `__koral_nanosleep` 一族，改成「原子状态 + 等待队列 + park/unpark」即可，API 拼写不动。

**P1 保持现状——短临界区**：通道/并发容器的内部存储锁、L1 对象锁（`__koral_lock_acquire` 自旋 + yield 退避）——持锁内无用户代码、持锁时间有界，堵 worker 的窗口是 nanoseconds 级；语义（五级分层的死锁责任）不受影响。

**P2 网络 reactor**（Q6 裁定分期）：socket 面（connect / accept / recv / send / UDP / UNIX）改非阻塞 + 事件驱动（poll/WSAPoll 起步，epoll/kqueue 后续——**工程修正**：select 砍掉，FD_SETSIZE 硬顶 1024 与万级验收矛盾），API 拼写不变——阻塞语义由挂起实现。「万级网络并发」的验收点在这一期。

**P3 阻塞长尾**：文件 IO、DNS（`getaddrinfo`）、进程 wait / 管道 drain → 补偿 worker 池（`run_blocking` 包装）或文档契约（Q4）。

### CFFI 契约

- **C 在真栈上跑**：递归、回调进 Koral（foreign 入口自动有虚拟线程上下文）、导出函数的 panic=abort 契约，全部无感、零配合。
- **阻塞的 foreign 调用阻塞整个 worker**（任何一期都不透明挂起 C 调用）。契约：foreign 调用不得长时间阻塞；出路 = `run_blocking`（补偿 worker）或显式 OS 线程（绑定虚拟线程，独占承载）。
- **C TLS 是承载线程的，不是虚拟线程的**（同 worker 的多条虚拟线程串行共享一块 C TLS；唤醒即迁移模式下还随唤醒漂移，Q1 (b)）。依赖线程亲和的 C 库（OpenSSL 错误队列一类）用绑定虚拟线程（OS 线程入口，独占承载）——这是唯一给出真隔离的形态。Koral 自身的 TLS 使用已收敛（见「执行身份统一」）。

### 与并发安全的关系

`sendable` 的「线程内私有状态」读作「**虚拟线程内私有**」——非 `sendable` 状态在栈与堆对象上、随执行体走（绑定/迁移都带着），隔离性不变。跨界四条路（闭包捕获、字段、全局量、通道）与全部检查点不变；worker 串行跑多条虚拟线程不产生并发（同一时刻一条在跑），数据竞争自由的承诺边界不变。[`concurrency-design.md`](concurrency-design.md) 是正本，本设计只换「线程」一词的操作定义，规则文本不动（Q15 确认措辞落点）。

### 与同步语义五级分层的关系

L1–L5 的语义与死锁责任表不变。两处执行形式随执行体换：

1. **L1 自旋退避**里的 `yield_thread()` 从 OS `sched_yield` / `SwitchToThread` 变为「让出 worker」——持锁方必然在跑（锁内无用户代码、不会 park），自旋等待仍成立，且不再空耗整个 OS 线程的调度权。
2. **L4 的 `init_owner` 与全局初始化链**从 OS 线程 id / TLS 改为虚拟线程 id / vthread-local——「同线程自依赖」的判定点更准确：只有**同虚拟线程**重入才是环；链的记录也不再被 worker 上串行的其他虚拟线程污染。

### API 面（Q7 裁定；Q8 按建议收口）

- `Task.spawn` / `run_task` / `Thread` 句柄（wait / try_wait / detach / id / name、单原子状态机）**语义不变**，只是「线程」实体换成虚拟线程。
- OS 线程入口 = `Task` builder 旋钮 **`set_os_thread()`**（Q7 裁定）：命名、栈配置同一条 builder 链。
- `spawn_thread` intrinsic 拆分：池上创建与独占承载创建两个落点（或一个带形态参数的 intrinsic），`std/primitives.koral` 签名与两侧编译器 intrinsic 表随之微调——这是本设计唯一的编译器触点。

## 实施前待澄清问题

> **已全部过闸（2026-12-02）**：大分叉 Q1/Q5/Q7/Q10/Q17 用户逐条裁定；二阶项（Q2/Q3/Q4/Q6/Q8/Q9 与 D/E 组确认类）按各条「建议」收口——文中「建议」字样即裁定内容，条目号保留作引用锚；如有异议可回改。

### A. 执行模型

**Q1 虚拟线程与承载线程的对应关系**（最大分叉）
(a) 真·绑定 home worker（永不在 worker 间移动）；(b) 唤醒即迁移（挂起保存上下文，唤醒入队、任何空闲 worker 接跑；LockOSThread pin API 可后置）；(c) 1:1（每条独占 OS 线程，只做身份统一）。
**裁定 (b)（2026-12-02，复议后用户确认；原倾向 (a)）**。理由：① 池上虚拟线程的 C TLS 本就无隔离（同 worker 串行共享一块 C TLS），绑定只推迟漂移、不给正确性——要隔离的用户走 OS 线程入口（绑定虚拟线程，独占承载）；② 绑 home 有卡死放大：worker 被 foreign 长调用 / 文件 IO 卡住时，挂在它队列上的唤醒全部饿死；③ 唤醒即迁移的最简实现（全局运行队列一把锁）比「每 worker 队列 + home 规则」更简单，工作窃取（per-worker deque）留 P2 纯优化；④ 迁移安全性所需的 vthread-local 收敛（名字、初始化链离 TLS）正是「执行身份统一」本来就要做的工作，绑定并不省掉它；⑤ Go / Loom 同为自由迁移，经验面一致。(c) 放弃规模性，只作 OS 线程入口形态。影响：C TLS 契约措辞、pin API 推迟、调试时 vthread↔worker 映射不固定。

**Q2 协作式还是时间片抢占**
**建议协作式**。抢占要信号打断含 C 帧的栈（对 CFFI 是危险面），收益只对 CPU-bound 伙伴公平性；文档写明 CPU-bound 需 `yield_thread()`。代价：CPU-bound 虚拟线程饿死同 worker 伙伴（范围=一条 worker）。

**Q3 worker 数与配置面**
固定 = `available_parallelism()`，还是留环境变量 / 启动配置？
**建议 P1 固定**，配置面随 P2 迁移一并议。

### B. 阻塞面与调度安全

**Q4 foreign 阻塞调用的策略**
契约（「不得长时间阻塞」写进 guide）+ 补偿 API + OS 线程出路，还是试图运行时检测？
**建议**：契约 + `run_blocking(f)`（进 std/async，语义 = 临时长出补偿 worker 承载）+ OS 线程出路；**不做运行时检测**（C 调用黑盒，检测不了）。Q4 连带定 `run_blocking` 的名字与模块归属。

**Q5 用户可见锁的挂起化范围确认**——**已裁定（2026-12-02）**：P1 走虚拟线程挂起改写——等待层整套 park 化：`Mutex.lock`、`MutexCondvar.wait`、`SharedMutex` 双锁、`Semaphore.acquire`、`Channel.send/recv`、`LatchGate`、`Lazy` 等待、`Thread.wait/try_wait`、`Timer/Ticker.wait`、`sleep`（即 std/sync + std/async 等待层整体从 OS 原语改为「原子状态 + 等待队列 + park/unpark」，API 拼写不动）。短临界区（容器内部存储锁、L1 对象锁）保持自旋/OS 锁不变。这是 P1 工作量的主体。

**Q6 IO 分期与目标挂靠**
「万级网络并发」挂在 P2（网络 reactor）。文件 IO / DNS / 进程 wait 留 P3（补偿池或契约）。
**建议按此分期**；若近期目标只是统一模型 + sync 层规模，P1 即可交付，P2 另立里程碑。

### C. API 形态

**Q7 OS 线程入口的拼写**——**已裁定（2026-12-02）**：(a) `Task` builder 加旋钮 **`set_os_thread()`**——名字与栈配置的 builder 链复用，公理 6 不长第二种 builder；连带定 `spawn_thread` intrinsic 的拆分形态（一个带形态参数或两个 intrinsic，实施时定）。

**Q8 `current_thread_id` 的语义迁移**
改为虚拟线程 id 后，需要 OS 线程 id 的场景（日志、affinity、C 对接）走什么？
**建议**：`current_thread_id()` 改语义（执行体 id，与「线程」一词的操作定义一致）；新增 `current_os_thread_id()` 或 FFI 直查（`__koral_thread_current_id` 保留原义）。

**Q9 全 worker 停摆时的行为**
（全部 worker 阻塞在不可挂起处、池里有可运行虚拟线程）长补偿 worker / 判 deadlock panic / 不处理。
**建议**：长补偿 worker（保住「有可运行者必前进」）；全池无可运行且全 park 时报 deadlock panic（Go 同形）。

### D. 运行时实现选型与平台验证

**Q10 上下文切换选型**——**已裁定（2026-12-02）**：**Windows Fiber + POSIX per-arch asm**（x86_64 SysV / arm64 AAPCS64 两份，Linux+macOS 共用）；全 asm（含 Windows）留作 Fiber 怪癖咬人时的退路（见下）。**跨线程切换已实证**（Win11 x64：主线程建 fiber、另一线程切入并往返 ×2，fiber 体跑在切入线程上）——Q1(b) 唤醒即迁移在 Fiber 后端上成立。
Windows：Fiber API（自带 SEH、TEB 栈界维护）vs 手写 Win64 asm + 手工维护 TEB/SEH。POSIX（Linux + macOS）：ucontext（`swapcontext`；glibc/musl 维护、Linux 上正确性没问题——问题是每次切换存信号掩码 + 全 FP 状态（数百 ns 级 vs asm 数十 ns 级），且已从 POSIX.1-2008 移出标准）vs per-arch 手写 asm（x86_64 SysV / arm64 AAPCS64，Linux 与 macOS 共用，每份约几十行）。**macOS 的强制面**：ucontext 在 macOS 是弃用接口（仍在但有历史缺陷记录、无未来保证），生产级选择实际只剩自写 asm；而 Linux+macOS 的 asm 是同一份，写一次两边齐活。
**裁定理由**：mac 反馈回路慢（Q17），一次到位避免「ucontext 在 mac 上打回再重写」的提交往返；代价是 P0 多两份 asm 的调试面。曾议备选「P0 先 Linux ucontext 立语义再切 asm」——不取。Fiber 的已知怪癖（FLS/TLS 语义、部分 Win32 API 不兼容）进 P0 验证清单。

**为什么 Windows 不也自写 asm（2026-12-02 追问）**：可以（Go 即此路），但 Windows 半边贵一档——① Win64 ABI 的 callee-saved 集合更大（XMM6–XMM15、MXCSR、x87 控制字都要进 swap）；② **必须手工同步 TEB 的 StackBase/StackLimit**，否则 `_chkstk` 栈探测、SEH 异常分发与 `_resetstkoflw`/`EXCEPTION_STACK_OVERFLOW` 溢出报告全失效——且失败模式是「随机坏、难归因」，不是当场崩；③ arch 账翻倍：Fiber 一套覆盖 Windows x86_64 + ARM64，自写则 win-x64 / win-arm64 各一份、各管各的 TEB（总账 2 份 asm vs 4 份）。Fiber = 系统代做「切栈 + TEB + 浮点状态 + guard 页」全套，怪癖面窄（不用 FLS、避少数 fiber-unsafe API）。Go 全 asm 是因为它把栈拷贝增长、g0 切换、cgo 回调揉在同一套调度核心里，且付了 TEB 手工维护的成本；Koral 足栈不拷贝，只需一个 swap，不必背这份责任。**退路**：P0 若发现 Fiber 怪癖真咬人，退路 = Win64/arm64 asm + 手工 TEB 维护（Go 已证明可行）。

**退路已触发并执行（2026-12-02，P1b）**：P1b 调试期 Fiber 怪癖真咬人——Windows 特有的丢唤醒挂死，vthread 体走 `println`（含锁内系统调用的长持锁窗口）即 ~25% 复现，Linux 全净、纯 C 层压测全净，锁死在 Fiber 切换与 CRT/TEB 的交界（取证见实现记录 bug 类 6）。用户裁定「不深挖了，就用 Go 同款」——Windows 后端整体换 **Win64 asm + 手工 TEB 三字段维护**，Fiber API 全退役（`ConvertThreadToFiberEx`/`CreateFiberEx`/`SwitchToFiber` 均已移出）。假栈获得内核线程栈同等待遇（按页增长、底部 `EXCEPTION_STACK_OVERFLOW` 优雅报告）的关键配方已实证（探针 `.verify-work/tebprobe.c`）：3 页 PAGE_GUARD 守卫窗 + 真实 StackLimit + 入口 trampoline 的 SEH 帧当报告落点。原「arch 账翻倍」的代价兑现为：x86_64 SysV / x86_64 Win64 / arm64 AAPCS64 共三份 asm，win-arm64 留 `#error` 作未来工作（半份 asm + TEB 走 x18）。**P0 记录的「跨线程切换已实证、退路未触发」在 P1b 翻案**——跨线程迁移本身无恙，咬人的是 Fiber 与 CRT 的交界。

**参照系：Go 与 JVM（Loom）**（2026-12-02 调研，服务 Q10 选型）：

| | Go | JVM（Project Loom） | Koral（本设计） |
|---|---|---|---|
| 栈形态 | 小栈（8KB 起）+ **拷贝增长**（运行时改写栈上指针） | 帧存**堆**上（stack chunk），线程栈只是暂存区 | **足栈真栈**（策略大小，不缩不拷贝） |
| 切换机制 | **per-arch 手写 asm**（`gogo`/`gosave`，存 `gobuf`：SP/PC/g/ctxt），三平台全自写 | **freeze/thaw 堆拷贝** + JIT/解释器帧元数据，**无纤程 asm、平台无关** | per-arch asm（同 Go 形态）；Windows 用 Fiber 免自维护 TEB |
| foreign/C 调用 | C 跑在**系统栈（g0）**上（小栈不能给 C 用），阻塞 C 占住 M，运行时缺线程补 M | JNI/native 帧期间**钉住 carrier**，阻塞 native 占住 carrier（ForkJoinPool 补偿缓解） | C 跑**虚拟线程真栈**（足栈无需拦截），阻塞占 worker，补偿 worker / `run_blocking` / OS 线程入口 |
| TLS | goroutine-local 在 `g` 结构；C TLS 是 M 的（cgo 文档警告） | `ThreadLocal` = 虚拟线程本地，carrier 隐藏 | vthread-local 槽；C TLS = 承载线程（契约） |
| Windows 特殊处理 | 自写 asm + **手工维护 TEB** StackBase/StackLimit（栈探测/SEH 依赖它） | 无 | 同 Go（原议 Fiber 系统代维护，P1b 退路触发后改为 Go 同款，见 Q10） |

两条结论：① **Go 证明「per-arch asm」是栈切换路线的工业标准做法**——它连 Windows 都自写（还额外维护 TEB）；Koral 本想用 Fiber 省掉 Windows 那半，P1b 实测 Fiber 与 CRT 的交界省不得，最终与 Go 同款。② **Loom 证明「可以不写 asm」，但代价是把栈搬进 GC 世界**——帧是堆对象、指针可重写、只在 yield 点切换、需要 JIT 帧元数据配合；Koral 是 RC + C 后端、帧归 C 所有、C 指针要稳，三条前提都不具备——这正是「学 Go 不学 Loom」的根据（与「替代方案·Loom 式栈拷贝续体」同源）。

**Q11 栈溢出检测改造确认**
POSIX 栈界判定改查「当前虚拟线程栈界登记」；guard 页归属虚拟线程栈；Windows 过滤器 + `_resetstkoflw` 路径在 Fiber 栈上复核（P0 验证清单）。
**建议确认**，无备选——沿用现行报告契约是「统一身份」的一部分。

**Q12 main-hop 与全局初始化链**
main-hop 保留但目标改为绑定虚拟线程；全局初始化链（`__koral_global_init_stack` TLS）vthread-local 化。
**建议确认**。连带：`__koral_main_hop` 的静态结果槽假设「一进程一 main」仍成立，不动。

**Q13 定时器唤醒源形态**
专用计时线程（最小堆 + unpark）vs worker 轮询超时。
**建议专用线程**——不偷 worker 的算力，语义最直。

**Q14 `fork`（进程 spawn）与虚拟线程共存的契约**
POSIX `fork+exec` 只能在承载线程上做（fork 后 async-signal-safe 窗口不变的约束），虚拟线程化后照旧；但「fork 时其他 worker 在跑」的既有约束要不要写进文档？
**建议**：随 P1 把契约写进 guide（现行行为不变，只是补文档）。

**Q17 macOS 验证方式与架构面**——**已裁定（2026-12-02）**：macOS 验证在**提交后由用户在另一台机器单独跑 verify.sh**，不进开发侧循环；开发期间实测面 = Windows + WSL（Ubuntu 24.04）。macOS 验收项照列（创建 / 切换 / 溢出报告 SIGBUS 路径 / 挂起唤醒 / Apple Silicon 16KB 页取整），执行时机在提交后。asm 后端的 arch 面定 **x86_64 + arm64** 两个（Linux 与 macOS 共用同一份 per-arch asm）。**连带影响 Q10**：macOS 反馈回路慢（每次验证 = 提交 + 转机），POSIX 后端「一次到位上 asm」的权重上升——少一轮「ucontext 在 mac 上打回再重写」的往返。

### E. 语义澄清确认（无备选，确认落点）

**Q15 「线程内私有」措辞的落点**
[`concurrency-design.md`](concurrency-design.md) 全文「线程」加一行指针（「线程 = 虚拟线程，见 virtual-thread-design.md」），还是逐处改词？
**建议**：指针行（去重铁律：一条事实一个家），guide 用户向文档用「虚拟线程」全名。

**Q16 五级分层随行改动的落点**
L1 `yield_thread` 语义、L4 `init_owner` 改虚拟线程 id——写进本设计（已写）还是回改 [`concurrency-design.md`](concurrency-design.md) 的表？
**建议**：本设计记「接口」，五级分层正本不动语义、只在实施时同步执行形式的措辞。

## 方案评估

### 好处

1. **规模化阻塞并发**：万级 parked 任务不占万级内核线程；创建成本微秒级（`pthread_create` 是几十微秒级 + 内核对象），绕开 pid/句柄上限。
2. **执行体统一**（用户点名的目标）：main / 任务 / OS 线程 / foreign 回调一个人口逻辑——身份、名字、溢出报告、析构归属、`Lazy` 判定、全局初始化链全收敛；今后任何「跟执行体走」的特性（TLS、追踪、结构化并发）挂同一基座。
3. **CFFI 无感**：C 在真大栈上跑，递归/取址/回调/longjmp 不需要任何配合——这是「不缩栈」裁定买到的东西，也是小栈方案（Go）与栈拷贝方案（Loom）都给不了的。
4. **语言零复杂度**：无染色、无第二种调用纪律（公理 6/9 保持：阻塞 API 还是同步拼写，调用点看不出调度）；`sendable`/对象锁/五级分层全部沿用；编译器改动 ≈ 0（spawn intrinsic 例外）。
5. **替换而非叠加**（公理 7）：替换「执行体 = OS 线程」，并把 main-hop、栈策略、线程名、spawn 四处现状收拢成一个模型。

### 代价与风险

1. **运行时复杂度集中且绝对量大**：上下文切换（per-arch/ABI）、调度器、**std/sync + std/async 等待层整体挂起化**（Q5）、定时器、溢出检测栈界改造。位置符合公理 4（复杂度在运行时/库作者侧，用户无感），但这是 std 最大的一次底层重写。
2. **同栈大小的内存账**：每条 parked 虚拟线程实驻 = 触碰页（典型几十 KB，深递归更多）+ 8MB VA 预留；万级 ≈ 数百 MB–GB 级 RSS，百万级不成立。这是「方便 CFFI」的直接价格（用户已认），评估要诚实记。
3. **协作式调度**：CPU-bound 虚拟线程饿死同 worker 伙伴；无时间片（不建议为它上信号抢占——与 CFFI 冲突）。
4. **C TLS / 线程亲和残余坑**：C 看见的「线程」是承载线程；串行共享 / 迁移漂移都可能让依赖 C TLS 的库出错。只能契约 + pin / 独占 OS 线程出路，消除不了。
5. **foreign / 文件 / DNS 阻塞占 worker**：P1 只解决 sync 层的规模；「万级网络并发」要等 P2 reactor，P1 的规模收益主要是任务/连接数不占内核线程与 sync 等待不堵 worker。
6. **per-platform 验证面大**：Windows TEB/SEH/浮点状态（现 asm 后端手工维护）、macOS asm 汇编面、信号与切换栈的交互、guard 页在自管栈上的行为——P0 原型先行的理由。

### 与替代路线的对比

- **vs async/await**：染色破坏局部可推理与「一个问题一种拼写」（公理 6/9），C 调用堵事件循环（CFFI 反向受损），编译器/语义大面积改动；已被「不做 actor/await 调用纪律」的既定裁定覆盖。虚拟线程是「保持同步拼写 + 获得规模」的唯一共存形态。
- **vs Go 式小栈/分段栈**：小栈 + 增长/拷贝与 C 指针、C 递归、回调不兼容——与 CFFI 目标正面冲突，用户裁定直接否。
- **vs Java Loom 式续体拷贝**：需要 GC 协作（Koral 是 RC，栈上临时的 +1 无法在拷贝时整编）与栈指针稳定性，复杂度不成比例。
- **vs 维持 1:1 OS 线程 + 库层线程池**：最简单，但统一不了 main / foreign 入口（用户目标 2 落空），且阻塞点挂不起、线程每连接上限无解（samples-capability 缺口）。

### 与其它语言的横向定位（组合对比，2026-12-02）

机制本身不独到（栈切换与调度是 Go 时代的成熟技术），独到的是**组合**——三个别家凑不齐的点：

1. **同步拼写 × 虚拟线程规模 × 类型级数据竞争自由 × 自动同步**四件套同框：Go 有前两样、竞争自由靠约定；Loom 有前两样、竞争自由没有；Rust 有竞争自由、但 async 染色且同步要手写 `Arc<Mutex>`；Koral 的 safe `sendable mutable` 还把同步本身免了单（编译器自动短锁）。
2. **执行模型为 CFFI 设计**：C 跑真栈零配合、foreign 入口自动有执行体、阻塞有绑定虚拟线程/补偿出路——对比 Go cgo 的系统栈中转、Loom JNI 的 pin carrier、BEAM NIF 的阻塞调度器，Koral 是唯一「C 互操作不别扭」的虚拟线程。
3. **审阅面不随并发规模涨**：并发安全看声明表（sendable 六形态 + 跨界四条路）而非锁清单——与「AI 生成 + 人审」的目标相乘，万级并发代码的 review 面积仍是几张声明表。

| 语言 | 阻塞拼写 | 规模化并发 | 数据竞争自由 | 自动同步 | C/FFI×执行体 | 内存 |
|---|---|---|---|---|---|---|
| Go | ✅ | ✅ goroutine | ❌ 约定 + 检测器 | ❌ | ⚠️ cgo 系统栈中转 | GC |
| Java/Loom | ✅ | ✅ 虚拟线程 | ❌ | ❌ | ⚠️ JNI pin carrier | GC |
| Rust | ❌ async 染色 | ⚠️ 靠 tokio 等 | ✅ Send/Sync | ❌ 手写 | ⚠️ async 桥接 | 所有权/RC |
| Kotlin/C# | ❌ suspend/async | ✅ | ❌ | ❌ | ⚠️ | GC |
| Swift | ⚠️ Task 包装 | ⚠️ | ⚠️ Sendable 推断痛苦 | ❌ | ⚠️ | ARC |
| C/C++ | ✅ | ❌ 1:1 | ❌ | ❌ | ✅ 原生 | 手动 |
| Erlang/BEAM | ✅（消息） | ✅ 进程 | ✅（隔离） | 隔离模型 | ❌ NIF 阻塞调度器 | 每进程 GC |
| **Koral** | ✅ | ✅ 虚拟线程 | ✅ 声明处 sendable | ✅ 自动短锁 | ✅ 真栈 + 绑定/补偿 | RC 确定性析构 |

诚实的另一面：机制成熟度、生态、工具链对所有对手都处劣势；足栈内存效率输 Go（百万级并发不成立）；无时间片抢占（Go 有）；数据竞争自由不含死锁自由与逻辑原子性（承诺边界不变）。

### 结论

**方案成立，值得做**：它是「同步拼写 + 规模 + CFFI 无感」三者唯一共存的形态，代价集中在运行时侧且可分期。但**价值兑现依赖分期**：P1 = 统一执行模型 + sync 层规模 + 内核线程数上限解除；「万级网络并发」的验收在 P2。若近期目标只是统一模型与任务规模，P1 即够；若目标是高并发网络服务，P2 是真正的验收点。**P0（上下文切换双平台原型）是技术风险闸门，先于一切开工。**

## 替代方案

以下取舍记录于本轮设计讨论（2026-12-02），不是事后补写。

- **async/await（无栈协程）**——**否**。第二套调用纪律（await 染色），调用点要判「会不会挂起」，破坏局部可推理（公理 9）；C 调用在事件循环里是阻塞事故；编译器降级、RC/Drop 时序全部重做。与 actor 否决同根据。
- **Go 式可增长小栈**——**否**（用户裁定）。小栈与 CFFI 不兼容（C 递归/栈指针/回调），而 CFFI 兼容正是本次的硬需求。
- **Loom 式栈拷贝续体**——**否**。GC 协作前提（栈上引用整编）Koral 不具备；栈指针不稳定破坏 CFFI；复杂度集中在编译器/运行时双侧，收益（更小的 parked 栈）本次明确不要。
- **每虚拟线程独占 OS 线程（1:1 身份壳）**——**不作基线**，但保留为 **OS 线程入口形态**（绑定虚拟线程）：它是 C TLS/线程亲和问题的出路，也是「开 OS 线程也跑一条虚拟线程」的统一性要求本身。
- **只加库层线程池、不动物理执行体**——**否**。统一不了 main/foreign 入口；阻塞点在 OS 调用里，库层挂不起；`sendable` 的「线程内私有」会裂成两种线程。
- **futex 化 L1 对象锁**——**否**（与本设计正交，维持现裁定）。现行自旋 + yield 退避在虚拟线程下反而更合适（yield = 让出 worker，见「五级分层」），不引 futex 依赖的决定不变。

## 风险与未决

| 项 | 说明 | 对策 |
|---|---|---|
| 上下文切换 per-platform | Windows TEB/SEH/浮点状态（asm 后端手工维护；Fiber 曾在此咬人，见 Q10）、guard 页在自管栈上的判定、Apple Silicon 16KB 页；**macOS 实测滞后到提交后**（Q17），mac 侧打回一次 = 一轮提交往返 | P0 原型先行（Q10/Q17）；per-arch asm 全平台（x86_64 SysV / x86_64 Win64 / arm64 AAPCS64），Windows 另加 TEB 手工维护 + trampoline SEH 帧 |
| worker 停摆 | 全部 worker 阻塞在不可挂起处（foreign/文件 IO），池里有可运行者 | 补偿 worker 兜底（Q9）；P2/P3 缩小不可挂起面 |
| 用户锁堵死调度 | Mutex 未挂起化时「持锁 park」系统性停摆 | Q5 确认 P1 整套挂起化 |
| C TLS / 线程亲和 | C 看到的是承载线程；串行共享、迁移漂移 | 契约 + 绑定虚拟线程（OS 线程入口）+ pin API（P2） |
| 溢出检测栈界 | POSIX 判定现查 pthread 栈界，切换后误判 | 栈界登记表改造（Q11），P0 验证清单 |
| 内存规模 | 同栈大小 ⇒ 万级可行、百万级不成立 | 记进用户文档；需要更大规模时是另一个设计 |

**未决（不阻塞开工）**：vthread 列表/观测面（dump、计数）；调度公平性/优先级；栈缓存复用（退出回收 vs 池化）；`run_blocking` 之外的 managed-blocking 细粒度 API。

## 实施

分期（未开工；每期独立过验证再进下一期）：

- **P0 可行性原型**（技术风险闸门）——**已落地（2026-12-02，开发侧 Windows + WSL 实测通过）**：上下文切换核心进 `std/koral_runtime.c`（`__koral_VtCtx` / `__koral_vt_ctx_create` / `__koral_vt_swap_to` / `__koral_vt_ctx_destroy`），Windows = Fiber API（`CreateFiberEx` + `SwitchToFiber`，系统维护 TEB/SEH；**P1b 时已被 Win64 asm + 手工 TEB 替代，见 Q10 退路记录**），POSIX = per-arch asm（x86_64 / arm64，Linux+macOS 共用）以文件内 `__asm__` 落——**不引 .S 文件**，构建线仍是「clang 直编 koral_runtime.c 单文件」不动；溢出分类改为查当前上下文的栈界登记（pthread 回退保留给承载线程）；钉测试 `tests/runtime-cases/vthread_ctx_pin.c` 进 verify.sh（机制 + 成本 + 溢出报告）。**实测**：Windows 切换 24.1ns / 创建 4.8µs，WSL Linux（x86_64 asm）9.4ns / 4.1µs，256×8MB 策略栈同进程同跑；两侧溢出均报 `Panic: stack overflow (thread: vt-overflow)`。**待验（提交后 mac，Q17）**：arm64 asm、macOS SIGBUS 路径、Apple Silicon 16KB 页取整；已知小差异记录：Windows 上溢出后的 abort 退出码随死亡路径为 3 或 139（报告行恒一致，verify 只钉行 + 非零退出）。**不过 P0 不进 P1。**
- **P1 核心**——**P1a 已落地（2026-12-02）**：调度器（worker 池、唤醒即迁移全局队列、定时唤醒线程、换出协议）+ 等待层挂起化——**std/sync + std/async 等待层的 C 原语全部换 park 型**（Mutex hand-off、Condvar 无隙等待、SharedMutex grant 语义、Timer/sleep/`Thread.wait` 定时 park、`run_blocking` 补偿、`yield` 让出），FFI 面逐字不变、std .koral 层零改动。压测钉 `tests/runtime-cases/vthread_sched_pin.c`（500 互斥风暴 / 生产消费 / 超时双形态 / 让出 / 并发睡眠 / 定时器取消 / rwlock / 补偿）双平台全绿，TSan 过。协议与踩坑见 [`../implementation/virtual-thread-implementation.md`](../implementation/virtual-thread-implementation.md)。**P1b 已落地（2026-12-02）**：执行身份统一（id/名字随虚拟线程、`ensure_bound` 惰性绑定 OS/foreign 入口、`current_thread_id` 收敛、全局初始化链 vthread-local；`Lazy.init_owner` 一类判定读同一身份，无独立改动）+ API 落点（`Task.set_os_thread` 分流 `spawn_thread`/`spawn_vthread`、intrinsic 双侧编译器镜像、统一线程句柄 + park 化 join/try_wait，OS 资源 spawn 侧即时回收）。Windows + WSL 全量回归绿。**未做**：guide 中英（P1b 收尾清单）。
- **P2 规模与迁移**——**P2a/P2b 已落地（2026-12-02）**：网络 reactor（socket 面 park 化，API 拼写与 FFI 逐字不变，`std/net` 零改动）——reactor 线程 + fd 注册表 + close 竞态篱笆（延迟真实 close 到末引用），后端 poll(POSIX)/WSAPoll(Windows) + UDP 踢醒；**万级连接验收过闸（双平台 10000/10000）**。pin API（`pin_current_thread`/`unpin_current_thread`，钉住 = 等待走承载阻塞路径，构造上不迁移）+ `KORAL_WORKERS` 配置。**未做**：工作窃取（全局队列的争用面优化，唤醒即迁移语义下是调度结构重设计，等实测争用）、可扩展后端（epoll/kqueue/IOCP，poll 之上纯性能升级）。对 Q6 分期一处工程修正：起步后端砍掉 select（FD_SETSIZE 顶 1024 与万级矛盾），POSIX 起步用 poll，epoll/kqueue 紧随。
- **P3 阻塞长尾**——**已落地（2026-12-02）**：DNS（getaddrinfo）/进程 wait（waitpid 族）/管道 drain（read_all_pipes）内部包 `run_blocking` 补偿（顺手修掉 P1a 补偿 worker 泄漏 bug）；文件/管道字节流读写定契约（阻塞 fd 占承载，无界流走 socket 或自包 `run_blocking`）。**观测面未做**（设计未定契约，留下一项）。

验证：虚拟线程是运行时特性——**语义层双编译器不需要差分同步**，唯 spawn intrinsic 触点两侧同批改；行为面用并发回归（Channel/锁/Timer/Join 的挂起语义、溢出报告、foreign 回调入口）钉住；**平台面：开发侧 Windows + WSL 全程实测，macOS 在提交后由用户另一台机器跑通同一批验收**（Q17 裁定；mac 侧的 SIGBUS 溢出路径与 16KB 页取整是专属验收项）；规模面以「N 条 parked 虚拟线程 + M worker 跑通」为 P1 验收、「万级连接」为 P2 验收。
