# Koral 标准库能力规划

> **Status**：P0/P1 completed；post-P1 extensions stabilized；P2 core completed · 2026-12-13
> **范围**：标准库面向 Go / Python 式“自带电池”目标的能力边界、成熟度判据与 P0–P2 顺序。
> **对应实现**：[std-capability-implementation.md](../implementation/std-capability-implementation.md)
>（P0 的 PR-0–PR-6 已收口；自动 manifest/prose 校验与自动准入闸门延期，后续公开面仍独立审核）。
> **相关约定**：API 形态与命名见 [`std-api-design.md`](std-api-design.md)，并发模型见
> [`concurrency-design.md`](concurrency-design.md) 与
> [`virtual-thread-design.md`](virtual-thread-design.md)。

## 摘要

Koral 的下一阶段不以“模块数量追平 Go / Python”为目标，而以
**应用级纵向链路能否只靠 std 打通**为目标：先收口错误、任务生命周期、测试与 CLI 等
跨模块契约，再补 HTTPS/HTTP、流式数据和密码学，最后扩大日常开发覆盖面。

## 当前实现状态（2026-12-13）

本页保留 P0/P1 的规划依据，但状态已经从提案变为实施记录：

- `std` manifest 当前有 28 个 module entry；28 个生成 API 页均由
  `koral_doc --check` 钉住。
- P0 API-1 至 P0.6 已完成：系统错误统一、泛型 `Task[T]` / `Thread[T]`、
  `TaskScope`、`std/testing`、`std/cli`、codec 契约审计、文档与验证治理。
- `std/io.Reader.read_all_limited(max_bytes:)` 提供统一的有界读取语义：超过限额返回
  `IoError.limit_exceeded(max_bytes)`，source error 原样传播，helper 不关闭
  caller-owned Reader。
- `std/url`、`std/tls`、`std/http`、`std/json`、`std/log`、`std/crypto` 与 `std/mime`
  的 P1/A-B 主干已实施；原始公开 API 设计继续记录在
  [`p1-network-api-design.md`](p1-network-api-design.md)，实施/验收细节记录在
  [`std-capability-implementation.md`](../implementation/std-capability-implementation.md)。
- 已完成的 P1 跨模块纵向链路覆盖 deadline DNS、TLS client、HTTP/1.1 client/server、
  response convenience factory、流式 JSON/body 与显式结构化日志字段。
- P1 原始验收范围已经收口。原 P1 之外的 redirect、CookieJar、proxy、TLS/HTTPS
  server、mTLS、client certificate、session policy、router pattern/middleware、
  CSV streaming、IDNA、MIME extended/sniff 与 `std/compress` 也已实现并完成 API
  stabilization；它们在成熟度与平台状态上仍按独立能力核验。
- P1 的三平台 runtime 验证与这些扩展的跨平台 parity 继续独立跟踪。当前 `std/compress`
  在 Windows、部分 TLS session/cache 能力在 macOS/Windows 明确返回
  `Unsupported`，不伪装成功。
- HTTP/2、gRPC、ORM/数据库、GUI、邮件/FTP 等仍不属于当前计划。

## 背景

### 已具备的底座

以 2026-12-08 的仓库为历史基线；后续 P0/P1 增量已增加模块入口与源码文件：

- 历史基线时，[std/koral.toml](../../std/koral.toml) 声明 19 个模块入口：
  根模块加 18 个子模块；当前数字见上方“当前实现状态”。
- 历史基线时，`std/` 有 124 个 `.koral` 源文件，约 4.1 万行实现；
  当前文件已因模块拆分增加。
- 核心值、Option/Result、String、slice、List、Deque、Dict、Set、迭代器与可冻结快照已具备。
- `std/io`、`std/os`、`std/proc` 已覆盖缓冲 I/O、标准流、文件/目录、路径、进程与信号。
- `std/net` 已覆盖 DNS、TCP、UDP、Unix socket、地址与超时；`std/async` / `std/sync` 已覆盖
  足栈虚拟线程、channel、锁、原子量、并发容器与任务池。
- `std/text`、`std/time`、`std/math`、`std/json` 已覆盖较深的文本、时间、数学与动态 JSON 能力。
- 历史基线时 API 文档有 19 个模块页；当前 28 个页面仍由
  `toolchain/doc --check` 做逐字节过期检查。
- `scripts/verify.sh` 已包含双编译器、运行时竞态、栈、调度、网络 reactor 与样例冒烟验证。

这些能力意味着 Koral 已超过语言玩具标准库的阶段。当前 P0/P1 已完成主要的应用
协议、开发工具与跨模块稳定契约；剩余工作集中在 P2 电池面和明确延期的高级协议。

### 当前剩余扩展方向

| 能力层 | 当前判断 | 主要缺口 |
|---|---|---|
| 核心数据与文本 | 强 | root std 已补齐高频 Rune 分类、full case fold 与 NFC/NFD/NFKC/NFKD normalization；regex property/segmentation 暂缓 |
| 系统 IO / OS / proc | 强 | API-1 已统一系统错误；net resolver 亦返回结构化错误 |
| 并发运行时 | 强 | `Task[T]` / `Thread[T]`、typed result、multi-waiter、TaskScope fail-fast 与 ambient cooperative cancel 已完成；任意 TaskLocal 仍不纳入 |
| socket 网络 | 强 | deadline DNS、TCP/Unix/UDP 与 reactor 已可组合 |
| 应用网络 | P1 + 扩展已实施 | URL/IDNA、TLS client/server、HTTP/1.1 client/server、redirect/cookie/proxy、router/middleware、MIME/multipart 与 WebSocket client 已落地；HTTP/2 暂缓 |
| 数据格式 | P1/P2 已增强 | JSON、CSV、Base64、Hex streaming、gzip/deflate 与 tar/ZIP archive core 已落地；filesystem extraction 仍不纳入 |
| 密码学 | P1 最小集合已实施 | SHA-256、HMAC-SHA-256、常量时间比较与安全 TLS backend；其余算法暂不扩面 |
| 开发者体验 | 已补齐核心 | `std/testing`、`std/cli`、结构化日志与全链验证已落地；benchmark/trace/metrics 仍属 P2 |
| 扩展类型 | P2 收口 | `std/compress`、BigInt、TOML、root Unicode identity API 与 `std/archive` 已落地；Decimal/Rational 仍不进当前 std |

