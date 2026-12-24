# std capability implementation

> **Status**：P0/P1 已完成；TLS/HTTP 扩展、`std/compress`、CSV streaming、router、IDNA 与 MIME 扩展已实施并完成 API stabilization · 2026-12-13
> **对应设计**：[std-capability-design.md](../design/std-capability-design.md)
> **当前范围**：P1 `std/url` 的完整 URL 值、`std/tls` client/server、`std/http` client/server、带 deadline 的 DNS、
> `std/io` 的公开系统错误、系统调用失败迁移、JSON token streaming、JSON Lines logging，以及
> SHA-1/SHA-256/SHA-512、HMAC-SHA-256/HMAC-SHA-512 与常量时间比较、
> 进程信号接收、MIME 值与流式 multipart，以及
> `std/cli` 的命令行 schema、reducer parse、help 与错误契约，以及
> codec 输入域、结构化错误、Base64/Hex 流式 adapter、文档与验证收口。

## 摘要

P1-A 从 `std/url` 开始：新增不可变 `Url` / `UrlHost`，支持 RFC 3986
absolute/relative 解析、authority 与 typed IP host、IPv6 zone、request target、
origin、known-scheme default port、RFC section 5 resolve 与结构比较。现有
percent/query helper 和 `UrlError` 保持兼容。

URL 文本 component 保持 percent-escaped 形态；解码仍由现有显式 helper 完成。
IPv6 IP literal 以 `std/ip.IpAddr` 保存，只有序列化时输出 RFC 6874 的
zone `%25` 形式。测试覆盖 RFC 3986 section 5.4 normal/abnormal examples、
IPv6 zone、端口错误、非法转义与双编译器回归。

API 风格复核后，`Url` 加入 `Parseable`；`UrlBuilder` 取代公开
`from_parts`，通过 `UrlAuthority` 区分没有 authority 与显式空 authority。
URL 继续保留 raw `userinfo()`，并额外提供 decoded `username()` /
`password()`。`effective_port()` 更名为 `port_or_known_default()`；
path/fragment 增加显式 decoded accessor，query 仍要求调用方选择 RFC
percent 或 form `+` 语义。

下一步已落地 `std/tls` 的客户端面：`TlsCertificate`、结构化 `TlsError`、
immutable `TlsClientConfig`、sendable `TlsConnector` 与泛型
`TlsConnection[T: Reader and Writer]`。
默认使用平台信任根、证书链与 hostname 验证；公开配置只新增 trust root 和
ALPN order，没有关闭验证的入口。后续扩展已加入服务端 `TlsAcceptor`、
certificate/private-key identity、client certificate、mTLS policy、bounded session
cache 与 server ticket policy；不支持时返回结构化 `Unsupported`。
API 稳定化后，certificate 提供 String/byte PEM 与 DER slice 输入并返回 immutable DER；
config 仅通过 `with_root` / `with_alpn` 组合；connector 分离 default `new` 与
`from_config`。连接在握手时缓存 ALPN 和 leaf-first peer chain，使 metadata accessor
不隐藏 backend error；`close` 和 `into_inner` 均要求 timeout 并执行 graceful
`close_notify`，`Drop` 仍只释放 native state、不做 I/O。

首轮 `std/http` 实现 client、server 与公开共享类型。API 稳定化后
`HttpMethod` 实现 `Parseable`；`HttpHeaders.get` 返回首个 field，
`get_all` 保留全部 field，不提供 `get_combined`。`HttpStatus`、
`HttpHeaders`、`HttpBody`、`HttpRequest`、`HttpResponse`、结构化 `HttpError`
与 immutable `HttpClientConfig` 按设计冻结。immutable config derivation
统一使用 `with_*`；client `send` 与 `send_with_timeout` 分离，
并提供 `get` / `head` / `post` 及各自 timeout 变体。client 只支持 `http` / `https`，
HTTP/1.1、`Content-Length`、chunked、keep-alive pool 和 body streaming。连接由
response body 一次性持有：body 耗尽后回池，未耗尽时 `close` 或 `Drop` 关闭
连接，不对不受限 body 执行 drain。

`HttpBody.from_bytes` 接受借用 slice 并在内部复制；限额读取改由
`std/io.Reader.read_all_limited` 提供，超限返回显式
kind 为 `IoErrorKind.LimitExceeded` 的 `IoError`，source error 原样传播，
helper 不接管 close。
response factory 位于 `HttpResponse`：`error`、`not_found`、`redirect`。

server 公开 mutable `HttpServerRequest`（peer、monotonic request id、
request accessor 与 decoded path parameter）、immutable `HttpServerConfig`
与共享 `HttpServer`，通过
既有 `TaskPool` 并发处理连接。server config 独立限制 worker thread、
accepted/open connection、TaskPool pending queue 与 TCP listen backlog；默认值保留
既有 4 workers、256 queue slots、128 backlog，并将 connection ceiling 设为 256。
parser 限制 header 行数与总
bytes，严格支持 HTTP/1.1 `Content-Length` / chunked request body，并将 request
body 保持为一次性 Reader；未消费完 body 的连接不会复用。response 按固定长度
或 chunked 输出，`Connection: close` 与 server shutdown 都会关闭 keep-alive
连接。`shutdown` 停止 accept，先中断空闲连接，再在总 timeout 内等待在途请求。
server 的 request timeout 覆盖 std 拥有的 header/body/response I/O；同步
handler 与任意 foreign Reader 进入调用后不可被抢占，只有调用返回后才能
检查 deadline。middleware 的 `use` 直接返回 `Void`。

