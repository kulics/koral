# 任务生命周期 API

> **Status**：Implemented · 2026-12-16
> **范围**：泛型 `Task[T]` / `Thread[T]`、TaskPool handle、协作式 cancellation 与 Result-first TaskScope。
> **对应实现**：[virtual-thread-implementation.md](../implementation/virtual-thread-implementation.md)
> **非范围**：Future/JoinHandle、强制终止 FFI/CPU、任意 TaskLocal、自动聚合异构结果。
> **相关正本**：[`std-capability-design.md`](std-capability-design.md) 的 P0.2 /
> [`concurrency-design.md`](concurrency-design.md) 的 channel-first 模型 /
> [`virtual-thread-design.md`](virtual-thread-design.md) 的虚拟线程模型 /
> [`std-api-design.md`](std-api-design.md)。

## 摘要

Koral 已经有 `Task` 负责配置创建、`Thread` 负责任务生命周期。下一步不新增第二套
句柄，直接把这两个已有类型泛型化：

```text
Task[T] --spawn()--> Thread[T]
```

- `Task[T: sendable]` 持有返回 `T` 的闭包；
- `Thread[T: sendable].wait()` 直接返回 `Result[T]`；
- `Thread.try_wait()` 返回 `Result[Option[T]]`，与 Process API 对齐；
- 重复 wait 回放共享 completion state 中的同一个结果，不新增一次性 `join`；
- `run_task_scope` 用闭包限定一组 child 的生命周期；
- channel 仍承担事件流、多结果、进度与跨组件协议。

runtime spawn ABI 可以继续运行 `() -> Void` wrapper；用户结果缓存在 Koral 侧的
completion state 中，不引入 async/await，也不需要额外 Future。

## 为什么不新增 `join` / JoinHandle

`wait` 已经是 Koral 的生命周期动词，Process 也使用同一拼写：

```koral
Process.wait(): Result[ExitStatus]
Process.try_wait(): Result[Option[ExitStatus]]
```

泛型化 Thread 后，最一致的形状是：

```koral
Thread[T].wait(): Result[T]
Thread[T].try_wait(): Result[Option[T]]
```

新增 `join()` 会让“等待完成”和“取得结果”分成两条动作面，却没有额外能力。
新增 JoinHandle 更糟：它会复制 Thread 的 wait/detach/Drop/self-wait/multi-waiter 状态机。

`wait` 不是 move-once join。Koral 的 Thread 是共享 mutable handle，completion 结果可从
共享状态按值复制；因此每个 waiter 都能观察同一 `T`。这与 Process.wait 的幂等语义
一致，也支持 TaskScope 在关闭时收口、调用方之后再次读取结果。

## Public API

### Task

```koral
public type mutable Task[T: sendable];

given[T: sendable] Task[T] {
    public parallel(f: sendable () -> T): Task[T];
    public concurrent(f: () -> T): Task[T];

    public with_name(self, name: String): Task[T];
    public with_stack_size(self, size: Int): Task[T];

    public spawn(self): Thread[T];
    public run(self): Result[T];
}
```

当前 `Task.parallel(() => {})` / `Task.concurrent(() => {})` 自动推断为
`Task[Void]`，调用写法不变。

通用 `Task[T]` 是非 sendable builder：它可以保存普通 `Task.concurrent`
捕获，因此必须在创建者线程组完成配置并 spawn。`Thread[T]` 是已绑定并启动
的执行实体，可以经 Channel、parallel closure 或共享对象跨线程 wait、cancel
和重放结果。

`T: sendable` 是必要边界：Thread handle 本身跨线程共享，任何 waiter 都可能是返回值
的接收者。不能只因 closure 在当前线程组运行就放宽。

### Thread

```koral
public type unsafe sendable mutable Thread[T: sendable];

given[T: sendable] Thread[T] {
    public cancel(self): Void;
    public cancel_after(self, timeout: Duration): Void;
    public cancellation_requested(self): Bool;
    public cancellation_reason(self): Option[CancellationReason];

    public wait(self): Result[T];
    public try_wait(
        self,
        timeout: Duration = 0ms,
    ): Result[Option[T]];

    public detach(self): Void;
    public id(self): UInt64;
    public name(self): Option[String];
}
```

