# virtual-thread-implementation — 虚拟线程落地记录

> 对应设计：[`../design/virtual-thread-design.md`](../design/virtual-thread-design.md)
> 体裁：实现记录。**首部为 2026-12-03 模型决议的实现影响清单与 2026-12-04 落地记录**；其下为 P0–P3 历史记录与踩坑清单——机制大半沿用，被退役的面已在影响清单标注，历史正文不再逐处改口。

## 模型决议的实现影响（2026-12-03）

创建面定为 `Task.parallel(sendable fn)` / `Task.concurrent(fn)` 两种，执行面定为平铺线程组（无树、组内封闭、全员线程稳定、不迁移）。对已落地 P0–P3 的影响分三档：

### 保留（已落地机制直接沿用）

- **足栈核心与三平台后端**：`__koral_VtCtx` / 切换 / 创建 / 销毁；Windows x64/ARM64 asm + 手工 TEB、x86_64 SysV、arm64 AAPCS64；溢出报告（trampoline SEH 帧 / altstack + 栈界登记）。
- **park 型等待层**：换出协议（park_state 三值 + 收尾器）与无隙等待（check-then-sleep 同锁）两条协议原样；Mutex hand-off、Condvar、SharedMutex、Timer/sleep、`Thread.wait/try_wait` 的 park 实现全部沿用——只有「unpark 后进哪个队列」变（见改造）。
- **身份与句柄**：统一 `KoralThreadHandle`、id/名字随执行体、join/try_wait/detach、`ensure_bound` 惰性绑定 foreign 入口。
- **组内 poller 与定时器线程**：fd/handle 注册表和延迟 close 篱笆保留；组线程在本组空队列时自行等待 epoll（Linux）/ kqueue（macOS、BSD）/ IOCP（Windows），定时器仍是最小堆线程并把唤醒投回目标组。pipe、eventfd、inotify、pidfd/进程句柄复用同一注册表。
- **bug 类 1–9 的全部修复**（见踩坑清单）——与调度拓扑无关，持续有效。

### 退役

| 件 | 去向 |
|---|---|
| `pin_current_thread` / `unpin_current_thread`（`__koral_thread_pin/_unpin` + std/async 封装） | 退役。迁移没了、TLS 稳定了，坑不存在 |
| `Task.set_os_thread()` builder 旋钮 | 退役。语义 = `Task.parallel` 旧名 |
| `run_blocking` 补偿（temp worker 机制、`g_temp_*` 三件） | 退役。补偿对象「共享池」不存在；阻塞改为分档契约 |
| getaddrinfo 的自动补偿包装 | 改契约（「会阻塞本线程组」）+ 出路 `Task.parallel` |
| 唤醒即迁移 / 全局运行队列 / `KORAL_WORKERS` | 退役。队列拓扑改每线程组（见改造）；池配置转库层池模块 |
| `spawn_vthread`（池化 intrinsic） | 退役。被 concurrent 创建 intrinsic 替代 |

### 改造

1. **创建 intrinsic 双镜像**：parallel（新 OS 线程 + 首个执行体）/ concurrent（本线程组入队）；koralc + compiler-reference 两侧同批改（本设计唯一的编译器触点）。
2. **调度器每线程组化**：全局队列 → 每线程组 runqueue；unpark 落本组 + 踢醒该线程；线程回收 = 组空（执行体归零）；换出协议/无隙等待不变。
3. **API 面**：`Task.parallel` / `Task.concurrent`（函数类型门：sendable 闭包 / 普通闭包）。2026-12-09 API-2 将 `Task` / `Thread` 泛型化为 `T`，completion 在 Koral 侧共享缓存，wait/try_wait 重放；运行时 C spawn ABI 仍为 `() -> Void` wrapper。
4. **契约文档**：TLS 稳定但兄弟共享（每线程命名空间）；阻塞分档（parallel 随便阻塞 / concurrent 拖整组 / 可挂起照常让线程）；亲和值体内创建（v1）。

## API-2：typed completion 与 TaskScope（2026-12-09）

- `Task[T]` 的用户 closure 返回 `T`；spawn wrapper 发布 `Option[T]`，避免
  `T = Void` 单态化为非法 C `void` 参数。
- `ThreadCompletion[T]` 是写一次 slot，不为每个 Thread 分配 Mutex。worker
  在 runtime `finished` 前发布 `Option[T]`；唯一收割 waiter acquire 观察到
  `finished`，收割后再 seq_cst 发布 Thread state `2`，其余 waiter 只在 state
  2 后读取同一结果。
- `Thread.try_wait` 与 `Process.try_wait` 对齐为 `Result[Option[T]]`；self-wait
  与 detached handle 返回 Error，不 panic。
- `TaskScope` 用 Open/Draining/Sealed + pending count 追踪用户 closure。body
  返回后进入 Draining；active child 在 pending 归零前仍可加入 descendant；
  pending 归零时 sealed，之后 spawn 直接 panic，不保留独立错误类型。公开 handle
  可 detach/drop，scope observer 不依赖 handle。
