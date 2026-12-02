# virtual-thread-implementation — 虚拟线程落地记录

> 对应设计：[`../design/virtual-thread-design.md`](../design/virtual-thread-design.md)
> 体裁：实现记录（只追加）。P0 与 P1a 的落地事实、协议定稿、踩坑清单。

## P0（2026-12-02，已落地）

- `__koral_VtCtx` 切换核心进 `std/koral_runtime.c`：Windows Fiber（`CreateFiberEx`/`SwitchToFiber`）+ POSIX per-arch asm（x86_64/arm64，文件内 `__asm__`，构建线保持「clang 直编 koral_runtime.c 单文件」零改动）。
- 溢出分类改查上下文栈界登记（pthread 回退保留给承载线程）。
- 钉：`tests/runtime-cases/vthread_ctx_pin.c`（机制 + 成本 + 溢出两模式）。实测 Windows 切换 24ns / 创建 4.8µs；WSL Linux（x86_64 asm）9.4ns / 4.1µs。
- **Fiber 跨线程切换实证**（Win11 x64）：主线程建 fiber、另一线程切入往返 ×2 正常——唤醒即迁移在 Fiber 后端成立，Q10 退路（全 asm）未触发。
- Windows 溢出后 abort 退出码随死亡路径 3 或 139（报告行恒一致）；CET 影子栈与 ret 式切换不兼容（构建未启用，已注释在案）。

## P1a（2026-12-02，已落地）

调度器 + park 化同步原语（C 运行时层，FFI 面逐字不变、std .koral 零改动）：

- **调度器**：worker 池（`available_parallelism`）、全局运行队列（唤醒即迁移，Q1 裁定 (b)）、定时唤醒线程（最小堆）、`run_blocking` 补偿 worker、`yield` 让出。
- **换出协议**（设计文档「调度」节）：`park_state` 三值（running/parking/parked）；park 置 parking 后换出，**收尾器**（worker 在 `swap_to(ctx)` 返回后运行）观察 permit 决定入队或标 parked；unpark 对 parked 直接入队、否则置 permit。上下文只在寄存器状态完整保存后才可入队——迁移安全。yield = permit 自置 + park，无额外机制。完成路径换回**当前承载线程**的 worker 上下文（不是创建者——迁移安全）。
- **同步原语**（全部 park 型）：Mutex（state 三值 + hand-off 交接）、Condvar（无隙等待 + 陈旧节点跳过）、SharedMutex（单一 FIFO 队列 + grant 语义）、Timer/Ticker 睡眠、`sleep`、`Thread.wait` 底层（OS 线程句柄的 join 仍阻塞承载——P1b 改 park 化）。等待节点引用计数：owner + 队列 + 定时堆各持一引，claim 先于放引（touch-before-drop）。
- **钉**：`tests/runtime-cases/vthread_sched_pin.c`——500×100 互斥风暴、4×4 生产消费（容量 64）、超时双形态、200×500 让出、20 路并发 50ms 睡眠、定时器取消、rwlock 读写、`run_blocking`。Windows 6/6、Linux 3/3 全绿；Linux TSan 过（告警均为测试自身轮询读的良性竞争）。

## 踩坑清单（P1a 调试期的五个 bug 类，按杀伤力排序）

1. **检查与睡之间的丢失唤醒类**（最难，Windows -O1 必现、-O0 不现）：等待方「读条件 → park」的间隙与唤醒方的 claim/unpark 交错，唤醒被吸收成假唤醒后条件永不再满足。纸面逐条推演全部封闭、机器持续复现——最终不靠推理靠**形态**根治：条件检查与置 parking 收进同一把调度锁（无隙等待，经典 check-then-sleep）。教训：这类协议不要写「检查、睡两步」，写「锁内检查+睡」。
2. **fast-path 绕过队列锁**：解锁的无锁 CAS(1→0) 插进「入队 + state=2」之间 → state=2 却无人持有，全体冻结。不变量「state==0 ⇒ 队列空」的维护必须全员过锁。
3. **陈旧节点吞信号**：超时的等待者留在条件队列里（懒删），signal 不跳过已 claim 的节点就会把唤醒丢在死节点上。signal 必须跳过陈旧节点循环。
4. **批醒与重查互斥**：rwlock「批量唤醒读者 + 醒后重查队列非空则重新入队」自相矛盾 → 读者永远睡。改 grant 语义（被醒 = 已获锁）+ 批量授权先置 state 再唤醒。
5. **permit 分支漏唤醒**：unpark 只置 permit 不广播 → 睡在共享条件上的绑定承载线程收不到。permit 与入队两分支都要广播（信号会打到错误的等待类）。