不增加 `ThreadError`。wait 的执行基础设施失败继续使用现有 Error 契约；若将来有
多个稳定分支需要判断，再单独提案类型化错误。

### wait / try_wait 语义

- `wait()`：等任务结束并返回 `Ok(T)`；
- `try_wait(0ms)`：非阻塞探测；运行中返回 `Ok(None())`；
- `try_wait(timeout)`：期限内未完成仍返回 `Ok(None())`；
- 完成时 `try_wait()` 返回 `Ok(Some(value))`；
- task 自己等待自己返回 Error，不 panic；
- detached handle 返回 Error；
- 成功后的重复 wait / try_wait 回放同一缓存结果；
- 任意共享 handle 的 waiter 都观察同一完成 outcome。

若 `T` 是 sendable mutable 对象，重复返回的是对象引用/句柄的 Koral 值副本；并发访问
仍受该对象的现有 sendable 锁/同步契约约束。

### 业务错误

业务失败仍放在 `T` 中，不增加 TaskResult / TaskError：

```koral
let task = Task.parallel(() => load_user()).spawn();
let user = task.wait().flatten() or return;
```

closure 返回 `Result[User]` 时类型是：

```text
Result[Result[User]]
│       └─ 业务结果
└─ wait 基础设施失败
```

现有 `flatten()` 保留外层或内层 Error。

### 快捷函数

```koral
public let spawn_parallel_task[T: sendable](
    f: sendable () -> T,
): Thread[T];

public let spawn_concurrent_task[T: sendable](
    f: () -> T,
): Thread[T];

public let run_parallel_task[T: sendable](
    f: sendable () -> T,
): Result[T];

public let run_concurrent_task[T: sendable](
    f: () -> T,
): Result[T];
```

现有 `Void` 调用保持 source-compatible；显式注解改为 `Thread[Void]`。

## 为什么 channel 仍然是主通道

`Thread[T]` 只覆盖“一个任务、一个终值”：

| 需求 | API |
|---|---|
| 单任务终值 | `Thread[T].wait()` |
| 零终值，仅等完成 | `Thread[Void].wait()` |
| 事件流 / 多结果 | channel |
| 进度 / 心跳 | channel |
| 服务组件之间的协议 | channel |
| worker 提前发送多个结果 | channel |

TaskPool 使用 `spawn[T]` 返回 `PoolThread[T]`；`run[T]` 是 `spawn + wait`。
构造面拆为最小 `TaskPool.new(workers)` 与
`TaskPool.new_with_config(workers, TaskPoolConfig)`；capacity、item/worker stack
与 name 都通过 immutable `with_*` policy 配置。
丢弃 `PoolThread` 等价 detach，不取消工作项。原 fire-and-forget `run` / `try_run`
分别迁移到 `spawn` / `try_spawn`。

池内 work item 不是公开 `Task` builder：公开 builder 可保存普通闭包并必须
留在创建者线程组；TaskPool 则只跨组运输 `sendable` work closure。工位组收到
工作后直接走内部 detached `spawn_concurrent`，不经过 `Task.spawn()`，也不为每项
制造可 join `Thread`、`ThreadCompletion`、任务级 `CancellationState` 或
`AtomicInt`。用户看到的 `PoolThread` 状态仍是提交者完成/取消契约的一份。

## TaskScope：词法生命周期边界

`Task[T]` / `Thread[T]` 提供单任务结果；TaskScope 在它之上提供一个不能泄漏 child
的词法边界。

它直接覆盖两类形态：

1. **请求式 fan-out**：同步 HTTP/业务入口并发读取用户、配置和权限；任一早退路径
   都必须先确认 child 全部结束，父请求不能带着后台工作返回。
2. **局部资源围栏**：child 共同使用当前函数创建的非 sendable/local 资源，调用者
   只能在 scope 结束后释放。这里 scope 的词法边界给资源 owner 一个可见的终止点。