- scope 首版不提供 wait/try_wait；batch barrier 用嵌套 `run_task_scope` 或
  `Thread[T].wait`，避免 self-wait 与 active-id 状态机。
- method-level sendable generic 在 concrete given 的声明、预注册和 body check
  三个阶段都要登记形状约束；两编译器同步补丁后，`TaskScope.spawn[T]` 才能
  接受 `Task[T]`。

### 落地记录（2026-12-04：S1–S4 全部实施）

**S1 模型翻转（一体落）——已实施**
- 运行时（`std/runtime/koral_runtime_thread.c` + `std/runtime/koral_runtime_net.c`）：每线程组队列（`__koral_Group`：本组 runqueue + 活体计数 + 组条件变量 + 惰性 poller；`__koral_VtCtx.home` 挂组，`home == NULL` = foreign 入口）；`__koral_spawn_parallel`（新 OS 线程 + 组循环 + 首体，线程栈与体栈同策略大小）/ `__koral_spawn_concurrent`（本组入队）；`__koral_group_loop`（组空回收线程；main 形态 = entry 完成即回、硬截止）；unpark 落本组并同时踢 condvar/poller；空队列时组线程直接等待本组 poller，park 协议不变。worker 池、全局队列、全局 reactor、迁移、temp worker、`KORAL_WORKERS` 全数移除。
- **main 入口统一为「组建组 + 派体 + 组循环」**（in-place 特例随之消失；main 体恒跑足栈）。foreign/ad-hoc 入口保持承载阻塞等待路径，`Task.concurrent` 从无组上下文调用 = panic（出路 `Task.parallel`）——裸 C main 之于测试同理（钉用组根包装承载整测）。
- 编译器双镜像：`spawn_thread`/`spawn_vthread` intrinsic → `spawn_parallel`/`spawn_concurrent`（MIR/TypedIntrinsic 节点、名称表、emit C 符号全链同批，两侧零残留）。
- std/async：`Task.parallel(f: sendable () -> Void)` / `Task.concurrent(f: () -> Void)` 类函数构造器（kind 在构造处由**参数类型**区分，`Task.new`/`set_os_thread` 退役）；`spawn_parallel_task` / `spawn_concurrent_task`（`run_task` 退役）；`pin_current_thread`/`unpin_current_thread` 退役。**类型门零新检查**：门 = 参数类型（现有 run_task 调用点本就过 sendable 门，纯改名迁移）；管道内部统一普通闭包（sendable→普通逐宽安全），门在公开构造器一处。

**S2 退役清算 + 契约——已实施**
`getaddrinfo` 去 run_blocking 括号（改契约注释）；`waitpid 族` 改进程事件、`read_all_pipes` 改组 poller 等待；`__koral_thread_pin/_unpin`、run_blocking temp 机制（`g_temp_*`）删除；`KORAL_WORKERS` 读取删除。

**S3 钉重铸 + 新钉——已实施**
- 重铸：`task_churn_pin`（改 `__koral_spawn_parallel`，bug 类 9 守卫与 40 发电池照旧）、`vthread_println_pin`/`vthread_sched_pin`/`net_reactor_pin`（组根包装：裸 C main 无组，整测以 parallel 根体承载；net 钉的两处**裸 `__koral_vt_swap_to` 直切**改 spawn+轮询——该 idiom 是 P0 时代产物，与组循环记账冲突，会挂死）；
- 退役：`pin_api_pin`（pin 退役）；
- **新钉 `group_model_pin`**：① 线程稳定（同体 park 前后 OS tid 相等）；② 组回收两半（体未尽而线程在、组空线程退——Toolhelp/proc/task_threads 三平台数线程）；③ TLS 兄弟共享（同组一体写、兄弟读）；④ kind 成本（parallel 落新线程 tid≠派生者、concurrent tid==派生者）。

**实施期修/教训三件**
1. **调度锁首触未初始化**：组启动路径裸用 `sched_lock` 而没先 `sched_ensure_lock`（Windows CRITICAL_SECTION 未 InitOnce 即用 = 段错误；Koral main 靠 with_name→ensure_bound 侥幸先初始化、纯 C main 必崩）——组循环/parallel 启动/run_main 三处补首触保证。
2. **closure env 协议复发**（bug 类 9 定凶时的教训）：测试把裸栈结构体当闭包 env 传——`retain = ++*env` 把首词当引用计数，release 归零时 `free(栈地址)`。env 必须带头计数（`task_churn_pin` 的 `Env` 同款）。
3. **裸 swap 直切 idiom 退役**：`__koral_vt_ctx_create + __koral_vt_swap_to` 同步跑子体是 P0 机制钉的写法；在组循环记账下会把外层体误判 parked、裸体收尾落错收尾器——用例统一「spawn + 轮询 finished」。

