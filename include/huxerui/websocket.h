#pragma once

/// @file
/// @brief Cross-platform C++20 WebSocket client library for HuxerUI.
///
/// Link HuxerUI::WebSocket and register websocket::Install in AppOptions::application_hooks to obtain the shared
/// WebSocketClient service through UseService<WebSocketClient>(). Convenience free functions ConnectAsync() and
/// CreateSession() are also available on the application thread.
///
/// All Tasks are lazy, single-consumer, and resume on the calling application thread so continuations may update
/// State directly. Canceling a pending Task suppresses result delivery according to HuxerUI's Task contract.
///
/// Platform backends:
/// - Windows: WinHTTP WebSocket API
/// - macOS: NSURLSessionWebSocketTask (Foundation)
/// - iOS: NSURLSessionWebSocketTask (Foundation)
/// - Linux: POSIX sockets + Mbed TLS + RFC 6455 client engine
/// - Android: POSIX sockets + Mbed TLS + RFC 6455 client engine with Android X509TrustManagerExtensions
/// - Web: Browser native WebSocket API

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/data.h>
#include <huxerui/http.h>
#include <huxerui/task.h>

namespace huxerui::websocket {

class WebSocketClient;

namespace detail {
class ClientState;
class ConnectionState;
class ReconnectingSessionState;
std::shared_ptr<WebSocketClient> GetOrCreateDefaultClient();
} // namespace detail

/// @brief Platform and build availability for one WebSocket capability.
enum class CapabilityStatus {
  Unsupported, ///< Not available on this platform or build.
  Available,   ///< Implemented and available for use.
};

/// @brief Static capabilities reported by the current build and platform.
struct Capabilities {
  /// Basic ws:// and wss:// client connections.
  CapabilityStatus client = CapabilityStatus::Unsupported;
  /// Custom HTTP request headers on the WebSocket opening handshake (Unsupported on Web).
  CapabilityStatus custom_headers = CapabilityStatus::Unsupported;
  /// Explicit Direct or Custom proxy configuration (Unsupported on Web).
  CapabilityStatus custom_proxy = CapabilityStatus::Unsupported;
  /// Manual RFC 6455 PingAsync() control frames with RTT measurement (Unsupported on Web and WinHTTP).
  CapabilityStatus protocol_ping = CapabilityStatus::Unsupported;
  /// Periodic RFC 6455 protocol-level keepalive pings configured via ProtocolHeartbeat (Unsupported on Web).
  CapabilityStatus protocol_heartbeat = CapabilityStatus::Unsupported;
  /// Access to HTTP 101 handshake response headers in HandshakeInfo (Unsupported on Web).
  CapabilityStatus response_headers = CapabilityStatus::Unsupported;
  /// Access to HTTP failure status codes (such as 401/403) in HandshakeFailed errors (Unsupported on Web).
  CapabilityStatus http_failure_status = CapabilityStatus::Unsupported;
  /// RFC 7692 permessage-deflate negotiation.
  CapabilityStatus permessage_deflate = CapabilityStatus::Unsupported;