独立 `HttpRouter` 的 `route` / `route_any` 同时支持 exact literal path、
`HttpRoutePattern` 的 `:param` 和 terminal `*wildcard`。pattern string 由注册入口解析并实现 `ToString`；route
match 参数表保持 protected，handler 只能通过 immutable accessor 读取按 URL
component 解码的结果；exact > param > wildcard。`HttpMiddleware` 接收 next
handler 与 request 并返回 `Result[HttpResponse]`，`use` 返回 `Result[Void]`，
以 first-registered outermost 组装。`handler` 捕获 immutable route 与
middleware snapshot。unmatched 返回 404，路径存在但 method 不匹配时返回 405
与 `Allow`；不提供 regex 路由。

client 从 `send` 入口建立一个绝对 `MonoTime` deadline，并把剩余时间依次传给
bounded DNS、TCP connect、TLS handshake、socket read/write 和 response body。
DNS helper 采用后台 OS-thread resolver；系统 `getaddrinfo` 尚不可取消，timeout
只保证调用方停止等待。HTTPS 通过既有 `TlsConnector` 和 `TcpSocket` transport，
强制 ALPN `http/1.1`，不增加绕过证书验证的配置。

`std/compress` 提供自举实现的 streaming gzip 与 zlib-wrapped DEFLATE Reader/Writer。
codec 构造和配置保持不透明，非法 level、buffer 和 output limit 属于调用方
编程错误并 panic。HTTP response decompression 为 client 的 explicit opt-in：启用后
自动协商 gzip/deflate、按 Content-Encoding 逆序解码，并在所有层完成后的总输出
上限处停止；默认不发送自动 `Accept-Encoding`。

client 的 redirect 默认 `Disabled`；same-origin / explicit cross-origin policy
带 hop limit，cross-origin 时移除 Authorization、Cookie 等敏感字段，非 replayable
body 的 307/308 返回 typed redirect error。`CookieJar` 接受已解析的 `SetCookie`
并提供 `store_from_headers` / `store_from_response`、per-domain / total eviction
与 site URL 感知选择。
`Cookie` / `SetCookie` 的 declaration、唯一 parser 与 storage normalization 归
`std/http` 所有，`std/mime` 不再复制或导出 cookie parser；原 MIME cookie
调用方显式改为 `using "std/http" { Cookie, SetCookie };`。

proxy 仅接受显式 HTTP/HTTPS URL、Result-validated Basic/Bearer auth、proxy TLS
policy 与 exact / suffix bypass。HTTP proxy 使用 absolute-form，HTTPS target
使用 CONNECT 后再建立 endpoint TLS。当前 transport 仍为 HTTP/1.1；未来 HTTP/2
必须作为 `std/http` 当前 module 的 transport extension 演进，不新增 API package。

## P1 JSON streaming

`std/json` 在保留既有 `JsonValue` 整树 API、Parseable、canonical printer 与
`JsonError` 的同时新增 `JsonToken`、`JsonDecodeOptions`、`JsonDecoder[R]` 和
`JsonEncoder[W]`。decoder 以增量 RFC 8259 字符串、number 与标点状态机工作，
reader 每次短读、任意 chunk boundary（含 UTF-8 code point、escape、literal 与
number 内部）都不改变结果；输入只保留有界 read-ahead、当前 token 与容器栈。

decoder `next` 返回容器/field/scalar token，`decode_value` 只构造当前根值，
`finish` 校验未闭合结构、空输入和尾随字符。depth、总输入 bytes 与解码后的
string/field UTF-8 bytes 可分别限制。所有 JSON/domain failure 都是
opaque `JsonError`（通过 `detail()` / `position()` 访问），position 为原始输入
UTF-8 byte offset；
wrapped Reader 的错误原样返回并保留原始 `Error`。

encoder 严格校验 root、array separator、object field/value 与 container close
状态；`encode_value` 继续使用 canonical object-key order。token/value 输出循环
处理短写，`finish` 验证结构后 flush，`into_inner` finish 后移交 writer。
wrapped Writer 错误原样返回。成功 `finish` 可重复调用，完成状态不能再写；
`Drop` 只 flush 已渲染的 bytes，不生成新内容也不调用 `finish`；flush failure
在无人可接收错误时 panic，避免静默截断。

2026-12-13 API stabilization：`JsonNumber.from_float` 对 NaN/±Inf panic；
整树与 streaming parser 均以 token 起点的
`JsonError` 拒绝 conversion 结果为非有限 `Float64` 的 number。精确整数域为
`Int.min..UInt.max`；其外整数与 fraction/exponent 使用 binary64 correct
rounding，有限浮点范围为 ±1.7976931348623157e308、最小非零幅度为
4.9406564584124654e-324；overflow 拒绝、underflow 可舍入至 signed zero，
序列化为最短 round-trip decimal。decoder options 改名为
`with_max_depth` / `with_max_bytes` / `with_max_string_bytes`。decoder
`into_inner` 返回 `Result[R]`，只在 `finish` 成功且 buffer 无 unread look-ahead
时移交；尾随输入因此不会被静默丢弃。

验证覆盖 arbitrary chunking、token sequence、`decode_value`、malformed /
truncated / trailing input、UTF-8 byte position、depth/byte/string limit、short
read/write、原始 IO error、finish/idempotence/into_inner/Drop semantics。

## P2 `std/toml`

`std/toml` 提供窄的 whole-document API：immutable `TomlValue`、
validated `TomlDateTime`、结构化 `TomlError` / `TomlErrorKind`、immutable
`TomlOptions` 与 `TomlValue.parse_with_options` / `Parseable.parse` /
`ToString`。公开构造或
解析可能失败的配置与日期时间只通过 `Result` 入口；错误字段为 protected，
只暴露只读 accessor。值树使用 `FrozenList` / `FrozenDict`，解析结果始终是
table root；不提供 builder、Reader/Writer 或增量 stream API。