## 目标

1. **先做可组合的系统标准库，再做全面应用标准库。**
   模块必须能通过 Reader / Writer、Result / Error、sendable / frozen 值等既有边界组合。
2. **用纵向场景衡量，不用模块数衡量。**
   一个只靠 std 构建、运行并测试的 HTTPS JSON 服务，比十个互不组合的小模块更有价值。
3. **保持局部可推理与单一主流表达。**
   不为追求表面覆盖率引入第二套错误传播、第二套并发模型或魔法式 I/O。
4. **先定义稳定契约，再扩大平台实现。**
   错误分类、取消、流式边界、资源限制和跨平台语义一旦公开即优先冻结。
5. **三平台是发布能力的一部分。**
   Windows、Linux、macOS 只有语义一致且有验证钉，能力才算完成。
6. **密码学只在经过审查的实现之上建设。**
   std 可以定义统一接口，但不以自研 TLS 或密码学原语为目标。

## 非目标

- 不追求与 Python 逐模块同名、同覆盖面。
- 不引入 `async/await`、actor 语义或第二套调度模型；Koral 继续使用显式的
  `Task.parallel` / `Task.concurrent` 与可 park 阻塞调用。
- 不在 P0 同时设计 HTTP/2、gRPC、ORM、数据库驱动、GUI 或邮件客户端。
- 不在 std 内自行实现 TLS、证书验证、现代密码算法或随机数算法；这些区域必须接入
  经过审计的后端并保留可替换边界。
- 不用模块数量、公开函数数量或文档页数量作为完成指标。
- 不为偶然重复提前抽象；新模块仍应满足
  [`samples-capability.md`](../implementation/samples-capability.md) 的第二用例与样本验证纪律。

## 方案

### 能力成熟度

每个公开模块至少标记以下成熟度；规划只以最后两档作为阶段完成门槛：

| 级别 | 含义 | 最低证据 |
|---|---|---|
| M0 缺失 | 只有说明或没有公开面 | 无 |
| M1 可用 | 单点场景可工作 | 单元测试 + API 文档 |
| M2 可组合 | 能与既有模块可靠组合 | 组合样例 + Reader/Writer/Error/sendable 契约 + 三平台语义 |
| M3 电池级 | 常见应用链路可依赖 | 纵向样例、黄金/属性测试、性能基线、限制与取消语义 |

新增模块在未达到 M2 前，不应在 README 或发布材料中作为“开箱可用”宣传。

### P0：收口现有 API

P0 的目标不是增加应用协议，而是把已经存在的系统能力变成可长期依赖的契约。

#### P0.1 统一机器可分类错误（API-1 已实施）

**问题**

API-1 前 OS、文件与网络操作大量把 `last_error_message()` 直接装进 `Result.Error`。
这已由 `std/io.SystemErrorKind` / `SystemError` 收口：调用方现在可以稳定判断
not-found、permission-denied、timeout、connection-refused、interrupted 与 retryable。

**已实施契约**

1. 定义跨平台 `SystemErrorKind` 与 `SystemError`，保留：
   - 稳定分类；
   - 平台错误码；
   - 原始消息；
   - 操作名；
   - 可选路径或地址上下文。
2. `IoError` 只保留流语义错误：`InvalidUtf8`、`WriteZero`、`UnexpectedEof`、`TimedOut`
   等；系统调用失败返回 `SystemError`，需要流语义翻译时显式包装。
3. `std/os`、`std/net`、`std/proc` 的公开 FFI 边界逐项迁移，禁止新增直接返回
   `last_error_message()` 字符串的路径。
4. `SpawnError` / `RunError` 通过 `Error.source` 保留底层 `SystemError`。
5. 提供 `kind`、`is_retryable`、`is_temporary` 等机器判断面；是否增加更多辅助方法在评审时冻结。
6. `SystemError` 的字段保持不公开，提供两层构造：
   - `public new(...)`：保留给外部 CFFI / 系统适配器的窄扩展点，实参包含
     kind、`Option[Int]` raw code、operation、subject 与 detail；
   - `protected from_errno` / `from_win32` / `from_winsock`：仅 `std` 包内可见，
     在系统调用失败后原地快照 last error，生成分类和可读消息。
   公开构造的必要性来自包外原生适配器：否则这些库只能各自发明错误类型，或把结构化
   系统错误退化回字符串。业务领域错误仍应定义自己的 `Error`；它们不应冒充
   `SystemError`。公开面不允许直接读取/修改任一字段，也不提供从 `String` 的隐式构造。
   `raw_code` 使用 `Option[Int]`，避免用 0 模拟“没有平台错误码”。

**实际修改面**

- `std/io/system_error.koral`
- `std/os/*.koral`
- `std/net/*.koral`
- `std/proc/*.koral`
- `std/runtime/` runtime C 单元 / `std/koral_runtime.h` 的错误码采集与平台映射
- 对应编译用例与生成 API 页

**完成结果**

- 公开系统操作错误可用 `when` / `is` 稳定分类，不依赖消息文字。
- 同一类错误在 Windows、Linux、macOS 上映射到相同 `kind`。
- `message()` 保持原诊断 detail 并稳定加入 operation/subject；`source()` 形成有效错误链。
- 所有 112 处 S0 `last_error_message()` 用点已迁移；resolver 的 bare system message
  也改为 `SystemError`。

#### P0.2 补齐任务生命周期（已实施）

