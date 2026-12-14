#if defined(__EMSCRIPTEN__)

#include "../../../src/websocket_internal.h"

#include <emscripten/websocket.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace huxerui::websocket::detail {

namespace {

class WebBrowserTransport final : public BackendTransport,
                                  public std::enable_shared_from_this<WebBrowserTransport> {
public:
  WebBrowserTransport(ParsedUrl url,
                      ConnectOptions options,
                      std::shared_ptr<BackendObserver> observer,
                      CallbackCompletion<WebSocketResult<BackendOpenResult>> connect_completion)
      : url_(std::move(url)),
        options_(std::move(options)),
        observer_(std::move(observer)),
        connect_completion_(std::move(connect_completion)) {}

  ~WebBrowserTransport() override {
    DestroySocket();
  }

  void StartConnect() {
    if (!emscripten_websocket_is_supported()) {
      FailConnect(WebSocketError{
          .code = WebSocketErrorCode::Unsupported,
          .message = "The current browser environment does not support WebSocket.",
      });
      return;
    }

    // Emscripten requires comma-separated protocols without spaces ("a,b").
    std::string protocols_csv;
    for (std::size_t i = 0; i < options_.subprotocols.size(); ++i) {
      if (i > 0) protocols_csv += ',';
      protocols_csv += options_.subprotocols[i];
    }

    EmscriptenWebSocketCreateAttributes attrs{};
    emscripten_websocket_init_create_attributes(&attrs);
    attrs.url = url_.normalized_url.c_str();
    attrs.protocols = protocols_csv.empty() ? nullptr : protocols_csv.c_str();
    attrs.createOnMainThread = true;

    socket_ = emscripten_websocket_new(&attrs);
    if (socket_ <= 0) {
      socket_ = 0;
      FailConnect(WebSocketError{
          .code = WebSocketErrorCode::ConnectionFailed,
          .message = "Failed to construct browser WebSocket.",
      });
      return;
    }

    // Retain self while callbacks are attached; released in DestroySocket().
    callback_self_ = shared_from_this();
    const bool ok =
        emscripten_websocket_set_onopen_callback(socket_, this, OnOpen) == EMSCRIPTEN_RESULT_SUCCESS &&
        emscripten_websocket_set_onerror_callback(socket_, this, OnError) == EMSCRIPTEN_RESULT_SUCCESS &&
        emscripten_websocket_set_onclose_callback(socket_, this, OnClose) == EMSCRIPTEN_RESULT_SUCCESS &&
        emscripten_websocket_set_onmessage_callback(socket_, this, OnMessage) == EMSCRIPTEN_RESULT_SUCCESS;
    if (!ok) {
      FailConnect(WebSocketError{
          .code = WebSocketErrorCode::ConnectionFailed,
          .message = "Failed to attach browser WebSocket event callbacks.",
      });
      return;
    }

    if (options_.connect_timeout) {
      auto self = shared_from_this();
      connect_timer_ = DeadlineTimer::Start(*options_.connect_timeout, [self]() {
        if (!self->opened_ && !self->closed_) {
          self->FailConnect(WebSocketError{
              .code = WebSocketErrorCode::Timeout,
              .message = "Browser WebSocket handshake timed out.",
          });
        }
      });
    }
  }

  void CancelConnect() {
    if (!opened_ && !closed_) {
      FailConnect(WebSocketError{
          .code = WebSocketErrorCode::Closed,
          .message = "Browser WebSocket connection canceled.",
      });
    }
  }

  void SubmitSend(std::uint64_t send_id, Message message) override {
    if (closed_ || socket_ <= 0) {
      observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(WebSocketError{
                                              .code = WebSocketErrorCode::Closed,
                                              .message = "Browser WebSocket is closed.",
                                          }));
      return;
    }

    EMSCRIPTEN_RESULT rc = EMSCRIPTEN_RESULT_FAILED;
    if (message.IsText()) {
      const auto view = message.TextView();
      if (view.find('\0') != std::string_view::npos) {
        observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(WebSocketError{
                                                .code = WebSocketErrorCode::Unsupported,
                                                .message = "Emscripten WebSocket text send does not support embedded NUL bytes.",
                                            }));
        return;
      }
      std::string owned(view);
      rc = emscripten_websocket_send_utf8_text(socket_, owned.c_str());
    } else {
      const auto bytes = message.BinaryView();
      std::uint8_t dummy = 0;
      void* ptr = bytes.empty() ? static_cast<void*>(&dummy) : const_cast<std::byte*>(bytes.data());
      rc = emscripten_websocket_send_binary(socket_, ptr, static_cast<std::uint32_t>(bytes.size()));
    }