  bool operator==(const Capabilities&) const = default;
};

/// @brief Queries static WebSocket capabilities for the current platform without opening any network connection.
Capabilities GetCapabilities() noexcept;

/// @brief Standard RFC 6455 WebSocket close status codes.
namespace CloseCode {
inline constexpr std::uint16_t Normal = 1000;
inline constexpr std::uint16_t GoingAway = 1001;
inline constexpr std::uint16_t ProtocolError = 1002;
inline constexpr std::uint16_t UnsupportedData = 1003;
inline constexpr std::uint16_t NoStatusReceived = 1005;
inline constexpr std::uint16_t AbnormalClosure = 1006;
inline constexpr std::uint16_t InvalidPayload = 1007;
inline constexpr std::uint16_t PolicyViolation = 1008;
inline constexpr std::uint16_t MessageTooBig = 1009;
inline constexpr std::uint16_t MandatoryExtension = 1010;
inline constexpr std::uint16_t InternalError = 1011;
} // namespace CloseCode

/// @brief Portable failure categories for WebSocket operations.
enum class WebSocketErrorCode {
  InvalidArgument,      ///< Invalid URL, header, subprotocol, limit, timeout, or close code.
  Unsupported,          ///< Requested capability or option is not supported on this platform.
  ResolveFailed,        ///< Hostname resolution failed.
  ConnectionFailed,     ///< Underlying transport connection failed before WebSocket upgrade.
  TlsFailed,            ///< TLS handshake or certificate trust verification failed.
  HandshakeFailed,      ///< HTTP Upgrade was rejected (non-101 status or invalid upgrade response).
  ProtocolError,        ///< RFC 6455 framing violation, invalid UTF-8 text payload, or protocol mismatch.
  MessageTooLarge,      ///< Incoming message exceeded Limits::max_message_bytes.
  Timeout,              ///< Connect handshake, ping/pong heartbeat, or close handshake timed out.
  Closed,               ///< Connection or session is already closed.
  Busy,                 ///< Overlapping operation in a slot that allows only one waiter (such as ReceiveAsync).
  BackpressureExceeded, ///< Bounded send queue is full (TrySend) or receive buffer limit was exceeded.
  Io,                   ///< Unclassified underlying transport I/O failure.
};

/// @brief Structured operational failure with portable error code and optional diagnostics.
struct WebSocketError {
  /// Stable category for application decisions.
  WebSocketErrorCode code = WebSocketErrorCode::Io;
  /// Native platform/system/TLS diagnostic code when available, or zero.
  int diagnostic_code = 0;
  /// HTTP response status code when HandshakeFailed occurred on a native backend (e.g., 401, 403, 503).
  std::optional<int> http_status{};
  /// RFC 6455 close code when the failure is associated with a close frame.
  std::optional<std::uint16_t> close_code{};
  /// Human-readable English diagnostic intended for logging and debugging.
  std::string message;

  bool operator==(const WebSocketError&) const = default;
};

/// @brief Owned operation result yielding a value or WebSocketError.
template <class T> using WebSocketResult = Result<T, WebSocketError>;

/// @brief Bounded buffering and message size limits for backpressure and memory safety.
struct Limits {
  /// Maximum assembled message size in bytes (default 16 MiB). Exceeding this fails with MessageTooLarge.
  std::size_t max_message_bytes = 16 * 1024 * 1024;
  /// High-water mark in bytes for queued unread incoming messages. Native backends pause socket reads once reached.
  std::size_t receive_queue_bytes = 4 * 1024 * 1024;
  /// Maximum count of queued unread incoming messages before pausing reads (or closing on Web).
  std::size_t receive_queue_messages = 256;
  /// High-water mark in bytes for outbound queued messages. SendAsync suspends while at or above this limit.
  std::size_t send_queue_bytes = 4 * 1024 * 1024;

  bool operator==(const Limits&) const = default;
};

/// @brief Protocol-level RFC 6455 Ping/Pong keepalive configuration.
///
/// Unsupported on Web because browsers do not expose RFC 6455 Ping/Pong frames; use ApplicationHeartbeat on
/// ReconnectingWebSocket for cross-platform (including Web) liveness detection.
struct ProtocolHeartbeat {
  /// Periodic ping interval. std::nullopt disables protocol-level keepalive pings.
  std::optional<std::chrono::milliseconds> interval{};
  /// Maximum time to wait for a Pong response after sending a Ping (ignored when interval is unset).
  std::chrono::milliseconds pong_timeout = std::chrono::seconds(10);