第二类是 scope 相对手工 join list 的增量：运行时登记补在 `Task` 创建处，公开
Thread 是否 drop/detach 都不改变 scope 的收口义务。

scope body 返回 `Result.Error` 时自动 cancel 兄弟；取消是 cooperative 请求，scope
仍等待全部 child 排干后才返回。未 wait 的 child Result 不参与该 policy。

### Public API

公开入口不是手工 `new()/close()`，而是闭包：

```koral
public type unsafe sendable mutable TaskScope;

given TaskScope {
    public spawn[T: sendable](
        self,
        task: Task[T],
    ): Thread[T];

    public spawn_parallel[T: sendable](
        self,
        f: sendable () -> T,
    ): Thread[T];

    public spawn_concurrent[T: sendable](
        self,
        f: () -> T,
    ): Thread[T];

    public cancel(self): Void;
    public cancel_after(self, timeout: Duration): Void;
    public cancellation_requested(self): Bool;
    public cancellation_reason(self): Option[CancellationReason];
};

public let run_task_scope[T: Any](
    body: (TaskScope) -> Result[T],
): Result[T];
```

`TaskScope` 不公开 constructor 和 close。它只由 `run_task_scope` 创建，scope
自身可跨线程共享，内部用同一 mutex/condvar 保护 pending count 与关闭状态。
公开 handle 是 body authority：它只在 `Open` 时自行拥有 spawn/cancel authority。
scope.spawn 接收已经配置好的 `Task[T]`：

```koral
let outcome: Result[Pair[User, Config]] = run_task_scope((scope) => {
    let user = scope.spawn(
        Task.parallel(() => load_user())
            .with_name("load-user"),
    );
    let config = scope.spawn(
        Task.concurrent(() => load_config()),
    );

    let u = user.wait() or return;
    let c = config.wait() or return;
    Result[Pair[User, Config]].Ok(Pair(u, c))
});
```

`spawn_parallel` / `spawn_concurrent` 是 `spawn(Task.parallel(...))` /
`spawn(Task.concurrent(...))` 的便捷方法，适合不需要 name/stack 配置的常见分支。
复杂配置仍走 `spawn(Task[T])`，所以 scope 不复制未来 Task 配置项。

`run_task_scope` 在 body Error 时 cancel、drain，并返回原错误；body Ok 时正常 drain。
业务错误由闭包自己的 `Result[T]` 表达。spawn 的底层创建失败本来就 panic；sealed
scope、或 `Draining` 中不属于 active descendant 的逃逸调用同样直接 panic，而不为
这个低概率调用约定保留一个错误类型。

### 三态关闭与动态 fan-out

Scope 不能把“body 返回”和“立刻拒绝 spawn”当成同一件事，否则正在执行的 child
不能再创建 grandchild。状态机是：

```text
Open -> Draining -> Sealed
```

- `Open`：run body 仍在，公开 TaskScope 持有 body authority，spawn/cancel 正常接受；
- `Draining`：body 已返回，但仍有 active child；已有 child 的 descendant spawn
  只能凭私有 descendant token 继续接受并计入 pending；
- `Sealed`：pending 已归零，后续 spawn panic。

spawn 必须与 closing/完成通知使用同一个 mutex 线性化：

1. body spawn 在锁内检查 `Open`；child spawn 在锁内检查当前虚拟线程绑定的
   private descendant token；
2. `Open`，或 `Draining + pending > 0 + active branch token` 时先为新 child
   分配 token、登记 active、增加 pending，再启动 task；
3. 只有 std.async builder 的内部 wrapper 可在用户闭包开始前 bind token、结束
   后 revoke token；公开 `Task` 构造与用户 closure 本身仍是普通 API；
4. wrapper 在完成时先移除 token binding 并撤销 token，再扣 pending；
5. wrapper 扣到 0 时，`Draining` 转为 `Sealed` 并唤醒 waiter。

