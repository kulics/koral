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

## 未做（P1b，见设计文档「实施」）

执行身份统一（四入口、`current_thread_id`/名字收敛、main-hop、`Lazy.init_owner`、全局初始化链 vthread-local）、API 落点（`Task.set_os_thread`、`spawn_vthread` intrinsic 拆分、两侧编译器 intrinsic 表、Thread 句柄 park 化 join）、guide 中英。
