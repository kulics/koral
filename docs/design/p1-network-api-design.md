# P1 应用网络公开 API

> **Status**：Implemented and API-stabilized · 2026-12-13
> **对应规划**：[std-capability-design.md](std-capability-design.md)  
> **范围**：P1-A `url -> tls -> http -> streaming JSON -> log` 的首轮公开面，以及
> P1-B `crypto` / `mime` 的非阻塞扩展边界。

## 摘要

P1 只冻结一条可验收的应用网络纵向链路。API 先保持窄面：

1. URL 是不可变值，Reader/Writer 是网络流边界。
2. TLS 首版只承诺客户端握手和安全默认值，不开放关闭验证的逃生门。
3. HTTP 首版覆盖 HTTP/1.1 client/server、body streaming、连接复用与总 deadline。
4. JSON 增加 token 流，不取代现有 `JsonValue` 整树 API。
5. 日志只接收显式字段，不引入隐式 request/task context。
6. `std/crypto` 与 `std/mime` 不作为 HTTPS JSON 验收的阻塞依赖。

以下为 Koral declaration-style 语法。省略号不表示公开 API；`given` 块内以分号列出签名，
与生成的 `docs/api/std/modules/<module>/` 聚类页面采用相同形式。

## 跨模块公共契约

### Reader / Writer

网络、TLS、HTTP body 与流式 codec 全部组合既有 `std/io.Reader` / `Writer`。实现必须循环处理
短读与短写；结束语义与现有约定一致，`read` 返回 `Ok(0)` 表示 EOF。

### timeout

HTTP client 的 timeout 是从 `send` 开始计算的一个绝对 deadline。DNS、connect、TLS handshake、
写 request、读 response headers 与 body read 共用剩余时间，不能在每阶段重新给满同一个 duration。
单个 socket read/write timeout 仍可作为底层阶段保护。

DNS 需要新增带 deadline 的公开入口：

```koral
public let try_lookup_host(
    host: String,
    port: UInt16,
    timeout: Duration =,
): Result[Option[List[SocketAddr]]];
```

`Ok(None())` 表示 deadline 前未完成。当前底层 `getaddrinfo` 不保证可中止；此 API 首版只保证
调用方停止等待，不承诺取消 resolver 系统调用。

### body ownership

HTTP response body 是推进连接状态的一次性 Reader：

- body 耗尽后，连接可回到 client pool；
- 调用 `close` 但 body 未耗尽时，关闭该连接，不在连接上 drain 未受限数据；
- body `Drop` 等价于 `close`；
- 有界读取统一使用 `Reader.read_all_limited(max_bytes:)`。它在读到
  `max_bytes + 1`（可行时）后返回
  `IoError.limit_exceeded(max_bytes)`，并原样保留 source Reader 的错误；
  helper 不关闭 caller-owned Reader。

## P1-A：必需主干

## `std/url`

保留格式语义，并统一命名为 `encode_percent`、`decode_percent`、
`parse_url_query`、`to_url_query` 与 `UrlError`。
新增不可变 URL 值：

