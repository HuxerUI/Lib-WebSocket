#include "websocket_internal.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <utility>

namespace huxerui::websocket {
namespace detail {

namespace {

bool DefaultShouldReconnect(const std::variant<WebSocketError, CloseInfo>& cause) noexcept {
  if (const auto* close = std::get_if<CloseInfo>(&cause)) {
    return close->code != CloseCode::Normal;
  }
  const auto& error = std::get<WebSocketError>(cause);
  switch (error.code) {
    case WebSocketErrorCode::InvalidArgument:
    case WebSocketErrorCode::Unsupported:
      return false;
    default:
      return true;
  }
}

bool IsApplicationInBackground() noexcept {
  try {
    return UseApplication().LifecycleState() == ApplicationLifecycleState::Background;
  } catch (...) {
    return false;
  }
}

} // namespace

ReconnectingSessionState::ReconnectingSessionState(std::shared_ptr<ClientState> client,
                                                   ConnectOptions base_options,
                                                   ReconnectPolicy policy)
    : client_(std::move(client)), base_options_(std::move(base_options)), policy_(std::move(policy)) {}

ReconnectingSessionState::~ReconnectingSessionState() {
  std::shared_ptr<ConnectionState> conn;
  std::optional<CallbackCompletion<void>> sleep_wake;
  DeadlineTimer ping_t;
  DeadlineTimer pong_t;
  {
    std::scoped_lock lock(mutex_);
    closed_ = true;
    state_ = SessionState::Closed;
    conn = std::exchange(active_connection_, nullptr);
    sleep_wake = std::exchange(sleep_wake_, std::nullopt);
    ping_t = std::move(hb_ping_timer_);
    pong_t = std::move(hb_pong_timer_);
  }
  ping_t.Cancel();
  pong_t.Cancel();
  if (conn) conn->Abort();
  if (sleep_wake) sleep_wake->Complete();
}

SessionState ReconnectingSessionState::State() const noexcept {
  std::scoped_lock lock(mutex_);
  return state_;
}

bool ReconnectingSessionState::ShouldReconnect(const std::variant<WebSocketError, CloseInfo>& cause) const {
  if (policy_.should_reconnect) {
    return policy_.should_reconnect(cause);
  }
  return DefaultShouldReconnect(cause);
}

std::chrono::milliseconds ReconnectingSessionState::ComputeBackoffDelay(std::size_t attempt) {
  const auto initial_ms = std::max<std::int64_t>(1, policy_.backoff.initial_delay.count());
  const auto max_ms = std::max<std::int64_t>(initial_ms, policy_.backoff.max_delay.count());
  const double mult = std::max(1.0, policy_.backoff.multiplier);
  const double exponent = static_cast<double>(attempt > 0 ? attempt - 1 : 0);
  double base = static_cast<double>(initial_ms) * std::pow(mult, std::min(exponent, 30.0));
  if (!std::isfinite(base) || base > static_cast<double>(max_ms)) {
    base = static_cast<double>(max_ms);
  }

  const double jitter = std::clamp(policy_.backoff.jitter_ratio, 0.0, 1.0);
  if (jitter > 0.0) {
    thread_local std::mt19937_64 rng([] {
      std::random_device rd;
      return (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    }());
    std::uniform_real_distribution<double> dist(1.0 - jitter, 1.0 + jitter);
    base *= dist(rng);
  }

  const auto clamped = std::clamp<std::int64_t>(static_cast<std::int64_t>(std::llround(base)), 0, max_ms);
  return std::chrono::milliseconds(clamped);
}

void ReconnectingSessionState::StartAppHeartbeatLocked(const std::shared_ptr<ConnectionState>& conn) {
  StopAppHeartbeatLocked();
  hb_ping_in_flight_ = false;
  hb_timed_out_ = false;
  if (!policy_.app_heartbeat) {
    return;
  }
  ArmAppHeartbeatLocked(conn);
}

void ReconnectingSessionState::ArmAppHeartbeatLocked(const std::shared_ptr<ConnectionState>& conn) {
  if (!policy_.app_heartbeat || closed_ || active_connection_ != conn) {
    return;
  }
  const auto interval = policy_.app_heartbeat->interval;
  const auto timeout = policy_.app_heartbeat->timeout;
  auto make_ping = policy_.app_heartbeat->make_ping;
  std::weak_ptr<ReconnectingSessionState> weak_self = shared_from_this();

  hb_ping_timer_ = DeadlineTimer::Start(interval, [weak_self, conn, timeout, make_ping = std::move(make_ping)]() {
    auto self = weak_self.lock();
    if (!self) return;

    Message ping_msg;
    {
      std::scoped_lock lock(self->mutex_);
      if (self->closed_ || self->active_connection_ != conn) {
        return;
      }
      self->hb_ping_in_flight_ = true;
      ping_msg = make_ping();
    }

    auto sent = conn->TrySend(std::move(ping_msg));
    if (!sent.Succeeded()) {
      {
        std::scoped_lock lock(self->mutex_);
        if (self->active_connection_ == conn) {
          self->hb_timed_out_ = true;
        }
      }
      conn->Abort();
      return;
    }

    std::scoped_lock lock(self->mutex_);
    if (self->closed_ || self->active_connection_ != conn || !self->hb_ping_in_flight_) {
      return;
    }
    self->hb_pong_timer_ = DeadlineTimer::Start(timeout, [weak_self, conn]() {
      auto self2 = weak_self.lock();
      if (!self2) return;
      bool should_abort = false;
      {
        std::scoped_lock lock2(self2->mutex_);
        if (!self2->closed_ && self2->active_connection_ == conn && self2->hb_ping_in_flight_) {
          self2->hb_timed_out_ = true;
          should_abort = true;
        }
      }
      if (should_abort) {
        conn->Abort();
      }
    });
  });
}

void ReconnectingSessionState::StopAppHeartbeatLocked() noexcept {
  hb_ping_timer_.Cancel();
  hb_pong_timer_.Cancel();
  hb_ping_in_flight_ = false;
}

Task<void> ReconnectingSessionState::WaitBackoffOrTriggerAsync(std::chrono::milliseconds delay) {
  auto self = shared_from_this();
  co_await AwaitCallback<void>([self, delay](CallbackCompletion<void> completion) {
    {
      std::scoped_lock lock(self->mutex_);
      if (self->closed_ || self->trigger_reconnect_) {
        self->trigger_reconnect_ = false;
        completion.Complete();
        return std::function<void()>{};
      }
      self->sleep_wake_ = completion;
    }

    auto timer = std::make_shared<DeadlineTimer>(DeadlineTimer::Start(delay, [self]() {
      std::optional<CallbackCompletion<void>> wake;
      {
        std::scoped_lock lock(self->mutex_);
        wake = std::exchange(self->sleep_wake_, std::nullopt);
      }
      if (wake) {
        wake->Complete();
      }
    }));

    return std::function<void()>([self, timer]() {
      timer->Cancel();
      std::scoped_lock lock(self->mutex_);
      self->sleep_wake_.reset();
    });
  });
}

Task<void> ReconnectingSessionState::WaitUntilForegroundAsync() {
  if (!policy_.pause_in_background) {
    co_return;
  }
  while (IsApplicationInBackground()) {
    {
      std::scoped_lock lock(mutex_);
      if (closed_ || trigger_reconnect_) {
        trigger_reconnect_ = false;
        co_return;
      }
    }
    co_await WaitBackoffOrTriggerAsync(std::chrono::milliseconds(250));
  }
}

Task<WebSocketResult<SessionEvent>> ReconnectingSessionState::NextEventAsync() {
  {
    std::scoped_lock lock(mutex_);
    if (next_event_busy_) {
      co_return WebSocketResult<SessionEvent>::Failure(
          WebSocketError{.code = WebSocketErrorCode::Busy,
                         .message = "Another NextEventAsync() call is already pending on this session."});
    }
    if (closed_) {
      co_return WebSocketResult<SessionEvent>::Failure(
          WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is closed."});
    }
    next_event_busy_ = true;
  }

  struct BusyGuard {
    std::shared_ptr<ReconnectingSessionState> self;
    ~BusyGuard() {
      std::scoped_lock lock(self->mutex_);
      self->next_event_busy_ = false;
    }
  } busy_guard{shared_from_this()};

  if (policy_.app_heartbeat) {
    const auto& hb = *policy_.app_heartbeat;
    if (hb.interval.count() <= 0 || hb.timeout.count() <= 0 || !hb.make_ping || !hb.is_pong) {
      std::scoped_lock lock(mutex_);
      closed_ = true;
      state_ = SessionState::Closed;
      co_return WebSocketResult<SessionEvent>::Failure(WebSocketError{
          .code = WebSocketErrorCode::InvalidArgument,
          .message = "ApplicationHeartbeat requires positive interval/timeout and non-empty make_ping/is_pong.",
      });
    }
  }

  while (true) {
    std::optional<ReconnectingEvent> pending_reconnecting;
    std::optional<std::chrono::milliseconds> backoff_wait;
    std::shared_ptr<ConnectionState> conn;
    {
      std::scoped_lock lock(mutex_);
      if (closed_) {
        co_return WebSocketResult<SessionEvent>::Failure(
            WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is closed."});
      }
      if (pending_reconnecting_event_) {
        pending_reconnecting = std::exchange(pending_reconnecting_event_, std::nullopt);
        pending_backoff_delay_ = pending_reconnecting->delay;
      } else {
        backoff_wait = std::exchange(pending_backoff_delay_, std::nullopt);
        conn = active_connection_;
      }
    }

    if (pending_reconnecting) {
      co_return WebSocketResult<SessionEvent>::Success(SessionEvent{*pending_reconnecting});
    }

    if (backoff_wait) {
      co_await WaitUntilForegroundAsync();
      {
        std::scoped_lock lock(mutex_);
        if (closed_) {
          co_return WebSocketResult<SessionEvent>::Failure(
              WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is closed."});
        }
      }
      co_await WaitBackoffOrTriggerAsync(*backoff_wait);
      {
        std::scoped_lock lock(mutex_);
        if (closed_) {
          co_return WebSocketResult<SessionEvent>::Failure(
              WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is closed."});
        }
      }
    }

    // Connect or reconnect when no active connection is present.
    if (!conn) {
      std::size_t attempt = 0;
      {
        std::scoped_lock lock(mutex_);
        if (closed_) {
          co_return WebSocketResult<SessionEvent>::Failure(
              WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is closed."});
        }
        attempt = consecutive_attempts_;
        state_ = (attempt == 0) ? SessionState::Connecting : SessionState::Reconnecting;
      }

      auto schedule_failure = [this](std::variant<WebSocketError, CloseInfo> cause) -> SessionEvent {
        bool will_reconnect = false;
        {
          std::scoped_lock lock(mutex_);
          const bool within_limit =
              !policy_.backoff.max_attempts || (consecutive_attempts_ < *policy_.backoff.max_attempts);
          will_reconnect = !closed_ && within_limit && ShouldReconnect(cause);
          if (will_reconnect) {
            ++consecutive_attempts_;
            const auto delay = ComputeBackoffDelay(consecutive_attempts_);
            state_ = SessionState::Reconnecting;
            pending_reconnecting_event_ = ReconnectingEvent{.next_attempt = consecutive_attempts_, .delay = delay};
          } else {
            closed_ = true;
            state_ = SessionState::Closed;
          }
        }
        return DisconnectedEvent{.cause = std::move(cause), .will_reconnect = will_reconnect};
      };

      ConnectOptions options = base_options_;
      if (policy_.prepare_connect) {
        auto prepared = co_await policy_.prepare_connect(attempt);
        if (!prepared.Succeeded()) {
          co_return WebSocketResult<SessionEvent>::Success(schedule_failure(std::move(prepared).Error()));
        }
        options = std::move(prepared).Value();
      }

      auto opened = co_await client_->ConnectAsync(std::move(options));
      if (!opened.Succeeded()) {
        co_return WebSocketResult<SessionEvent>::Success(schedule_failure(std::move(opened).Error()));
      }

      WebSocket ws = std::move(opened).Value();
      HandshakeInfo handshake = ws.Handshake();
      std::size_t succeeded_attempt = 0;
      {
        std::scoped_lock lock(mutex_);
        if (closed_) {
          ws.Abort();
          co_return WebSocketResult<SessionEvent>::Failure(
              WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is closed."});
        }
        succeeded_attempt = consecutive_attempts_;
        consecutive_attempts_ = 0;
        active_connection_ = std::exchange(ws.state_, nullptr);
        state_ = SessionState::Connected;
        StartAppHeartbeatLocked(active_connection_);
      }
      co_return WebSocketResult<SessionEvent>::Success(
          SessionEvent{ConnectedEvent{.handshake = std::move(handshake), .attempt = succeeded_attempt}});
    }

    // Connected: receive next message or close/error.
    auto received = co_await conn->ReceiveAsync();
    if (received.Succeeded()) {
      if (auto* msg = std::get_if<Message>(&received.Value())) {
        if (policy_.app_heartbeat && policy_.app_heartbeat->is_pong(*msg)) {
          std::scoped_lock lock(mutex_);
          if (active_connection_ == conn) {
            hb_ping_in_flight_ = false;
            hb_pong_timer_.Cancel();
            ArmAppHeartbeatLocked(conn);
          }
          continue; // Swallow application heartbeat pong.
        }
        co_return WebSocketResult<SessionEvent>::Success(SessionEvent{std::move(*msg)});
      }

      auto close_info = std::get<CloseInfo>(std::move(received).Value());
      std::variant<WebSocketError, CloseInfo> cause = std::move(close_info);
      bool will_reconnect = false;
      {
        std::scoped_lock lock(mutex_);
        const bool timed_out = hb_timed_out_;
        StopAppHeartbeatLocked();
        if (active_connection_ == conn) {
          active_connection_.reset();
        }
        if (timed_out) {
          cause = WebSocketError{
              .code = WebSocketErrorCode::Timeout,
              .message = "Application heartbeat pong timed out.",
          };
        }
        const bool within_limit =
            !policy_.backoff.max_attempts || (consecutive_attempts_ < *policy_.backoff.max_attempts);
        will_reconnect = !closed_ && within_limit && ShouldReconnect(cause);
        if (will_reconnect) {
          ++consecutive_attempts_;
          const auto delay = ComputeBackoffDelay(consecutive_attempts_);
          state_ = SessionState::Reconnecting;
          pending_reconnecting_event_ = ReconnectingEvent{.next_attempt = consecutive_attempts_, .delay = delay};
        } else {
          closed_ = true;
          state_ = SessionState::Closed;
        }
      }
      co_return WebSocketResult<SessionEvent>::Success(
          SessionEvent{DisconnectedEvent{.cause = std::move(cause), .will_reconnect = will_reconnect}});
    }

    // Receive returned error.
    std::variant<WebSocketError, CloseInfo> cause = std::move(received).Error();
    bool will_reconnect = false;
    {
      std::scoped_lock lock(mutex_);
      const bool timed_out = hb_timed_out_;
      StopAppHeartbeatLocked();
      if (active_connection_ == conn) {
        active_connection_.reset();
      }
      if (timed_out) {
        cause = WebSocketError{
            .code = WebSocketErrorCode::Timeout,
            .message = "Application heartbeat pong timed out.",
        };
      }
      const bool within_limit =
          !policy_.backoff.max_attempts || (consecutive_attempts_ < *policy_.backoff.max_attempts);
      will_reconnect = !closed_ && within_limit && ShouldReconnect(cause);
      if (will_reconnect) {
        ++consecutive_attempts_;
        const auto delay = ComputeBackoffDelay(consecutive_attempts_);
        state_ = SessionState::Reconnecting;
        pending_reconnecting_event_ = ReconnectingEvent{.next_attempt = consecutive_attempts_, .delay = delay};
      } else {
        closed_ = true;
        state_ = SessionState::Closed;
      }
    }
    co_return WebSocketResult<SessionEvent>::Success(
        SessionEvent{DisconnectedEvent{.cause = std::move(cause), .will_reconnect = will_reconnect}});
  }
}

Task<WebSocketResult<void>> ReconnectingSessionState::SendAsync(Message message) {
  std::shared_ptr<ConnectionState> conn;
  {
    std::scoped_lock lock(mutex_);
    if (closed_ || !active_connection_) {
      co_return WebSocketResult<void>::Failure(
          WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is not connected."});
    }
    conn = active_connection_;
  }
  co_return co_await conn->SendAsync(std::move(message));
}

WebSocketResult<void> ReconnectingSessionState::TrySend(Message message) {
  std::shared_ptr<ConnectionState> conn;
  {
    std::scoped_lock lock(mutex_);
    if (closed_ || !active_connection_) {
      return WebSocketResult<void>::Failure(
          WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is not connected."});
    }
    conn = active_connection_;
  }
  return conn->TrySend(std::move(message));
}

void ReconnectingSessionState::TriggerReconnect() noexcept {
  std::optional<CallbackCompletion<void>> wake;
  {
    std::scoped_lock lock(mutex_);
    if (closed_) return;
    trigger_reconnect_ = true;
    wake = std::exchange(sleep_wake_, std::nullopt);
  }
  if (wake) {
    wake->Complete();
  }
}

Task<void> ReconnectingSessionState::CloseAsync(std::uint16_t code, std::string reason) {
  std::shared_ptr<ConnectionState> conn;
  std::optional<CallbackCompletion<void>> wake;
  {
    std::scoped_lock lock(mutex_);
    closed_ = true;
    state_ = SessionState::Closed;
    StopAppHeartbeatLocked();
    conn = std::exchange(active_connection_, nullptr);
    wake = std::exchange(sleep_wake_, std::nullopt);
  }
  if (wake) {
    wake->Complete();
  }
  if (conn) {
    (void)co_await conn->CloseAsync(code, std::move(reason), std::chrono::seconds(5));
  }
}

} // namespace detail

// -----------------------------------------------------------------------------
// ReconnectingWebSocket public handle
// -----------------------------------------------------------------------------

ReconnectingWebSocket::ReconnectingWebSocket(std::shared_ptr<detail::ReconnectingSessionState> state) noexcept
    : state_(std::move(state)) {}

ReconnectingWebSocket::ReconnectingWebSocket(ReconnectingWebSocket&& other) noexcept
    : state_(std::exchange(other.state_, nullptr)) {}

ReconnectingWebSocket& ReconnectingWebSocket::operator=(ReconnectingWebSocket&& other) noexcept {
  if (this != &other) {
    state_ = std::exchange(other.state_, nullptr);
  }
  return *this;
}

ReconnectingWebSocket::~ReconnectingWebSocket() = default;

SessionState ReconnectingWebSocket::State() const noexcept {
  return state_ ? state_->State() : SessionState::Closed;
}

Task<WebSocketResult<SessionEvent>> ReconnectingWebSocket::NextEventAsync() const {
  if (!state_) {
    co_return WebSocketResult<SessionEvent>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is empty."});
  }
  co_return co_await state_->NextEventAsync();
}

Task<WebSocketResult<void>> ReconnectingWebSocket::SendAsync(Message message) const {
  if (!state_) {
    co_return WebSocketResult<void>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is empty."});
  }
  co_return co_await state_->SendAsync(std::move(message));
}

Task<WebSocketResult<void>> ReconnectingWebSocket::SendTextAsync(std::string text) const {
  return SendAsync(Message::Text(std::move(text)));
}

Task<WebSocketResult<void>> ReconnectingWebSocket::SendBinaryAsync(Bytes data) const {
  return SendAsync(Message::Binary(std::move(data)));
}

WebSocketResult<void> ReconnectingWebSocket::TrySend(Message message) const {
  if (!state_) {
    return WebSocketResult<void>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "ReconnectingWebSocket is empty."});
  }
  return state_->TrySend(std::move(message));
}

void ReconnectingWebSocket::TriggerReconnect() const noexcept {
  if (state_) {
    state_->TriggerReconnect();
  }
}

Task<void> ReconnectingWebSocket::CloseAsync(std::uint16_t code, std::string reason) const {
  if (!state_) {
    co_return;
  }
  co_await state_->CloseAsync(code, std::move(reason));
}

} // namespace huxerui::websocket
