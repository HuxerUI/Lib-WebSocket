#include "websocket_internal.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace huxerui::websocket {

// -----------------------------------------------------------------------------
// Capabilities
// -----------------------------------------------------------------------------

Capabilities GetCapabilities() noexcept {
  return detail::QueryPlatformCapabilities();
}

// -----------------------------------------------------------------------------
// Message
// -----------------------------------------------------------------------------

Message Message::Text(std::string utf8) {
  return Message(std::move(utf8));
}

Message Message::Binary(Bytes data) {
  return Message(std::move(data));
}

MessageKind Message::Kind() const noexcept {
  return std::holds_alternative<std::string>(payload_) ? MessageKind::Text : MessageKind::Binary;
}

bool Message::IsText() const noexcept {
  return Kind() == MessageKind::Text;
}

bool Message::IsBinary() const noexcept {
  return Kind() == MessageKind::Binary;
}

std::size_t Message::Size() const noexcept {
  if (const auto* text = std::get_if<std::string>(&payload_)) {
    return text->size();
  }
  return std::get<Bytes>(payload_).size();
}

bool Message::Empty() const noexcept {
  return Size() == 0;
}

std::string_view Message::TextView() const {
  if (const auto* text = std::get_if<std::string>(&payload_)) {
    return *text;
  }
  throw std::logic_error("HuxerUI WebSocket Message does not hold text");
}

std::span<const std::byte> Message::BinaryView() const {
  if (const auto* bytes = std::get_if<Bytes>(&payload_)) {
    return *bytes;
  }
  throw std::logic_error("HuxerUI WebSocket Message does not hold binary data");
}

std::string Message::TakeText() && {
  if (auto* text = std::get_if<std::string>(&payload_)) {
    return std::move(*text);
  }
  throw std::logic_error("HuxerUI WebSocket Message does not hold text");
}

Bytes Message::TakeBinary() && {
  if (auto* bytes = std::get_if<Bytes>(&payload_)) {
    return std::move(*bytes);
  }
  throw std::logic_error("HuxerUI WebSocket Message does not hold binary data");
}

// -----------------------------------------------------------------------------
// detail::ConnectionState
// -----------------------------------------------------------------------------