```koral
public type sendable UrlHost {
    Name(value: String),
    Ip(value: IpAddr),
};

public type sendable UrlAuthority;
public type mutable UrlBuilder;
public type sendable Url;

given Url: Parseable {
    public parse(input: String): Result[Url];
};

given UrlAuthority {
    public empty(): UrlAuthority;
    public new(
        host: UrlHost,
        port: Option[UInt16] = .None(),
        username: Option[String] = .None(),
        password: Option[String] = .None(),
    ): Result[UrlAuthority];
    public host(self): Option[UrlHost];
    public port(self): Option[UInt16];
    public username(self): Option[String];
    public password(self): Option[String];
    public userinfo(self): Option[String];
};

given UrlBuilder {
    public new(): UrlBuilder;
    public from_url(url: Url): UrlBuilder;
    public with_scheme(self, scheme: String): UrlBuilder;
    public clear_scheme(self): UrlBuilder;
    public with_authority(self, authority: UrlAuthority): UrlBuilder;
    public clear_authority(self): UrlBuilder;
    public with_path(self, path: String): UrlBuilder;
    public with_query(self, query: String): UrlBuilder;
    public clear_query(self): UrlBuilder;
    public with_fragment(self, fragment: String): UrlBuilder;
    public clear_fragment(self): UrlBuilder;
    public build(self): Result[Url];
};

given Url {
    public resolve(self, reference: String): Result[Url];
    public scheme(self): Option[String];
    public userinfo(self): Option[String];
    public username(self): Option[String];
    public password(self): Option[String];
    public authority(self): Option[UrlAuthority];
    public host(self): Option[UrlHost];
    public port(self): Option[UInt16];
    public port_or_known_default(self): Option[UInt16];
    public path(self): String;
    public decoded_path(self): Result[String];
    public query(self): Option[String];
    public fragment(self): Option[String];
    public decoded_fragment(self): Result[Option[String]];
    public request_target(self): String;
    public origin(self): Option[Url];
    public is_absolute(self): Bool;
};

given Url: ToString {
    public to_string(self): String;
};

given Url: Eq {
    public equals(self, other: Url): Bool;
};
```

首版不做 IDNA 或自动 canonicalization。`path`、`query`、`fragment` 的 accessor
返回 URL 文本中已经转义的 bytes 对应 String；percent decode 由现有显式 helper 完成。

`userinfo` 保留 serialized raw component；`username` / `password` 返回 decoded
text。两者按第一个 raw `:` 分割，username/password 内的 `:` 必须各自
percent-encode。`+` 不作为空格。

`UrlBuilder` 是 URL construction 的唯一公开 builder；它不改写 encoded
component。`with_query("")` / `clear_query()` 以及 `with_fragment("")` /
`clear_fragment()` 必须保持不同。`UrlAuthority.empty()` 可构造显式空
authority，`None()` authority 则表示没有 `//`。

`origin` 在缺少 scheme/host 时返回 `None()`。`port_or_known_default` 只识别已冻结的已知 scheme 默认端口，
未知 scheme 返回 `None()`。

## `std/tls`

```koral
public type sendable TlsCertificate;

given TlsCertificate {
    public from_pem(bytes: []UInt8): Result[TlsCertificate];
    public from_pem_all(bytes: []UInt8): Result[FrozenList[TlsCertificate]];
    public from_der(bytes: []UInt8): Result[TlsCertificate];
    public der(self): FrozenList[UInt8];
};

public type sendable TlsPrivateKey;

given TlsPrivateKey {
    public from_pem(
        bytes: []UInt8,
        password: Option[String] = .None(),
    ): Result[TlsPrivateKey];
    public from_der(bytes: []UInt8): Result[TlsPrivateKey];
};

public type sendable TlsErrorKind {
    Handshake(),
    Certificate(),
    HostMismatch(),
    Protocol(),
    Io(),
    TimedOut(),
    Unsupported(),
    Other(),
};

public type sendable TlsError;

given TlsError {
    public kind(self): TlsErrorKind;
    public operation(self): String;
    public detail(self): String;
};

given TlsError: Error {
    public message(self): String;
    public source(self): Option[Error];
};

public type sendable TlsClientConfig;

given TlsClientConfig {
    public new(): TlsClientConfig;
    public with_root(self, certificate: TlsCertificate): TlsClientConfig;
    public with_alpn(self, protocols: []String): TlsClientConfig;
};

public type sendable TlsConnector;

given TlsConnector {
    public new(): TlsConnector;
    public from_config(config: TlsClientConfig): TlsConnector;

    public connect[T: Reader and Writer](
        self,
        transport: T,
        server_name: String,
        timeout: Duration =,
    ): Result[TlsConnection[T]];
};

public type mutable TlsConnection[T: Reader and Writer];

given[T: Reader and Writer] TlsConnection[T]: Reader {
    public read(self, into: []mutable UInt8 =): Result[Int];
};

given[T: Reader and Writer] TlsConnection[T]: Writer {
    public write(self, from: []UInt8 =): Result[Int];
    public flush(self): Result[Void];
};

given[T: Reader and Writer] TlsConnection[T] {
    public close(self, timeout: Duration =): Result[Void];
    public alpn_protocol(self): Option[String];
    public peer_certificates(self): FrozenList[TlsCertificate];
    public into_inner(self, timeout: Duration =): Result[T];
};
```

