#pragma once

/// @file
/// @brief Cross-platform C++20 WebSocket client API for HuxerUI applications.
///
/// Include <huxerui/websocket.h> and link HuxerUI::WebSocket. Register websocket::Install in
/// AppOptions::application_hooks to install the shared WebSocketClient service for UseService<WebSocketClient>()
/// and ensure active connections retire cleanly on application shutdown. Convenience free functions ConnectAsync()
/// and CreateSession() are also available on the application thread.
///
/// Create and await returned Tasks on the owning application thread. Continuations resume on that thread so
/// application code may update State directly. Canceling an owning Task suppresses result delivery according to
/// HuxerUI's Task contract rather than returning an error value.
///
/// Platform backends:
/// - Windows: WinHTTP WebSocket API.
/// - macOS (12+): NSURLSessionWebSocketTask.
/// - iOS (15+): NSURLSessionWebSocketTask.
/// - Linux: Non-blocking POSIX sockets, Mbed TLS, and the library's RFC 6455 client engine.
/// - Android (API 23+): Non-blocking POSIX sockets, Mbed TLS, RFC 6455 client engine, and Android
///   X509TrustManagerExtensions / ProxySelector via HuxerUI's Java platform module.
/// - Web: Browser native WebSocket API. Inspect GetCapabilities() for browser sandbox restrictions.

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
  /// The capability is not supported on this platform or build.
  Unsupported,
  /// The capability is implemented and available for use.
  Available,
};

/// @brief Static WebSocket capabilities supported by the current platform build.
///
/// Inspect this snapshot before passing platform-restricted options such as custom opening handshake headers,
/// explicit proxies, or RFC 6455 Ping frames.
/// @see GetCapabilities()
struct Capabilities {
  /// Basic ws:// and wss:// client connections.
  CapabilityStatus client = CapabilityStatus::Unsupported;
  /// Custom HTTP request headers on the opening handshake. Unsupported on Web.
  CapabilityStatus custom_headers = CapabilityStatus::Unsupported;
  /// Direct or Custom proxy routing through ConnectOptions::proxy. Unsupported on Web.
  CapabilityStatus custom_proxy = CapabilityStatus::Unsupported;
  /// Manual RFC 6455 PingAsync() control frames with round-trip measurement. Unsupported on Web and WinHTTP.
  CapabilityStatus protocol_ping = CapabilityStatus::Unsupported;
  /// Periodic RFC 6455 protocol-level keepalive pings configured via ProtocolHeartbeat. Unsupported on Web.
  CapabilityStatus protocol_heartbeat = CapabilityStatus::Unsupported;
  /// Access to HTTP 101 handshake response headers in HandshakeInfo::headers. Unsupported on Web.
  CapabilityStatus response_headers = CapabilityStatus::Unsupported;
  /// Access to HTTP failure status codes in WebSocketError::http_status. Unsupported on Web.
  CapabilityStatus http_failure_status = CapabilityStatus::Unsupported;
  /// RFC 7692 permessage-deflate negotiation.
  CapabilityStatus permessage_deflate = CapabilityStatus::Unsupported;

  bool operator==(const Capabilities&) const = default;
};

/// @brief Reports static WebSocket capabilities for the current build without performing network I/O.
/// @return Capability availability flags for the active platform backend.
/// @code{.cpp}
/// using namespace huxerui::websocket;
/// const Capabilities caps = GetCapabilities();
/// const bool can_send_headers = (caps.custom_headers == CapabilityStatus::Available);
/// @endcode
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

/// @brief Portable failure categories for WebSocket handshake, framing, backpressure, and transport operations.
enum class WebSocketErrorCode {
  /// A URL, header, subprotocol, limit, timeout, UTF-8 text payload, or close argument is invalid.
  InvalidArgument,
  /// The requested capability or option is not supported on this platform.
  Unsupported,
  /// Hostname resolution failed before a TCP connection could be established.
  ResolveFailed,
  /// The underlying TCP or proxy tunnel connection failed before WebSocket upgrade.
  ConnectionFailed,
  /// TLS negotiation or platform certificate chain verification failed.
  TlsFailed,
  /// The server rejected the opening HTTP upgrade or returned a non-101 response.
  HandshakeFailed,
  /// The peer violated RFC 6455 framing, UTF-8 text validation, or subprotocol negotiation.
  ProtocolError,
  /// An incoming message exceeded Limits::max_message_bytes.
  MessageTooLarge,
  /// The connect handshake, ping/pong heartbeat, or close handshake reached its deadline.
  Timeout,
  /// The connection or session is already closing or closed.
  Closed,
  /// Another operation already occupies a single-waiter slot, such as ReceiveAsync() or NextEventAsync().
  Busy,
  /// The bounded send queue was full in TrySend(), or the browser receive queue reached its protection limit.
  BackpressureExceeded,
  /// An unclassified platform transport read or write failure occurred.
  Io,
};