    if (rc != EMSCRIPTEN_RESULT_SUCCESS) {
      observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(WebSocketError{
                                              .code = WebSocketErrorCode::Io,
                                              .diagnostic_code = rc,
                                              .message = "Browser WebSocket send failed.",
                                          }));
      return;
    }

    // Apply asynchronous backpressure if the browser's bufferedAmount reaches send_queue_bytes.
    const std::size_t buffered = PlatformBufferedSendBytes();
    if (buffered >= options_.limits.send_queue_bytes) {
      pending_drain_sends_.push_back(send_id);
      ScheduleDrainPoll();
    } else {
      observer_->OnSendCompleted(send_id, WebSocketResult<void>::Success());
    }
  }

  void ResumeReceive() override {
    // Browser WebSocket is push-based and cannot pause TCP reads; clearing the pause marker lets
    // normal intake continue once the consumer drains the bounded receive queue.
    receive_backpressure_active_ = false;
  }

  WebSocketResult<void> SendPing(Bytes) override {
    return WebSocketResult<void>::Failure(WebSocketError{
        .code = WebSocketErrorCode::Unsupported,
        .message = "Browser WebSocket API does not expose RFC 6455 Ping frames; use ApplicationHeartbeat instead.",
    });
  }

  void RequestClose(std::uint16_t code, std::string reason) override {
    if (closed_ || socket_ <= 0) return;
    emscripten_websocket_close(socket_, code, reason.empty() ? nullptr : reason.c_str());
  }

  void Abort() noexcept override {
    if (closed_) return;
    closed_ = true;
    connect_timer_.Cancel();
    drain_timer_.Cancel();
    FailPendingDrains(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "Browser WebSocket aborted."});
    DestroySocket();
  }

  std::size_t PlatformBufferedSendBytes() const noexcept override {
    if (closed_ || socket_ <= 0) return 0;
    std::size_t pending = 0;
    if (emscripten_websocket_get_buffered_amount(socket_, &pending) == EMSCRIPTEN_RESULT_SUCCESS) {
      return pending;
    }
    return 0;
  }