namespace detail {

namespace {

WebSocketError MakeError(WebSocketErrorCode code, std::string message, int diagnostic = 0,
                         std::optional<int> http_status = std::nullopt,
                         std::optional<std::uint16_t> close_code = std::nullopt) {
  return WebSocketError{
      .code = code,
      .diagnostic_code = diagnostic,
      .http_status = http_status,
      .close_code = close_code,
      .message = std::move(message),
  };
}

} // namespace

ConnectionState::ConnectionState(Limits limits) : limits_(limits) {}

ConnectionState::~ConnectionState() {
  Abort();
}

void ConnectionState::AttachTransport(std::shared_ptr<BackendTransport> transport, HandshakeInfo handshake) {
  std::scoped_lock lock(mutex_);
  transport_ = std::move(transport);
  handshake_ = std::move(handshake);
}

bool ConnectionState::IsOpen() const noexcept {
  std::scoped_lock lock(mutex_);
  return state_ == State::Open && transport_ != nullptr;
}

std::size_t ConnectionState::PendingSendBytes() const noexcept {
  std::scoped_lock lock(mutex_);
  const std::size_t extra = transport_ ? transport_->PlatformBufferedSendBytes() : 0;
  return pending_send_bytes_ + extra;
}

WebSocketResult<void> ConnectionState::ValidateOutgoingMessage(const Message& message) const {
  if (message.IsText() && !IsValidUtf8(message.TextView())) {
    return WebSocketResult<void>::Failure(
        MakeError(WebSocketErrorCode::InvalidArgument, "Outgoing WebSocket text message must be valid UTF-8."));
  }
  return WebSocketResult<void>::Success();
}

void ConnectionState::MaybeResumeReceiveLocked(bool& should_resume) {
  should_resume = false;
  if (!reads_paused_ || state_ == State::Closed || !transport_) {
    return;
  }
  const std::size_t low_bytes = std::max<std::size_t>(1, limits_.receive_queue_bytes / 2);
  const std::size_t low_messages = std::max<std::size_t>(1, limits_.receive_queue_messages / 2);
  if (incoming_bytes_ <= low_bytes && incoming_messages_.size() <= low_messages) {
    reads_paused_ = false;
    should_resume = true;
  }
}

void ConnectionState::DrainBackpressureWaitersLocked(
    std::vector<CallbackCompletion<WebSocketResult<void>>>& ready_waiters) {
  if (state_ != State::Open) {
    return;
  }
  const std::size_t low_water = std::max<std::size_t>(1, limits_.send_queue_bytes / 2);
  if (pending_send_bytes_ > low_water && pending_send_bytes_ >= limits_.send_queue_bytes) {
    return;
  }
  while (!backpressure_waiters_.empty()) {
    if (pending_send_bytes_ > 0 && pending_send_bytes_ >= limits_.send_queue_bytes) {
      break;
    }
    auto waiter = std::move(backpressure_waiters_.front());
    backpressure_waiters_.pop_front();
    ready_waiters.push_back(std::move(waiter.completion));
    // Wake one at a time if a single large message could immediately refill the queue.
    if (pending_send_bytes_ + waiter.message_bytes >= limits_.send_queue_bytes) {
      break;
    }
  }
}

void ConnectionState::FailAllPendingLocked(
    const WebSocketError& error,
    std::optional<CloseInfo> close_info,
    std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>>& recv_waiter,
    std::vector<CallbackCompletion<WebSocketResult<void>>>& send_waiters,
    std::vector<CallbackCompletion<WebSocketResult<void>>>& bp_waiters,
    std::vector<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>>& ping_waiters,
    std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>>& close_waiters) {
  if (incoming_messages_.empty() && receive_waiter_.has_value()) {
    recv_waiter = std::exchange(receive_waiter_, std::nullopt);
    terminal_delivered_ = true;
  }
  for (auto& [id, entry] : in_flight_sends_) {
    if (entry.second) {
      send_waiters.push_back(std::move(*entry.second));
    }
  }
  in_flight_sends_.clear();
  pending_send_bytes_ = 0;

  while (!backpressure_waiters_.empty()) {
    bp_waiters.push_back(std::move(backpressure_waiters_.front().completion));
    backpressure_waiters_.pop_front();
  }

  while (!pending_pings_.empty()) {
    ping_waiters.push_back(std::move(pending_pings_.front().completion));
    pending_pings_.pop_front();
  }

  close_waiters.swap(close_waiters_);
  (void)error;
  (void)close_info;
}

Task<WebSocketResult<ReceiveEvent>> ConnectionState::ReceiveAsync() {
  auto self = shared_from_this();
  return AwaitCallback<WebSocketResult<ReceiveEvent>>([self](CallbackCompletion<WebSocketResult<ReceiveEvent>> completion) {
    bool should_resume = false;
    std::shared_ptr<BackendTransport> transport;
    std::optional<WebSocketResult<ReceiveEvent>> immediate;
    {
      std::scoped_lock lock(self->mutex_);
      if (self->receive_waiter_.has_value()) {
        immediate = WebSocketResult<ReceiveEvent>::Failure(
            MakeError(WebSocketErrorCode::Busy, "Another ReceiveAsync() operation is already pending."));
      } else if (!self->incoming_messages_.empty()) {
        Message msg = std::move(self->incoming_messages_.front());
        self->incoming_messages_.pop_front();
        self->incoming_bytes_ = (self->incoming_bytes_ >= msg.Size()) ? (self->incoming_bytes_ - msg.Size()) : 0;
        self->MaybeResumeReceiveLocked(should_resume);
        transport = self->transport_;
        immediate = WebSocketResult<ReceiveEvent>::Success(ReceiveEvent{std::move(msg)});
      } else if (self->state_ == State::Closed) {
        if (!self->terminal_delivered_) {
          self->terminal_delivered_ = true;
          if (self->terminal_close_.has_value()) {
            immediate = WebSocketResult<ReceiveEvent>::Success(ReceiveEvent{*self->terminal_close_});
          } else if (self->terminal_error_.has_value()) {
            immediate = WebSocketResult<ReceiveEvent>::Failure(*self->terminal_error_);
          } else {
            immediate = WebSocketResult<ReceiveEvent>::Failure(
                MakeError(WebSocketErrorCode::Closed, "WebSocket connection is closed."));
          }
        } else {
          immediate = WebSocketResult<ReceiveEvent>::Failure(
              MakeError(WebSocketErrorCode::Closed, "WebSocket connection is closed."));
        }
      } else {
        self->receive_waiter_ = completion;
      }
    }

    if (should_resume && transport) {
      transport->ResumeReceive();
    }
    if (immediate.has_value()) {
      completion.Complete(std::move(*immediate));
      return std::function<void()>{};
    }

    return std::function<void()>([self]() {
      std::scoped_lock lock(self->mutex_);
      self->receive_waiter_.reset();
    });
  });
}

Task<WebSocketResult<void>> ConnectionState::SendAsync(Message message) {
  auto validated = ValidateOutgoingMessage(message);
  if (!validated.Succeeded()) {
    co_return validated;
  }

  const std::size_t msg_size = message.Size();

  // Wait for outbound backpressure slot if queue is currently at or above send_queue_bytes.
  while (true) {
    bool need_wait = false;
    {
      std::scoped_lock lock(mutex_);
      if (state_ != State::Open || !transport_) {
        co_return WebSocketResult<void>::Failure(
            MakeError(WebSocketErrorCode::Closed, "Cannot send on a closing or closed WebSocket."));
      }
      if (pending_send_bytes_ > 0 && pending_send_bytes_ >= limits_.send_queue_bytes) {
        need_wait = true;
      }
    }
    if (!need_wait) {
      break;
    }

    auto self = shared_from_this();
    auto bp_result = co_await AwaitCallback<WebSocketResult<void>>(
        [self, msg_size](CallbackCompletion<WebSocketResult<void>> completion) {
          std::uint64_t waiter_id = 0;
          {
            std::scoped_lock lock(self->mutex_);
            if (self->state_ != State::Open || !self->transport_) {
              completion.Complete(WebSocketResult<void>::Failure(
                  MakeError(WebSocketErrorCode::Closed, "Cannot send on a closing or closed WebSocket.")));
              return std::function<void()>{};
            }
            if (self->pending_send_bytes_ == 0 || self->pending_send_bytes_ < self->limits_.send_queue_bytes) {
              completion.Complete(WebSocketResult<void>::Success());
              return std::function<void()>{};
            }
            waiter_id = self->next_send_id_++;
            self->backpressure_waiters_.push_back(PendingBackpressureSend{
                .id = waiter_id,
                .message_bytes = msg_size,
                .completion = completion,
            });
          }
          return std::function<void()>([self, waiter_id]() {
            std::scoped_lock lock(self->mutex_);
            auto it = std::find_if(self->backpressure_waiters_.begin(), self->backpressure_waiters_.end(),
                                   [waiter_id](const PendingBackpressureSend& w) { return w.id == waiter_id; });
            if (it != self->backpressure_waiters_.end()) {
              self->backpressure_waiters_.erase(it);
            }
          });
        });

    if (!bp_result.Succeeded()) {
      co_return bp_result;
    }
  }

  // Submit the message to the platform backend and await completion.
  auto self = shared_from_this();
  auto owned_msg = std::make_shared<Message>(std::move(message));
  co_return co_await AwaitCallback<WebSocketResult<void>>(
      [self, owned_msg, msg_size](CallbackCompletion<WebSocketResult<void>> completion) {
        std::shared_ptr<BackendTransport> transport;
        std::uint64_t send_id = 0;
        {
          std::scoped_lock lock(self->mutex_);
          if (self->state_ != State::Open || !self->transport_) {
            completion.Complete(WebSocketResult<void>::Failure(
                MakeError(WebSocketErrorCode::Closed, "Cannot send on a closing or closed WebSocket.")));
            return std::function<void()>{};
          }
          send_id = self->next_send_id_++;
          self->pending_send_bytes_ += msg_size;
          self->in_flight_sends_.emplace(
              send_id, std::make_pair(msg_size, std::optional<CallbackCompletion<WebSocketResult<void>>>(completion)));
          transport = self->transport_;
        }

        transport->SubmitSend(send_id, std::move(*owned_msg));
        return std::function<void()>{};
      });
}

WebSocketResult<void> ConnectionState::TrySend(Message message) {
  auto validated = ValidateOutgoingMessage(message);
  if (!validated.Succeeded()) {
    return validated;
  }

  const std::size_t msg_size = message.Size();
  std::shared_ptr<BackendTransport> transport;
  std::uint64_t send_id = 0;
  {
    std::scoped_lock lock(mutex_);
    if (state_ != State::Open || !transport_) {
      return WebSocketResult<void>::Failure(
          MakeError(WebSocketErrorCode::Closed, "Cannot send on a closing or closed WebSocket."));
    }
    const std::size_t current_bytes = pending_send_bytes_ + transport_->PlatformBufferedSendBytes();
    if (current_bytes > 0 && (current_bytes >= limits_.send_queue_bytes ||
                              current_bytes + msg_size > limits_.send_queue_bytes)) {
      return WebSocketResult<void>::Failure(
          MakeError(WebSocketErrorCode::BackpressureExceeded, "WebSocket outbound send queue is full."));
    }
    send_id = next_send_id_++;
    pending_send_bytes_ += msg_size;
    in_flight_sends_.emplace(
        send_id, std::make_pair(msg_size, std::optional<CallbackCompletion<WebSocketResult<void>>>{}));
    transport = transport_;
  }

  transport->SubmitSend(send_id, std::move(message));
  return WebSocketResult<void>::Success();
}

Task<WebSocketResult<std::chrono::milliseconds>> ConnectionState::PingAsync(Bytes payload,
                                                                            std::chrono::milliseconds timeout) {
  if (payload.size() > 125) {
    co_return WebSocketResult<std::chrono::milliseconds>::Failure(
        MakeError(WebSocketErrorCode::InvalidArgument, "RFC 6455 Ping payload must not exceed 125 bytes."));
  }
  if (timeout.count() <= 0) {
    co_return WebSocketResult<std::chrono::milliseconds>::Failure(
        MakeError(WebSocketErrorCode::InvalidArgument, "Ping timeout must be positive."));
  }

  auto self = shared_from_this();
  auto payload_ptr = std::make_shared<Bytes>(std::move(payload));
  co_return co_await AwaitCallback<WebSocketResult<std::chrono::milliseconds>>(
      [self, payload_ptr, timeout](CallbackCompletion<WebSocketResult<std::chrono::milliseconds>> completion) {
        std::shared_ptr<BackendTransport> transport;
        std::uint64_t ping_id = 0;
        {
          std::scoped_lock lock(self->mutex_);
          if (self->state_ != State::Open || !self->transport_) {
            completion.Complete(WebSocketResult<std::chrono::milliseconds>::Failure(
                MakeError(WebSocketErrorCode::Closed, "Cannot ping a closing or closed WebSocket.")));
            return std::function<void()>{};
          }
          transport = self->transport_;
          ping_id = self->next_ping_id_++;
          self->pending_pings_.push_back(PendingPing{
              .id = ping_id,
              .payload = *payload_ptr,
              .sent_at = std::chrono::steady_clock::now(),
              .completion = completion,
          });
        }

        auto sent = transport->SendPing(*payload_ptr);
        if (!sent.Succeeded()) {
          {
            std::scoped_lock lock(self->mutex_);
            auto it = std::find_if(self->pending_pings_.begin(), self->pending_pings_.end(),
                                   [ping_id](const PendingPing& p) { return p.id == ping_id; });
            if (it != self->pending_pings_.end()) {
              self->pending_pings_.erase(it);
            }
          }
          completion.Complete(WebSocketResult<std::chrono::milliseconds>::Failure(std::move(sent).Error()));
          return std::function<void()>{};
        }

        auto timer = std::make_shared<DeadlineTimer>(DeadlineTimer::Start(timeout, [self, ping_id]() {
          std::optional<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>> timed_out;
          {
            std::scoped_lock lock(self->mutex_);
            auto it = std::find_if(self->pending_pings_.begin(), self->pending_pings_.end(),
                                   [ping_id](const PendingPing& p) { return p.id == ping_id; });
            if (it != self->pending_pings_.end()) {
              timed_out = std::move(it->completion);
              self->pending_pings_.erase(it);
            }
          }
          if (timed_out) {
            timed_out->Complete(WebSocketResult<std::chrono::milliseconds>::Failure(
                MakeError(WebSocketErrorCode::Timeout, "Timed out waiting for WebSocket Pong response.")));
          }
        }));

        return std::function<void()>([self, ping_id, timer]() {
          timer->Cancel();
          std::scoped_lock lock(self->mutex_);
          auto it = std::find_if(self->pending_pings_.begin(), self->pending_pings_.end(),
                                 [ping_id](const PendingPing& p) { return p.id == ping_id; });
          if (it != self->pending_pings_.end()) {
            self->pending_pings_.erase(it);
          }
        });
      });
}

Task<WebSocketResult<CloseInfo>> ConnectionState::CloseAsync(std::uint16_t code, std::string reason,
                                                             std::chrono::milliseconds timeout) {
  auto valid = ValidateCloseArguments(code, reason);
  if (!valid.Succeeded()) {
    co_return WebSocketResult<CloseInfo>::Failure(std::move(valid).Error());
  }
  if (timeout.count() <= 0) {
    co_return WebSocketResult<CloseInfo>::Failure(
        MakeError(WebSocketErrorCode::InvalidArgument, "Close timeout must be positive."));
  }

  auto self = shared_from_this();
  auto reason_ptr = std::make_shared<std::string>(std::move(reason));
  co_return co_await AwaitCallback<WebSocketResult<CloseInfo>>(
      [self, code, reason_ptr, timeout](CallbackCompletion<WebSocketResult<CloseInfo>> completion) {
        std::shared_ptr<BackendTransport> transport;
        bool should_send_close = false;
        std::optional<WebSocketResult<CloseInfo>> immediate;
        {
          std::scoped_lock lock(self->mutex_);
          if (self->state_ == State::Closed) {
            if (self->terminal_close_) {
              immediate = WebSocketResult<CloseInfo>::Success(*self->terminal_close_);
            } else {
              immediate = WebSocketResult<CloseInfo>::Success(
                  CloseInfo{.code = CloseCode::AbnormalClosure, .reason = {}, .was_clean = false});
            }
          } else {
            self->close_waiters_.push_back(completion);
            if (!self->close_requested_) {
              self->close_requested_ = true;
              self->state_ = State::Closing;
              should_send_close = true;
              transport = self->transport_;
            }
          }
        }

        if (immediate) {
          completion.Complete(std::move(*immediate));
          return std::function<void()>{};
        }

        if (should_send_close && transport) {
          transport->RequestClose(code, *reason_ptr);
        }

        auto timer = std::make_shared<DeadlineTimer>(DeadlineTimer::Start(timeout, [self]() {
          std::shared_ptr<BackendTransport> t;
          std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>> waiters;
          {
            std::scoped_lock lock(self->mutex_);
            if (self->state_ == State::Closed) return;
            t = self->transport_;
            waiters.swap(self->close_waiters_);
          }
          if (t) {
            t->Abort();
          }
          const auto err = MakeError(WebSocketErrorCode::Timeout, "WebSocket close handshake timed out.");
          for (auto& w : waiters) {
            w.Complete(WebSocketResult<CloseInfo>::Failure(err));
          }
        }));

        return std::function<void()>([timer]() { timer->Cancel(); });
      });
}

void ConnectionState::Abort() noexcept {
  std::shared_ptr<BackendTransport> transport;
  std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>> recv_waiter;
  std::vector<CallbackCompletion<WebSocketResult<void>>> send_waiters;
  std::vector<CallbackCompletion<WebSocketResult<void>>> bp_waiters;
  std::vector<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>> ping_waiters;
  std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>> close_waiters;
  const WebSocketError aborted_err =
      MakeError(WebSocketErrorCode::Closed, "WebSocket connection was aborted.");
  {
    std::scoped_lock lock(mutex_);
    transport = std::exchange(transport_, nullptr);
    if (state_ == State::Closed) {
      return;
    }
    state_ = State::Closed;
    if (!terminal_close_ && !terminal_error_) {
      terminal_error_ = aborted_err;
    }
    FailAllPendingLocked(aborted_err, std::nullopt, recv_waiter, send_waiters, bp_waiters, ping_waiters, close_waiters);
  }

  if (transport) {
    transport->Abort();
  }
  if (recv_waiter) {
    recv_waiter->Complete(WebSocketResult<ReceiveEvent>::Failure(aborted_err));
  }
  for (auto& w : send_waiters) {
    w.Complete(WebSocketResult<void>::Failure(aborted_err));
  }
  for (auto& w : bp_waiters) {
    w.Complete(WebSocketResult<void>::Failure(aborted_err));
  }
  for (auto& w : ping_waiters) {
    w.Complete(WebSocketResult<std::chrono::milliseconds>::Failure(aborted_err));
  }
  for (auto& w : close_waiters) {
    w.Complete(WebSocketResult<CloseInfo>::Failure(aborted_err));
  }
}

bool ConnectionState::OnMessage(Message message) {
  std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>> direct_waiter;
  bool should_pause = false;
  {
    std::scoped_lock lock(mutex_);
    if (state_ == State::Closed) {
      return false;
    }
    if (incoming_messages_.empty() && receive_waiter_.has_value()) {
      direct_waiter = std::exchange(receive_waiter_, std::nullopt);
    } else {
      incoming_bytes_ += message.Size();
      incoming_messages_.push_back(std::move(message));
      if (incoming_bytes_ >= limits_.receive_queue_bytes ||
          incoming_messages_.size() >= limits_.receive_queue_messages) {
        reads_paused_ = true;
        should_pause = true;
      }
    }
  }
  if (direct_waiter) {
    direct_waiter->Complete(WebSocketResult<ReceiveEvent>::Success(ReceiveEvent{std::move(message)}));
  }
  return should_pause;
}

void ConnectionState::OnClose(CloseInfo info) {
  std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>> recv_waiter;
  std::vector<CallbackCompletion<WebSocketResult<void>>> send_waiters;
  std::vector<CallbackCompletion<WebSocketResult<void>>> bp_waiters;
  std::vector<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>> ping_waiters;
  std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>> close_waiters;
  const WebSocketError closed_err = MakeError(
      WebSocketErrorCode::Closed,
      info.reason.empty() ? "WebSocket connection closed." : "WebSocket connection closed: " + info.reason,
      0, std::nullopt, info.code);
  {
    std::scoped_lock lock(mutex_);
    if (state_ == State::Closed) {
      return;
    }
    state_ = State::Closed;
    terminal_close_ = info;
    FailAllPendingLocked(closed_err, info, recv_waiter, send_waiters, bp_waiters, ping_waiters, close_waiters);
  }

  if (recv_waiter) {
    recv_waiter->Complete(WebSocketResult<ReceiveEvent>::Success(ReceiveEvent{info}));
  }
  for (auto& w : send_waiters) {
    w.Complete(WebSocketResult<void>::Failure(closed_err));
  }
  for (auto& w : bp_waiters) {
    w.Complete(WebSocketResult<void>::Failure(closed_err));
  }
  for (auto& w : ping_waiters) {
    w.Complete(WebSocketResult<std::chrono::milliseconds>::Failure(closed_err));
  }
  for (auto& w : close_waiters) {
    w.Complete(WebSocketResult<CloseInfo>::Success(info));
  }
}

void ConnectionState::OnError(WebSocketError error) {
  std::optional<CallbackCompletion<WebSocketResult<ReceiveEvent>>> recv_waiter;
  std::vector<CallbackCompletion<WebSocketResult<void>>> send_waiters;
  std::vector<CallbackCompletion<WebSocketResult<void>>> bp_waiters;
  std::vector<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>> ping_waiters;
  std::vector<CallbackCompletion<WebSocketResult<CloseInfo>>> close_waiters;
  {
    std::scoped_lock lock(mutex_);
    if (state_ == State::Closed) {
      return;
    }
    state_ = State::Closed;
    terminal_error_ = error;
    FailAllPendingLocked(error, std::nullopt, recv_waiter, send_waiters, bp_waiters, ping_waiters, close_waiters);
  }

  if (recv_waiter) {
    recv_waiter->Complete(WebSocketResult<ReceiveEvent>::Failure(error));
  }
  for (auto& w : send_waiters) {
    w.Complete(WebSocketResult<void>::Failure(error));
  }
  for (auto& w : bp_waiters) {
    w.Complete(WebSocketResult<void>::Failure(error));
  }
  for (auto& w : ping_waiters) {
    w.Complete(WebSocketResult<std::chrono::milliseconds>::Failure(error));
  }
  for (auto& w : close_waiters) {
    w.Complete(WebSocketResult<CloseInfo>::Failure(error));
  }
}

void ConnectionState::OnSendCompleted(std::uint64_t send_id, WebSocketResult<void> result) {
  std::optional<CallbackCompletion<WebSocketResult<void>>> send_completion;
  std::vector<CallbackCompletion<WebSocketResult<void>>> bp_ready;
  {
    std::scoped_lock lock(mutex_);
    auto it = in_flight_sends_.find(send_id);
    if (it != in_flight_sends_.end()) {
      const std::size_t bytes = it->second.first;
      pending_send_bytes_ = (pending_send_bytes_ >= bytes) ? (pending_send_bytes_ - bytes) : 0;
      send_completion = std::move(it->second.second);
      in_flight_sends_.erase(it);
    }
    DrainBackpressureWaitersLocked(bp_ready);
  }
  if (send_completion) {
    send_completion->Complete(std::move(result));
  }
  for (auto& w : bp_ready) {
    w.Complete(WebSocketResult<void>::Success());
  }
}

void ConnectionState::OnPong(Bytes payload) {
  const auto now = std::chrono::steady_clock::now();
  std::optional<CallbackCompletion<WebSocketResult<std::chrono::milliseconds>>> matched;
  std::chrono::milliseconds rtt{0};
  {
    std::scoped_lock lock(mutex_);
    auto it = std::find_if(pending_pings_.begin(), pending_pings_.end(),
                           [&payload](const PendingPing& p) { return p.payload == payload; });
    if (it == pending_pings_.end() && !pending_pings_.empty()) {
      // Some servers echo empty pong or omit payload; fall back to FIFO oldest ping.
      it = pending_pings_.begin();
    }
    if (it != pending_pings_.end()) {
      rtt = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->sent_at);
      if (rtt.count() < 0) rtt = std::chrono::milliseconds(0);
      matched = std::move(it->completion);
      pending_pings_.erase(it);
    }
  }
  if (matched) {
    matched->Complete(WebSocketResult<std::chrono::milliseconds>::Success(rtt));
  }
}