/// @brief Structured WebSocket operation failure with portable category and optional platform diagnostics.
struct WebSocketError {
  /// Stable failure category for application error handling and reconnect decisions.
  WebSocketErrorCode code = WebSocketErrorCode::Io;
  /// Native system, WinHTTP, POSIX errno, NSURLSession, or Mbed TLS diagnostic code, or zero when unavailable.
  int diagnostic_code = 0;
  /// HTTP response status code (such as 401, 403, or 503) when HandshakeFailed occurred on a native backend.
  std::optional<int> http_status{};
  /// RFC 6455 close status code associated with the failure when available.
  std::optional<std::uint16_t> close_code{};
  /// Human-readable English diagnostic intended for logging; do not parse it as a stable error code.
  std::string message;

  bool operator==(const WebSocketError&) const = default;
};

/// @brief Owned operation result yielding a value or a WebSocketError.
///
/// Check Succeeded() before calling Value(), operator->(), or Error(). Accessing the unavailable branch throws
/// std::logic_error.
/// @tparam T Success value type, or void when success carries no payload.
template <class T> using WebSocketResult = Result<T, WebSocketError>;

/// @brief Bounded message size and send/receive queue watermarks for memory safety and backpressure.
///
/// Every field must be positive; zero values are rejected with WebSocketErrorCode::InvalidArgument.
struct Limits {
  /// Maximum assembled message size in bytes (default 16 MiB). Larger incoming messages fail with MessageTooLarge.
  std::size_t max_message_bytes = 16 * 1024 * 1024;
  /// High-water byte threshold for queued unread incoming messages. Native backends pause socket reads once
  /// reached and resume after draining to half capacity; Web closes with BackpressureExceeded if exceeded.
  std::size_t receive_queue_bytes = 4 * 1024 * 1024;
  /// High-water message count threshold for queued unread incoming messages.
  std::size_t receive_queue_messages = 256;
  /// High-water byte threshold for outbound queued messages. SendAsync() suspends while at or above this limit
  /// and TrySend() returns BackpressureExceeded.
  std::size_t send_queue_bytes = 4 * 1024 * 1024;

  bool operator==(const Limits&) const = default;
};

/// @brief Protocol-level RFC 6455 Ping/Pong keepalive configuration for a single WebSocket connection.
///
/// Unsupported on Web because browsers do not expose RFC 6455 Ping/Pong frames; setting interval on Web fails
/// with WebSocketErrorCode::Unsupported. Use ApplicationHeartbeat with ReconnectingWebSocket when identical
/// liveness checks are needed across Web and native platforms.
struct ProtocolHeartbeat {
  /// Interval between periodic RFC 6455 Ping frames. std::nullopt disables protocol-level keepalive pings.
  /// Must be positive when set. On Windows WinHTTP, intervals below 15 seconds are clamped to 15 seconds.
  std::optional<std::chrono::milliseconds> interval{};
  /// Maximum time to wait for a Pong reply after sending a Ping before failing the connection with Timeout.
  /// Must be positive when interval is set.
  std::chrono::milliseconds pong_timeout = std::chrono::seconds(10);

  bool operator==(const ProtocolHeartbeat&) const = default;
};