**S4-池模块收编 std/async（2026-12-04 后补）——已实施**
- `std/async/pool.koral`（库层池）：`TaskPool.spawn[T] -> Result[PoolThread[T]]`、`try_spawn`、`run = spawn + wait`、`close`、`wait`、`try_wait`、`workers` 与 `PoolThread.cancel`。确定性失败是 `TaskPoolError`；公共语义仍是全局有界队列。每项拥有提交者需要的 `PoolThreadStorage` completion/cancel state；执行层不复用公开 `Task.spawn()`，工位组收到 sendable work closure 后直接调用 detached `spawn_concurrent`，PoolThread Drop 后工作继续，pool Drop 仍后台排干。这样避免每项额外生成 `Task` builder、`ThreadCompletion`、任务级 `CancellationState`、`Thread` 与 `AtomicInt`。
- **TaskScope capability revocation**：storage 在同一 mutex 下维护
  `Open/Draining/Sealed`、pending、active token 与 `thread_id -> token` binding。
  `Task.spawn_observed` 的 private `on_start` 在 scoped wrapper 开始时 bind
  token，`on_done` 先撤销 token 再扣 pending。公开 TaskScope 在 `Open` 持有
  body authority；`Draining` 只认当前虚拟线程的 active descendant token。Arc
  不参与判定，escaped holder 不能靠保留引用或其它 child pending 延长 scope。
- **回执形态决议（2026-12-04，实现后评估翻案）**：初版 `run` 返回工作项执行体句柄（`Result[Thread]`），靠回执会合——工作项带 1 容量回复通道，工位 spawn 后回执。评估后**否决、改纯入队**（Ok/Err = 接受与否）：① 句柄绑在 spawn 上，「提交即返回凭证」的行业形态（Java Future / tokio JoinHandle）结构性做不到，会合等待让 run 阻塞到派发、积压时随 FIFO 排队；② 每项多一个 1 容量通道 + 一对 park/unpark；③ `Thread` 名承载不了「执行体句柄」语义（业界同位 API 一律叫工作项完成凭证，线程是池的内部事务）；④ 等完成被现成件覆盖且更便宜——批次 = `LatchGate`，单件/结果 = 闭包自捕获通道（结果本来就要走通道，send 即完成信号，句柄的 join 冗余）。改后阻塞契约只剩「满则背压」，与「工作项 = 数据」同拍。v2 若「可 join 凭证」成刚需：运行时 pending handle（先建句柄后绑体，小改 spawn 管道）再回来。
- 实现要点五件：① **close 与提交在线性化门上登记**——`begin_submission` 在短 spin lock 内承认 active submission，真正入队在锁外；close 后已登记提交仍可排干，未登记提交拒绝。② **队列通知只在边沿**——空→非空唤醒消费者、满→非满唤醒生产者；等待侧在条件 mutex 下重查 queue state，关闭 check-then-sleep 丢唤窗口。③ **工位以 16 项小批取队**，摊薄全局队列锁与跨站点唤醒，但每批后仍 `yield_thread()` 保留协作公平性。④ **WorkTracker 只保留一个原子 pending 计数**，每个 batch 最后一体一次扣 batch size，失败提交逐项回滚；wait 的谓词仍是 `pending == 0`。⑤ 工作项走 detached concurrent + 组循环回收，不构造可 join Thread。需要限制在途数时，在 `run` 前先 `Semaphore.acquire`，工作体末尾 `defer release`，提交失败补偿释放。
- `item_stack_size`/`worker_stack_size` 旋钮 0 = 统一默认；注意 **0 不是 64KB**，必须不调用 `with_stack_size(0)`，故 spawn path 对 0 直传默认。
- 钉：`tests/compiler-cases/task_pool_test.koral`（双编译器过）覆盖 close/run、满队列与排干；`tests/runtime-cases/detached_spawn_pin.c` 跟踪 `VtCtx` 分配净值，钉住 detached 组循环回收。命名、try_wait、Drop、fan-out、小栈旋钮仍保持原覆盖。语言面小坑一枚：**带缺省的参数必须按标签传**（`TaskPool.new(1, capacity = 8, item_stack_size = ...)`）。

## 历史记录（P0–P3，2026-12-02 落地；下文「池」「迁移」「pin」等字样属当时形态，退役面见上文清单）

### P0（2026-12-02，已落地）

- `__koral_VtCtx` 切换核心进 `std/runtime/koral_runtime_thread.c`：POSIX per-arch asm（x86_64/arm64，文件内 `__asm__`）；Windows 后端 P0 为 Fiber，P1b 换 Win64 asm + 手工 TEB（见 bug 类 6）。driver 与 hand-rolled verify 线都编译全部 runtime C 单元。
- 溢出分类改查上下文栈界登记（pthread 回退保留给承载线程）。
- 钉：`tests/runtime-cases/vthread_ctx_pin.c`（机制 + 成本 + 溢出两模式）。实测 Windows 切换 24ns / 创建 4.8µs；WSL Linux（x86_64 asm）9.4ns / 4.1µs。
- Windows 溢出后 abort 退出码随死亡路径 3 或 139（报告行恒一致）；CET 影子栈与 ret 式切换不兼容（构建未启用，已注释在案）。