parser 按 TOML v1 value grammar 处理 basic/literal/multiline string、array、
inline table、signed 64-bit integer、IEEE-754 float、四种 date/time 形式、
dotted key、table 与 array-of-tables。重复 key、dotted definition 与 table /
value / array-table 冲突不会被合并或覆盖。选项分别限制整包 UTF-8 bytes、
结构深度和单段 decoded key bytes；所有格式与限额错误保留原始 byte
position。渲染器只接受 table root，按 key 的 bytewise lexicographic order
输出 canonical TOML；`inf` / `nan` 及其有符号形式按 TOML spelling 保留。

当前没有把 TOML 接入任何 toolchain consumer。manifest/config consumer
迁移与第二个真实消费者仍是后续工作，不属于本次 API。

## P2 `std/math.BigInt`

`std/math` 增加 immutable sendable `BigInt`。内部 little-endian 30-bit limb
storage 保持 protected，不暴露 byte/limb 表示。公开面覆盖
`from_int` / `from_uint`、`Parseable`、`RadixParseable`、radix 2–36 rendering、
`Option[Int]` / `Option[UInt]` checked conversion、sign/bit length、精确
`Eq` / `Ord` / `Hash`、`Zero` / `One`、Integer arithmetic、GCD/LCM/pow/log、
以及 infinite two's-complement `& | ^ !`、shift 语义。

BigInt 不实现 `BinaryInteger`：rotate、fixed-width zero count、byte swap 等要求
固定宽度，任意精度整数没有稳定定义。`/` 向零截断，`%` 与被除数同号；零
除数沿用 primitive integer 的 panic 契约。out-of-range native conversion 返回
`None`，不把值域不匹配伪装成可包装 error。

## P2 root Unicode 高频面

root `std` 只扩高频分类，不新建 `std/unicode`。`Rune` 增加 `is_letter` /
`is_mark` / `is_number` / `is_punctuation` / `is_symbol` /
`is_separator` / `is_titlecase` / `is_cased` / `is_printable`，`String`
增加 `is_blank`。所有 predicate 共用同一 runtime-generated Unicode property
table，与既有 `is_alphabetic` / `is_numeric` / `is_uppercase` /
`is_lowercase` 保持一致。

现有 `to_lowercase` / `to_uppercase` 继续是 simple one-codepoint mapping，
不改变兼容性。normalization、case fold、script/category/property data API、
regex `\\p{...}` / `\\P{...}`、segmentation、locale/collation 明确保留为
future `std/unicode` / consumer-driven extension，不进入本次 root API。

## P1 structured logging

`std/log` 冻结结构化事件值 `LogLevel`、`LogValue`、`LogRecord` 与
sendable `LogSink`。`Logger` 保持非泛型并持有 sendable `LogSink` trait
object，使用固定最低 level。`Logger.is_enabled` 对外复用同一
level predicate，`log` 在 UTC timestamp、field snapshot 或 sink/serialization
之前过滤；接受的事件先把传入 `Dict` 拷贝成 immutable `FrozenDict`，
因此 sink 不保留可变调用方状态。

`JsonLineLogSink[W: Writer]` 在每条 record 后 flush。编码顺序固定为
`event`、`fields`、`level`、`timestamp`，field key 按 String 的 bytewise
顺序排序；字符串按 JSON 规则逐 byte escape，非有限 Float64 输出 JSON
`null`，每条 JSONL record 精确追加一个 LF。timestamp 由
`DateTime.now_utc()` 生成。sink 持有的 mutex 覆盖 `write_all` 的全部短写与 flush，多个
handle 间共享状态，完整 line 不会互相穿插。底层 write/flush Error 原样
传播，不改写成日志错误或静默丢弃。

因为 `LogSink` trait 本身 sendable，泛型 `Writer` 必须同时满足 `sendable`
才能被放入 trait object；非 sendable writer 仍可构造类型，但不能跨线程
作为 `LogSink` 使用。`JsonLineSinkState` 是明确的 unsafe sendable 边界，
Writer 只通过 state 内的 mutex 访问。`StderrLogSink` 的所有 `new` handle
共享一个 process-wide state 和 lock，避免各 handle 只各自保护一次短写。
`Logger` 另持共享 mutex，以同步任意 `LogSink` 的调用契约。

HTTP server loopback test 是首个真实消费者：handler 从 `HttpServerRequest`
和其 request accessor 显式放入 `method`、`path`、`request_id`、`peer`，不读取
TaskLocal。并发日志测试覆盖共享 sink、短写、line 完整性、level filter、
JSON escaping 和 write/flush error propagation。P1 不包含 global logger、TaskLocal、async sink/queue、text sink、logging
scope、metrics、tracing、采样或动态 filter。

## P1-B `std/crypto`

`std/crypto` 冻结可扩展的 `Digester` trait、immutable `Digest` result、
mutable streaming `Sha1` / `Sha256` / `Sha512` 与泛型 `Hmac[D]`。
`Digester` 提供 `new(): Self`、可扩展 `algorithm(): String`、
`block_size()`、`output_size()`、`update()` 与 `finish_into()`；
`given Digester.finish()` 统一分配结果，`digest` / `digest_from_reader` /
`hmac` 是由 `Self` 绑定的 trait 静态方法，直接以 `Sha256.digest(...)`
等形式调用。短 output buffer 返回 Error 且不消耗 state；成功 finish 释放平台
context，并拒绝再次 update/finish。