/// @brief Complete configuration for establishing one WebSocket connection.
/// @see WebSocketClient::ConnectAsync(), ConnectAsync()
struct ConnectOptions {
  /// Absolute ws:// or wss:// URL without userinfo, whitespace, control characters, or fragments ('#').
  std::string url;
  /// Additional HTTP headers sent during the opening handshake. Header names must be valid RFC 9110 tokens and
  /// must not override managed handshake headers (Host, Upgrade, Connection, Sec-WebSocket-*). Nonempty headers
  /// fail with WebSocketErrorCode::Unsupported on Web.
  std::vector<HttpHeader> headers{};
  /// Ordered candidate subprotocol tokens for Sec-WebSocket-Protocol negotiation. Tokens must be unique valid
  /// RFC 9110 tokens. Supported on all six platforms.
  std::vector<std::string> subprotocols{};
  /// Overall deadline covering DNS, TCP/proxy connect, TLS handshake, and HTTP 101 upgrade. Must be positive
  /// when set; std::nullopt disables the library deadline.
  std::optional<std::chrono::milliseconds> connect_timeout = std::chrono::seconds(15);
  /// Proxy routing policy. Defaults to HttpProxyMode::System. Direct and Custom modes fail with
  /// WebSocketErrorCode::Unsupported on Web.
  HttpProxy proxy{};
  /// Message size and send/receive backpressure bounds.
  Limits limits{};
  /// Optional RFC 6455 protocol-level keepalive configuration. Setting interval fails with Unsupported on Web.
  ProtocolHeartbeat heartbeat{};
};

/// @brief Metadata negotiated during a successful HTTP 101 WebSocket opening handshake.
struct HandshakeInfo {
  /// Normalized absolute ws:// or wss:// URL of the established connection.
  std::string url;
  /// Subprotocol selected by the server via Sec-WebSocket-Protocol, or empty when none was negotiated.
  std::string subprotocol;
  /// HTTP 101 response headers exposed by native backends. Always empty on Web.
  std::vector<HttpHeader> headers{};

  bool operator==(const HandshakeInfo&) const = default;
};

/// @brief Close handshake status reported when a WebSocket closes.
struct CloseInfo {
  /// RFC 6455 close status code (for example CloseCode::Normal, CloseCode::NoStatusReceived, or
  /// CloseCode::AbnormalClosure).
  std::uint16_t code = CloseCode::Normal;
  /// Optional UTF-8 close reason phrase (at most 123 UTF-8 bytes per RFC 6455).
  std::string reason;
  /// True when the RFC 6455 close handshake completed cleanly; false on abrupt transport drop.
  bool was_clean = false;

  bool operator==(const CloseInfo&) const = default;
};

/// @brief Payload kind of a WebSocket data message.
enum class MessageKind {
  /// UTF-8 text payload (RFC 6455 opcode 0x1).
  Text,
  /// Opaque binary payload (RFC 6455 opcode 0x2).
  Binary,
};

/// @brief An owned WebSocket text or binary message.
///
/// Construct with Message::Text() or Message::Binary(). Inspect Kind(), IsText(), or IsBinary() before accessing
/// the typed payload.
/// @code{.cpp}
/// using namespace huxerui::websocket;
/// Message greeting = Message::Text("hello");
/// Message packet = Message::Binary({std::byte{0x01}, std::byte{0x02}});
/// @endcode
class Message final {
public:
  Message() : payload_(std::string{}) {}

  /// @brief Creates a text message owning the supplied UTF-8 string.
  /// @param utf8 Owned UTF-8 payload. Outgoing text is validated as strict UTF-8 when sent.
  /// @return A Message whose Kind() is MessageKind::Text.
  static Message Text(std::string utf8);

  /// @brief Creates a binary message owning the supplied bytes.
  /// @param data Owned opaque binary payload.
  /// @return A Message whose Kind() is MessageKind::Binary.
  static Message Binary(Bytes data);

  /// @brief Returns whether this message carries text or binary data.
  /// @return MessageKind::Text or MessageKind::Binary.
  MessageKind Kind() const noexcept;

  /// @brief Reports whether Kind() is MessageKind::Text.
  /// @return True for text messages; false for binary messages.
  bool IsText() const noexcept;

  /// @brief Reports whether Kind() is MessageKind::Binary.
  /// @return True for binary messages; false for text messages.
  bool IsBinary() const noexcept;

  /// @brief Returns the payload byte length.
  /// @return Number of UTF-8 bytes for text messages, or byte count for binary messages.
  std::size_t Size() const noexcept;