### P1a（2026-12-02，已落地）

调度器 + park 化同步原语（C 运行时层，FFI 面逐字不变、std .koral 零改动）：

- **调度器**：worker 池（`available_parallelism`）、全局运行队列（唤醒即迁移，Q1 裁定 (b)——2026-12-03 决议退役，队列拓扑改每线程组）、定时唤醒线程（最小堆）、`run_blocking` 补偿 worker（2026-12-03 退役）、`yield` 让出。
- **换出协议**（设计文档「调度」节）：`park_state` 三值（running/parking/parked）；park 置 parking 后换出，收尾器（worker 在 `swap_to(ctx)` 返回后运行）观察 permit 决定入队或标 parked；unpark 对 parked 直接入队、否则置 permit。上下文只在寄存器状态完整保存后才可入队——迁移安全。yield = permit 自置 + park，无额外机制。完成路径换回当前承载线程的 worker 上下文。
- **同步原语**（全部 park 型）：Mutex（state 三值 + hand-off 交接）、Condvar（无隙等待 + 陈旧节点跳过）、SharedMutex（单一 FIFO 队列 + grant 语义）、Timer/Ticker 睡眠、`sleep`、`Thread.wait` 底层。等待节点引用计数：owner + 队列 + 定时堆各持一引，claim 先于放引（touch-before-drop）。
- **钉**：`tests/runtime-cases/vthread_sched_pin.c`——500×100 互斥风暴、4×4 生产消费（容量 64）、超时双形态、200×500 让出、20 路并发 50ms 睡眠、定时器取消、rwlock 读写、`run_blocking`。Windows 6/6、Linux 3/3 全绿；Linux TSan 过。

## 踩坑清单（bug 类 1–9，按杀伤力排序）

1. **检查与睡之间的丢失唤醒类**（最难，Windows -O1 必现、-O0 不现）：等待方「读条件 → park」的间隙与唤醒方的 claim/unpark 交错，唤醒被吸收成假唤醒后条件永不再满足。纸面逐条推演全部封闭、机器持续复现——最终不靠推理靠**形态**根治：条件检查与置 parking 收进同一把调度锁（无隙等待，经典 check-then-sleep）。教训：这类协议不要写「检查、睡两步」，写「锁内检查+睡」。
2. **fast-path 绕过队列锁**：解锁的无锁 CAS(1→0) 插进「入队 + state=2」之间 → state=2 却无人持有，全体冻结。不变量「state==0 ⇒ 队列空」的维护必须全员过锁。
3. **陈旧节点吞信号**：超时的等待者留在条件队列里（懒删），signal 不跳过已 claim 的节点就会把唤醒丢在死节点上。signal 必须跳过陈旧节点循环。
4. **批醒与重查互斥**：rwlock「批量唤醒读者 + 醒后重查队列非空则重新入队」自相矛盾 → 读者永远睡。改 grant 语义（被醒 = 已获锁）+ 批量授权先置 state 再唤醒。
5. **permit 分支漏唤醒**：unpark 只置 permit 不广播 → 睡在共享条件上的绑定承载线程收不到。permit 与入队两分支都要广播。
6. **Fiber 后端与 CRT/stdout 长持锁的丢唤醒类**（Windows 特有，Linux 0 复现）：vthread 体走 `println`（锁内含系统调用的长持锁窗口）即 ~25% 挂死。锁定「CRT/TEB 交界」后按 Q10 退路换后端：Windows 换 Win64 asm + 手工 TEB 维护，Fiber 全退役。教训：跨用户态切换机制 × CRT 内部锁是独立风险面；退路要真写进设计文档，咬人时直接换不要恋战。
7. **改道不补启动 = 潜伏挂死**（P1a 埋、P2 期全链才炸）：`__koral_nanosleep` 改走 park 定时器后，纯 sleep 程序从不 spawn → 调度器不启动 → 定时器线程不存在 → 永挂。修法：认领汇聚点 `wait_claimed` 开头 `sched_ensure()`。教训：把「某调用改走调度器」的改动必须连带回答「调度器还没启动时这条调用是谁在服务」。
8. **push 不唤醒定时器线程 = 冷堆挂死**（同族续）：condvar 超时等待、rwlock 超时等待、`Thread.try_wait_ms` 三处 push 后漏 `wake_all`。修法：唤醒下沉进 `timer_push_locked` 本体——**共性步骤收进被调方，别让每个调用点各记一条**。
9. **跨赛段的过期 `finished` 读 = publish 双跑 = 双 free**（P1a 埋、任务搅动下低频爆，2026-12-03 收口）：worker 循环在 `swap_to` 返回后先跑收尾器（可能重新入队），再读 `vt->finished` 决定 publish——窗口被抢占时另一 worker 跑完整个新赛段（finish + publish + free），滞留 worker 读到新赛段的完成位再 publish 一次（双 free），另一 worker 的收尾器还把死上下文复活进队列。修法：**赛段结果在 `swap_to` 返回瞬间快照**（此刻上下文既不在队列也不在别处运行），publish 判定只信快照；`publish_finished` 加一次性认领。教训：**「完成/发布」决策读取的状态必须属于刚结束的那段执行**。钉：`tests/runtime-cases/task_churn_pin.c`（verify 40 发并行电池）。