三个 `Digester.digest_from_reader` specializations 在 8 KiB buffer 上循环 Reader，短读不影响结果，
EOF 后 finish，底层 Reader `Error` 原样返回。密码学算法没有在 Koral 或项目
C shim 中重写：
macOS 走 CommonCrypto，Linux 走 OpenSSL EVP/HMAC，Windows 走 BCrypt/CNG。
manifest `c_sources` / `links` 只选择对应 host 的 shim；API 不暴露 backend。
shim 仅保存 native context、复制输入/输出并映射失败。`Digest` 通过 `Eq`
实现 `==`/`!=`；内部 private `constant_time_equal` 只对等长输入做固定次数
byte traversal，不分支于 byte 差异，长度本身不是秘密。Digest 的公开大小
访问器统一命名为 `size()`，与 `Digester.output_size()` 保持一致。

`SecureRandomSource.new()` 继续是唯一的标准安全随机入口；`std/crypto` 不
重复提供随机 API。本次把 `samples/sha256sum` 改成
`Sha256.digest_from_reader` 的消费者，使样例只保留 CLI 与 file policy；旧的
sample 内 SHA-256 compression 逻辑已移除。

验证固定 SHA-1/SHA-256/SHA-512 vector、million-`a` SHA-256、RFC 4231
HMAC-SHA256/HMAC-SHA512 向量，分块 streaming、1–16 byte short Reader、Reader
error preservation 与等长/非等长 constant-time compare。macOS local backend 在
frozen reference 与 self-hosted compiler 下通过。Linux source 已以本机
OpenSSL headers 做 `-Wall -Wextra -Werror` syntax check；Windows source 已用
MinGW headers 编译并链接 BCrypt。Linux/Windows 尚未运行目标平台二进制，不能
以 cross check 替代平台 runtime CI。

## P1 `std/proc` signal receive

`SignalReceiver` 增补进程级接收端：`receive_signal(s)`、阻塞 `recv`、带
绝对 timeout 的 `try_recv` 与 idempotent `close`。全进程同一时间只允许一个
receiver；Unix handler 只记录最小事件并写入 process-lifetime self-pipe，
normal Koral wait path 负责消费、取消与 timeout。重复订阅、`Kill`、`Stop`、
`Pipe` 与平台不支持项返回 `Error`；close/Drop 恢复安装前 disposition。
Unix occurrence 可以 coalesce，Windows 首版只接受 Ctrl-C/Ctrl-Break 对应的
`Interrupt`。

## P1-B `std/mime`

`std/mime` 提供 immutable `MediaType`、`ContentDisposition` 与流式 multipart。
Cookie / Set-Cookie 是 HTTP 语义值，现由 `std/http` 单独拥有，仍实现
`std/text.Parseable`。token、quoted-string、反斜杠 quoted-pair、参数重复、CR/LF 与其他
control byte 都在 parser/render 边界校验。MIME 参数名与 media
type/disposition 主 token 统一为小写；值与参数顺序保留。`Cookie` 只代表
request header 中的单个 cookie-pair，`Cookie.parse_header` 负责有序的
`name=value; ...` header；`SetCookie` 单独保留并验证 Domain、Path、Expires、
Max-Age、Secure、HttpOnly、Partitioned、SameSite 与扩展属性。parser 将
quoted-string / quoted-pair cookie value 规范化为未引用值；request
`Cookie` header 每次序列化时重新 quote/escape DQUOTE、backslash 与分隔符，
因此从 `CookieJar` 发送始终可逆且不会把已解码的分号当成新 cookie。std/http
不会自动读取、保存或发送 cookie。

multipart parser 用固定 4 KiB source chunk、一个前向 boundary suffix
window 和有界 header/preamble line buffer 工作；part body 只经 caller 提供的
buffer 返回，不建立 `Dict`、临时文件或整包副本。`MultipartPart.close()` 与
`MultipartReader.next_part()` 只按流前进到相邻 delimiter，不 rewind。
reader 接受 RFC 允许的 delimiter transport padding，但强制 CRLF，且
truncated body、缺失 close delimiter、不合法 suffix、bare LF、超限 header
或 UTF-8 header 都直接失败。boundary 的 RFC 2046 长度/字符域在构造时验证。`MultipartReader.new` 与 `MultipartWriter.new` 都返回
`Result`，非法 boundary 统一为 position 0 的 `MimeError`，不再通过 panic。

`MultipartWriter` 接收 `HttpHeaders` 与 `HttpBody`，用 `Writer.write_all`
循环处理短写，按 part 逐段输出 delimiter、field、CRLF 与 body，最后输出
close delimiter 后 flush。重复成功 finish 幂等；未结束 writer 在 Drop 时
finish，不可恢复的底层失败通过 panic 防止静默截断。writer 发送前复核
header token、值控制字符、单行与总 header bytes 上限。multipart 自身的
syntax、framing、header 与 delimiter failure 返回 opaque `MimeError`（通过
`detail()` / `position()` 访问）；reader 的 position 随任意短读跨 chunk
累计已消费的输入 bytes。wrapped Reader/Writer failure 原样保留，重复 lifecycle
调用返回同一个 remembered error。multipart 只与
std/http 的共享 header/body 类型组合，不自动设置 request/response header，
也不注册 HttpClient/Server 中间件。

验证覆盖 media/disposition quoted parameter、重复参数、cookie attrs、
header injection、1–N byte 短读短写、跨 boundary 任意 chunk、自动 drain、
HttpBody streaming、transport padding、preamble/epilogue、空或截断 delimiter、
malformed suffix 与 bare LF。流式 body 不依赖已知 Content-Length；调用方
仍负责 multipart 之外的总 transfer budget。RFC 2231 extended/continuation
parameter 与 `sniff_media_type` 已由后续扩展实现；`std/mime` 不再重复 Cookie
类型或 parser。

## P1 TLS 原生边界

TLS 只通过审计后的平台库完成：macOS 使用 Security.framework 的 SecureTransport，
Linux 使用 OpenSSL，Windows 使用 Schannel。C shim 只管理连接级 opaque state、
内存 input/output BIO、证书转换和状态复制；Koral 驱动泛型 transport 的
短读/短写，项目内没有 TLS record、握手状态机或密码学实现。