  /// @brief Reports whether the payload contains zero bytes.
  /// @return True when Size() is zero.
  bool Empty() const noexcept;

  /// @brief Borrows the UTF-8 string stored in this message without copying.
  /// @return Read-only string view valid while this Message remains alive and unmodified.
  /// @throws std::logic_error If Kind() is not MessageKind::Text.
  std::string_view TextView() const;

  /// @brief Borrows the binary bytes stored in this message without copying.
  /// @return Read-only byte span valid while this Message remains alive and unmodified.
  /// @throws std::logic_error If Kind() is not MessageKind::Binary.
  std::span<const std::byte> BinaryView() const;

  /// @brief Moves the owned UTF-8 string out of this rvalue message.
  /// @return Owned string payload.
  /// @throws std::logic_error If Kind() is not MessageKind::Text.
  std::string TakeText() &&;

  /// @brief Moves the owned binary buffer out of this rvalue message.
  /// @return Owned byte buffer.
  /// @throws std::logic_error If Kind() is not MessageKind::Binary.
  Bytes TakeBinary() &&;

  bool operator==(const Message&) const = default;

private:
  explicit Message(std::string text) : payload_(std::move(text)) {}
  explicit Message(Bytes binary) : payload_(std::move(binary)) {}

  std::variant<std::string, Bytes> payload_;
};

/// @brief Event returned by WebSocket::ReceiveAsync(): either a complete data Message or a CloseInfo notification.
using ReceiveEvent = std::variant<Message, CloseInfo>;

/// @brief Exclusive, move-only handle to one RFC 6455 WebSocket connection.
///
/// A live WebSocket supports full-duplex I/O: one pending ReceiveAsync() may overlap with queued SendAsync() or
/// TrySend() calls. SendAsync() preserves FIFO order and suspends when PendingSendBytes() reaches
/// Limits::send_queue_bytes. Destroying or reassigning an open handle aborts the transport asynchronously without
/// blocking the application thread.
///
/// @code{.cpp}
/// using namespace huxerui;
/// using namespace huxerui::websocket;
///
/// Task<void> EchoOnce(std::string url) {
///   auto opened = co_await ConnectAsync({.url = std::move(url)});
///   if (!opened.Succeeded()) co_return;
///
///   WebSocket ws = std::move(opened).Value();
///   if (!(co_await ws.SendTextAsync("ping")).Succeeded()) co_return;
///
///   auto event = co_await ws.ReceiveAsync();
///   if (event.Succeeded()) {
///     if (const auto* msg = std::get_if<Message>(&event.Value())) {
///       // Process msg->TextView() or msg->BinaryView()
///     }
///   }
///   co_await ws.CloseAsync();
/// }
/// @endcode
/// @see ConnectAsync(), WebSocketClient::ConnectAsync(), ReconnectingWebSocket
class WebSocket final {
public:
  WebSocket() noexcept = default;
  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;
  WebSocket(WebSocket&& other) noexcept;
  WebSocket& operator=(WebSocket&& other) noexcept;
  ~WebSocket();

  /// @brief Returns the opening handshake metadata recorded when this connection opened.
  /// @return Borrowed reference valid while this WebSocket remains alive; empty for a default or moved-from handle.
  const HandshakeInfo& Handshake() const noexcept;

  /// @brief Reports whether the connection is currently open for sending messages.
  /// @return True while open; false once closing, closed, default-constructed, or moved from.
  bool IsOpen() const noexcept;

  /// @brief Returns the approximate number of outbound payload bytes currently queued for transmission.
  /// @return Pending bytes in the library send queue plus any platform send buffer (such as Web bufferedAmount).
  std::size_t PendingSendBytes() const noexcept;

  /// @brief Receives the next assembled data message or peer CloseInfo in wire order.
  ///
  /// At most one ReceiveAsync() may be pending at a time; overlapping calls fail with WebSocketErrorCode::Busy.
  /// Incoming text messages are validated as strict UTF-8 before delivery. Messages buffered before closure are
  /// delivered prior to CloseInfo.
  /// @return Lazy Task yielding a ReceiveEvent on success, or a WebSocketError on transport/protocol failure or
  /// after the terminal close event has already been consumed.
  Task<WebSocketResult<ReceiveEvent>> ReceiveAsync() const;