### 后端替换的实证配方（`.verify-work/tebprobe.c` 探针可复跑）

独立/自定义假栈（VirtualAlloc 自管）被内核当线程栈做「按页增长 + 底部优雅 STACK_OVERFLOW」的配方三件：① **布局** `[按需增长的保留区][3 页 PAGE_GUARD|RW 守卫窗][1 页已提交 RW 顶页]`（守卫窗是增长触发器；TEB StackBase=顶、StackLimit=RW 下限**必须真实**、DeallocationStack=映射基址）；② **TEB 三字段随切换存取**（Go 同款，StackLimit 是活值）；③ **溢出报告落点 = 入口 trampoline 的 SEH 帧**（栈顶全提交，解卷后跑 handler）。

组内默认大小另走 slab：每块一次预留四个 `[guard][usable]` 固定槽。Windows 槽首租与独立栈共用初始化：只提交顶页与其下三页 `PAGE_GUARD`，TEB 的 `StackBase/StackLimit/DeallocationStack` 指向同一增长模型；归还槽保留 live StackLimit。触到底部的 slab 与独立栈经过相同异常分类和命名 panic。POSIX 对应为一块 `mmap`，每槽首租才 `mprotect(PROT_NONE)` guard。空闲链归还/再取零 VM 系统调用，也没有 decommit/dontneed 回退；组注销一次释放整块 slab。自定义尺寸保留独立映射，避免稀有尺寸永久占住专桶。`stack_slab_reserve_pin` 同时持有 64 个空闲体，钉住 Windows commit charge。实测切换约 14ns 级，栈映射不再进槽复用热路径。

## P1b（2026-12-02，已落地）

执行身份统一 + 统一线程句柄 + 创建 intrinsic（运行时、std API、双编译器镜像三面）：

- **统一句柄** `KoralThreadHandle`（kind 0=OS 线程 / 1=池化 vthread，refs=2）：`Thread.wait` 走 park 化等待链；OS 资源 spawn 侧即时回收。
- **身份统一**：id/名字随 vthread 上下文；`ensure_bound` 惰性绑定 OS/外部线程——进运行时的一切都是虚拟线程；全局初始化链挂 ctx（`ginit_*` 三件）。
- **spawn 分流**：`Task` 加 `set_os_thread` 开关（2026-12-03 退役，并入 `Task.parallel`）——`spawn_thread` 与 `spawn_vthread` 两个 intrinsic（后者 2026-12-03 退役，改 concurrent 形态）；koralc + compiler-reference 两侧镜像，穷尽检查当站点清单，套件裁判。
- **钉**：p1b 冒烟（池化 + 独立线程 + 身份 + park join）Windows 10/10、WSL 10/10。

## P2a/P2c（2026-12-02 起，2026-12-06 组内 poller 收口）：万级连接验收过闸

would-block 的 socket 操作挂起虚拟线程而不是占住承载线程；`__koral_socket_*` 拼写与返回契约逐字不变。进程已无全局 reactor 线程：每个 `__koral_Group` 首次 I/O 等待时惰性建本组 poller，空 runqueue 的组线程直接阻塞在 epoll/kqueue/IOCP；外组 unpark 和定时器只向目标组的 kick 描述符/完成端口投事件。yield-only 队列永不真空时，组循环在每次派发前做一次非阻塞收割，避免 CPU 兄弟饿死已就绪 I/O。

注册表从 socket 专用改为公共 source：socket、pipe、eventfd、inotify、pidfd 和进程退出共享 waiter 队列、generation、引用计数与 closed 篱笆。注册归等待者的 home group；空闲注册在该次等待结束后立即撤销，所以 socket 跨组传递时第一次真正等待就登记到新组。close 仍把真实系统关闭延迟到末引用，避免 fd 号复用盗领旧事件；connect 完成 = 写就绪 + `SO_ERROR`；`wait_readable` 先零超时探测。

平台路径：Linux = `epoll` + `eventfd` kick/pidfd；macOS/BSD = `kqueue`，文件 fd 用 `EVFILT_READ/WRITE`，子进程用 `EVFILT_PROC`；Windows = 组专属 IOCP，socket 事件与进程句柄通过 `RegisterWaitForSingleObject` 汇入完成端口。Windows 注册对象把每个已投递/处理中 completion key 算作生命周期引用；注销回调并不会早于 key 消费释放对象，组回收也会先摘除/持引用再关闭端口。Windows 子进程捕获管道改为一端继承、父端带 `FILE_FLAG_OVERLAPPED` 的命名管道，`ReadFile`/`WriteFile` 的完成同样走组 IOCP。POSIX 管道置非阻塞；两类管道均不再启动每流读线程。