`TlsClientConfig.new()` 使用系统信任根并默认启用证书链、host name、有效期与签名算法验证。
`TlsConnector.new()` 使用默认 policy；`from_config` 明确使用 immutable policy。
ALPN 选择结果与 peer chain 在握手完成时缓存；backend metadata failure 因此先作为握手错误返回，
accessor 不会隐藏错误。`peer_certificates()` 按 leaf（peer）到 root（trust anchor）方向排序。
`close` / `into_inner` 在 deadline 内尝试 graceful TLS `close_notify`；
`Drop` 只释放 native state，不执行 I/O，也不暴露强制移交 API。
首版不公开关闭验证、InsecureSkipVerify 或 backend trait。backend 可替换性只作为内部 C shim
与 manifest `c_sources` / `links` 边界，不进入 Koral 公开 API。

TLS server、客户端证书、私钥文件与会话复用不属于 P1-A。

## `std/http`

### 基础类型

```koral
public type sendable HttpMethod {
    Get(),
    Head(),
    Post(),
    Put(),
    Delete(),
    Connect(),
    Options(),
    Trace(),
    Patch(),
    Extension(value: String),
};

given HttpMethod: Parseable {
    public parse(text: String): Result[HttpMethod];
};

given HttpMethod: ToString {
    public to_string(self): String;
};

public type sendable HttpStatus;

given HttpStatus {
    public new(code: UInt16): Result[HttpStatus];
    public code(self): UInt16;
    public reason(self): String;
    public is_informational(self): Bool;
    public is_success(self): Bool;
    public is_redirect(self): Bool;
    public is_client_error(self): Bool;
    public is_server_error(self): Bool;
};

public type mutable HttpHeaders;

given HttpHeaders {
    public new(): HttpHeaders;
    public get(self, name: String): Option[String];
    public get_all(self, name: String): List[String];
    public contains(self, name: String): Bool;
    public set(self, name: String, value: String): Result[Void];
    public append(self, name: String, value: String): Result[Void];
    public remove(self, name: String): Void;
    public pairs(self): List[Pair[String, String]];
};
```

header name 只接受 HTTP token；value 拒绝 CR/LF。`get` 返回大小写不敏感匹配的第一个
field；`get_all` 保留原始出现顺序和所有 field。`pairs` 保留输入顺序。不存在
公开 `get_combined`；调用方需要组合语义时自行遍历 `get_all`。

### Body

```koral
public type mutable HttpBody;

given HttpBody {
    public from_bytes(bytes: []UInt8): HttpBody;
    public from_string(text: String): HttpBody;

    public from_reader[R: Reader](
        reader: R,
        content_length: Option[Int] = .None(),
    ): HttpBody;

    public content_length(self): Option[Int];
    public close(self): Result[Void];
};

given HttpBody: Reader {
    public read(self, into: []mutable UInt8 =): Result[Int];
};

given HttpBody: Drop {};
```

`content_length` 必须与 framing 判断一致；请求端 `None()` 使用 chunked transfer，响应端由
`Content-Length` / chunked / EOF 由 parser 决定。
`from_bytes` 在构造时复制借用 slice，所以返回的 body 独立拥有 bytes。
通用和限额读取只通过 `std/io.Reader` 完成；`HttpBody` 不重复公开 `read_all`。

### Request / response / error