// -----------------------------------------------------------------------------
// detail::ClientState
// -----------------------------------------------------------------------------

ClientState::~ClientState() {
  ShutdownAll();
}

void ClientState::TrackConnection(const std::shared_ptr<ConnectionState>& connection) {
  std::scoped_lock lock(mutex_);
  if (shutdown_) {
    connection->Abort();
    return;
  }
  connections_.erase(
      std::remove_if(connections_.begin(), connections_.end(),
                     [](const std::weak_ptr<ConnectionState>& w) { return w.expired(); }),
      connections_.end());
  connections_.push_back(connection);
}

void ClientState::ShutdownAll() noexcept {
  std::vector<std::shared_ptr<ConnectionState>> live;
  {
    std::scoped_lock lock(mutex_);
    if (shutdown_) return;
    shutdown_ = true;
    for (const auto& weak : connections_) {
      if (auto conn = weak.lock()) {
        live.push_back(std::move(conn));
      }
    }
    connections_.clear();
  }
  for (auto& conn : live) {
    conn->Abort();
  }
}

Task<WebSocketResult<WebSocket>> ClientState::ConnectAsync(ConnectOptions options) {
  auto validated = ValidateConnectOptions(options);
  if (!validated.Succeeded()) {
    co_return WebSocketResult<WebSocket>::Failure(std::move(validated).Error());
  }

  {
    std::scoped_lock lock(mutex_);
    if (shutdown_) {
      co_return WebSocketResult<WebSocket>::Failure(
          MakeError(WebSocketErrorCode::Closed, "WebSocketClient has shut down."));
    }
  }

  auto connection = std::make_shared<ConnectionState>(options.limits);
  auto opened = co_await PlatformConnectAsync(std::move(validated).Value(), std::move(options), connection);
  if (!opened.Succeeded()) {
    co_return WebSocketResult<WebSocket>::Failure(std::move(opened).Error());
  }

  connection->AttachTransport(std::move(opened->transport), std::move(opened->handshake));
  TrackConnection(connection);
  co_return WebSocketResult<WebSocket>::Success(WebSocket(std::move(connection)));
}