**问题**

运行时已有虚拟线程和 park/reactor，但 `Task` / `Thread` 仍只能返回 `Void`；单项结果
需要手写 channel。统一 cancel 与 TaskLocal 不属于当前主线；TaskScope 缺少一个
自然的词法入口。

**计划**

1. 泛型化 `Task[T]` / `Thread[T]`，让现有 `wait(): Result[T]` 和
   `try_wait(): Result[Option[T]]` 直接返回完成结果。
2. 保留 channel 作为事件流、多结果、进度与跨组件协议。
3. `run_task_scope(body)` 为 child 提供词法生命周期边界。
4. runtime cancellation state 隐式传播；Thread/TaskScope/PoolThread 作为 owner 暴露 cancel，
   不公开 CancellationToken。
5. scope body 的 `Result.Error` 自动 cancel sibling；未观察 child 结果不参与 policy。

**约束**

- cancel 是 cooperative request；现有 socket/condvar/timer 等 park point 返回
  `CancellationError`，不可中断 foreign 调用仍由调用方切分 checkpoint。
- 不为“看起来像 async”给同步调用引入第二种拼写。
- Koral panic 是进程终止；Thread 不提供 catch/recovery 语义。
- P0 不重做调度器拓扑；尽量建立在已有 park / timer / channel 上。

**预计修改面**

- `std/async/builder.koral`
- `std/async/thread.koral`
- `std/async/pool.koral`
- 增加共享 completion state 与内部 result cache
- `run_task_scope` / TaskScope 使用 Open/Draining/Sealed state；增加
  `spawn_parallel` / `spawn_concurrent` 快路径；TaskScope 首版不提供
  wait/try_wait，batch barrier 由嵌套 scope 或 Thread handle 表达。
- runtime 需要时，修改对应的 `std/runtime/*.c` 或 `std/koral_runtime.h`
- multi-waiter、self-wait、detach、result replay、scope close 与清理用例

**完成条件**

- 泛型 Task/Thread 的单项结果、Void、业务 Result flatten、multi-waiter 在三平台通过。
- `run_task_scope` 返回前没有仍运行的 child，early return、
  异构 result 与局部资源释放顺序通过。
- TaskPool 提供 `spawn -> PoolThread[T]`，取消前保留 queued/running 的 cooperative 语义；
  业务 Result 仍由 `T` 自己表达。

#### P0.3 建立 `std/testing`（已实施）

**问题**

多个样例各自实现 `TestResult`、`fail`、`assert_eq`、`run_case`。测试框架分散在样例中，
无法形成可复用的测试声明、断言、fixture 与 runner 约定。

**计划**

详细契约由 [`testing-design.md`](testing-design.md) 单独维护。

首版只新增：

1. `#test` 顶层测试声明与 `#if test` 测试构建条件；
2. 带调用点文件/行/列的 `#expect`；
3. `std/testing.Test` 的 `name`、`log`、`run`、`cleanup`、`temp_dir`；
4. 类型化 pass/fail/skip；
5. `koralc test`、`koral test` 与隔离的顺序 runner。

golden/snapshot、property、seed/replay、benchmark 不进入本轮设计或公开 API，待真实
用例和失败模型独立审核。

**预计修改面**

- `std/koral.toml`
- 新增 `std/testing/*.koral`
- `samples/*/test/*.koral`
- `tests/compiler-cases/*testing*.koral`
- `scripts/verify.sh`
- 新生成 API 文档页

**完成条件**

- 样例中不再保留同形 `TestResult` / `pass` / `fail` / `assert_*` / `run_case` 实现。
- 同一测试入口在正常、断言失败、fixture/setup error 三条路径上行为可解释；panic
  仍遵守进程终止契约，不被测试框架恢复。
- pinned native stage0 与 self-hosted compiler 对测试声明、断言、输出和退出码一致。
- `koralc test` 与 `koral test` 的行为一致并接入 `scripts/verify.sh`。

#### P0.4 建立 `std/cli`（已实施）

**问题**

命令行工具仍手写短选项、长选项、重复值、参数校验、`--`、usage 与错误码。`grep` 已经形成
完整但不可复用的实现。

**计划**

1. 新增 `std/cli`，覆盖：
   - 短/长选项与短选项簇；
   - 值、布尔、可重复值；
   - `--` 结束解析；
   - 子命令；
   - 类型化 parse error；
   - 自动 usage 与稳定退出码映射。
2. 先迁移一个复杂样例和一个工具链命令作为两个独立消费者，避免只为 `grep` 量身定做。
3. 不在 P0 引入宏式声明、自动派生或全配置系统。

**预计修改面**

- `std/koral.toml`
- 新增 `std/cli/*.koral`
- `samples/grep/src/grep.koral`
- 一个 `toolchain/` CLI 入口（候选 `koral-migrate` 或 `koralfmt`）
- 对应测试、样例黄金测试、生成 API 页

**完成条件**

- 两个消费者覆盖 flag、值、重复值、子命令、usage/error 中至少各一项。
- 解析器不要求 sample 将业务参数模型转换成字符串字典再手工二次解析。
- help 与 parse error 文本有逐字节或规范化测试。

#### P0.5 流式与 codec 契约审计（已实施）

**问题**

JSON、CSV、base64、hex、url 目前偏向整块 `String` / `List[UInt8]` 输入。已存在 Reader /
Writer 抽象，但没有统一的流式编解码、错误位置与资源限制规则。

**计划**

1. 审计 `std/json`、`std/csv`、`std/base64`、`std/hex`、`std/url`：
   - 流边界与分块语义；
   - 空输入、截断、尾随垃圾、重复键与最大深度；
   - 错误位置是字节偏移、rune 偏移还是记录号；
   - 是否有大小 / 深度上限，何处配置。