  /// @brief Sends a complete text or binary message with FIFO ordering and asynchronous backpressure.
  ///
  /// If PendingSendBytes() is at or above Limits::send_queue_bytes, the Task suspends until queued bytes drain
  /// below the low-water mark. Outbound text messages are validated as strict UTF-8 before admission.
  /// @param message Owned text or binary message to transmit.
  /// @return Lazy Task yielding success once the transport accepts or writes the message, or a WebSocketError
  /// (InvalidArgument for invalid UTF-8, Closed if not open, or Io on write failure).
  Task<WebSocketResult<void>> SendAsync(Message message) const;

  /// @brief Convenience wrapper that sends a UTF-8 text message via SendAsync().
  /// @param text Owned UTF-8 payload.
  /// @return Lazy Task yielding success or a WebSocketError.
  Task<WebSocketResult<void>> SendTextAsync(std::string text) const;

  /// @brief Convenience wrapper that sends a binary message via SendAsync().
  /// @param data Owned binary payload.
  /// @return Lazy Task yielding success or a WebSocketError.
  Task<WebSocketResult<void>> SendBinaryAsync(Bytes data) const;

  /// @brief Attempts to enqueue a message without suspending for send backpressure.
  /// @param message Owned text or binary message to enqueue.
  /// @return Success if accepted into the outbound queue; BackpressureExceeded if the queue is full;
  /// InvalidArgument for invalid UTF-8 text; or Closed if the connection is not open.
  WebSocketResult<void> TrySend(Message message) const;

  /// @brief Sends an RFC 6455 Ping control frame and awaits the matching Pong reply.
  /// @param payload Optional ping payload of at most 125 bytes.
  /// @param timeout Positive deadline to wait for the Pong reply.
  /// @return Lazy Task yielding measured round-trip duration in milliseconds on success, Unsupported on backends
  /// without manual Ping support (Web and WinHTTP), InvalidArgument if payload exceeds 125 bytes or timeout is
  /// non-positive, Timeout if no Pong arrives in time, or Closed/Io on transport failure.
  Task<WebSocketResult<std::chrono::milliseconds>> PingAsync(
      Bytes payload = {},
      std::chrono::milliseconds timeout = std::chrono::seconds(10)) const;

  /// @brief Initiates an RFC 6455 close handshake and waits for completion or timeout.
  ///
  /// Repeated calls after closure begins wait for the same close handshake. If the deadline expires before the
  /// peer completes closure, the underlying transport is aborted and Timeout is returned.
  /// @param code Client-sendable close status code: CloseCode::Normal (1000) or 3000..4999.
  /// @param reason Optional UTF-8 reason string of at most 123 bytes.
  /// @param timeout Positive maximum duration to wait for close completion.
  /// @return Lazy Task yielding the final CloseInfo on success, InvalidArgument for invalid code/reason/timeout,
  /// or Timeout/Io if the handshake does not complete cleanly.
  Task<WebSocketResult<CloseInfo>> CloseAsync(
      std::uint16_t code = CloseCode::Normal,
      std::string reason = {},
      std::chrono::milliseconds timeout = std::chrono::seconds(5)) const;

  /// @brief Immediately aborts the underlying transport without waiting for a close handshake.
  ///
  /// Pending ReceiveAsync(), SendAsync(), PingAsync(), and CloseAsync() operations fail promptly with Closed.
  void Abort() noexcept;

private:
  explicit WebSocket(std::shared_ptr<detail::ConnectionState> state) noexcept;

  std::shared_ptr<detail::ConnectionState> state_;

  friend class detail::ClientState;
  friend class detail::ReconnectingSessionState;
};

/// @brief Exponential backoff parameters with symmetric random jitter for ReconnectingWebSocket.
struct BackoffPolicy {
  /// Delay before the first reconnect attempt.
  std::chrono::milliseconds initial_delay = std::chrono::milliseconds(500);
  /// Maximum delay cap between reconnect attempts.
  std::chrono::milliseconds max_delay = std::chrono::seconds(30);
  /// Growth multiplier applied per consecutive attempt (clamped to >= 1.0).
  double multiplier = 2.0;
  /// Symmetric random jitter fraction in [0.0, 1.0] (0.2 varies the delay by ±20%).
  double jitter_ratio = 0.2;
  /// Optional maximum number of consecutive reconnect attempts; std::nullopt retries until closed or stopped.
  std::optional<std::size_t> max_attempts{};