std::shared_ptr<WebSocketClient> GetOrCreateDefaultClient() {
  try {
    return UseService<WebSocketClient>();
  } catch (const std::logic_error&) {
    static const auto fallback = std::shared_ptr<WebSocketClient>(new WebSocketClient(std::make_shared<ClientState>()));
    return fallback;
  }
}

} // namespace detail

// -----------------------------------------------------------------------------
// WebSocket public handle
// -----------------------------------------------------------------------------

WebSocket::WebSocket(std::shared_ptr<detail::ConnectionState> state) noexcept : state_(std::move(state)) {}

WebSocket::WebSocket(WebSocket&& other) noexcept : state_(std::exchange(other.state_, nullptr)) {}

WebSocket& WebSocket::operator=(WebSocket&& other) noexcept {
  if (this != &other) {
    if (state_) {
      state_->Abort();
    }
    state_ = std::exchange(other.state_, nullptr);
  }
  return *this;
}

WebSocket::~WebSocket() {
  if (state_) {
    state_->Abort();
  }
}

const HandshakeInfo& WebSocket::Handshake() const noexcept {
  static const HandshakeInfo empty{};
  return state_ ? state_->Handshake() : empty;
}

bool WebSocket::IsOpen() const noexcept {
  return state_ && state_->IsOpen();
}

