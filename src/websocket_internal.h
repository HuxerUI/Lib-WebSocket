#pragma once

#include <huxerui/websocket.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace huxerui::websocket::detail {

struct ParsedUrl {
  bool secure = false;
  std::string scheme;         // "ws" or "wss"
  std::string host;           // unbracketed host (IPv4, DNS, or unbracketed IPv6)
  std::string host_header;    // RFC 9110 Host header (bracketed for IPv6, includes non-default port)
  std::uint16_t port = 80;
  std::string target;         // path + optional "?query", always starts with '/'
  std::string normalized_url; // original validated URL
};

struct ParsedProxyUrl {
  bool secure = false;
  std::string host;
  std::uint16_t port = 8080;
  std::string username;
  std::string password;
};

/// Strict RFC 3629 UTF-8 validation.
bool IsValidUtf8(std::string_view text) noexcept;

/// Parses and validates an absolute ws:// or wss:// URL without fragments.
WebSocketResult<ParsedUrl> ParseWebSocketUrl(std::string_view url);

/// Parses and validates an HTTP proxy URL (http://[user:pass@]host[:port]).
WebSocketResult<ParsedProxyUrl> ParseProxyUrl(std::string_view url);

/// Validates RFC 9110 HTTP token characters.
bool IsHttpToken(std::string_view token) noexcept;

/// Case-insensitive ASCII comparison.
bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept;

/// Validates ConnectOptions (URL, headers, subprotocols, timeouts, proxy, limits, heartbeat).
WebSocketResult<ParsedUrl> ValidateConnectOptions(const ConnectOptions& options);

/// Validates RFC 6455 client-sendable close code (1000 or 3000..4999) and UTF-8 reason <= 123 bytes.
WebSocketResult<void> ValidateCloseArguments(std::uint16_t code, std::string_view reason);

/// Validates RFC 6455 received close code (valid wire codes).
bool IsValidWireCloseCode(std::uint16_t code) noexcept;

/// RAII handle for a one-shot deadline timer (browser timer on Web, shared timer queue on native).
class DeadlineTimer final {
public:
  DeadlineTimer() noexcept = default;
  DeadlineTimer(const DeadlineTimer&) = delete;
  DeadlineTimer& operator=(const DeadlineTimer&) = delete;
  DeadlineTimer(DeadlineTimer&& other) noexcept;
  DeadlineTimer& operator=(DeadlineTimer&& other) noexcept;
  ~DeadlineTimer();

  static DeadlineTimer Start(std::chrono::milliseconds delay, std::function<void()> callback);
  void Cancel() noexcept;

private:
  explicit DeadlineTimer(std::function<void()> cancel) noexcept : cancel_(std::move(cancel)) {}
  std::function<void()> cancel_;
};

/// Observer implemented by ConnectionState and invoked by platform backends from any thread.
class BackendObserver {
public:
  virtual ~BackendObserver() = default;

  /// Delivers a complete assembled data message. Returns true if the receive queue has reached
  /// its high-water mark and the backend should pause reading until ResumeReceive() is called.
  virtual bool OnMessage(Message message) = 0;

  /// Delivers an orderly or abnormal close event after previously delivered messages.
  virtual void OnClose(CloseInfo info) = 0;

  /// Delivers a terminal transport or protocol error.
  virtual void OnError(WebSocketError error) = 0;

  /// Reports completion of one SubmitSend() call.
  virtual void OnSendCompleted(std::uint64_t send_id, WebSocketResult<void> result) = 0;

  /// Reports receipt of a Pong control frame matching a prior SendPing() call.
  virtual void OnPong(Bytes payload) = 0;
};

/// Platform-specific WebSocket connection transport owned by ConnectionState.
class BackendTransport {
public:
  virtual ~BackendTransport() = default;

  /// Queues or writes one data message asynchronously; must eventually call observer->OnSendCompleted(send_id, ...).
  virtual void SubmitSend(std::uint64_t send_id, Message message) = 0;