2. P0 只冻结“可分块、可定位、可限额”的公共契约与测试向量。
3. P0 不要求所有 codec 都先变成流式实现；已证明会阻塞应用级链路的 decoder/encoder
   可在 P1 首批落地。
4. `std/url` 的完整 `Url` 类型与 resolve 不混入这次审计，作为 P1 网络链的一部分。

**预计修改面**

- `std/json/*.koral`
- `std/csv/*.koral`
- `std/base64/*.koral`
- `std/hex/*.koral`
- `std/url/*.koral`
- 各自错误类型、API 注释、生成文档
- 边界 / 属性 / 大输入测试

**完成条件**

- 每个 codec 有公开的输入域、输出确定性、错误位置与大小/深度规则。
- base64/csv/url 不再只有两个主路径用例；关键边界都直接回归。
- JSON 与 CSV 的流式方案在 API 文档中有明确入口或明确延期理由。

#### P0.6 文档与验证治理（已实施）

**问题**

P0 启动时手写文档仍写 14 个模块，`sha256sum` 仍把已存在的 stdin Reader 描述为缺口，
样本能力记录也保留了 reactor 落地前的“无 poll”描述。P0 已修正这些现状，并把
19 个模块页的生成检查接入全链验证。自动从 manifest 校验 prose 模块清单，以及
自动化新模块准入闸门，明确延后，不作为 P0 完成前置条件。

**计划**

1. 保留 `std/koral.toml` 作为模块入口的结构化真相来源；自动由 manifest 派生
   prose 清单的工作延期到 P1/P2：
   - 模块数量；
   - 模块入口表；
   - 模块依赖方向。
2. 更新 README、设计图和 API 目录概述；prose 自动过期闸门延期。
3. 修正样本与能力记录中的旧缺口说明。
4. 给每个新 std 模块保留人工审核必备证据：
   - API 文档；
   - 单元 / 属性测试；
   - 一个组合样例；
   - Windows / Linux / macOS 语义说明。
5. 模块新增仍由审核检查“谁使用它”，自动准入闸门延期。

**预计修改面**

- `docs/README.md`
- `docs/api/README.md`
- `docs/design/module-design.md`
- `docs/implementation/samples-capability.md`
- `samples/sha256sum/src/sha256sum.koral`
- `toolchain/doc/*.koral`
- `scripts/verify.sh`

**完成条件**

- P0 当时的 19 个生成 API 页通过 `koral_doc --self-test` / `--check`；
  P1、post-P1 与 P2 增量完成后，当前 28 个生成 API 页继续通过同一门禁并由 manifest 人工核对。
- 样本头注、能力记录与当前 reactor / stdin 能力一致。
- 新模块的 API、组合样例与跨平台语义作为人工 API 审核项；自动闸门延期。

### P1：应用网络纵向链路

P1 只承接一条主干；以下链路已完成并进入稳定 API：

```text
Url -> DNS/TCP -> TLS -> HTTP -> 流式 JSON -> timeout/logging
```

P1 的公开签名、跨模块契约、非目标与实施顺序曾由
[`p1-network-api-design.md`](p1-network-api-design.md) 冻结。该文档作为本节的
API 审核结果；实施已按独立小批次完成并继续通过 API stabilization。

#### 已实施模块与稳定化结果

1. **`std/io` / deadline transport**
   - `Reader.read_all_limited` 固定读 `max_bytes + 1`（可行时），超限返回
     `IoError.limit_exceeded(max_bytes)`，wrapped Reader error 原样返回且不接管
     close。
   - deadline DNS 从 `HttpClient.send` 建立单一绝对 deadline；剩余时间传递给
     DNS、connect、TLS、socket read/write 和 response body。

2. **`std/url`**
   - `Url` 实现 `Parseable`；immutable value 支持 scheme、authority、typed
     IPv4/IPv6/zone host、port、path/query/fragment、origin 与 resolve。
   - `UrlBuilder` 取代公开 `from_parts`；`UrlAuthority` 区分缺少 authority 与显式空
     authority。raw `userinfo` 与 decoded `username` / `password` 分开。
   - `effective_port` 稳定为 `port_or_known_default`；decoded path/fragment 为显式
     accessor，query 保留调用方可选择 RFC percent 或 form `+` 的语义。

3. **`std/tls`**
   - certificate 支持 String/byte PEM 与 DER slice，内部保存 immutable DER；
     `TlsError` 保存 kind、operation、detail 与 source chain。
   - immutable `TlsClientConfig` 只通过 `with_root` / `with_alpn` 派生；
     connector 分为 default `new` 与 `from_config`。
   - generic `TlsConnection[T: Reader and Writer]` 支持短读/短写、deadline handshake、
     ALPN 与 leaf-first peer chain cache。`close` / `into_inner` 要求 timeout，
     graceful `close_notify`；Drop 仅释放 native state。
   - P1 公开 API 不提供关闭验证或 insecure escape hatch；后续扩展已加入
     `TlsIdentity` / `TlsPrivateKey`、`TlsAcceptor`、mTLS client auth、client
     certificate、session cache/ticket policy。backend 不支持的 session/cache 功能
     返回 `Unsupported`。

4. **`std/http`**
   - `HttpMethod` 实现 `Parseable`；`HttpHeaders.get` 固定首个 match，
     `get_all` 保留全部 field，不公开隐含 combined semantics。
   - `HttpBody.from_bytes` 拷贝借用 slice；body 是一次性 Reader。耗尽后连接回池，
     未耗尽时 close/Drop 关闭连接，不对不受限 body 隐式 drain。
   - immutable client/server config 统一 `with_*`；client 分离 `send` 与
     `send_with_timeout`，并提供 `get` / `head` / `post` 的 timeout 变体。
     `error`、`not_found`、`redirect` 位于 `HttpResponse`。
   - server 覆盖 fixed/chunked request/response、Expect、205 framing、keep-alive、
     `Connection: close` 与 graceful shutdown。请求 handler 只能显式使用
     `HttpServerRequest` 的 peer、request id 与 request accessors。
   - P1 的 `HttpRouter` 覆盖 exact method/literal route、404 与 405；post-P1 已扩展
     `:param`、terminal `*wildcard`、immutable middleware snapshot。regex 路由仍不做。
   - post-P1 client API 已增加显式 redirect policy、CookieJar、HTTP/HTTPS proxy、
     memory-body replay 与 opt-in gzip/deflate response decoding。