  bool operator==(const ProtocolHeartbeat&) const = default;
};

/// @brief Complete configuration for establishing a WebSocket connection.
struct ConnectOptions {
  /// Absolute ws:// or wss:// URL without fragments.
  std::string url;
  /// Additional HTTP headers sent during the opening handshake. Nonempty headers fail with Unsupported on Web.
  std::vector<HttpHeader> headers{};
  /// Ordered candidate subprotocol tokens for Sec-WebSocket-Protocol negotiation (supported on all 6 platforms).
  std::vector<std::string> subprotocols{};
  /// Maximum time allowed for TCP, TLS, and HTTP 101 upgrade. std::nullopt disables the library timeout.
  std::optional<std::chrono::milliseconds> connect_timeout = std::chrono::seconds(15);
  /// Proxy routing policy. Defaults to System. Direct and Custom fail with Unsupported on Web.
  HttpProxy proxy{};
  /// Message size and send/receive backpressure bounds.
  Limits limits{};
  /// Optional RFC 6455 protocol-level keepalive settings. Nonempty interval fails with Unsupported on Web.
  ProtocolHeartbeat heartbeat{};
};

/// @brief Metadata negotiated during a successful HTTP 101 WebSocket handshake.
struct HandshakeInfo {
  /// Connected WebSocket URL.
  std::string url;
  /// Subprotocol selected by the server, or empty if none was negotiated.
  std::string subprotocol;
  /// Opening handshake response headers when exposed by the platform backend (empty on Web).
  std::vector<HttpHeader> headers{};

  bool operator==(const HandshakeInfo&) const = default;
};

/// @brief Final close handshake metadata for a WebSocket connection.
struct CloseInfo {
  /// RFC 6455 status code (e.g., 1000 for normal closure, 1005 if omitted, 1006 on abnormal drop).
  std::uint16_t code = CloseCode::Normal;
  /// Optional UTF-8 close reason phrase (at most 123 UTF-8 bytes per RFC 6455).
  std::string reason;
  /// True when the RFC 6455 close handshake completed cleanly.
  bool was_clean = false;

  bool operator==(const CloseInfo&) const = default;
};

/// @brief Payload kind of a WebSocket data message.
enum class MessageKind {
  Text,   ///< UTF-8 text message (RFC 6455 opcode 0x1).
  Binary, ///< Opaque binary message (RFC 6455 opcode 0x2).
};

/// @brief An owned WebSocket text or binary data message.
class Message final {
public:
  Message() : payload_(std::string{}) {}

  static Message Text(std::string utf8);
  static Message Binary(Bytes data);

  MessageKind Kind() const noexcept;
  bool IsText() const noexcept;
  bool IsBinary() const noexcept;
  std::size_t Size() const noexcept;
  bool Empty() const noexcept;

  /// Borrows the UTF-8 string view. Throws std::logic_error if Kind() != MessageKind::Text.
  std::string_view TextView() const;
  /// Borrows the binary byte span. Throws std::logic_error if Kind() != MessageKind::Binary.
  std::span<const std::byte> BinaryView() const;

  /// Moves out the UTF-8 string. Throws std::logic_error if Kind() != MessageKind::Text.
  std::string TakeText() &&;
  /// Moves out the binary bytes. Throws std::logic_error if Kind() != MessageKind::Binary.
  Bytes TakeBinary() &&;

  bool operator==(const Message&) const = default;

private:
  explicit Message(std::string text) : payload_(std::move(text)) {}
  explicit Message(Bytes binary) : payload_(std::move(binary)) {}

  std::variant<std::string, Bytes> payload_;
};

/// @brief Next event yielded by WebSocket::ReceiveAsync(): either a data Message or orderly CloseInfo.
using ReceiveEvent = std::variant<Message, CloseInfo>;

/// @brief Exclusive, move-only ownership of a single RFC 6455 WebSocket connection.
///
/// Full-duplex concurrency rules:
/// - At most one ReceiveAsync() may be pending at a time; overlapping calls fail with Busy.
/// - SendAsync() may overlap with ReceiveAsync(). Multiple queued sends preserve FIFO order and apply
///   asynchronous backpressure when PendingSendBytes() reaches Limits::send_queue_bytes.
/// - Destroying a live WebSocket initiates nonblocking abort and resource cleanup without blocking the UI thread.
class WebSocket final {
public:
  WebSocket() noexcept = default;
  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;
  WebSocket(WebSocket&& other) noexcept;
  WebSocket& operator=(WebSocket&& other) noexcept;
  ~WebSocket();