token registry 以当前 virtual-thread id 为键，所有修改与 state/pending 共用 scope
mutex；它不是 TaskLocal，也不加入公开 API。token 只在 Open 或 active pending branch
仍成立时可 bind；stale token、pending 已归零及 Sealed 都失败。公开 holder 被保存或
传给另一条普通 task 时没有 token，因此不能靠“scope 里还有 pending”冒充合法 descendant。

因此没有“父 child 正要 spawn、计数先归零、scope 已返回”的窗口。这个三态模型既支持
同层并发 fan-out，也支持 child 在收口阶段继续调用现有 `scope.spawn(_parallel/_concurrent)`
API 创建后代；child 不需要请求、保存或返回特殊 ScopedThread。

### close 的位置

body 正常返回后，`run_task_scope` 自动执行以下步骤：

1. 将 scope 从 `Open` 转为 `Draining`；
2. 等待 pending 归零且状态转为 `Sealed`；
3. 全部完成后直接返回 `body_result`。

因此用户不需要看到 `close()`，也不能忘记 close。body 提前 return 时仍走同一收口
路径。作用域返回前，仍有 pending child 时，descendant spawn 允许参与收尾；完全
sealed 后再 spawn/spawn_parallel/spawn_concurrent，直接 panic。

scope 等待的不是公开 `Thread.wait()`，而是每个受管 wrapper 在用户闭包结束并发布
`T` 后发出的内部 completion。公开 handle 即使被 drop/detach，也不会取消 scope
对用户闭包生命周期的登记；这正是 TaskScope 相对单纯 Thread list 的必要能力。

### 为什么不提供 scope.wait / try_wait

TaskScope 首版只提供一个组合点：`run_task_scope` body 的结束。body 之外的
自动 wait-all 已足够保证没有 child 逃逸；body 内需要单项完成或 typed result 时，
直接保留 `Thread[T]` 并调用 wait/try_wait。

这样能删除整组复杂度：

- scope 不记录 active child thread id；
- child 不可能等到自己的 scope；
- 不新增 scope 级 self-wait error；
- 不定义“wait 当前批次后还能继续 spawn”的并发快照语义；
- `TaskScope` 公开面只剩 spawn。

能力损失只是一项便利：不能在同一 scope 内对全部 current child 做一次无结果
barrier，尤其是 fire-and-forget child 没保存 handle 时。这个场景可用嵌套 scope
表达：

```koral
run_task_scope((outer) => {
    run_task_scope((batch) => {
        batch.spawn_concurrent(() => step_a());
        batch.spawn_concurrent(() => step_b());
        return {};
    });
    // batch 的全部 child 已结束，outer 继续
});
```

若未来多个模拟样例反复需要这种 barrier，可再单独提案；那时必须同时定义
self-wait、并发 spawn 快照和错误面，不能隐式加回来。

### “拿到结果”是谁的责任

Scope 保证的是**全部 child 已经结束**，不会强行聚合异构 `T`：

- body 可直接 `Thread[T].wait()` 得到每个 typed result；
- 同构结果可以放入 `List[Thread[T]]`；
- 事件流和动态结果继续使用 channel；
- body 可以将完成的 handle 放进返回值 `R`；scope 已收口，之后再 wait 只回放缓存结果。

这避免把 `List[Error]`、异构结果擦除、首错策略、关闭顺序或一次性结果消费塞进
TaskScope。

### 结构化并发边界

`run_task_scope` 提供**词法生命周期结构化 + body-error cancellation policy**：

- 返回前没有仍在运行的 scope child；
- early return 也不会泄漏 child；
- 异构 result 仍保持类型；
- body `Result.Error` 自动 cancel 兄弟；
- 未观察的 child Result 不自动解释为 scope failure；
- Koral panic 是进程终止，不承诺 recoverable cleanup。

child 可在 park point 收到 `CancellationError`，CPU/不可中断 FFI 仍需
`check_cancellation()` 或自行合作；scope 取消后仍收口，不承诺强杀。