钉：`tests/runtime-cases/net_reactor_pin.c`（超时语义、1024 并发回显、定时器交错、close 竞态；POSIX `full` 验 10000，Windows 用 5000 作为合理服务规模门槛）和 `tests/runtime-cases/group_poller_pin.c`（socket 跨组、park 化 pipe/process、Linux eventfd/inotify/pidfd）。Windows 没有照搬 wepoll：socket 继续通过每 fd 的 WSA event → 组 IOCP 兼容桥，进程句柄和 overlapped pipe 也落 IOCP；这足够覆盖普通客户端/低万级服务负载，不为次要网络平台额外维护一套 epoll 兼容层。踩坑：客户端顺序 close 的 TIME_WAIT 挤爆临时端口（Windows ~16k）→ `SO_LINGER(0)` + `SO_REUSEADDR` + 新 fd 重试 + backlog 16384。

## P2b（2026-12-02，已落地；pin 面 2026-12-03 退役）

- pin API（`pin_current_thread`/`unpin_current_thread`）——**2026-12-03 决议退役**（迁移退役、TLS 稳定后无坑可绕）。钉当时的鉴别力记录：钉住者 20 次等待承载零变化 vs 未钉对照组迁移 19 次。
- worker 配置 `KORAL_WORKERS`——**2026-12-03 转库层**（池模块配置面）。

## P3（2026-12-02，已落地；补偿面 2026-12-03 转契约）

- **补偿修复**（P1a 遗留真 bug）：`run_blocking` 临时 worker「下个空闲循环退场」只有注释没有检查——每次调用泄漏一线程。改为「并发阻塞数 = 临时工数」不变量。**机制随 run_blocking 退役**，不变量写法留档。
- **自动补偿的粗粒度长尾**：`getaddrinfo` 原先由 `run_blocking` 包装——**2026-12-03 改契约**（「会阻塞本线程组」+ `Task.parallel` 出路）；`waitpid 族` 与子进程 pipe 在 2026-12-06 改为 poller 挂起，不再属于不可挂起长尾。
- **契约（文档化）**：仍只作用于普通同步文件 IO/DNS/foreign 长调用；socket、pipe、eventfd、inotify、pidfd 和进程退出均走组 poller，不会占住本组。
- **观测面**：设计未定契约，仍未做。

## 已收口（2026-12-03）：任务/计时搅动下的低频堆/栈破坏 = bug 类 9

- **症状**：`sync_mutex_test`、`async_timer_cancel_reset_race_test` 等用例在 verify 套件的**并行负载**下低频崩（AV / GS cookie 快速失败两张脸；单跑大多过）；三轮全链 1731→1734→1737/1738。**非 P2/P3 引入**（stash 回合并点的旧运行时同率崩）；非合并编译器（纯 C 复现件同崩）。
- **定凶过程**：纯 C 复现件（现 `tests/runtime-cases/task_churn_pin.c`，负载下 Windows 约 8-11/40）→ 隔离区实验（ctx 结构体与栈都不真释放 + 全触点校验）当场在源头抓获「finalize 触碰已退役 ctx」→ 事件环 trace 铁证：`run_out(赛段A) → unpark/retire(publish) → finalize(赛段A) 爆` 这个单线程不可能的顺序，坐实**两个 worker 同时在一个上下文的循环体内**（bug 类 9，详见踩坑清单）。
- **修法**：worker 循环在 `swap_to` 返回的瞬间**快照本赛段结果**（此时上下文既不在队列也不在任何核上跑，快照无竞态），finalizer 之后的发布判定只用快照——永不复查共享 `finished`（那是「曾经结束」不是「本次结束」）；`__koral_thread_publish_finished` **一次性认领**（`h->finished` 交换），二次进入直接退出，不再双排干/双毁/双放实体引用。
- **修后**：修复版 Windows 120/120 全净（插桩版 0 复活），五 pin + net 10k 验收全绿；Linux 侧 bug 版 80 发未爆（该窗口是 Windows 调度时机特性），机制与修复是结构性的、平台无关。
- **已排除**（定凶前）：timer 上下文生命周期（已加引用计数硬化）、运行队列双入队（in_runqueue 守卫 + 完工守卫 + unpark 拒收 finished）、堆块越界/双免（自研红区+魔数分配器全程接管 malloc/free，7 崩 0 命中）。
- **教训**：自研复现件的 closure env 必须遵守引用计数协议（`retain = ++*env`），裸指针当 env 是野写自伤——本次一度把自伤当成目标 bug 的现场（12/12 必崩），浪费了一轮；复现件先过协议检查再采信。另：**verify.sh 开局 `rm -rf .verify-work`**——调研草稿别放它的 WORK 目录（本次被连坐清掉一批），独立草稿目录（`.dbgwork/`）自管。
- **后记（runtime stress 段的追踪器误报）**：refcount_release_race 等三钉的「地址基」free 追踪器在 24B 热尺寸级会被年轻对象（join 的 waiter 节点）回收同一槽位骗过——同地址的合法 free 被记成「已注册块的第 2 次 free」。定性三步：尺寸隔离实验（fixture 加 256B 尾巴挪出热级 → 0/40，坐实别名依赖）+ 红区魔数分配器（每块独立 VirtualAlloc，全程接管 malloc/free → 0/40 无真双免）+ 事件环现场。修法两道叠加：追踪器升级「复用感知」（新分配落到注册地址即解除追踪；真双免仍必报）+ fixture 尺寸隔离。RC 协议本身（RcBox：free 唯一判定点在 weak 归零跨越）经数学推演与红区验证均恰好一免。
- **macOS 验收侧证（Q17，arm64）**：同窗口的 ASan 铁证——**同一 VtCtx（208B）被 memset 于已 free 的块**（两个 worker 的 `thread_publish_finished` 双跑），与上面的事件环证据同源互证。互补硬化随验收落地：`finished` **全原子**（trampoline 释放写 × unpark/finalize/快照的获取读——汇编换栈不是 C11 边，缺配对时另一核的 unpark 可能读不到完工位、把已完工上下文重新入队，换进 trampoline 尾巴的死路）；`handle->vt` 槽位原子交换（`handle_is_self` 的读竞争）。