  bool operator==(const BackoffPolicy&) const = default;
};

/// @brief Cross-platform application-layer heartbeat policy for ReconnectingWebSocket.
///
/// Works identically across all six platforms including Web, where browsers do not expose RFC 6455 Ping/Pong.
/// Both make_ping and is_pong must be nonempty and interval/timeout must be positive.
struct ApplicationHeartbeat {
  /// Time between consecutive outbound application ping messages while connected.
  std::chrono::milliseconds interval = std::chrono::seconds(25);
  /// Maximum time to wait for a matching pong message after sending a ping before aborting and reconnecting.
  std::chrono::milliseconds timeout = std::chrono::seconds(10);
  /// Factory invoked to construct each outbound ping Message.
  std::function<Message()> make_ping;
  /// Predicate invoked on each incoming Message. Returning true marks the heartbeat healthy and consumes the
  /// message internally so NextEventAsync() does not deliver heartbeat noise to application code.
  std::function<bool(const Message&)> is_pong;
};

/// @brief Observable lifecycle state of a ReconnectingWebSocket session.
enum class SessionState {
  /// Created, before NextEventAsync() starts the first connection attempt.
  Idle,
  /// Initial connection attempt is in progress.
  Connecting,
  /// A WebSocket connection is currently active.
  Connected,
  /// Waiting for backoff or establishing a subsequent reconnect attempt.
  Reconnecting,
  /// Permanently closed by CloseAsync() or terminated by ReconnectPolicy.
  Closed,
};

/// @brief Policy governing reconnection, dynamic credential refresh, application heartbeat, and lifecycle pause.
/// @see CreateSession(), WebSocketClient::CreateSession()
struct ReconnectPolicy {
  /// Exponential backoff schedule applied between reconnect attempts.
  BackoffPolicy backoff{};
  /// Optional application-layer ping/pong liveness probe supported on all six platforms.
  std::optional<ApplicationHeartbeat> app_heartbeat{};
  /// Optional asynchronous hook invoked before each connect/reconnect attempt (0-based attempt index) to build
  /// fresh ConnectOptions, such as attaching a refreshed authentication token. When empty, base_options is reused.
  std::function<Task<WebSocketResult<ConnectOptions>>(std::size_t attempt)> prepare_connect{};
  /// Optional predicate deciding whether to reconnect after a failure or peer closure. When empty, defaults to
  /// stopping on CloseCode::Normal (1000), InvalidArgument, and Unsupported, and reconnecting on other causes.
  std::function<bool(const std::variant<WebSocketError, CloseInfo>&)> should_reconnect{};
  /// When true, pauses reconnect backoff while UseApplication().LifecycleState() is Background and resumes once
  /// the application returns to the foreground.
  bool pause_in_background = true;
};

/// @brief Event emitted by ReconnectingWebSocket::NextEventAsync() when a connection is established.
struct ConnectedEvent {
  /// Negotiated opening handshake metadata for the new connection.
  HandshakeInfo handshake;
  /// Zero-based attempt count since session start or the previous disconnection.
  std::size_t attempt = 0;

  bool operator==(const ConnectedEvent&) const = default;
};

/// @brief Event emitted when an active connection ends or a connection attempt fails.
struct DisconnectedEvent {
  /// Operational error or peer close status that ended the attempt or connection.
  std::variant<WebSocketError, CloseInfo> cause;
  /// True when the session will emit ReconnectingEvent and retry; false when the session transitions to Closed.
  bool will_reconnect = false;

  bool operator==(const DisconnectedEvent&) const = default;
};

/// @brief Event emitted immediately before waiting for the backoff delay preceding a reconnect attempt.
struct ReconnectingEvent {
  /// One-based consecutive reconnect attempt number.
  std::size_t next_attempt = 0;
  /// Computed backoff duration (after jitter) that the next NextEventAsync() call will wait.
  std::chrono::milliseconds delay{};

  bool operator==(const ReconnectingEvent&) const = default;
};