  /// Returns negotiated opening handshake metadata (empty for a moved-from or default-constructed instance).
  const HandshakeInfo& Handshake() const noexcept;

  /// Reports whether the connection is currently open for sending data messages.
  bool IsOpen() const noexcept;

  /// Returns the current number of outbound message bytes buffered locally or in the platform send queue.
  std::size_t PendingSendBytes() const noexcept;

  /// Receives the next complete UTF-8 text message, binary message, or peer CloseInfo.
  /// Incoming messages are buffered up to Limits::receive_queue_bytes / receive_queue_messages; native backends
  /// pause reading from the transport when full to apply TCP backpressure.
  Task<WebSocketResult<ReceiveEvent>> ReceiveAsync() const;

  /// Sends a complete message with asynchronous backpressure.
  /// Outbound text payloads are validated as UTF-8. Suspends if the send queue is at or above send_queue_bytes.
  Task<WebSocketResult<void>> SendAsync(Message message) const;

  /// Convenience wrapper sending a UTF-8 text message.
  Task<WebSocketResult<void>> SendTextAsync(std::string text) const;

  /// Convenience wrapper sending a binary message.
  Task<WebSocketResult<void>> SendBinaryAsync(Bytes data) const;

  /// Nonblocking send attempt. Returns BackpressureExceeded immediately if the outbound queue is full.
  WebSocketResult<void> TrySend(Message message) const;

  /// Sends an RFC 6455 Ping frame (at most 125 bytes) and awaits the matching Pong, returning round-trip latency.
  /// Returns Unsupported on backends that do not expose manual Ping frames (such as Web and WinHTTP).
  Task<WebSocketResult<std::chrono::milliseconds>> PingAsync(
      Bytes payload = {},
      std::chrono::milliseconds timeout = std::chrono::seconds(10)) const;

  /// Initiates an RFC 6455 close handshake and awaits completion or timeout. Idempotent after close begins.
  Task<WebSocketResult<CloseInfo>> CloseAsync(
      std::uint16_t code = CloseCode::Normal,
      std::string reason = {},
      std::chrono::milliseconds timeout = std::chrono::seconds(5)) const;

  /// Immediately aborts the underlying transport without waiting for a close handshake.
  void Abort() noexcept;

private:
  explicit WebSocket(std::shared_ptr<detail::ConnectionState> state) noexcept;

  std::shared_ptr<detail::ConnectionState> state_;

  friend class detail::ClientState;
  friend class detail::ReconnectingSessionState;
};

/// @brief Exponential backoff with jitter for ReconnectingWebSocket.
struct BackoffPolicy {
  /// Delay before the first reconnect attempt.
  std::chrono::milliseconds initial_delay = std::chrono::milliseconds(500);
  /// Upper bound on backoff delay.
  std::chrono::milliseconds max_delay = std::chrono::seconds(30);
  /// Exponential growth factor (>= 1.0).
  double multiplier = 2.0;
  /// Symmetric random jitter fraction in [0.0, 1.0] (e.g., 0.2 means ±20%).
  double jitter_ratio = 0.2;
  /// Optional cap on consecutive reconnect attempts. std::nullopt retries indefinitely until closed.
  std::optional<std::size_t> max_attempts{};