## macOS 验收期的同步层两件（2026-12-03，Q17 本地验证）

### 已修：唤醒类混流（拆条件变量时的自伤）

- **症状**：给同步层加定向唤醒（signal 一个 worker，替代每 hand-off 全广播）后，`refcount_concurrent_release_stress` 100% 挂死。
- **根因**：调度条件变量拆成两类（worker 等 `cvw`、载体/timer 等 `cv`）时，**timer 线程的空堆等待漏改**——它还睡在 `cvw` 上，把唤醒 worker 的信号吃掉，runnable 永远等不到人接。
- **修法**：`sched_wait`（worker 类）与 `sched_wait_carrier`（载体类）分家，timer 空堆等待归载体类。**教训**：拆唤醒类时要枚举**全部**等待方——定时线程这类「隐形等待者」最容易漏；错类等待者吞掉信号后症状是丢唤醒，不是错误。

### 记档（未修）：park 型同步层的争用成本

- **症状**：`sync_atomic_cell_update_counter_test`（8 任务 × 5 万次 `AtomicCell.update_and_get`）实测 **~27s**（干净机）；应为毫秒级。同一形状换 OS 线程 + pthread 互斥会快两个数量级。
- **定性**：短临界区 + 高争用下，hand-off 型 park 互斥的每次交接 = 换栈 + 调度锁 + 唤醒；系统态时间以百秒计（psynch）。已落的缓解（**定向唤醒**替代全广播、**park 前自旋**）把它从分钟级拉回 27s 量级——仍在差分步 60s/测的预算边缘。
- **试过并回退**：Go 式「放锁 + 唤醒 + 重争」（无 hand-off）+ 无锁解锁快路径 + held/waiters 两位编码。**引入活锁**（纯互斥压测 8 任务 ×20 万 lock/unlock 冻结；tracing 证实是唤醒/入队交界丢上下文），已整体回退到 hand-off。重攻此题请自备：(a) 互斥状态机的**不变量清单**（state 与队列的蕴含关系）先写在纸上并逐条破坏测试；(b) 纯互斥压测 + AtomicCell 压测两件夹具；(c) ASan 判内存病、**TSan 不可用**（汇编换栈它跟不了，SEGV 在它自己的 StackDepot 内部）。
- **候选方向**（未试）：临界区内联短自旋（hand-off 前给队首等待者一个自旋窗）；`AtomicCell.update_and_get` 的乐观形改单锁贯穿（f 短时）或给 Int 等平凡 T 走 CAS 快路径；调度锁分片（按 vthread 哈希）。

## macOS 验收期的 net reactor 三件（2026-12-03，Q17 本地验证）

`net_reactor_pin` 在 mac 上从未绿过（此前两条全链都在更早的阶段折了）。查下来一真两形态：

### 已修（测试侧）：可移植 sockaddr 契约——mac 的 `sin_len` 一票否决