macOS 的 manifest 选择 `tls_macos.c`，运行时通过 `dlopen`/`dlsym` 加载系统
Security/CoreFoundation；这避免把现有只支持 `-l` 的 manifest link 模型错误地
当成 framework link。Linux manifest 选择 `tls_linux.c` 并链接 `ssl` / `crypto`；
Windows 选择 `tls_windows.c`，通过现有 Windows SDK SSPI/Crypt32 边界执行
Schannel client handshake、系统/custom-root 验证、ALPN 与 peer chain 复制。

SecureTransport 默认验证路径由原生 backend 自动执行。配置 custom root 时，
shim 开启 server-auth break，使用 `SecTrust` 将额外 root 追加到系统根集合
并完成评估后才恢复握手；不会进入跳过验证模式。ALPN 和 peer certificate
chain 也由各自平台 API 返回。Windows 的 peer/ALPN/session 功能均不伪装成功。
Koral 在 handshake 成功时复制 ALPN 与 peer chain；复制失败变成明确 handshake
错误，而不是让 accessor 静默返回缺省值。peer chain 缓存顺序为 leaf-first，
随后逐级走向 trust anchor。

### P1 TLS 验证

- `tls_api_compile_test.koral` 钉住 String/byte PEM 与 DER slice 解析、具体
  `TlsErrorKind`、immutable fluent config、sendable connector default/config
  constructor、`TlsConnection` 泛型 transport、deadline 与 close/transfer 生命周期；
- C shim 以 `-Wall -Wextra -Werror` 通过 macOS 本地 SDK 语法检查、本机 OpenSSL
  3.5 头文件对应的 Linux source 语法检查，以及 Windows MinGW/clang-target
  语法与链接检查；
- self-hosting compiler 与 frozen reference compiler 均编译并运行 API test；
- macOS 本地额外以 OpenSSL `s_server` 和由测试 CA 签发的 localhost 证书验证了
  custom root、hostname、ALPN、peer chain、HTTP 字节读写全链，结果为
  `tls local ok`；
- Linux 与 Windows 运行时握手未在本机执行；两者只完成对应 C source 的
  语法/链接检查，不能替代平台 CI 的协议与验证测试。

### P1 HTTP client 验证

- `http_client_api_test.koral` 覆盖 `Parseable` method、status、首个/全部
  header 语义、response factory、borrowed-byte ownership、request body 单设语义、
  generic Reader、known/unknown content length 和 `std/io` byte limit；
- `http_client_local_test.koral` 使用真实 loopback `TcpSocketListener` 验证请求行 /
  Host serialization、同连接的 `Content-Length` 与 chunked response、trailer
  终止、短 body / bad header / bad chunk failure，以及未读 response body 的
  `Drop` 关闭连接和下一请求重新建连；
- `net_lookup_host_test.koral` 固定 deadline 的数字地址 success 与负 timeout；
  主机名失败码分类由 C runtime pin 在无外部 DNS 的环境中覆盖；测试不依赖
  外部 DNS；
- self-hosting compiler 与 frozen reference compiler 均运行上述 focused suite；
- HTTPS transport 由 TLS 与 HTTP 层的类型检查、TLS local handshake，以及
  `https_server_default_test.koral` / `https_server_mtls_test.koral` 的服务端
  HTTPS、ALPN 与 client-certificate 验证覆盖。

### P1 HTTP server 验证

- `http_server_local_test.koral` 使用真实 loopback `HttpClient` 验证
  `HttpServer` 绑定、`HttpServerRequest` handler context、`HttpRouter`
  exact route / route-any / 404 / 405+Allow、固定与 chunked request body、response
  serialization、keep-alive、显式 `Connection: close`、malformed connection
  拒绝、`Expect: 100-continue`、205 framing 与幂等 graceful shutdown；
- 同一测试走通 `HttpClient -> HttpServer -> JsonDecoder/JsonValue -> LogRecord`
  的流式 JSON/body 纵向链路，handler 显式记录 method/path/peer/
  request id；
- malformed request 路径停止连接，不把未消费的 request body 或 parser
  remainder 误当作下一请求；
- self-hosting compiler 与 frozen reference compiler 均纳入 focused suite。

## Standard module source organization

The large P1 application modules are split by responsibility while their
existing package entries remain the public module roots:

- URL: types, component codecs, parser/core, URL value, builder, rendering;
- TLS: types, errors, certificates, config, connector, connection;
- HTTP: types, cookie value/store, helpers, values, body, compression adapter,
  redirect/proxy policy, request/response, connection, client, server framing,
  route pattern/middleware, server lifecycle;
- Compression: zlib bridge, options/errors, gzip/deflate streaming encoder/decoder;
- JSON streaming: shared stream types, decoder, encoder;
- MIME: value parser/renderer, multipart types, reader, writer;
- logging: values, sinks, logger;
- hex/base64: errors/types, whole-value codecs, streaming adapters;
- CSV: error, parser, writer;
- CLI: specification, errors/help, parser core, help renderer, entry parser.

Entry files own the complete local closure, so no implementation file is left
unowned. Splitting changes no public declaration or behavior; package-local
symbols use `protected` only where sibling implementation files must share
state or helpers.

API-1 把 S0 建立的分类探针变成 `std/io` 的公开 `SystemErrorKind` /
`SystemError`，并迁移系统标准库里所有直接返回 `last_error_message()` 的公开
失败路径。迁移后的错误保留稳定分类、raw code、operation、subject 和原始
诊断文本。`SystemError` 只属于 `std/io`，没有并入根 `std`。

S0 盘点的 112 处 `last_error_message()` 用点现为 **0**。地址/UTF-8/路径/
大小等领域校验仍返回原来的类型化错误或 String；它们没有被伪装成系统错误。