/// @brief Ordered event stream yielded by ReconnectingWebSocket::NextEventAsync().
using SessionEvent = std::variant<ConnectedEvent, Message, DisconnectedEvent, ReconnectingEvent>;

/// @brief Move-only managed WebSocket session with automatic reconnect, backoff, token refresh, and app heartbeat.
///
/// Drive the session by awaiting NextEventAsync() in a loop inside a HuxerUI TaskScope. Destroying or moving
/// over an active session aborts its connection and cancels pending timers cleanly.
///
/// @code{.cpp}
/// using namespace huxerui;
/// using namespace huxerui::websocket;
/// using namespace std::chrono_literals;
///
/// Task<void> StreamEvents() {
///   ReconnectPolicy policy;
///   policy.backoff = {.initial_delay = 500ms, .max_delay = 30s};
///   policy.app_heartbeat = ApplicationHeartbeat{
///       .interval = 25s,
///       .timeout = 10s,
///       .make_ping = [] { return Message::Text(R"({"type":"ping"})"); },
///       .is_pong = [](const Message& msg) { return msg.IsText() && msg.TextView() == R"({"type":"pong"})"; },
///   };
///
///   auto session = CreateSession({.url = "wss://stream.example.com/ws"}, std::move(policy));
///   while (true) {
///     auto next = co_await session.NextEventAsync();
///     if (!next.Succeeded()) break;
///     if (std::holds_alternative<ConnectedEvent>(next.Value())) {
///       co_await session.SendTextAsync(R"({"type":"subscribe"})");
///     } else if (const auto* msg = std::get_if<Message>(&next.Value())) {
///       // Handle inbound message
///     }
///   }
/// }
/// @endcode
/// @see CreateSession(), WebSocketClient::CreateSession(), ReconnectPolicy
class ReconnectingWebSocket final {
public:
  ReconnectingWebSocket() noexcept = default;
  ReconnectingWebSocket(const ReconnectingWebSocket&) = delete;
  ReconnectingWebSocket& operator=(const ReconnectingWebSocket&) = delete;
  ReconnectingWebSocket(ReconnectingWebSocket&& other) noexcept;
  ReconnectingWebSocket& operator=(ReconnectingWebSocket&& other) noexcept;
  ~ReconnectingWebSocket();

  /// @brief Returns the current managed session lifecycle state.
  /// @return Current SessionState, or SessionState::Closed for a default or moved-from handle.
  SessionState State() const noexcept;

  /// @brief Advances the session state machine and yields the next connection event or incoming Message.
  ///
  /// At most one NextEventAsync() may be pending at a time; overlapping calls return WebSocketErrorCode::Busy.
  /// Messages matching ApplicationHeartbeat::is_pong are consumed internally and never returned here.
  /// @return Lazy Task yielding a SessionEvent, or WebSocketErrorCode::Closed once the session has ended,
  /// InvalidArgument if ApplicationHeartbeat is malformed, or Busy on overlapping calls.
  Task<WebSocketResult<SessionEvent>> NextEventAsync() const;

  /// @brief Sends a complete message on the currently active connection with asynchronous backpressure.
  /// @param message Owned text or binary message to transmit.
  /// @return Lazy Task yielding success, Closed if the session is not currently Connected, or a send error.
  Task<WebSocketResult<void>> SendAsync(Message message) const;

  /// @brief Convenience wrapper sending a UTF-8 text message on the currently active connection.
  /// @param text Owned UTF-8 payload.
  /// @return Lazy Task yielding success or a WebSocketError.
  Task<WebSocketResult<void>> SendTextAsync(std::string text) const;

  /// @brief Convenience wrapper sending a binary message on the currently active connection.
  /// @param data Owned binary payload.
  /// @return Lazy Task yielding success or a WebSocketError.
  Task<WebSocketResult<void>> SendBinaryAsync(Bytes data) const;

  /// @brief Attempts to enqueue a message without waiting on the currently active connection.
  /// @param message Owned text or binary message to enqueue.
  /// @return Success if queued, Closed if not currently Connected, BackpressureExceeded if the send queue is full,
  /// or InvalidArgument for invalid UTF-8 text.
  WebSocketResult<void> TrySend(Message message) const;

  /// @brief Interrupts any pending backoff wait or background pause and triggers an immediate reconnect attempt.
  void TriggerReconnect() const noexcept;