- **症状**：`timeout_case` 首个 connect 直接 -1，`errno=47 EAFNOSUPPORT`；连 bind 都是假失败（listen 隐式绑出了端口）。
- **根因**：runtime 的 POSIX 路径吃 **Koral 可移植 sockaddr**（16B：`[0..1]`=family LE、`[2..3]`=port BE、`[4..7]`=addr，见 `SocketAddr.to_sockaddr_bytes` 与 `__koral_decode_sockaddr_portable`），decode 时在 BSD 上补 `sin_len`。钉的 `fill_loopback` 却 memcpy 了 **native `sockaddr_in`**——win/linux 无 `sin_len` 字节、两种布局恰好重合，mac 上 family 被顶到 0x0200。**契约正方是可移植格式**（Koral stdlib 产的就是它），钉是错方。
- **修法**：`fill_loopback` 两平台同形、显式装可移植字节（family LE u16 + port BE u16 + 127.0.0.1）。教训：**跨平台字节契约不要用平台 struct 拼**——重合是巧合，BSD 的 `sin_len` 是照妖镜。

### 已修（运行时侧）：reactor 快照→投递的 fd 复用竞态（代数围栏）

- **根因**：reactor 把 poll 兴趣快照成 fd 列表，poll 之后**按 fd 号回查 entry** 再 claim waiter。快照到投递的窗口里若该 fd 关闭并被新连接复用，**陈旧的就绪事件会认领新连接的等待者**——正在 connect 的 socket 被别人的写就绪唤醒时 `SO_ERROR` 还是 0（进行中），于是**伪成功**：send 入缓冲、握手从未完成、收尾时 RST（w=5 转 r=-1 ECONNRESET / w=-1 EPIPE 一串）。
- **修法**：`SockEntry` 加唯一 `gen` 代数戳；快照记 `(fd, gen, 方向)`，投递时**代数比对**，不符即弃。不持引用跨越 poll（持引用会让已 close 的 socket 多活一段，反把 4 元组碰撞窗口撑大——试过并弃）。顺带：`__koral_socket_connect` 的 park 唤醒后用 `getpeername` 硬校验真完成（ENOTCONN 则回炉），封死「写就绪误报→SO_ERROR 进行中为 0」的伪成功面。

### 记档（测试侧）：somaxconn=128 的幽灵连接——回声失败潮的真凶

- **症状**：1024 并发 connect 的规模段**双峰**抖动：一跑全绿、一跑几百个 echo 失败（ECONNRESET/EPIPE）；worker 数 4/8 反而比 12 更糟（时序竞态面）。ASan 全程干净（不是内存病）。
- **定凶**：端口级配对追踪（客户端本地端口 ↔ 服务端对端端口）——失败潮里 **`cli_pair=1024 / srv_pair=1021`**：失败的连接**从未被 accept**，却显示「已连接」且 send 成功。真凶=**backlog 溢出的幽灵连接**：`kern.ipc.somaxconn=128`（mac，listen 要 16384 也被钳到 128），千级突发下内核握完手就丢弃未 accept 的 socket，首发数据触发 RST。win（backlog 尊重）/linux（somaxconn 高）上钉全绿的原因。分波 connect 12/12 全绿反证归因。
- **修法（按钉自己的设计注释补全）**：注释早写明「backlog 会溢出、生产客户端会重试」——但原重试只盖 connect 失败，没盖「幽灵在 I/O 才爆」。改为**整段 episode 重试**（connect+send+recv 一把，连接级死亡 `w<0||r<0` 重试 25 轮；数据级不符=真 bug 立即报）。15/15 全绿，close 形态、**10k full 形态 `conn_ok=10000 conn_fail=0`** 全过。
- **教训**：端口/4 元组级配对是查「谁的连接死、何时死」的利器（`getsockname`/`getpeername` 双侧打点按端口 join）；**双峰抖动先想系统性事件**（backlog/端口耗尽/fd 上限），别按单发竞态一条条猜——本次在单发竞态上空转了很久。
- **模型翻转后的第二形态（2026-12-04）**：组模型（一线程=一组、协作循环）把 connect 突发压得更集中，溢出的第二张脸是 **connect 直接 ECONNRESET**（队列满即 RST，不再都是「握完手再丢」的幽灵）——10k full 挂 ~2700 个 `connect_fail`。又抓到 episode 重试的形状漏洞：**connect 连败 25 次直接放弃整个客户端**，外层 25 轮 episode 预算轮不到。改为 connect 耗尽也走 episode 级退避重试后 7/7 全绿。**留观**：组模型下 accept 侧与 connect 突发同线程串行（unpark 入队尾、排在上万 runnable 之后），accept 密集负载的调度公平性是新模型的固有张力——真服务要 `Task.parallel` 起独立接收组（模型契约里「阻塞停组、parallel 是逃生口」的正例）。

## 后续未做（2026-12-03 决议后的新清单）

捕获搬移（v2）；抢占轨道（safepoint/减量计数）；观测面；
win-arm64 后端（`#error` 留未来）；reactor 可扩展后端（epoll/kqueue/IOCP，纯性能升级）；
**park 互斥的高争用成本**（mac 记档：短临界区高争用 ~27s，缓解已落、候选方向见
「同步层两件」——调度锁分片/临界区自旋窗/AtomicCell 快路径）。mac 验证（Q17）已于
2026-12-03 用户侧执行并落记录（见「macOS 验收」两节）。