5. **`std/json`**
   - 保留 `JsonValue` / `Parseable` 整树 API，新增 token streaming
     `JsonDecoder[R]` / `JsonEncoder[W]`。
   - options 命名稳定为 `with_max_depth` / `with_max_bytes` /
     `with_max_string_bytes`；domain/position 失败使用 `JsonError`，wrapped I/O
     error 原样返回。
   - `JsonNumber.from_float` 返回 `Result` 并拒绝 NaN/Inf；整树与 streaming number
     overflow 使用 token 起点 `JsonError`。有限 float 以最短 round-trip decimal
     序列化。
   - decoder `into_inner` 返回 `Result[R]`，只在 finish 成功且无 unread look-ahead
     时移交，避免静默丢弃 trailing input；encoder finish/Drop 生命周期已冻结。

6. **`std/log`**
   - immutable `LogRecord` / `LogLevel` / `LogValue`、sendable `LogSink`、固定 level
     的 `Logger` 与 JSON Lines sink 已实施。
   - logger 在 timestamp、field snapshot 与 sink/serialization 前过滤；sink 通过共享
     mutex 保证短写、flush 与整行非交错，wrapped Writer error 原样返回。
   - 真实 HTTP server handler 已验证 method/path/request id/peer 显式字段链路；
     global logger、TaskLocal、queue、metrics/tracing 仍不属于 P1。

7. **`std/crypto`**
   - 可扩展 `Digester` trait、immutable `Digest` result、streaming
     `Sha1` / `Sha256` / `Sha512`、泛型 `Hmac[D]` 与静态
     `digest` / `digest_from_reader` / `hmac` 已实施。
   - hash state 使用 macOS CommonCrypto、Linux OpenSSL、Windows BCrypt/CNG；
     HMAC 由泛型 wrapper 复用 Digester；safe random 继续只由
     `SecureRandomSource.new()` 提供。

8. **`std/mime`**
   - `MediaType`、`ContentDisposition` 实现 `std/text.Parseable`；`Cookie` /
     `SetCookie` 是 HTTP 语义值，canonical type 与唯一 parser 已归 `std/http`。
   - multipart reader/writer 保持 4 KiB chunk、固定 header/preamble limits、
     one-active-part、`next_part` drain、close/finish 幂等与 Drop contract。
   - reader 与 writer 的 `new(..., boundary)` 都返回 `Result`；非法 boundary 返回
     position 0 的 `MimeError`。syntax/framing/header/delimiter failure 返回累计 consumed
     input position 的 `MimeError`，wrapped Reader/Writer error 原样保留。
   - post-P1 已增加 RFC 2231 extended/continuation parameter 与 MIME sniff API。

原始实施能力顺序：

1. `std/url` 完整化：scheme、authority、host/port、path、query、fragment、相对解析与
   IPv6/zone；保留当前 percent/query 函数。
2. `std/crypto`：摘要、HMAC、常量时间比较、安全随机；首批只定义经过验证的最小集合。
3. `std/tls`：证书链、主机校验、ALPN、Reader/Writer 组合；底层可替换。
4. `std/http`：先 HTTP/1.1 client/server；Request/Response、headers、body Reader、
   timeout、连接复用。
5. `std/mime`：content type、multipart/form-data；Cookie / Set-Cookie 由
   `std/http` 作为 HTTP 语义值拥有并解析。
6. `std/log`：结构化字段、级别、sink；请求上下文由字段显式传递。

`std/crypto` 与 `std/mime` 属于 P1-B，不阻塞
`Url -> DNS/TCP -> TLS -> HTTP -> 流式 JSON -> log` 主链。P1-A 的必做面是
`std/url` 完整化、`std/net` deadline DNS、`std/tls` client、`std/http`
HTTP/1.1 client/server、`std/json` token streaming 与 `std/log`。

**P1 验收样例**

以下链路已由 loopback、协议、错误传播与双编译器测试覆盖，仅靠 std：

- 发起带 timeout 的 HTTPS JSON 请求；
- 提供并发 HTTP 服务；
- 服务端显式把请求字段传给日志；
- body 以流式方式跨大输入处理，不要求全量落内存；
- 三平台源码构建/语义入口一致；当前机器运行与 cross-platform syntax/link/runtime
  边界以 implementation note 中的记录为准。

#### P1 收口与后续处置

P1 原始范围与后续补充能力按当前实现收口如下；post-P1 能力已经实施的不再写作
“未来缺口”，但仍以各自的成熟度和平台 parity 独立记录。