  /// Resumes reading after OnMessage() previously returned true to pause reads for backpressure.
  virtual void ResumeReceive() = 0;

  /// Sends an RFC 6455 Ping frame with payload (<= 125 bytes). Returns Unsupported if not supported.
  virtual WebSocketResult<void> SendPing(Bytes payload) = 0;

  /// Initiates an RFC 6455 Close handshake. Backend must settle via OnClose or OnError.
  virtual void RequestClose(std::uint16_t code, std::string reason) = 0;

  /// Immediately aborts the underlying connection without blocking the caller. Idempotent.
  virtual void Abort() noexcept = 0;

  /// Optional extra bytes buffered inside the platform transport (e.g., WebSocket.bufferedAmount on Web).
  virtual std::size_t PlatformBufferedSendBytes() const noexcept { return 0; }
};

struct BackendOpenResult {
  std::shared_ptr<BackendTransport> transport;
  HandshakeInfo handshake;
};

/// Platform hooks implemented in platform/<os>/src/websocket_<os>.cpp|.mm
Capabilities QueryPlatformCapabilities() noexcept;
void InstallPlatformHooks(ApplicationContext& context);
Task<WebSocketResult<BackendOpenResult>> PlatformConnectAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer);

/// Shared connection state managing full-duplex queues, backpressure, ping/pong, and close lifecycle.
class ConnectionState final : public BackendObserver, public std::enable_shared_from_this<ConnectionState> {
public:
  explicit ConnectionState(Limits limits);
  ~ConnectionState() override;

  void AttachTransport(std::shared_ptr<BackendTransport> transport, HandshakeInfo handshake);

  const HandshakeInfo& Handshake() const noexcept { return handshake_; }
  bool IsOpen() const noexcept;
  std::size_t PendingSendBytes() const noexcept;

  Task<WebSocketResult<ReceiveEvent>> ReceiveAsync();
  Task<WebSocketResult<void>> SendAsync(Message message);
  WebSocketResult<void> TrySend(Message message);
  Task<WebSocketResult<std::chrono::milliseconds>> PingAsync(Bytes payload, std::chrono::milliseconds timeout);
  Task<WebSocketResult<CloseInfo>> CloseAsync(std::uint16_t code, std::string reason,
                                              std::chrono::milliseconds timeout);
  void Abort() noexcept;

  // BackendObserver overrides (thread-safe, may be called from any thread):
  bool OnMessage(Message message) override;
  void OnClose(CloseInfo info) override;
  void OnError(WebSocketError error) override;
  void OnSendCompleted(std::uint64_t send_id, WebSocketResult<void> result) override;
  void OnPong(Bytes payload) override;

private:
  struct PendingBackpressureSend {
    std::uint64_t id = 0;
    std::size_t message_bytes = 0;
    CallbackCompletion<WebSocketResult<void>> completion;
  };

  struct PendingPing {
    std::uint64_t id = 0;
    Bytes payload;
    std::chrono::steady_clock::time_point sent_at;
    CallbackCompletion<WebSocketResult<std::chrono::milliseconds>> completion;
  };

  enum class State {
    Open,
    Closing,
    Closed,
  };

  WebSocketResult<void> ValidateOutgoingMessage(const Message& message) const;
  void MaybeResumeReceiveLocked(bool& should_resume);
  void DrainBackpressureWaitersLocked(std::vector<CallbackCompletion<WebSocketResult<void>>>& ready_waiters);
  void FailAllPendingLocked(const WebSocketError& error,
                            std::optional<CloseInfo> close_info,
                            std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>>& recv_waiter,
                            std::vector<CallbackCompletion<WebSocketResult<void>>>& send_waiters,
                            std::vector<CallbackCompletion<WebSocketResult<void>>>& bp_waiters,
                            std::vector<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>>& ping_waiters,
                            std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>>& close_waiters);