```koral
public type mutable HttpRequest;

given HttpRequest {
    public new(method: HttpMethod, url: Url): HttpRequest;
    public method(self): HttpMethod;
    public url(self): Url;
    public headers(self): HttpHeaders;
    public body(self): Option[HttpBody];
    public set_header(self, name: String, value: String): Result[Void];
    public with_body(self, body: HttpBody): HttpRequest;
};

public type mutable HttpResponse;

given HttpResponse {
    public new(status: HttpStatus): HttpResponse;
    public status(self): HttpStatus;
    public headers(self): HttpHeaders;
    public body(self): HttpBody;
    public set_header(self, name: String, value: String): Result[Void];
    public with_body(self, body: HttpBody): HttpResponse;
    public error(status: HttpStatus, text: String): HttpResponse;
    public not_found(detail: String = "Not Found"): HttpResponse;
    public redirect(location: String, status: HttpStatus): Result[HttpResponse];
};

public type sendable HttpErrorKind {
    Dns(),
    Connect(),
    Tls(),
    Timeout(),
    Protocol(),
    HeaderLimit(),
    BodyLimit(),
    ConnectionClosed(),
    ServerClosed(),
    Other(),
};

public type sendable HttpError;

given HttpError {
    public kind(self): HttpErrorKind;
    public operation(self): String;
    public detail(self): String;
};

given HttpError: Error {
    public message(self): String;
    public source(self): Option[Error];
};
```

Request builder 方法返回同一个 shared handle。body 只允许设置一次；重复设置返回 `Error`，
而不是静默丢弃旧 Reader。

### Client

```koral
public type sendable HttpClientConfig;

given HttpClientConfig {
    public new(): HttpClientConfig;
    public with_connect_timeout(self, timeout: Duration): HttpClientConfig;
    public with_request_timeout(self, timeout: Duration): HttpClientConfig;
    public with_max_idle_connections_per_host(self, count: Int): HttpClientConfig;
    public with_max_response_header_bytes(self, bytes: Int): HttpClientConfig;
    public with_max_response_headers(self, count: Int): HttpClientConfig;
    public with_tls_config(self, config: TlsClientConfig): HttpClientConfig;
};

public type mutable HttpClient;

given HttpClient {
    public new(): HttpClient;
    public from_config(config: HttpClientConfig): HttpClient;
    public send(self, request: HttpRequest): Result[HttpResponse];
    public send_with_timeout(self, request: HttpRequest, timeout: Duration =): Result[HttpResponse];
    public get(self, url: Url): Result[HttpResponse];
    public get_with_timeout(self, url: Url, timeout: Duration =): Result[HttpResponse];
    public head(self, url: Url): Result[HttpResponse];
    public head_with_timeout(self, url: Url, timeout: Duration =): Result[HttpResponse];
    public post(self, url: Url, content_type: String, body: HttpBody): Result[HttpResponse];
    public post_with_timeout(
        self,
        url: Url,
        content_type: String,
        body: HttpBody,
        timeout: Duration =,
    ): Result[HttpResponse];
    public close_idle(self): Void;
};
```

`send` 使用 client config 的 request timeout；显式 timeout 使用独立
`send_with_timeout`，不会用 `Option[Duration]` 复用默认值与覆盖值。
client 必须支持 `http` / `https`，HTTPS 走既有 `TlsConnection`。不自动 redirect，
不内建 proxy、cookie jar、compression 或 content negotiation。POST 不做 MIME
推断，调用方必须显式提供 `content_type`。

### Server