| 能力 | 当前结果 | 后续处置 |
|---|---|---|
| HTTPS JSON client | 已满足 | `HttpClient` 已组合 deadline DNS、TLS client、HTTP body 与 JSON streaming |
| 并发 HTTP server + 结构化日志 | 已满足 | `HttpServer` / `HttpRouter` 已提供并发 HTTP/1.1 服务，日志字段由 handler 显式传入 |
| HTTP redirect response | 已满足 | `HttpResponse.redirect` 可构造合法 Location/3xx response |
| HTTP client 自动 redirect | 已实施（post-P1） | `HttpRedirectPolicy` 固定 Disabled / SameOrigin / CrossOrigin、body replay 与 secret stripping |
| Cookie / Set-Cookie value | 已实施（归属调整） | canonical type 与唯一 parser 归 `std/http`；`std/mime` 不再重复导出 |
| CookieJar / 自动读写 cookie | 已实施（post-P1） | bounded jar、domain/path/secure/expiry/SameSite、显式 site URL |
| gzip/deflate HTTP decoding | 已实施（post-P1） | `std/compress` streaming codec 与 explicit-opt-in HTTP decoding |
| TLS server / HTTPS server / mTLS | 已实施（post-P1） | `TlsAcceptor`、identity、mTLS、`HttpServer.bind_tls` |
| TLS client certificate / session reuse | 已实施（post-P1） | client identity、cache/ticket policy；不支持的平台显式返回 `Unsupported` |
| CSV streaming | 已实施（post-P1） | `CsvReader` / `CsvWriter`、dialect、limits、stream lifecycle |
| path parameter / wildcard / middleware | 已实施（post-P1） | pattern routing 与 immutable middleware snapshot |
| proxy | 已实施（post-P1） | explicit HTTP/HTTPS proxy、Basic/Bearer、TLS policy、bypass |
| MIME RFC 2231 / MIME sniffing | 已实施（post-P1） | extended/continuation parameter 与 byte-sniff API |
| URL IDNA / 自动 canonicalization | IDNA 已实施；自动 canonicalization 仍舍弃 | IDNA conversion 保持显式，不改变 URL equality 或存储 spelling |

P1 的原始完成门槛已经满足，公开 API 已完成 stabilization；当前收尾工作只剩
平台 runtime 验证与实现记录同步，不再存在 P1 公开签名缺口。上表中的 post-P1
能力有独立设计与 API 稳定化结果，但仍需分别判断其 M2/M3 成熟度，不能因为实现
存在就自动宣布三平台电池级完成。

#### 模块源码组织

公开 module root 保持不变，但大型 P1 模块已按职责拆分：URL
（types/codec/parser/value/builder/render）、TLS
（types/error/certificate/config/connector/connection）、HTTP
（types/helper/value/body/request-response/connection/client/server-framing/router/server）、
JSON streaming（shared stream types/decoder/encoder）、MIME
（values/multipart types/reader/writer）、log（values/sinks/logger），以及
Base64/Hex/CSV/CLI 的 error/value/codec/CLI responsibilities。
entry file 负责完整 local closure；package-local sharing 使用 `protected`。
拆分不改变公开 declaration 或 module API。

### P2：日常开发电池

P1 纵向链路已稳定，P2 按下面的组合价值和依赖顺序推进：

| 优先级 | 能力 | 当前状态 | 下一步 / 成熟度要求 |
|---|---|---|---|
| P2-A | BigInt | 已实施 | `std/math.BigInt`：Parse/Radix、arith/bitwise、Integer/Hash/Ord、checked native conversion |
| P2-A | TOML | 已实施 | 独立 `std/toml`；整块 parse/render、typed error、limits，无 builder/streaming |
| P2-A | root Unicode 高频面 | 已实施 | Rune category-group predicates、`String.is_blank`、full case fold 与 canonical/compatibility normalization |
| P2-B | Unicode segmentation / regex properties | 暂缓 | 只在真实 grapheme/search consumer 出现后扩展 |
| P2-B | tar / zip / archive core | 已实施 | `std/archive` 只提供 bounded Reader/Writer 格式核心；filesystem extraction 留给独立安全策略 |
| P2-C | metrics / trace span / exporter | 不进当前 std | 属 observability 生态协议；现有 `LogSink` / `Writer` 可作实现边界 |
| P2-C | benchmark report / comparison | 当前跳过 | 性能基线决定后再设计结构化结果与跨运行比较；当前不启动该 API |
| P2-C | file watch / event notification | 待需求 | 仅在现有 poller 可复用且有跨平台事件语义时设计；包含 overflow/rename/close |
| P2-C | Decimal / Rational | 暂缓 | 不是通用 std 基础；只有业务精度/rounding consumer 明确后再议 |
| P2-C | YAML / XML / locale | 暂缓 | 只在工具链或样例出现至少两个独立需求后审查 |

P2 的当前公开实施已收口为 BigInt、TOML、root Unicode identity API 与 `std/archive`。`std/compress`
仍按 Windows `Unsupported` 单独判断平台成熟度；`std/tls` server/client-certificate
API 同理需要目标平台 runtime 验证。性能基线与 benchmark API 不阻塞已完成的
P2 实施。Decimal/Rational 与 observability 不占用当前 std 规划位。

P2 不按包名照搬 Python。一个包只有在 Koral 的真实样例或工具链至少形成两个使用场景后，
才提升到 std。

### 暂缓

- HTTP/2、gRPC；
- ORM、数据库驱动、数据库连接池；
- 完整邮件、FTP 等传统协议；
- GUI、机器学习、科学计算大包；
- 平台语法糖或 async 染色的重新议案。

### P0 启动顺序与公开 API 闸门

P0 从**非公开 API 基线**开始，先把现状变成可审查的数据，再决定第一套公开契约。
任何修改 `std/koral.toml` 模块表、公开 type/trait/function、公开方法签名、默认参数、
`Result` 中可观察错误类型或既有方法行为的提交，都必须在实施前单独呈现 API diff。

#### S0：审计与基线（不改公开 API）

1. 盘点 `std/os`、`std/net`、`std/io`、`std/proc` 中所有
   `Result.Error(last_error_message())`、裸字符串错误和已类型化错误。
2. 逐项记录：公开入口、底层系统码来源、当前 message、预期稳定 kind、三平台差异。
3. 给运行时错误码采集补内部测试夹具；只增加 internal C/Koral helper，不新增公开声明。
4. 建立现有行为基线：签名、错误文本、三平台 smoke 用例和 API 文档 `--check`。
5. 修正文档里的 14/17 模块计数漂移、样例 stdin/reactor 过时说明。
6. 全链验证后停下，不顺手暴露任何新 type、trait 或方法。

**S0 完成标准**