std::size_t WebSocket::PendingSendBytes() const noexcept {
  return state_ ? state_->PendingSendBytes() : 0;
}

Task<WebSocketResult<ReceiveEvent>> WebSocket::ReceiveAsync() const {
  if (!state_) {
    co_return WebSocketResult<ReceiveEvent>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket is empty or moved-from."});
  }
  co_return co_await state_->ReceiveAsync();
}

Task<WebSocketResult<void>> WebSocket::SendAsync(Message message) const {
  if (!state_) {
    co_return WebSocketResult<void>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket is empty or moved-from."});
  }
  co_return co_await state_->SendAsync(std::move(message));
}

Task<WebSocketResult<void>> WebSocket::SendTextAsync(std::string text) const {
  return SendAsync(Message::Text(std::move(text)));
}

Task<WebSocketResult<void>> WebSocket::SendBinaryAsync(Bytes data) const {
  return SendAsync(Message::Binary(std::move(data)));
}

WebSocketResult<void> WebSocket::TrySend(Message message) const {
  if (!state_) {
    return WebSocketResult<void>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket is empty or moved-from."});
  }
  return state_->TrySend(std::move(message));
}

Task<WebSocketResult<std::chrono::milliseconds>> WebSocket::PingAsync(Bytes payload,
                                                                      std::chrono::milliseconds timeout) const {
  if (!state_) {
    co_return WebSocketResult<std::chrono::milliseconds>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket is empty or moved-from."});
  }
  co_return co_await state_->PingAsync(std::move(payload), timeout);
}