## 公开契约

`std/io` 暴露：

- `SystemErrorKind`：13 个稳定值，从 NotFound 到 Other；
- `SystemError.new(kind, operation:, raw_code:, subject:, detail:)`：
  供包外原生适配器构造结构化错误；
- `kind`、`raw_code`、`operation`、`subject`、`detail`；
- `is_retryable`、`is_temporary`；
- `Error.message`、`Error.source`。

字段仍是私有的。`std` 包内构造器
`from_errno` / `from_win32` / `from_winsock` 是 `protected`；Windows
Winsock 路径不再把 WSA code 当成 CRT errno 分类。根模块的
`last_error_message()` 保留为兼容 helper，但 `std/io` / `os` / `net` /
`proc` 的公开系统失败不再使用它。

## 迁移清单

基线统计来自 S0，覆盖每一个 `last_error_message()` 直接调用点：

| 模块 | 文件 | 基线用点 | 当前迁移 |
|---|---|---:|---|
| `std/io` | `stdio.koral` | 3 | stdin read、stdout/stderr write → CRT `SystemError` |
| `std/os` | `dir.koral` | 6 | create/remove/open/temporary directory → CRT 或 Win32 `SystemError` |
| `std/os` | `env.koral` | 6 | env mutation、cwd、hostname、current executable |
| `std/os` | `file.koral` | 13 | read/write、stat、sync、lock、pread/pwrite、seek |
| `std/os` | `fs.koral` | 13 | open/stat/path/link/permission/time/truncate/temp file |
| `std/net` | `tcp_listener.koral` | 7 | create/setopt/bind/listen/accept/address query |
| `std/net` | `tcp_socket.koral` | 25 | connect、option、address、shutdown、read/write |
| `std/net` | `udp_socket.koral` | 15 | bind、send/recv、connect、option、address |
| `std/net` | `unix_socket.koral` | 10 | Unix connect/bind/listen/accept/read/write |
| `std/proc` | `builder.koral` | 1 | spawn 的 Other；NotFound / PermissionDenied 也保留底层错误 |
| `std/proc` | `pipes.koral` | 3 | child stdin/stdout/stderr pipe |
| `std/proc` | `process.koral` | 8 | signal、wait、try_wait、output drain |
| `std/proc` | `signal.koral` | 1 | raise signal 与 receiver |
| `std/proc` | `utils.koral` | 1 | send process signal |
| 合计 | 14 个文件 | 112 | **0** 处直接 `last_error_message()` |

额外迁移 `net/lookup.koral`：`getaddrinfo` 失败过去只有自定义 String，
现在是 resolver-domain `SystemError`。这不属于 S0 的 112 个 last-error 用点。

## 错误域与快照

运行时保持四个来源域：

| 域 | 使用面 | 构造路径 |
|---|---|---|
| POSIX / CRT errno | POSIX 系统调用、Windows `_read` / `_write` / `_wstat` 等 CRT 调用 | `from_errno` |
| Win32 last error | Win32 文件、进程、环境、pipe 与 handle API | `from_win32` |
| Winsock | socket create/connect/bind/accept/io/option | `from_winsock` |
| resolver | POSIX `gai` / Windows Winsock resolver | 内部 resolver capture + `SystemError.new` |

`koral_runtime.c` 在失败点保存 raw code 和对应文本：

- CRT 路径立即快照 `errno` 与 `strerror`；
- Win32 / Winsock 路径立即快照各自 code 与 `FormatMessage` 文本；
- custom timeout/refusal 文本仍是一次性 TLS snapshot；
- cleanup `close`、free、锁释放不会把已保存 code/detail 换成另一条失败；
- socket reactor 把 Windows Winsock code 保存在独立 TLS，而不是只复制进
  CRT `errno`。

纯分类函数仍是：

- `__koral_system_error_kind_errno`
- `__koral_system_error_kind_win32`
- `__koral_system_error_kind_winsock`
- 内部 `__koral_system_error_kind_resolver`

## 分类与 retry 语义

| kind | POSIX errno 代表 | Win32 代表 | Winsock / resolver 代表 |
|---|---|---|---|
| NotFound | `ENOENT` | file/path not found | resolver host/data not found |
| PermissionDenied | `EACCES`, `EPERM` | access denied/sharing/privilege | `WSAEACCES` |
| AlreadyExists | `EEXIST` | file/already exists | — |
| InvalidInput | `EINVAL`, `ENAMETOOLONG`, `EISDIR` | invalid parameter/name/handle | `WSAEINVAL`, `WSAEFAULT`, `EAI_*` bad argument |
| Interrupted | `EINTR` | operation aborted | `WSAEINTR` |
| TimedOut | `ETIMEDOUT` | wait/error timeout | `WSAETIMEDOUT`, resolver temporary failure |
| WouldBlock | `EAGAIN`, `EWOULDBLOCK`, `EINPROGRESS`, `EALREADY` | I/O/lock pending | corresponding `WSAE*` |
| ConnectionRefused | `ECONNREFUSED` | — | `WSAECONNREFUSED` |
| ConnectionReset | `ECONNRESET`, `ECONNABORTED` | — | reset/aborted/not-connected |
| BrokenPipe | `EPIPE`, `ENOTCONN`, `ESHUTDOWN` | broken/no-data pipe | `WSAESHUTDOWN` |
| AddressInUse | `EADDRINUSE` | address already associated | `WSAEADDRINUSE` |
| Unsupported | not supported / sys / address family | not supported/not implemented | unsupported option/protocol/address family |
| Other | 未识别 | 未识别 | 未识别 |