- 每个公开系统操作失败点都能在错误清单中追到。
- 每个错误有“稳定分类 / raw code / message / retryable”四列评审结论。
- `koral_doc --check` 与现有测试全部保持通过。
- git diff 中没有新增公开声明，没有 manifest 新模块，没有生成 API 页的 API 差异。

#### API-1：`SystemError`（已审核实施）

S0 后第一份公开 API 提案只处理系统错误，不同时夹带测试框架、CLI 或任务 API。
推荐模块归属为 `std/io`，避免扩大根 `std` prelude 的命名占用；OS/net/proc 本来已依赖
`std/io`。

已落地公开构造面：

```koral
given SystemError {
    public new(
        kind: SystemErrorKind,
        operation: String =,
        raw_code: Option[Int] =,
        subject: Option[String] =,
        detail: String =,
    ): SystemError;
};
```

已落地 `protected` 构造面只供同包 std 模块使用：

```koral
given SystemError {
    protected from_errno(operation: String =, subject: Option[String] =): SystemError;
    protected from_win32(operation: String =, subject: Option[String] =): SystemError;
    protected from_winsock(operation: String =, subject: Option[String] =): SystemError;
};
```

`from_errno` / `from_win32` / `from_winsock` 必须在失败 syscall 后的下一次系统调用前
使用；它们同时快照 code 与 message，避免 detail 与 code 来自两个不同错误。平台不适用的
构造器可在条件编译下不存在，因为它们不是公开 API。

实施证据位于 `../implementation/std-capability-implementation.md`，包含：

1. 候选 `SystemErrorKind` / `SystemError` 完整声明与方法签名；
2. 将被迁移的公开调用点清单；
3. 旧 message → 新 `message()` 的兼容对照；
4. 生成 API 页 diff；
5. 三平台 kind 映射表；
6. 至少一个 `os`、一个 `net`、一个 `proc` 的迁移示例。

用户批准后已按本节实施；后续 API-2 仍须独立审核。

#### API-2：任务结果生命周期审核

`SystemError` 迁移完成并通过验证后，再单独审核：

- `Task[T]` / `Thread[T]`；
- `wait` / `try_wait` 直接返回 `T` / `Option[T]`；
- `run_task_scope` 的词法收口。

统一 cancel 和 TaskLocal 不属于本次审核；TaskScope 不承担自动 cancel 或结果聚合。

#### API-3 与 API-4：`std/testing` / `std/cli`

两个模块分别审核：

- 先提交最小签名面与一份真实消费者迁移；
- 先证明至少两个独立用例需要它；
- 只在审核通过后写入 `std/koral.toml`；
- 每个模块只新增一个 API 页，不同时扩大 P1/P2 的其它模块。

#### 公开 API 提案报告模板

每次遇到公开 API 变化，实施前固定报告：

1. **新增 / 修改 / 删除了哪些声明**；
2. **为什么不能做成 internal / sample**；
3. **模块归属与 import 影响**；
4. **兼容性与迁移成本**；
5. **三平台行为与错误模型**；
6. **`docs/api/std/modules/<module>/*.html` 预期 diff**；
7. **最小实现、测试与退出条件**。

## P0 修改清单

P0 提交前应按以下小批次进行，每批保持可回滚、可生成、可验证。

### PR-0：S0 审计与契约定位

- [x] 完成 S0，保持当时公开 API 与 manifest 不变。
- [ ] 审核本文的目标、非目标、P0/P1/P2。
- [x] 决定 `SystemError` 归属 `std/io`。
- [x] 冻结 kind、原始码与 message/source。
- [x] `Task[T]` / `Thread[T]` 泛型化，不新增 Future / JoinHandle。
- [x] `wait` 改为幂等 `Result[T]`，不新增一次性 join。
- [x] `try_wait` 改为 `Result[Option[T]]`，与 Process 对齐。
- [x] 统一 cancel / TaskLocal 推迟。
- [x] `run_task_scope` 命名与 spawn_parallel/spawn_concurrent 快路径。
- [x] TaskScope 首版不提供 wait/try_wait；嵌套 scope 是 batch barrier。
- [x] scope drain、typed result 与 descendant spawn 用例覆盖生命周期边界。
- [x] 钉住 Draining 中 descendant spawn 与 pending 归零竞态。
- [ ] 决定新增子模块只为 `testing`、`cli`，还是同时开放其它占位模块。
- [x] 收到 API-1 审核结果后进入 PR-1。

### PR-1：SystemError 与运行时映射

- [x] 新增 `SystemErrorKind` / `SystemError` 与测试夹具。
- [x] 运行时增加跨平台 errno / Win32 / socket error 采集和分类。
- [x] 迁移 `std/os`、`std/net`、`std/proc` 的公开系统调用错误。
- [x] 保留 `SpawnError` / `RunError` 的稳定分类与 `source`。
- [x] 确保所有新公开错误可以 `when`，不要求比较 message。
- [x] 增加跨平台分类探针；当前平台运行 pin，三平台入口统一。
- [x] 重新生成 `docs/api/std`。

### PR-2：泛型 Task/Thread 与 TaskScope

- [x] 泛型化 `Task[T]`、`Thread[T]` 与快捷函数。
- [x] wait/try_wait 返回 completion result；增加 Result flatten 用例。
- [x] 增加 `run_task_scope` 的异构 child 登记、早退与 close race。
- [x] 增加 multi-waiter、self-wait、detach、Drop 与 scope lifecycle 钉。
- [x] 更新虚拟线程设计、实现记录与生成 API 页。

### PR-3：`std/testing`