Task<WebSocketResult<CloseInfo>> WebSocket::CloseAsync(std::uint16_t code, std::string reason,
                                                       std::chrono::milliseconds timeout) const {
  if (!state_) {
    co_return WebSocketResult<CloseInfo>::Success(
        CloseInfo{.code = CloseCode::Normal, .reason = {}, .was_clean = true});
  }
  co_return co_await state_->CloseAsync(code, std::move(reason), timeout);
}

void WebSocket::Abort() noexcept {
  if (state_) {
    state_->Abort();
  }
}

// -----------------------------------------------------------------------------
// WebSocketClient & Free functions & Install
// -----------------------------------------------------------------------------

WebSocketClient::WebSocketClient(std::shared_ptr<detail::ClientState> state) noexcept : state_(std::move(state)) {}

Task<WebSocketResult<WebSocket>> WebSocketClient::ConnectAsync(ConnectOptions options) const {
  if (!state_) {
    co_return WebSocketResult<WebSocket>::Failure(
        WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocketClient is unavailable."});
  }
  co_return co_await state_->ConnectAsync(std::move(options));
}

ReconnectingWebSocket WebSocketClient::CreateSession(ConnectOptions base_options, ReconnectPolicy policy) const {
  return ReconnectingWebSocket(
      std::make_shared<detail::ReconnectingSessionState>(state_, std::move(base_options), std::move(policy)));
}

void Install(ApplicationContext& context) {
  detail::InstallPlatformHooks(context);
  auto state = std::make_shared<detail::ClientState>();
  auto client = std::shared_ptr<WebSocketClient>(new WebSocketClient(std::move(state)));
  context.Provide(std::move(client));
}

Task<WebSocketResult<WebSocket>> ConnectAsync(ConnectOptions options) {
  auto client = detail::GetOrCreateDefaultClient();
  co_return co_await client->ConnectAsync(std::move(options));
}

ReconnectingWebSocket CreateSession(ConnectOptions base_options, ReconnectPolicy policy) {
  auto client = detail::GetOrCreateDefaultClient();
  return client->CreateSession(std::move(base_options), std::move(policy));
}

} // namespace huxerui::websocket