  /// @brief Permanently closes the session, cancels pending reconnect timers, and closes any active connection.
  /// @param code Client-sendable close status code forwarded to the active connection if open.
  /// @param reason Optional UTF-8 close reason (at most 123 bytes).
  /// @return Lazy Task completing once shutdown of the active connection finishes.
  Task<void> CloseAsync(std::uint16_t code = CloseCode::Normal, std::string reason = {}) const;

private:
  explicit ReconnectingWebSocket(std::shared_ptr<detail::ReconnectingSessionState> state) noexcept;

  std::shared_ptr<detail::ReconnectingSessionState> state_;

  friend class WebSocketClient;
};

/// @brief Application service that opens WebSocket connections and retires them on Runtime shutdown.
///
/// Register once via websocket::Install in AppOptions::application_hooks and acquire via UseService<WebSocketClient>().
/// @code{.cpp}
/// using namespace huxerui;
/// using namespace huxerui::websocket;
///
/// Task<void> OpenWithService() {
///   auto client = UseService<WebSocketClient>();
///   auto opened = co_await client->ConnectAsync({.url = "wss://echo.example.com/ws"});
///   if (opened.Succeeded()) {
///     co_await opened->CloseAsync();
///   }
/// }
/// @endcode
/// @see Install(), ConnectAsync(), CreateSession()
class WebSocketClient final {
public:
  /// @brief Opens a single RFC 6455 WebSocket connection.
  /// @param options Absolute ws:// or wss:// URL, optional headers, subprotocols, proxy, limits, and heartbeat.
  /// @return Lazy Task yielding an owning WebSocket handle on HTTP 101 upgrade, or a WebSocketError.
  Task<WebSocketResult<WebSocket>> ConnectAsync(ConnectOptions options) const;

  /// @brief Creates a managed ReconnectingWebSocket session bound to this client's lifetime.
  /// @param base_options Default connection options used when ReconnectPolicy::prepare_connect is unset.
  /// @param policy Backoff, reconnect predicate, token refresh hook, heartbeat, and lifecycle pause settings.
  /// @return Owning ReconnectingWebSocket starting in SessionState::Idle.
  ReconnectingWebSocket CreateSession(ConnectOptions base_options, ReconnectPolicy policy = {}) const;

private:
  explicit WebSocketClient(std::shared_ptr<detail::ClientState> state) noexcept;

  std::shared_ptr<detail::ClientState> state_;

  friend void Install(ApplicationContext& context);
  friend std::shared_ptr<WebSocketClient> detail::GetOrCreateDefaultClient();
};

/// @brief Installs WebSocketClient and platform integrations on the application context.
///
/// Register once in AppOptions::application_hooks. Required on Android so the TLS certificate verification and
/// system proxy Java module is available; recommended on all platforms so open connections abort cleanly during
/// application shutdown.
/// @param context Application installation context supplied by HuxerUI during startup.
/// @code{.cpp}
/// const huxerui::Application application{
///     App,
///     {.application_hooks = {huxerui::websocket::Install}},
/// };
/// @endcode
void Install(ApplicationContext& context);

/// @brief Opens a single WebSocket connection using the installed WebSocketClient service (or a fallback client
/// when Install() was not registered).
/// @param options Absolute ws:// or wss:// URL, optional headers, subprotocols, proxy, limits, and heartbeat.
/// @return Lazy Task yielding an owning WebSocket handle on HTTP 101 upgrade, or a WebSocketError.
/// @see WebSocketClient::ConnectAsync()
Task<WebSocketResult<WebSocket>> ConnectAsync(ConnectOptions options);

/// @brief Creates a managed ReconnectingWebSocket session using the installed WebSocketClient service (or a
/// fallback client when Install() was not registered).
/// @param base_options Default connection options used when ReconnectPolicy::prepare_connect is unset.
/// @param policy Backoff, reconnect predicate, token refresh hook, heartbeat, and lifecycle pause settings.
/// @return Owning ReconnectingWebSocket starting in SessionState::Idle.
/// @see WebSocketClient::CreateSession()
ReconnectingWebSocket CreateSession(ConnectOptions base_options, ReconnectPolicy policy = {});

} // namespace huxerui::websocket