  bool operator==(const BackoffPolicy&) const = default;
};

/// @brief Cross-platform application-level heartbeat policy (works identically on Web and all native platforms).
struct ApplicationHeartbeat {
  /// Interval between outbound application ping messages while connected.
  std::chrono::milliseconds interval = std::chrono::seconds(25);
  /// Maximum time to wait for a matching pong message after sending a ping before treating the connection as dead.
  std::chrono::milliseconds timeout = std::chrono::seconds(10);
  /// Required factory producing the outbound ping Message (e.g., JSON text or binary sentinel).
  std::function<Message()> make_ping;
  /// Required predicate identifying an inbound pong Message. Matching messages are consumed internally.
  std::function<bool(const Message&)> is_pong;
};

/// @brief Lifecycle state of a ReconnectingWebSocket session.
enum class SessionState {
  Idle,         ///< Created but NextEventAsync() has not yet initiated the first connection.
  Connecting,   ///< Initial connection attempt in progress.
  Connected,    ///< Active WebSocket connection established.
  Reconnecting, ///< Waiting for backoff or establishing a subsequent reconnect attempt.
  Closed,       ///< Permanently closed by the caller or stopped by policy.
};

/// @brief Policy controlling automatic reconnection, dynamic auth refresh, heartbeat, and app lifecycle behavior.
struct ReconnectPolicy {
  /// Exponential backoff parameters between attempts.
  BackoffPolicy backoff{};
  /// Optional application-layer ping/pong liveness probe (supported on all 6 platforms including Web).
  std::optional<ApplicationHeartbeat> app_heartbeat{};
  /// Optional async hook called before every connect/reconnect attempt (attempt is 0-based) to supply fresh
  /// ConnectOptions (e.g., refreshed auth token or updated URL/headers).
  std::function<Task<WebSocketResult<ConnectOptions>>(std::size_t attempt)> prepare_connect{};
  /// Optional predicate deciding whether to reconnect after an error or peer close.
  /// Defaults to reconnecting on transient failures and stopping on CloseCode::Normal (1000) or Unsupported/InvalidArgument.
  std::function<bool(const std::variant<WebSocketError, CloseInfo>&)> should_reconnect{};
  /// When true, pauses reconnect attempts while the HuxerUI application is in Background and resumes on Active.
  bool pause_in_background = true;
};

/// @brief Emitted when ReconnectingWebSocket establishes a connection.
struct ConnectedEvent {
  HandshakeInfo handshake;
  /// Zero-based attempt counter since the session started or last recovered.
  std::size_t attempt = 0;

  bool operator==(const ConnectedEvent&) const = default;
};

/// @brief Emitted when an active connection drops or closes, or when a connect attempt fails permanently.
struct DisconnectedEvent {
  std::variant<WebSocketError, CloseInfo> cause;
  /// True if the session will schedule another reconnect attempt; false if the session is now Closed.
  bool will_reconnect = false;

  bool operator==(const DisconnectedEvent&) const = default;
};

/// @brief Emitted immediately before waiting for the backoff delay prior to a reconnect attempt.
struct ReconnectingEvent {
  /// One-based reconnect attempt number.
  std::size_t next_attempt = 0;
  /// Computed backoff duration (after jitter).
  std::chrono::milliseconds delay{};

  bool operator==(const ReconnectingEvent&) const = default;
};

/// @brief Ordered event stream yielded by ReconnectingWebSocket::NextEventAsync().
using SessionEvent = std::variant<ConnectedEvent, Message, DisconnectedEvent, ReconnectingEvent>;

/// @brief Move-only managed WebSocket session with automatic reconnect, backoff, token refresh, and app heartbeat.
///
/// Drive the session by awaiting NextEventAsync() in a loop owned by a HuxerUI TaskScope:
/// @code{.cpp}
/// auto session = websocket::CreateSession({.url = "wss://echo.example.com/ws"});
/// while (true) {
///   auto next = co_await session.NextEventAsync();
///   if (!next.Succeeded()) break;
///   if (auto* connected = std::get_if<websocket::ConnectedEvent>(&next.Value())) {
///     co_await session.SendTextAsync("hello");
///   } else if (auto* msg = std::get_if<websocket::Message>(&next.Value())) {
///     HandleMessage(*msg);
///   }
/// }
/// @endcode
class ReconnectingWebSocket final {
public:
  ReconnectingWebSocket() noexcept = default;
  ReconnectingWebSocket(const ReconnectingWebSocket&) = delete;
  ReconnectingWebSocket& operator=(const ReconnectingWebSocket&) = delete;
  ReconnectingWebSocket(ReconnectingWebSocket&& other) noexcept;
  ReconnectingWebSocket& operator=(ReconnectingWebSocket&& other) noexcept;
  ~ReconnectingWebSocket();