TaskScope 是运行时 capability。Koral 当前没有 non-escaping borrowed value
类型，因此不能在编译期阻止 scope 被保存或传出 closure。公开 holder 在 `Open`
持有 body authority；`Draining` 后只有 std 内部 active descendant token 可以继续
spawn/cancel。token 绑定于当前 scoped wrapper 的 virtual-thread id，既支持
parallel/concurrent child 动态 fan-out，也拒绝落到普通 task、已完成 branch 或
sealed scope 的逃逸 holder。

这不是照搬 Go `WaitGroup`。`run_task_scope` 将登记关闭、body Error policy、
取消传播和词法返回绑定在一起，但不自动聚合异构 child 结果。

## 为什么返回普通 Thread，而不是 ScopedThread

当前不应只为“scope 专属”新增 `ScopedThread[T]`：

- scope 保存内部 completion owner，返回的公开 handle 不负责维持 scope 生命周期；
- scoped handle 即使被 drop、detach 或越过 body 返回，scope 仍等待用户闭包；
- handle 逃逸后只是一个已完成结果的 `Thread[T]`，不会再拥有运行中的 child；
- `ScopedThread` 会复制 wait/try_wait/detach/id/name，或被迫包装、解包 `Thread`。

只有它能提供普通 Thread 做不到的类型能力时才值得新增，例如非逃逸 borrow、
编译期禁止 detach/escape。当前 Koral 没有这类非逃逸语义，因此先返回普通
`Thread[T]`。

扩展点应放在 `TaskScope`：

- `spawn(Task[T])` 承接所有 builder 配置；
- `spawn_parallel` / `spawn_concurrent` 承接常见快路径；
- future cancel/deadline policy 只进入 scope 状态，不复制 Thread。

## when-all / when-any

scope 的自动 close 已经是“隐式 when-all”，但它不聚合结果。body 可以创建若干 typed
handle，再分别 wait；异构结果仍保持编译期类型。

首轮不应在 TaskScope 上公开 `when_any`：

- 异构 `Thread[T]` 没有公共 result 类型；
- 返回“哪个结束”通常还要再查 typed result；
- 没有 cancel 时，when-any 只能观察，无法得到常见的 fail-fast 价值；
- channel 天然支持事件流，且 Koral 已采用 channel-first。

后续可单独评估同构组合子：

```koral
wait_all[T: sendable](threads: List[Thread[T]]): Result[List[T]]
wait_any[T: sendable](threads: List[Thread[T]]): Result[Pair[Int, T]]
```

它们只扩展既有 Thread completion，不要求 scope，也不复制 handle 类型。异构
when-any 继续通过 channel 发送带类型标签的事件，或先把各 child 映射为公共返回类型。
至少两处真实调用证明需要时，才公开这些 helper。

## 最小实现

### 2A：Task / Thread

1. 泛型化 `Task` / `Thread`。
2. wrapper closure 将 `T` 放入内部 completion state。
3. runtime 仍传 `() -> Void`，不改 C spawn ABI。
4. 现有 wait 状态机加入缓存读取：
   - 一名 waiter 收割 OS thread 并发布 `T`；
   - 其余 waiter 只等待并读取缓存。
5. `try_wait` 改为 `Result[Option[T]]`。
6. TaskPool 内部迁移为 `List[Thread[Void]]`。
7. 快捷函数返回 `Thread[T]`。

### 2B：TaskScope

1. scope 内部保存 Open/Draining/Sealed、pending count、mutex/condvar；
2. `spawn(Task[T])` 以同一同步区完成“验证 body/descendant authority + 分配 token
   + 增加 pending”；task 的真正创建仍在临界区外进行，但 pending 已保留关闭；
3. builder private wrapper bind token、执行普通用户 closure、在 `T` 发布后
   revoke token 并减少 pending；
4. body 返回后进入 Draining；pending 归零后 sealed；
5. `run_task_scope` 接收 `Result[T]` body；Error 触发 cancel-and-drain；
6. 不提供 TaskScope.wait；单项 timed wait 由 Thread.try_wait 表达。