```koral
public type mutable HttpServerRequest;

given HttpServerRequest {
    public peer_addr(self): SocketAddr;
    public request_id(self): UInt64;
    public request(self): HttpRequest;
};

public type sendable HttpServerConfig;

given HttpServerConfig {
    public new(): HttpServerConfig;
    public with_max_request_headers(self, count: Int): HttpServerConfig;
    public with_max_request_header_bytes(self, bytes: Int): HttpServerConfig;
    public with_request_io_timeout(self, timeout: Duration): HttpServerConfig;
    public with_keepalive_timeout(self, timeout: Duration): HttpServerConfig;
    public with_max_request_body_bytes(self, bytes: Int): HttpServerConfig;
    public with_worker_threads(self, count: Int): HttpServerConfig;
    public with_max_connections(self, count: Int): HttpServerConfig;
    public with_task_queue_capacity(self, capacity: Int): HttpServerConfig;
    public with_listen_backlog(self, backlog: Int): HttpServerConfig;
    public with_shutdown_timeout(self, timeout: Duration): HttpServerConfig;
    public shutdown_timeout(self): Duration;
};

public type mutable HttpServer;

given HttpServer {
    public bind[T: ToSocketAddr](addr: T): Result[HttpServer];

    public bind_with_config[T: ToSocketAddr](
        addr: T,
        config: HttpServerConfig,
    ): Result[HttpServer];

    public local_addr(self): Result[SocketAddr];

    public serve(
        self,
        handler: sendable (HttpServerRequest) -> Result[HttpResponse],
    ): Result[Void];

    public shutdown(self): Result[Void];
    public shutdown_with_timeout(self, timeout: Duration): Result[Void];
};

public type mutable HttpRouter;

given HttpRouter {
    public new(): HttpRouter;
    public route(
        self,
        method: HttpMethod,
        pattern: String,
        handler: sendable (HttpServerRequest) -> Result[HttpResponse],
    ): Result[Void];
    public route_any(
        self,
        pattern: String,
        handler: sendable (HttpServerRequest) -> Result[HttpResponse],
    ): Result[Void];
    public handler(self): sendable (HttpServerRequest) -> Result[HttpResponse];
};
```

首版 `serve` 自己建立并发连接处理；请求 handler 可在 socket 对应线程组中运行。TLS server
不在 P1-A。HTTP/1.1 parser 必须支持 `Content-Length`、chunked、keep-alive 与 `Connection: close`。
`HttpRouter` 独立于 transport，只提供 exact literal path + exact `HttpMethod` 路由。
未匹配返回 404；同路径存在其他 method 时返回带 `Allow` 的 405。暂不支持 wildcard、
regex 或 path parameter。`handler()` 捕获 immutable route snapshot，避免 route mutation
与并发 handler race。language 已允许 sendable function type，因此公开 handler signature
直接使用该函数类型，不新增仅包装函数的 nominal type。
当前 transport 和 framing 仍固定为 HTTP/1.1；未来 HTTP/2 应扩展现有
`std/http` module，而不是拆成新的 package/API root。

## `std/json` 流式 API

```koral
public type sendable JsonToken {
    Null(),
    Bool(value: Bool),
    Number(value: JsonNumber),
    String(value: String),
    ArrayStart(),
    ArrayEnd(),
    ObjectStart(),
    Field(value: String),
    ObjectEnd(),
};

public type sendable JsonDecodeOptions;

given JsonDecodeOptions {
    public new(): JsonDecodeOptions;
    public with_max_depth(self, depth: Int): JsonDecodeOptions;
    public with_max_bytes(self, bytes: Int): JsonDecodeOptions;
    public with_max_string_bytes(self, bytes: Int): JsonDecodeOptions;
};

public type mutable JsonDecoder[R: Reader];

given[R: Reader] JsonDecoder[R] {
    public new(from: R): JsonDecoder[R];
    public with_options(
        from: R,
        options: JsonDecodeOptions,
    ): JsonDecoder[R];

    public next_token(self): Result[Option[JsonToken]];
    public decode_value(self): Result[JsonValue];
    public position(self): Int;
    public finish(self): Result[Void];
    public into_inner(self): Result[R];
};

public type mutable JsonEncoder[W: Writer];

given[W: Writer] JsonEncoder[W] {
    public new(into: W): JsonEncoder[W];
    public write_token(self, token: JsonToken): Result[Void];
    public encode_value(self, value: JsonValue): Result[Void];
    public finish(self): Result[Void];
    public into_inner(self): Result[W];
};
```

decoder/encoder 严格校验容器状态；错误使用 opaque `JsonError`，由 `detail()` /
`position()` 访问。`decode_value` 只构造当前一个值，不能绕过 depth / byte
limit。encoder 的 `finish` 执行结构完整性检查并 flush，
底层 Writer 错误原样返回。decoder `into_inner` 必须先成功 `finish`，并确认 buffer
中不存在未消费的 read-ahead 后才移交 Reader；尾随非 whitespace 不会被静默丢弃。