private:
  void ScheduleDrainPoll() {
    if (drain_poll_active_ || closed_ || pending_drain_sends_.empty()) return;
    drain_poll_active_ = true;
    auto self = shared_from_this();
    drain_timer_ = DeadlineTimer::Start(std::chrono::milliseconds(16), [self]() {
      self->drain_poll_active_ = false;
      if (self->closed_) return;
      const std::size_t low_water = std::max<std::size_t>(1, self->options_.limits.send_queue_bytes / 2);
      if (self->PlatformBufferedSendBytes() <= low_water) {
        std::deque<std::uint64_t> ready;
        ready.swap(self->pending_drain_sends_);
        for (std::uint64_t id : ready) {
          self->observer_->OnSendCompleted(id, WebSocketResult<void>::Success());
        }
      } else {
        self->ScheduleDrainPoll();
      }
    });
  }

  void FailPendingDrains(const WebSocketError& err) {
    std::deque<std::uint64_t> leftover;
    leftover.swap(pending_drain_sends_);
    for (std::uint64_t id : leftover) {
      observer_->OnSendCompleted(id, WebSocketResult<void>::Failure(err));
    }
  }

  void DestroySocket() noexcept {
    const EMSCRIPTEN_WEBSOCKET_T sock = std::exchange(socket_, 0);
    if (sock > 0) {
      emscripten_websocket_close(sock, CloseCode::Normal, nullptr);
      // emscripten_websocket_delete detaches all callbacks before dropping callback_self_.
      emscripten_websocket_delete(sock);
    }
    auto release = std::exchange(callback_self_, nullptr);
    (void)release;
  }

  void FailConnect(WebSocketError err) {
    closed_ = true;
    connect_timer_.Cancel();
    drain_timer_.Cancel();
    auto completion = std::exchange(connect_completion_, std::nullopt);
    DestroySocket();
    if (completion) {
      completion->Complete(WebSocketResult<BackendOpenResult>::Failure(std::move(err)));
    }
  }

  static bool OnOpen(int, const EmscriptenWebSocketOpenEvent*, void* user) {
    auto* self = static_cast<WebBrowserTransport*>(user);
    if (!self || self->closed_ || self->opened_) return false;
    self->connect_timer_.Cancel();

    std::string negotiated;
    int proto_len = 0;
    if (emscripten_websocket_get_protocol_length(self->socket_, &proto_len) == EMSCRIPTEN_RESULT_SUCCESS &&
        proto_len > 1) {
      std::string buf(static_cast<std::size_t>(proto_len), '\0');
      if (emscripten_websocket_get_protocol(self->socket_, buf.data(), proto_len) == EMSCRIPTEN_RESULT_SUCCESS) {
        if (!buf.empty() && buf.back() == '\0') buf.pop_back();
        negotiated = std::move(buf);
      }
    }

    self->opened_ = true;
    HandshakeInfo info{
        .url = self->url_.normalized_url,
        .subprotocol = std::move(negotiated),
        .headers = {},
    };
    auto completion = std::exchange(self->connect_completion_, std::nullopt);
    if (completion) {
      completion->Complete(WebSocketResult<BackendOpenResult>::Success(BackendOpenResult{
          .transport = self->shared_from_this(),
          .handshake = std::move(info),
      }));
    }
    return false;
  }

  static bool OnError(int, const EmscriptenWebSocketErrorEvent*, void* user) {
    auto* self = static_cast<WebBrowserTransport*>(user);
    if (!self || self->closed_) return false;
    // Browsers fire onerror right before onclose; record error flag and let OnClose supply close code.
    self->saw_error_ = true;
    return false;
  }

  static bool OnClose(int, const EmscriptenWebSocketCloseEvent* event, void* user) {
    auto* self = static_cast<WebBrowserTransport*>(user);
    if (!self || self->closed_) return false;
    auto keep_alive = self->shared_from_this();

    const std::uint16_t code = event ? static_cast<std::uint16_t>(event->code) : CloseCode::AbnormalClosure;
    const bool clean = event ? event->wasClean : false;
    const std::string reason = event ? std::string(event->reason) : std::string{};

    if (!self->opened_) {
      self->FailConnect(WebSocketError{
          .code = WebSocketErrorCode::ConnectionFailed,
          .close_code = code,
          .message = reason.empty()
                         ? ("Browser WebSocket handshake failed (close code " + std::to_string(code) + ").")
                         : ("Browser WebSocket handshake failed: " + reason),
      });
      return false;
    }

    self->closed_ = true;
    self->connect_timer_.Cancel();
    self->drain_timer_.Cancel();
    self->FailPendingDrains(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "Browser WebSocket closed."});
    self->DestroySocket();

    if (self->saw_error_ && !clean) {
      self->observer_->OnError(WebSocketError{
          .code = WebSocketErrorCode::Io,
          .close_code = code,
          .message = reason.empty()
                         ? ("Browser WebSocket disconnected abnormally (code " + std::to_string(code) + ").")
                         : reason,
      });
    } else {
      self->observer_->OnClose(CloseInfo{.code = code, .reason = reason, .was_clean = clean});
    }
    return false;
  }

  static bool OnMessage(int, const EmscriptenWebSocketMessageEvent* event, void* user) {
    auto* self = static_cast<WebBrowserTransport*>(user);
    if (!self || self->closed_ || !event) return false;
    auto keep_alive = self->shared_from_this();

    std::size_t payload_bytes = static_cast<std::size_t>(event->numBytes);
    if (event->isText && payload_bytes > 0 && event->data[payload_bytes - 1] == 0) {
      --payload_bytes;
    }

    if (payload_bytes > self->options_.limits.max_message_bytes) {
      self->closed_ = true;
      self->drain_timer_.Cancel();
      if (self->socket_ > 0) {
        emscripten_websocket_close(self->socket_, CloseCode::MessageTooBig, "Message too large");
      }
      self->FailPendingDrains(WebSocketError{
          .code = WebSocketErrorCode::MessageTooLarge,
          .close_code = CloseCode::MessageTooBig,
          .message = "Incoming browser WebSocket message exceeded max_message_bytes limit.",
      });
      self->DestroySocket();
      self->observer_->OnError(WebSocketError{
          .code = WebSocketErrorCode::MessageTooLarge,
          .close_code = CloseCode::MessageTooBig,
          .message = "Incoming browser WebSocket message exceeded max_message_bytes limit.",
      });
      return false;
    }

    // Browser push cannot pause TCP reads; if the receive queue is already saturated, fail safely to prevent OOM.
    if (self->receive_backpressure_active_) {
      self->closed_ = true;
      self->drain_timer_.Cancel();
      if (self->socket_ > 0) {
        emscripten_websocket_close(self->socket_, CloseCode::PolicyViolation, "Receive buffer limit exceeded");
      }
      const WebSocketError err{
          .code = WebSocketErrorCode::BackpressureExceeded,
          .close_code = CloseCode::PolicyViolation,
          .message = "Browser WebSocket receive queue exceeded configured backpressure limit.",
      };
      self->FailPendingDrains(err);
      self->DestroySocket();
      self->observer_->OnError(err);
      return false;
    }

    Message msg;
    if (event->isText) {
      std::string text(reinterpret_cast<const char*>(event->data), payload_bytes);
      msg = Message::Text(std::move(text));
    } else {
      Bytes bytes(payload_bytes);
      if (payload_bytes > 0) {
        std::memcpy(bytes.data(), event->data, payload_bytes);
      }
      msg = Message::Binary(std::move(bytes));
    }

    if (self->observer_->OnMessage(std::move(msg))) {
      self->receive_backpressure_active_ = true;
    }
    return false;
  }

  ParsedUrl url_;
  ConnectOptions options_;
  std::shared_ptr<BackendObserver> observer_;
  std::optional<CallbackCompletion<WebSocketResult<BackendOpenResult>>> connect_completion_;

  EMSCRIPTEN_WEBSOCKET_T socket_ = 0;
  std::shared_ptr<WebBrowserTransport> callback_self_;
  bool opened_ = false;
  bool closed_ = false;
  bool saw_error_ = false;
  bool receive_backpressure_active_ = false;

  DeadlineTimer connect_timer_;
  DeadlineTimer drain_timer_;
  bool drain_poll_active_ = false;
  std::deque<std::uint64_t> pending_drain_sends_;
};

} // namespace