`is_retryable` 覆盖 Interrupted、TimedOut、WouldBlock、ConnectionRefused 与
ConnectionReset。`is_temporary` 收敛为 Interrupted、TimedOut、WouldBlock。
分类之外的原始 code 仍可由 `raw_code` 判断。

## IoError 与领域错误

`IoError.invalid_utf8()`、`write_zero()`、`unexpected_eof()` 保持不变。
accept 的 deadline 仍是 `IoError.timed_out()`；socket `read` / `write` 的系统
timeout 先捕获并耗掉 `SystemError` snapshot，再按既有公开语义返回
`IoError.timed_out()`。其它 socket syscall 失败直接返回 `SystemError`。

负 offset、非法地址、空 UDP buffer、负 timeout、路径/地址解析、glob 语法、
进程 detached 状态与 Piped stdin 等不是系统调用错误，仍保持各自的 String /
typed/domain error。

## Error source 链

`SpawnError` 保留 `SpawnErrorKind.NotFound` / `PermissionDenied` / `Other`
分类，并增加 `SystemError` cause payload；`source()` 返回该 cause。
`RunErrorKind.Other` 保留 program wrapper 和 String/Error cause，`source()`
返回底层 `SpawnError`、`SystemError` 或领域 String。`RunErrorKind.Timeout`
仍无 source，
因为它是 command policy deadline，不是底层 syscall root failure。

因此典型 `Command.run` spawn 失败链是：

```text
RunError -> SpawnError -> SystemError
```

## 验证

`tests/runtime-cases/system_error_classify_pin.c` 现在钉住：

- POSIX / CRT errno 分类和 unknown fallback；
- errno capture 的 raw code/detail snapshot；
- Windows Win32 文件/锁/管道分类与 capture；
- Winsock connection/timeout/address 分类、独立域 capture；
- Win32 / Winsock code 不交叉解释。

`tests/compiler-cases` 增加或扩展：

- `system_error_api_test.koral`：构造、全部 accessor、message、retryability、
  Error source；
- `os_file_info_test.koral`：missing file → `SystemError.NotFound` 与 context；
- `net_tcp_test.koral` / `net_lookup_host_test.koral`：connect/resolver 映射；
- `proc_spawn_error_test.koral` / `proc_run_error_partial_test.koral`：
  typed wrapper、三层 source chain。

API-1 生成页为：

- `docs/api/std/modules/io/index.html`；
- `docs/api/std/modules/proc/index.html`；
- `os` / `net` / root 签名页已重新生成并由 `--check` 校验无变化。

## API-1 不变量

- `SystemError` 只位于 `std/io`，根 `std` 不导出。
- 未增加 manifest module。
- validation / parse errors 不强制改为 `SystemError`。
- timeout 的既有 `IoError.timed_out()` 语义保留。
- raw code 保持 `Option[Int]`；错误码域不会丢失。
- 任何公开系统失败的 `SystemError` snapshot 都在下一次 syscall 前捕获。
- API-2 / P1 / P2 API 不包含在本次实现中。

## API-4：`std/cli`

`std/cli` 使用 reducer 风格的公开模型：

- `CliSpec[T]` 通过 `flag` / `option` / `argument` 和 `subspec` 组装完整 schema；
- `subspec(child_spec, wrap)` 直接接收 child `CliSpec`，不要求结果类型实现
  command trait；
- 常用声明使用 `short` / `help` 默认参数；需要 repeatable、required、
  trailing 等配置时使用 `CliFlagConfig` / `CliOptionConfig` /
  `CliArgumentConfig` 对应的 `*_config` 入口，配置值方法统一使用 `with_*`；
- `CliParser.from_spec(spec)` 验证并深拷贝 schema 后创建独立的
  `CliParser[T]`，其 item/subcommand metadata 不随原 `CliSpec` 后续变更；
- `CliParser[T]` 直接持有 immutable frozen snapshot，不再额外包装内部
  `CliParserSpec`；同时保留 `parse`/`help` 的可复用入口；
- 每次 occurrence 调用 `apply: (T, token) -> Result[T]` 生成下一状态；
- `CliParser[T].parse(args())` 直接返回 `Result[T]`；
  `parse_or_exit(args())` 额外处理错误并退出，供应用入口减少样板代码；
- `CliHelp` 与 `CliError` 都走 `Result.Error`，后者通过 `CliErrorKind`
  提供稳定分类。

CLI 不做隐式类型转换。消费者在 `apply` 内显式调用 `Int.parse`、`Path` 构造
或其它业务转换；转换失败自动包装为 `CliError.InvalidValue`。

公开命令行语法固定为一套可测试规则：

- `-x`、`-abc`、`-o value`、`-ovalue`；
- `--flag`、`--option value`、`--option=value`；
- `--` 结束当前 parser 的 option 解析；
- option 可与普通 positional 交错；
- value option 终止短选项簇，簇尾剩余文本是完整 value；
- 单值 option 重复出现采用 last-value-wins；
- `.with_repeatable()` 保留全部 occurrence，顺序不变；
- `.with_trailing()` 的 positional 只接受 `--` 后 token；
- root option 仅在 subspec 名之前有效；
- 不支持长选项缩写、自动 `--no-*`、逗号分隔多值或 response file。

`CliParser.parse(args())` 不打印、不退出。`CliHelp` 由应用输出并返回 0；
parse error 的约定退出码为 2。`grep`、`koral` 与 `koralfmt` 已分别覆盖
复杂短选项、subspec、Reducer、repeatable option/argument、trailing argument
以及自动 help。随后同一迁移面继续覆盖 `cat`、`sha256sum`、`grep-j`、
`koral-migrate` 与 `koral_doc`。

`toolchain/koral` 不再维护 `CliArgs + command string + dispatch`。根 parser
直接返回持有业务 closure 的 `KoralAction`；每个子 spec reducer 产出结构化
command，并在 wrap 时建立 action。`koral --help`、`koral build --help` 和
`koral help` 都从 `CliSpec` 生成，不再维护第二份 help text。