另有两条小经验：等待节点引用计数（owner+队列+堆）必须 claim-先于-放引；取证用的事件环要防「认领未填」与轮询洪水两类假象（本例中两次取证被假象误导）。

## P1b（2026-12-02，已落地）

执行体身份统一 + 统一线程句柄 + `spawn_vthread` intrinsic（运行时、std API、双编译器镜像三面）：

- **统一句柄** `KoralThreadHandle`（kind 0=OS 线程 / 1=池化 vthread，tid=实体 id，os_tid 自判，refs=2）：`Thread.wait` 走 park 化等待链（发布完成时认领唤醒），OS 资源在 spawn 侧即时回收（`pthread_detach`/`CloseHandle`），句柄末引时清空陈旧等待链。
- **身份统一**：id/名字随 vthread 上下文走（迁移安全）；`ensure_bound` 惰性绑定 OS/外部线程——进运行时的一切都是虚拟线程；全局初始化链从 TLS 改挂 ctx（`ginit_*` 三件）。`current_thread_id()` 返回 vthread id。
- **spawn 分流**：`Task` 加 `os_thread` 开关（`set_os_thread`）——`spawn_thread`（OS 线程承载一条 vthread）与 `spawn_vthread`（池化）两个 intrinsic；koralc + compiler-reference 两侧镜像（or 模式共享 case 体、typed/MIR/mono/sema/codegen 全链），穷尽检查当站点清单，套件裁判。
- **钉**：p1b 冒烟（池化 + 独立线程 + 身份 + park join）Windows 10/10、WSL 10/10。

## 踩坑清单（续）：bug 类 6——Windows Fiber 后端 × 长持锁（P1b 调试期）

6. **Fiber 后端与 CRT/stdout 长持锁的丢唤醒类**（Windows 特有，Linux 0 复现）：vthread 体内只要走 `println`（固定串、无 malloc 也一样）就 ~25% 挂死，现场是 vthread 永久停在 stdout 互斥的等待上（parked、等待节点无认领）；纯 spawn/join 15/15 净、纯 C 层互斥/handle 压测全净、ASan 报告是 fiber 栈误报。触发面锁定「锁内含系统调用的长持锁窗口」× Fiber 切换的 CRT/TEB 交界——不再深挖，**按 Q10 记录在案的退路换后端**（用户裁定「就用 Go 同款」）：Windows 池上后端换 Win64 asm + 手工 TEB 维护，Fiber 全部退役。换后同一冒烟 15/15、15/15、15/15 全净。教训：跨用户态切换机制 × CRT 内部锁是独立风险面；退路要真写进设计文档，咬人时直接换不要恋战。

### 后端替换的实证配方（`.verify-work/tebprobe.c`，探针可复跑）

假栈（VirtualAlloc 自管）要被内核当线程栈做「按页增长 + 底部优雅 STACK_OVERFLOW」，配方三件：

1. **布局**：`[按需增长的保留区][3 页 PAGE_GUARD|RW 守卫窗][1 页已提交 RW 顶页]`——守卫窗是内核栈增长的触发器（裸未提交页 = 野写，不增长）；TEB `StackBase`=顶、`StackLimit`=RW 下限（**必须真实**，谎报全提交则触碰变野 AV）、`DeallocationStack`=映射基址。触碰守卫窗 → 内核补交并下滑窗口（实测 3 页窗滑动、增长存活）。
2. **TEB 三字段随切换存取**（Go 同款）：`StackLimit` 是活值（内核增长时下滑），存进上下文随切换保存/恢复；Base/Dealloc 按上下文静态恢复。窗口期不跑任何可探测栈的代码。
3. **溢出报告的落点 = 入口 trampoline 的 SEH 帧**：底部溢出的异常回溯找到 trampoline 帧（栈顶、全提交）解卷后才跑 handler——这正是系统 fiber 启动桩白送的角色；`__try/__except` 过滤器只报 STACK_OVERFLOW（真故障继续上抛，保住 ASan/崩溃报告的旧命运）。曾试的两个替代（SetThreadStackGuarantee、着陆页）都非必要。

实测（探针 + pin）：假栈增长存活、底部死于 `0xC00000FD`、报告行 `Panic: stack overflow (thread: …)` 照旧；切换 14ns 级与 Fiber 同档。

## 未做（P1b 之后）

guide 中英；mac 提交后验证（用户侧，Q17：arm64 asm、SIGBUS 路径、16KB 页取整）；win-arm64 后端（当前 `#error` 留作未来工作，asm 半份 + TEB 走 x18）；P2（网络 reactor、工作窃取、pin API）、P3（文件/DNS/进程补偿）。