Capabilities QueryPlatformCapabilities() noexcept {
  return Capabilities{
      .client = emscripten_websocket_is_supported() ? CapabilityStatus::Available : CapabilityStatus::Unsupported,
      .custom_headers = CapabilityStatus::Unsupported,
      .custom_proxy = CapabilityStatus::Unsupported,
      .protocol_ping = CapabilityStatus::Unsupported,
      .protocol_heartbeat = CapabilityStatus::Unsupported,
      .response_headers = CapabilityStatus::Unsupported,
      .http_failure_status = CapabilityStatus::Unsupported,
      .permessage_deflate = CapabilityStatus::Unsupported,
  };
}

void InstallPlatformHooks(ApplicationContext&) {}

Task<WebSocketResult<BackendOpenResult>> PlatformConnectAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer) {
  // Fail-fast on capabilities restricted by the browser WebSocket security model.
  if (!options.headers.empty()) {
    co_return WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
        .code = WebSocketErrorCode::Unsupported,
        .message = "Browser native WebSocket does not support custom opening handshake HTTP headers.",
    });
  }
  if (options.proxy.mode != HttpProxyMode::System) {
    co_return WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
        .code = WebSocketErrorCode::Unsupported,
        .message = "Browser native WebSocket only supports HttpProxyMode::System.",
    });
  }
  if (options.heartbeat.interval.has_value()) {
    co_return WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
        .code = WebSocketErrorCode::Unsupported,
        .message = "Browser native WebSocket does not support RFC 6455 ProtocolHeartbeat; use ReconnectingWebSocket ApplicationHeartbeat.",
    });
  }

  auto url_ptr = std::make_shared<ParsedUrl>(std::move(url));
  auto opts_ptr = std::make_shared<ConnectOptions>(std::move(options));
  co_return co_await AwaitCallback<WebSocketResult<BackendOpenResult>>(
      [url_ptr, opts_ptr, observer = std::move(observer)](
          CallbackCompletion<WebSocketResult<BackendOpenResult>> completion) mutable {
        auto transport = std::make_shared<WebBrowserTransport>(std::move(*url_ptr), std::move(*opts_ptr),
                                                               std::move(observer), std::move(completion));
        transport->StartConnect();
        return std::function<void()>([transport]() { transport->CancelConnect(); });
      });
}

} // namespace huxerui::websocket::detail

#endif // defined(__EMSCRIPTEN__)