  const Limits limits_;
  HandshakeInfo handshake_;

  mutable std::mutex mutex_;
  std::shared_ptr<BackendTransport> transport_;
  State state_ = State::Open;
  bool reads_paused_ = false;
  bool close_requested_ = false;

  // Incoming queue (ordered messages followed by optional terminal close or error)
  std::deque<Message> incoming_messages_;
  std::size_t incoming_bytes_ = 0;
  bool terminal_delivered_ = false;
  std::optional<CloseInfo> terminal_close_;
  std::optional<WebSocketError> terminal_error_;
  std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>> receive_waiter_;

  // Outgoing sends and backpressure waiters
  std::uint64_t next_send_id_ = 1;
  std::size_t pending_send_bytes_ = 0;
  std::map<std::uint64_t, std::pair<std::size_t, std::optional<CallbackCompletion<WebSocketResult<void>>>>>
      in_flight_sends_;
  std::deque<PendingBackpressureSend> backpressure_waiters_;

  // Pending pings
  std::uint64_t next_ping_id_ = 1;
  std::deque<PendingPing> pending_pings_;

  // Pending close waiters
  std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>> close_waiters_;
};

/// Owns active connection tracking for graceful application shutdown.
class ClientState final : public std::enable_shared_from_this<ClientState> {
public:
  ClientState() = default;
  ~ClientState();

  void TrackConnection(const std::shared_ptr<ConnectionState>& connection);
  void ShutdownAll() noexcept;
  Task<WebSocketResult<WebSocket>> ConnectAsync(ConnectOptions options);

private:
  std::mutex mutex_;
  std::vector<std::weak_ptr<ConnectionState>> connections_;
  bool shutdown_ = false;
};

/// Internal state for ReconnectingWebSocket.
class ReconnectingSessionState final : public std::enable_shared_from_this<ReconnectingSessionState> {
public:
  ReconnectingSessionState(std::shared_ptr<ClientState> client,
                           ConnectOptions base_options,
                           ReconnectPolicy policy);
  ~ReconnectingSessionState();

  SessionState State() const noexcept;
  Task<WebSocketResult<SessionEvent>> NextEventAsync();
  Task<WebSocketResult<void>> SendAsync(Message message);
  WebSocketResult<void> TrySend(Message message);
  void TriggerReconnect() noexcept;
  Task<void> CloseAsync(std::uint16_t code, std::string reason);

private:
  bool ShouldReconnect(const std::variant<WebSocketError, CloseInfo>& cause) const;
  std::chrono::milliseconds ComputeBackoffDelay(std::size_t attempt);
  Task<void> WaitBackoffOrTriggerAsync(std::chrono::milliseconds delay);
  Task<void> WaitUntilForegroundAsync();
  void StartAppHeartbeatLocked(const std::shared_ptr<ConnectionState>& conn);
  void ArmAppHeartbeatLocked(const std::shared_ptr<ConnectionState>& conn);
  void StopAppHeartbeatLocked() noexcept;

  std::shared_ptr<ClientState> client_;
  ConnectOptions base_options_;
  ReconnectPolicy policy_;

  mutable std::mutex mutex_;
  SessionState state_ = SessionState::Idle;
  bool next_event_busy_ = false;
  bool closed_ = false;
  bool trigger_reconnect_ = false;
  std::size_t consecutive_attempts_ = 0;
  std::shared_ptr<ConnectionState> active_connection_;
  std::optional<ReconnectingEvent> pending_reconnecting_event_;
  std::optional<std::chrono::milliseconds> pending_backoff_delay_;
  std::optional<CallbackCompletion<void>> sleep_wake_;
  DeadlineTimer hb_ping_timer_;
  DeadlineTimer hb_pong_timer_;
  bool hb_ping_in_flight_ = false;
  bool hb_timed_out_ = false;
};

} // namespace huxerui::websocket::detail