JSON number domain 为语法合法且结果可表示的有限数字：`Int.min..UInt.max` 的整数 token
保留精确表示；其他整数 token、fraction/exponent token 通过 `Float64` 按 binary64
correct rounding 转换，有限值范围为 ±1.7976931348623157e308，最小非零幅度为
4.9406564584124654e-324。conversion overflow 为 ±Inf 时返回 token 起点的
`JsonError`；underflow 可舍入到 0（负值可保留 `-0.0`）。`JsonNumber.from_float`
只接受有限 `Float64`，NaN 与 ±Inf 返回 `JsonError`。浮点序列化使用能 round-trip
回相同 binary64 bits 的最短 decimal。

## `std/log`

```koral
public type sendable LogLevel {
    Trace(),
    Debug(),
    Info(),
    Warn(),
    Error(),
};

public type sendable LogValue {
    String(value: String),
    Int(value: Int64),
    UInt(value: UInt64),
    Float(value: Float64),
    Bool(value: Bool),
    Null(),
};

public type sendable LogRecord(
    public level: LogLevel,
    public event: String,
    public fields: FrozenDict[String, LogValue],
    public timestamp: DateTime,
);

public trait sendable LogSink {
    write_record(self, record: LogRecord): Result[Void];
};

public type unsafe sendable mutable Logger;

given Logger {
    public new(sink: LogSink, level: LogLevel = .Info()): Logger;
    public is_enabled(self, level: LogLevel): Bool;
    public log(
        self,
        level: LogLevel,
        event: String,
        fields: Dict[String, LogValue],
    ): Result[Void];
};

public type unsafe sendable mutable JsonLineLogSink[W: Writer];

given[W: Writer and sendable] JsonLineLogSink[W]: LogSink {
    public write_record(self, record: LogRecord): Result[Void];
};

given[W: Writer] JsonLineLogSink[W] {
    public new(into: W): JsonLineLogSink[W];
};

public type unsafe sendable mutable StderrLogSink;

given StderrLogSink: LogSink {
    public write_record(self, record: LogRecord): Result[Void];
};

given StderrLogSink {
    public new(): StderrLogSink;
};
```

`Logger` 保持非泛型，构造参数持有 sendable `LogSink` trait object；`JsonLineLogSink`
要求 writer 本身也 sendable，constructor 与 `LogSink` conformance 保持同一约束。
`Logger.is_enabled` 使用固定最低
level；`log` 在生成 timestamp、冻结 `fields` 或调用 sink/serialization 之前应用同一
filter。

P1 logging wire format 在此冻结：`Logger.log` 生成的 record timestamp 使用
`DateTime.now_utc()`；sink 只编码 record 中已提供的 timestamp，不修改或重新生成它。JSON object
顶层顺序固定为 `event`、`fields`、`level`、`timestamp`；field key 按 String bytewise
顺序排序；非有限 `Float64`（NaN、±Infinity）编码为 JSON `null`；每条 JSONL record
由且仅由一个 LF byte 结束。

首版不提供 global logger、TaskLocal logger、async sink/queue、text sink、scope、
采样、动态 filter 或 trace/metrics 集成。请求 context 由服务端 handler 显式转成
`fields`。

## P1-B：非阻塞扩展

### `std/crypto`

```koral
public trait Digester {
    new(): Self;
    algorithm(self): String;
    block_size(self): Int;
    output_size(self): Int;
    update(self, bytes: []UInt8): Void;
    finish_into(self, into: []mutable UInt8): Result[Void];
};

public type sendable Digest;

given Digester {
    public finish(self): Digest;
    public digest(bytes: []UInt8): Digest;
    public digest_from_reader[R: Reader](from: R): Result[Digest];
    public hmac(key: []UInt8, message: []UInt8 =): Digest;
}

given Digest {
    public bytes(self): FrozenList[UInt8];
    public size(self): Int;
    public to_hex(self): String;
}

given Digest: Eq {
    equals(self, other: Digest): Bool;
}

public type mutable Sha256;

given Sha256: Digester;
```