实现保持 runtime 平铺模型；scope 只是 std 层 ownership 协调器。

## cooperative cancellation

主流语言并不都提供可终止任意线程的 cancel：

| 语言/运行时 | 现实形态 |
|---|---|
| Go goroutine | 无 kill；`context.Context` 是显式传参和合作检查 |
| Rust `std::thread` | 无 cancellation |
| C++ `std::thread` | 无 cancellation；`std::jthread` 只发 stop request |
| Java thread / Future | interrupt / cancel 是请求，不保证停止阻塞 I/O |
| Swift Task | `cancel()` 设置状态，任务与库仍需合作检查 |

统一取消不引入公开 CancellationToken。运行时为每条 virtual thread 保存内部
cancellation state，并通过 Task/Scope/PoolThread owner 暴露 cancel。park 型等待可
被取消唤醒并返回 `CancellationError`；CPU/FFI 只承诺 cooperative checkpoint。

## TaskLocal 不进入 API-2

TaskLocal 会隐藏 request id、logger、trace 等值的来源和继承规则。当前没有两个独立
场景证明它值得隐藏传播路径，因此继续显式传参或传消息。

## 兼容性

大多数调用方式可保留：

```koral
let t = Task.parallel(() => 42).spawn();
let value = t.wait().unwrap();
```

公开 API 变化：

- `Task` → `Task[T: sendable]`；
- `Thread` → `Thread[T: sendable]`；
- `Thread.wait(): Result[Void]` → `Result[T]`；
- `Thread.try_wait(): Bool` → `Result[Option[T]]`；
- `run_parallel_task` / `run_concurrent_task` 改为 spawn + wait；
- 新增 `spawn_parallel_task` / `spawn_concurrent_task` 返回 `Thread[T]`；
- `run_task_scope` body 改为 `Result[T]`，body Error 触发 cancel-and-drain；
- TaskPool 的旧 `run` / `try_run` 迁移到 `spawn` / `try_spawn`；
- `TaskPool.run` 现在返回 `Result[T]`；`PoolThread[T]` 提供 wait/cancel；

显式类型迁移：

```koral
List[Thread]          -> List[Thread[Void]]
Channel[Thread]       -> Channel[Thread[Void]]
private field: Thread -> private field: Thread[Void]
```

## 验证

至少覆盖：

1. `Task[Void]` 的既有调用和 TaskPool；
2. `T = Int` / `T = String` wait；
3. closure 返回 `Result[T]` 的 flatten；
4. wait 后重复 wait 回放结果；
5. 多 waiter 并发 wait；
6. `try_wait` 未完成 / 完成 / timeout；
7. self-wait 与 detach 后 wait；
8. copied handle 的 Drop / wait 竞态；
9. managed/sendable result 无泄漏；
10. scope body 早退时等待全部 child；
11. scope 早退、异构结果与 scoped closure 内 wait error；
12. drop/detach 公开 Thread 后 scope 仍等待 child closure；
13. scope spawn/close race、stale branch 与 escaped scope 的 panic；
14. scope drain、typed result、nested batch；
15. Draining 中 parallel/concurrent descendant spawn、动态 fan-out 与 nested batch；
16. sendable scope 跨 OS thread 的 child spawn；
17. Thread、Scope、PoolThread cancel 与 park wake race；
18. cancellation propagation、deadline reason 与 child result replay；
19. Void wait 改 Result 后的 call-site 迁移；
20. Windows / Linux / macOS 通过现有 verify 入口。

## API 审核问题

1. 是否接受 `wait(): Result[T]`，并移除额外 `join`？
2. 是否接受重复 wait 回放缓存结果，保持现有幂等性？
3. 是否接受 `try_wait(): Result[Option[T]]` 与 Process 对齐？
4. `run_task_scope` 只把 body Error 转为 cancel policy，不解释未观察 child Result？
5. 是否确认 TaskScope 首版不提供 wait/try_wait，batch barrier 用嵌套 scope 表达？
6. Open/Draining/Sealed 是否允许活跃 child 在 Draining 中 spawn descendant？