验证包括：

- `std_cli_core_test.koral`：clusters、attached values、repeat、`--`、
  subspec、immutable reducer、trailing、`T = Void` 与错误分类；
- `std_cli_help_error_test.koral`：help 和诊断文本的逐项黄金断言；
- `samples/grep`、`cat`、`sha256sum`、`grep-j` 原有黄金测试；
- `toolchain/koral` 9 个工具链测试；
- `toolchain/koralfmt` 336 个 formatter 测试与 corpus gate。
- `koral-migrate` 构建、`koral_doc --self-test` 与 `--check`。

为支撑该 API，同时补齐了编译器的四个基础能力：

- 泛型 closure 的 `Void` 参数与 `Void` 存储字段在 C lowering 中被 unit-erased；
- lambda body 的构造器约束可反推 method-level generic 参数；
- generic method 的显式 type arguments 保留 named-argument metadata；
- 显式 rename import 只使原名 declaration 的 trait method face 可达。

生成 API 页为 [`docs/api/std/modules/cli/index.html`](../api/std/modules/cli/index.html)。

## PR-5：codec 契约与流式 Base64/Hex

### 错误面

五个 codec 共用“detail + byte position”形态：

| 模块 | 错误类型 | position 含义 |
|---|---|---|
| JSON | `JsonError` | 原始输入 UTF-8 byte offset；JSONC 复用同一 offset 域 |
| CSV | `CsvError` | 原始输入 UTF-8 byte offset；截断指 EOF |
| Base64 | `Base64Error` | encoded input UTF-8 byte offset |
| Hex | `HexError` | encoded input UTF-8 byte offset |
| URL | `UrlError` | component/query 原始 UTF-8 byte offset |

错误只包装 codec/domain 语法失败。流式 Base64/Hex 的底层 `Reader`/`Writer`
错误直接保留为原始 `Error`，不会改写成 codec 错误。

### 整块契约

- **JSON**：严格 RFC 8259；top-level parse 必须消费到 EOF；duplicate key 为
  last-value-wins；对象序列化按 key 字典序排序；array 保序；最大递归深度
  256；没有额外 byte/string/number/item 上限。
- **CSV**：输入接受 LF、CRLF 与裸 CR；空行跳过；strict quoting；输出统一
  LF；字段仅在含 comma、quote、CR 或 LF 时加引号；没有 codec-specific
  row/field/byte 上限。
- **Base64**：standard 只接受 canonical padded；URL-safe 接受 canonical
  padded 或 raw-unpadded；两者都拒绝字母表混用、空白、中间 padding 与
  non-zero discarded bits；编码输出 canonical。
- **Hex**：编码固定 lowercase；解码接受大小写、要求偶数长度，不跳过
  whitespace 或 prefix；`dump_hex` 固定 16-byte row / lowercase offset。
- **URL**：percent component 使用 RFC 3986 unreserved + `safe`；query 使用
  form flavor 的 `+` space；`to_url_query` key 排序且 value 保序；没有额外
  component/query 上限。

### 流式 API

PR-5 公开四个 adapter：

```koral
Base64Decoder[R: Reader].new(from: R)
Base64Decoder[R: Reader].new_url(from: R)
Base64Encoder[W: Writer].new(into: W)
Base64Encoder[W: Writer].new_url(into: W, padding: Bool = true)

HexDecoder[R: Reader].new(from: R)
HexEncoder[W: Writer].new(into: W)
```

Decoder 实现 `Reader`，Encoder 实现 `Writer`。短读、短写必须循环处理；
decoder 只保留未完成的 quartet/nibble，encoder 为 Base64 保留最多两字节
原始 tail。Encoder 的 `flush` 不完成尾组；`finish` 发出 padding/tail 后再
flush；`into_inner` 隐式 finish。重复成功 finish 是幂等的，finish 后 write
返回错误。未显式 finish 且仍持有 wrapped writer 的 encoder 在 Drop 时完成；
若此时失败则 panic，避免静默截断。

CSV 的 record reader/writer 不在 PR-5 公开。`CsvReader` / `CsvWriter` 名称
留给独立 API 审核；JSON token/state-machine API 已在 P1 streaming 中按已批准
设计公开，`Url` 也已由 P1 完整 URL 类型实现。
P1 HTTP 类型不占用这些名称。

### 验证

- Base64/Hex stream wrapper 覆盖 0–256 byte deterministic property round-trip、
  arbitrary chunk boundaries、short reads/short writes、padded/raw URL tail、
  malformed EOF、position、flush/finish/idempotence 与 finish 后 write。
- CSV/URL 增加 deterministic randomized round-trip。
- JSON 增加 canonical object-key output 回归。
- 五个 structured error 的 payload accessor 与 source 契约单独钉住。

生成 API 页覆盖 `docs/api/std/modules/{base64,csv,hex,json,url}/index.html`。

## PR-6：P0 文档与验证收口

P0 启动时的 14/17/18 页计数漂移已统一为 `std/koral.toml` 当前的
19 个模块（根模块加 18 个子模块）。`sha256sum` stdin、reactor 与
blocking-network 的过时说明已修正。

验证入口已收敛为：

- `koral_doc --self-test`；
- `koral_doc --check`；
- `scripts/verify.sh` 的 seed / bootstrap / stage2 / differential 全链。

P0 不实现 manifest/prose 自动同步，也不实现新模块自动准入脚本。这两项
需要独立的结构化文档 schema 与模块证据模型，人工审核成本低于首版自动化
误报成本。它们被明确延期，不影响 P0 完成；新模块仍由 API 审核人工检查
API 文档、组合样例和 Windows / Linux / macOS 语义。