- [x] 冻结 `#test`、`#if test`、`#expect` 与 `Test` 首版设计。
- [x] 新增 `std/testing` manifest / API / 入口。
- [x] 两编译器实现测试声明、测试条件、断言与签名诊断。
- [x] 实现断言、测试上下文、cleanup、temp_dir 与 pass/fail/skip。
- [x] 实现 `koralc test` / `koral test` 顺序隔离 runner。
- [x] 自测 `std/testing`。
- [x] 迁移 `cat` 与 `sha256sum` 的简单测试。
- [x] 迁移 `grep` 与 `grep-j`，由后者验证并发 fixture 与失败输出。
- [x] 接入 `scripts/verify.sh`。
- [x] 重新生成 API 文档。

### PR-4：`std/cli`

- [x] 新增 `std/cli` manifest / API / 入口。
- [x] 实现 flags、values、repeated values、`--`、subcommands、help、typed errors。
- [x] 迁移 `grep` 或等量复杂样例作为第一消费者。
- [x] 迁移一个工具链 CLI 作为第二消费者。
- [x] 保证 help/error/exit code 有黄金测试。
- [x] 重新生成 API 文档。

### PR-5：codec 契约与边界回归

- [x] 为 JSON/CSV/base64/hex/url 分别登记输入域、确定性、错误位置与资源限制。
- [x] 补 base64/csv/url 的边界、随机 round-trip 与 malformed 输入测试。
- [x] 落地 Base64/Hex 的流式 Reader/Writer adapter。
- [x] JSON 流式 API 延后到 P1；CSV 流式 API 留待独立消费者与 dialect 需求。
- [x] 预留 `JsonDecoder` / `JsonEncoder` / `CsvReader` / `CsvWriter` / `Url`，
  本 PR 不公开这些类型。
- [x] 确认 `std/url` 完整化不与 P1 HTTPS/HTTP 命名冲突。
- [x] 重新生成 API 文档。

### PR-6：文档与门禁收口

- [x] 修正 14 个模块的旧手写计数及模块图。
- [x] 确认当前 manifest/prose 自动同步超出 P0；延期到后续独立文档治理工作。
- [x] 修正 `sha256sum` 的 stdin 过时说明。
- [x] 修正 `samples-capability` 的 reactor / blocking-network 过时说明。
- [x] 明确新模块保留 API、组合样例、跨平台语义三项人工准入要求；
  自动闸门延期。
- [x] 分别跑 `koral_doc --self-test`、`koral_doc --check` 与完整
  `scripts/verify.sh`。

## 替代方案

### 继续按“补模块”推进

否定。当前底层模块已经较多，继续增加零散 codec/便利函数会放大错误模型、取消与测试
契约不一致。后续新增能力必须先回答“它参与哪条纵向链路”。

### 先实现 Python 级全量表面

否定。覆盖面广不等于可组合，且会在 `0.x` 阶段冻结大量未经真实样例验证的 API。
Koral 应先通过 HTTP/HTTPS 纵向链路建立 API 设计反馈，再扩张 P2。

### 先做 HTTP，再补错误与取消

否定。HTTP 会放大 timeout、cancel、retryable、body streaming、source chain 等问题；先用
字符串错误和局部 timeout 实现，只会在协议完成后返工。

### 引入 async/await

否定。现有虚拟线程把阻塞调用留在单一调用形态，并有 epoll/kqueue/IOCP、park 型同步与
显式线程组成本模型；增加语法染色会替换而非增强现有模型。

### 自研 TLS / crypto

否定。密码学实现和证书验证的正确性、侧信道与维护成本不能由一个通用标准库团队在短期
承担。先定义安全边界和统一接口，接入经过审计的后端。

## 风险与未决

1. **SystemError 的归属（已定案）**：放在 `std/io`，限制根 prelude 的命名占用。
2. **错误粒度**：分类太细会锁住平台差异，太粗又无法做重试策略；P0 先覆盖可跨平台的
   稳定子集，其余保留 raw code。
3. **泛型迁移面**：显式 `Thread` 注解必须变为 `Thread[Void]`，并同步检查跨模块
   channel、TaskPool 与公共 docs。
4. **结果缓存竞态**：并发 wait 必须共享同一个 completion result；发布与重放都要
   与 wait 状态的 acquire/release 对齐。
5. **CLI 与工具链**：迁移 `grep` 可能改变当前黄金输出；迁移时必须把业务行为与参数解析
   分开验证。
6. **外部 crypto/TLS 后端**：许可、构建链接、证书来源和平台矩阵需要独立交付设计。
7. **跨平台 CI**：若仓库当前没有三平台自动闸门，P0 至少保留统一测试入口，发布前再决定
   托管 runner 配置。
8. **文档自动化**：prose 过期检查不能依赖脆弱文本正则，应优先生成清单或读取结构化标记。

## 实施

P0 与 P1-A/P1-B 已完成；post-P1 TLS/HTTP/codec/URL/MIME 扩展也已完成 API
stabilization；收缩后的 P2（BigInt、TOML、root Unicode 高频面）已实施并完成
API stabilization。本文继续承载 P2 状态与后续需求驱动提案入口。
PR-0–PR-6 是已实施或已明确延期并收口的 P0 项；P1 的 URL、TLS、HTTP、JSON、
log、crypto 与 MIME 已通过独立 API 审核、实现、stabilization 与验证。
后续公开面仍按独立 API 审核实施，不从既有 API 隐式夹带其它公开面。

每个 PR 必须同时满足：

- 双编译器通过；
- 对应 `koral_doc --check` 通过；
- 变更模块至少达到 M2；
- `scripts/verify.sh` 全链通过；
- 没有把 P1/P2 范围隐式塞入当前 PR。

P0 的两项自动化（manifest/prose 生成或校验、新模块自动准入闸门）不再视为
P0 阻塞，留待后续文档治理或具体模块需求驱动。阶段完成时，把对应项改为
当前设计与结果链接，过程细节、踩坑与验收数字记录到 `docs/implementation/`。
当前状态与 API stabilization 已链接到
[`p1-network-api-design.md`](p1-network-api-design.md) 和
[`std-capability-implementation.md`](../implementation/std-capability-implementation.md)。