  /// Returns the current managed session state.
  SessionState State() const noexcept;

  /// Advances the session state machine and yields the next ConnectedEvent, Message, DisconnectedEvent, or
  /// ReconnectingEvent. Returns WebSocketErrorCode::Closed once the session terminates permanently.
  /// At most one NextEventAsync() may be pending at a time; overlapping calls return Busy.
  Task<WebSocketResult<SessionEvent>> NextEventAsync() const;

  /// Sends a message on the currently active connection (returns Closed if not currently Connected).
  Task<WebSocketResult<void>> SendAsync(Message message) const;
  Task<WebSocketResult<void>> SendTextAsync(std::string text) const;
  Task<WebSocketResult<void>> SendBinaryAsync(Bytes data) const;

  /// Nonblocking send attempt on the currently active connection.
  WebSocketResult<void> TrySend(Message message) const;

  /// Skips any pending reconnect backoff delay and triggers an immediate reconnect attempt.
  void TriggerReconnect() const noexcept;

  /// Permanently closes the session, cancels pending reconnects, and closes any active connection.
  Task<void> CloseAsync(std::uint16_t code = CloseCode::Normal, std::string reason = {}) const;

private:
  explicit ReconnectingWebSocket(std::shared_ptr<detail::ReconnectingSessionState> state) noexcept;

  std::shared_ptr<detail::ReconnectingSessionState> state_;

  friend class WebSocketClient;
};

/// @brief Application service that opens WebSocket connections and manages their lifetime with the Runtime.
///
/// Register once via websocket::Install in AppOptions::application_hooks and acquire via UseService<WebSocketClient>().
class WebSocketClient final {
public:
  /// Opens a single RFC 6455 WebSocket connection.
  Task<WebSocketResult<WebSocket>> ConnectAsync(ConnectOptions options) const;

  /// Creates a managed ReconnectingWebSocket session bound to this client.
  ReconnectingWebSocket CreateSession(ConnectOptions base_options, ReconnectPolicy policy = {}) const;

private:
  explicit WebSocketClient(std::shared_ptr<detail::ClientState> state) noexcept;

  std::shared_ptr<detail::ClientState> state_;

  friend void Install(ApplicationContext& context);
  friend std::shared_ptr<WebSocketClient> detail::GetOrCreateDefaultClient();
};

/// @brief Installs WebSocketClient and platform integrations on the application context.
///
/// Register in AppOptions::application_hooks. Required on Android to register the TLS trust and proxy Java module;
/// recommended on all platforms so active connections are retired cleanly on application shutdown.
void Install(ApplicationContext& context);

/// @brief Convenience free function to open a WebSocket connection using the installed WebSocketClient service
/// (or a default client instance when Install() has not been registered).
Task<WebSocketResult<WebSocket>> ConnectAsync(ConnectOptions options);

/// @brief Convenience free function to create a managed ReconnectingWebSocket session using the installed
/// WebSocketClient service (or a default client instance when Install() has not been registered).
ReconnectingWebSocket CreateSession(ConnectOptions base_options, ReconnectPolicy policy = {});

} // namespace huxerui::websocket