`SecureRandomSource.new()` 已提供安全随机源，因此本模块不重复声明随机 API。SHA-256/HMAC
实现必须接入经过审查的后端；`samples/sha256sum` 可验证向量，但不能把样例实现直接当作
长期密码学实现。Digest 的 `==`/`!=` 由 `Eq` 统一提供，内部使用 constant-time
byte comparison；底层 byte-slice helper 不作为独立公开 API。

### `std/mime`

```koral
public type sendable MediaType;

given MediaType: Parseable {
    public parse(text: String): Result[MediaType];
};

given MediaType {
    public type_name(self): String;
    public subtype(self): String;
    public parameter(self, name: String): Option[String];
};

given MediaType: ToString {
    public to_string(self): String;
};

public type sendable ContentDisposition;
public type sendable Cookie;
public type sendable SetCookie;

given ContentDisposition: Parseable {
    public parse(text: String): Result[ContentDisposition];
};

given Cookie: Parseable {
    public parse(text: String): Result[Cookie];
};

given SetCookie: Parseable {
    public parse(text: String): Result[SetCookie];
};

public type mutable MultipartPart;

given MultipartPart: Reader {
    public read(self, into: []mutable UInt8 =): Result[Int];
};

given MultipartPart {
    public headers(self): HttpHeaders;
    public name(self): Option[String];
    public file_name(self): Option[String];
    public close(self): Result[Void];
};

public type mutable MultipartReader[R: Reader];

given[R: Reader] MultipartReader[R] {
    public new(from: R, boundary: String): Result[MultipartReader[R]];
    public next_part(self): Result[Option[MultipartPart]];
};

public type mutable MultipartWriter[W: Writer];

given[W: Writer] MultipartWriter[W] {
    public new(into: W, boundary: String): Result[MultipartWriter[W]];
    public write_part(
        self,
        headers: HttpHeaders,
        body: HttpBody,
    ): Result[Void];
    public finish(self): Result[Void];
};
```

`MultipartPart` 必须流式读取；P1 不提供把整个 multipart body 读入 `Dict` 的便利函数。
四个 MIME 值类型实现 `std/text.Parseable` 并复用现有 `parse` method。
multipart boundary 在构造时验证；`MultipartReader` 与 `MultipartWriter` 的非法 boundary
都返回 position 0 的 `MimeError`。multipart 自身的 syntax、framing、header 与 delimiter
failure 统一返回 opaque `MimeError`（由 `detail()` / `position()` 访问），其中
reader position 是已累计消费的原始输入 byte 数；wrapped Reader/Writer 的
error 保持原类型、message 与 source。

## 实施顺序与退出条件

1. `std/url`：RFC 3986 parse/resolve/IPv6/zone 黄金向量和随机 round-trip。
2. TLS backend spike：三平台链接、系统根、host 验证与错误映射完成后冻结 shim。
3. `std/tls`：真实服务器握手、证书错误、ALPN、短读/短写和 timeout。
4. `std/http` client：HTTP/1.1 framing、pool、总 deadline、未耗尽 body 关闭连接。
5. `std/json` streaming：分块边界、状态错误、max depth/byte/string limit。
6. HTTPS JSON 纵向样例：全部只依赖 std。
7. `std/http` server：并发连接、keep-alive、shutdown、协议测试。
8. `std/log`：handler 显式字段和 JSON Lines sink。
9. `std/mime` / `std/crypto`：只在存在两个消费者或主链需用时进入实施。

每一步已经单独审查公开 API diff，各模块已达到对应 P1 验收范围。P1 的完成门槛是
“只靠 std 发起带 timeout 的 HTTPS JSON 请求，并提供带结构化日志的并发 HTTP 服务”；
该链路已经由 API、组合样例与测试收口。P1 后续功能的当前处置统一记录在
[`std-capability-design.md`](std-capability-design.md) 的“P1 收口与后续处置”。
