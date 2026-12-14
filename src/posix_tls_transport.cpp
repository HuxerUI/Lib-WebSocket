#if defined(__linux__)

#include "posix_tls_transport.h"
#include "rfc6455.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::websocket::detail {

namespace {

using SteadyClock = std::chrono::steady_clock;

std::string FormatErrno(const char* prefix, int err) {
  return std::string(prefix) + ": " + std::strerror(err) + " (errno " + std::to_string(err) + ").";
}

std::string FormatMbedTlsError(const char* prefix, int rc) {
  char buf[256]{};
  mbedtls_strerror(rc, buf, sizeof(buf));
  return std::string(prefix) + ": " + std::string(buf) + " (mbedtls " + std::to_string(rc) + ").";
}

bool SetNonBlocking(int fd) noexcept {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void SetCloseOnExec(int fd) noexcept {
  const int flags = fcntl(fd, F_GETFD, 0);
  if (flags >= 0) {
    fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }
}

int RemainingMs(std::optional<SteadyClock::time_point> deadline) noexcept {
  if (!deadline) return -1;
  const auto now = SteadyClock::now();
  if (now >= *deadline) return 0;
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now).count();
  return static_cast<int>(std::min<std::int64_t>(ms, 600000));
}

bool WaitFdReady(int fd, short events, std::optional<SteadyClock::time_point> deadline,
                 const std::atomic<bool>& canceled, bool& timed_out) {
  timed_out = false;
  while (!canceled.load(std::memory_order_acquire)) {
    int timeout = RemainingMs(deadline);
    if (deadline && timeout == 0) {
      timed_out = true;
      return false;
    }
    const int slice = (timeout < 0) ? 50 : std::min(timeout, 50);
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    const int rc = poll(&pfd, 1, slice);
    if (rc > 0) {
      return true;
    }
    if (rc < 0 && errno != EINTR) {
      return false;
    }
  }
  return false;
}

int BioSendCallback(void* ctx, const unsigned char* buf, std::size_t len) {
  const int fd = *static_cast<const int*>(ctx);
  const ssize_t rc = send(fd, buf, len, MSG_NOSIGNAL);
  if (rc < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  return static_cast<int>(rc);
}

int BioRecvCallback(void* ctx, unsigned char* buf, std::size_t len) {
  const int fd = *static_cast<const int*>(ctx);
  const ssize_t rc = recv(fd, buf, len, 0);
  if (rc < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  if (rc == 0) {
    return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
  }
  return static_cast<int>(rc);
}

struct SocketAndTls {
  int fd = -1;
  bool use_tls = false;
  mbedtls_entropy_context entropy{};
  mbedtls_ctr_drbg_context ctr_drbg{};
  mbedtls_ssl_context ssl{};
  mbedtls_ssl_config conf{};
  mbedtls_x509_crt cacert{};
  bool tls_initialized = false;

  SocketAndTls() = default;
  SocketAndTls(const SocketAndTls&) = delete;
  SocketAndTls& operator=(const SocketAndTls&) = delete;

  ~SocketAndTls() {
    Close();
  }

  void InitTlsStructs() {
    if (tls_initialized) return;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&cacert);
    tls_initialized = true;
  }

  void Close() noexcept {
    if (tls_initialized) {
      mbedtls_ssl_free(&ssl);
      mbedtls_ssl_config_free(&conf);
      mbedtls_x509_crt_free(&cacert);
      mbedtls_ctr_drbg_free(&ctr_drbg);
      mbedtls_entropy_free(&entropy);
      tls_initialized = false;
    }
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
  }

  // Nonblocking write; returns >0 bytes written, 0 for would-block, <0 for fatal error.
  ssize_t WriteSome(const std::byte* data, std::size_t len, bool& want_read, bool& want_write, int& err_code) {
    want_read = false;
    want_write = false;
    err_code = 0;
    if (!use_tls) {
      const ssize_t rc = send(fd, data, len, MSG_NOSIGNAL);
      if (rc < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          want_write = true;
          return 0;
        }
        err_code = errno;
        return -1;
      }
      return rc;
    }
    const int rc = mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(data), len);
    if (rc > 0) return rc;
    if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
      want_read = true;
      return 0;
    }
    if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
      want_write = true;
      return 0;
    }
    err_code = rc;
    return -1;
  }

  // Nonblocking read; returns >0 bytes read, 0 for would-block, -2 for clean EOF, -1 for fatal error.
  ssize_t ReadSome(std::byte* buf, std::size_t len, bool& want_read, bool& want_write, int& err_code) {
    want_read = false;
    want_write = false;
    err_code = 0;
    if (!use_tls) {
      const ssize_t rc = recv(fd, buf, len, 0);
      if (rc > 0) return rc;
      if (rc == 0) return -2;
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        want_read = true;
        return 0;
      }
      err_code = errno;
      return -1;
    }
    const int rc = mbedtls_ssl_read(&ssl, reinterpret_cast<unsigned char*>(buf), len);
    if (rc > 0) return rc;
    if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return -2;
    if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
      want_read = true;
      return 0;
    }
    if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
      want_write = true;
      return 0;
    }
    err_code = rc;
    return -1;
  }
};

WebSocketResult<int> ConnectTcpNonBlocking(const std::string& host, std::uint16_t port,
                                           std::optional<SteadyClock::time_point> deadline,
                                           const std::atomic<bool>& canceled) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  const std::string port_str = std::to_string(port);
  addrinfo* res = nullptr;
  const int gai = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    return WebSocketResult<int>::Failure(WebSocketError{
        .code = WebSocketErrorCode::ResolveFailed,
        .diagnostic_code = gai,
        .message = std::string("DNS resolution failed for ") + host + ": " + gai_strerror(gai),
    });
  }

  int last_errno = EHOSTUNREACH;
  bool any_timeout = false;

  for (addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
    if (canceled.load(std::memory_order_acquire)) {
      freeaddrinfo(res);
      return WebSocketResult<int>::Failure(WebSocketError{
          .code = WebSocketErrorCode::Closed,
          .message = "WebSocket TCP connect was canceled.",
      });
    }

    int fd = socket(cur->ai_family, cur->ai_socktype, cur->ai_protocol);
    if (fd < 0) {
      last_errno = errno;
      continue;
    }
    SetCloseOnExec(fd);
    if (!SetNonBlocking(fd)) {
      last_errno = errno;
      close(fd);
      continue;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    const int rc = connect(fd, cur->ai_addr, cur->ai_addrlen);
    if (rc == 0) {
      freeaddrinfo(res);
      return WebSocketResult<int>::Success(fd);
    }
    if (errno == EINPROGRESS) {
      bool timed_out = false;
      if (!WaitFdReady(fd, POLLOUT, deadline, canceled, timed_out)) {
        close(fd);
        if (timed_out) {
          any_timeout = true;
          break;
        }
        if (canceled.load(std::memory_order_acquire)) {
          freeaddrinfo(res);
          return WebSocketResult<int>::Failure(WebSocketError{
              .code = WebSocketErrorCode::Closed,
              .message = "WebSocket TCP connect was canceled.",
          });
        }
        last_errno = errno;
        continue;
      }
      int so_err = 0;
      socklen_t len = sizeof(so_err);
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
        freeaddrinfo(res);
        return WebSocketResult<int>::Success(fd);
      }
      last_errno = (so_err != 0) ? so_err : ECONNREFUSED;
      close(fd);
      continue;
    }

    last_errno = errno;
    close(fd);
  }

  freeaddrinfo(res);
  if (any_timeout) {
    return WebSocketResult<int>::Failure(WebSocketError{
        .code = WebSocketErrorCode::Timeout,
        .message = "TCP connection timed out.",
    });
  }
  return WebSocketResult<int>::Failure(WebSocketError{
      .code = WebSocketErrorCode::ConnectionFailed,
      .diagnostic_code = last_errno,
      .message = FormatErrno("TCP connection failed", last_errno),
  });
}

WebSocketResult<void> WriteAllBlockingUntil(SocketAndTls& io, std::span<const std::byte> data,
                                            std::optional<SteadyClock::time_point> deadline,
                                            const std::atomic<bool>& canceled) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    bool want_read = false;
    bool want_write = false;
    int err = 0;
    const ssize_t n = io.WriteSome(data.data() + offset, data.size() - offset, want_read, want_write, err);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0) {
      return WebSocketResult<void>::Failure(WebSocketError{
          .code = WebSocketErrorCode::Io,
          .diagnostic_code = err,
          .message = io.use_tls ? FormatMbedTlsError("TLS write failed during handshake", err)
                                : FormatErrno("Socket write failed during handshake", err),
      });
    }
    bool timed_out = false;
    const short events = want_read ? POLLIN : POLLOUT;
    if (!WaitFdReady(io.fd, events, deadline, canceled, timed_out)) {
      if (timed_out) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::Timeout,
            .message = "Timed out writing WebSocket handshake.",
        });
      }
      return WebSocketResult<void>::Failure(WebSocketError{
          .code = WebSocketErrorCode::Closed,
          .message = "WebSocket handshake write canceled.",
      });
    }
  }
  return WebSocketResult<void>::Success();
}

WebSocketResult<Bytes> ReadChunkUntil(SocketAndTls& io, std::optional<SteadyClock::time_point> deadline,
                                      const std::atomic<bool>& canceled) {
  Bytes chunk(8192);
  while (true) {
    bool want_read = false;
    bool want_write = false;
    int err = 0;
    const ssize_t n = io.ReadSome(chunk.data(), chunk.size(), want_read, want_write, err);
    if (n > 0) {
      chunk.resize(static_cast<std::size_t>(n));
      return WebSocketResult<Bytes>::Success(std::move(chunk));
    }
    if (n == -2) {
      return WebSocketResult<Bytes>::Failure(WebSocketError{
          .code = WebSocketErrorCode::ConnectionFailed,
          .message = "Server closed connection during WebSocket handshake.",
      });
    }
    if (n < 0) {
      return WebSocketResult<Bytes>::Failure(WebSocketError{
          .code = WebSocketErrorCode::Io,
          .diagnostic_code = err,
          .message = io.use_tls ? FormatMbedTlsError("TLS read failed during handshake", err)
                                : FormatErrno("Socket read failed during handshake", err),
      });
    }
    bool timed_out = false;
    const short events = want_write ? POLLOUT : POLLIN;
    if (!WaitFdReady(io.fd, events, deadline, canceled, timed_out)) {
      if (timed_out) {
        return WebSocketResult<Bytes>::Failure(WebSocketError{
            .code = WebSocketErrorCode::Timeout,
            .message = "Timed out reading WebSocket handshake response.",
        });
      }
      return WebSocketResult<Bytes>::Failure(WebSocketError{
          .code = WebSocketErrorCode::Closed,
          .message = "WebSocket handshake read canceled.",
      });
    }
  }
}

class PosixWebSocketTransport final : public BackendTransport,
                                      public std::enable_shared_from_this<PosixWebSocketTransport> {
public:
  PosixWebSocketTransport(std::unique_ptr<SocketAndTls> io,
                          Limits limits,
                          ProtocolHeartbeat heartbeat,
                          Bytes initial_bytes,
                          std::shared_ptr<BackendObserver> observer)
      : io_(std::move(io)),
        limits_(limits),
        heartbeat_(heartbeat),
        initial_bytes_(std::move(initial_bytes)),
        observer_(std::move(observer)),
        decoder_(limits.max_message_bytes) {
    if (pipe(wakeup_pipe_) == 0) {
      SetNonBlocking(wakeup_pipe_[0]);
      SetNonBlocking(wakeup_pipe_[1]);
      SetCloseOnExec(wakeup_pipe_[0]);
      SetCloseOnExec(wakeup_pipe_[1]);
    }
  }

  ~PosixWebSocketTransport() override {
    CloseWakeupPipe();
  }

  void StartLoop() {
    auto self = shared_from_this();
    std::thread([self]() { self->RunLoop(); }).detach();
  }

  void SubmitSend(std::uint64_t send_id, Message message) override {
    Bytes encoded = rfc6455::EncodeClientMessage(message);
    {
      std::scoped_lock lock(mutex_);
      if (aborted_ || close_sent_) {
        observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(WebSocketError{
                                                .code = WebSocketErrorCode::Closed,
                                                .message = "WebSocket transport is closing or closed.",
                                            }));
        return;
      }
      outbound_.push_back(OutboundFrame{.send_id = send_id, .data = std::move(encoded)});
    }
    WakeLoop();
  }

  void ResumeReceive() override {
    {
      std::scoped_lock lock(mutex_);
      reads_paused_ = false;
    }
    WakeLoop();
  }

  WebSocketResult<void> SendPing(Bytes payload) override {
    Bytes encoded = rfc6455::EncodeClientPing(payload);
    {
      std::scoped_lock lock(mutex_);
      if (aborted_ || close_sent_) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::Closed,
            .message = "Cannot send Ping on a closing or closed WebSocket.",
        });
      }
      outbound_.push_back(OutboundFrame{.send_id = 0, .data = std::move(encoded)});
    }
    WakeLoop();
    return WebSocketResult<void>::Success();
  }

  void RequestClose(std::uint16_t code, std::string reason) override {
    Bytes encoded = rfc6455::EncodeClientClose(code, reason);
    {
      std::scoped_lock lock(mutex_);
      if (aborted_ || close_sent_) return;
      close_sent_ = true;
      outbound_.push_back(OutboundFrame{.send_id = 0, .is_close = true, .data = std::move(encoded)});
    }
    WakeLoop();
  }

  void Abort() noexcept override {
    {
      std::scoped_lock lock(mutex_);
      aborted_ = true;
      reads_paused_ = false;
    }
    WakeLoop();
  }

private:
  struct OutboundFrame {
    std::uint64_t send_id = 0; // 0 for control frames (ping/pong/close)
    bool is_close = false;
    Bytes data;
    std::size_t offset = 0;
  };

  void WakeLoop() noexcept {
    const int wfd = wakeup_pipe_[1];
    if (wfd >= 0) {
      const char b = 1;
      if (write(wfd, &b, 1) < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        return;
      }
    }
  }

  void DrainWakeupPipe() noexcept {
    const int rfd = wakeup_pipe_[0];
    if (rfd < 0) return;
    char buf[64];
    while (read(rfd, buf, sizeof(buf)) > 0) {
    }
  }

  void CloseWakeupPipe() noexcept {
    if (wakeup_pipe_[0] >= 0) {
      close(wakeup_pipe_[0]);
      wakeup_pipe_[0] = -1;
    }
    if (wakeup_pipe_[1] >= 0) {
      close(wakeup_pipe_[1]);
      wakeup_pipe_[1] = -1;
    }
  }

  void QueueControlFrameLocked(Bytes frame, bool is_close = false) {
    outbound_.push_back(OutboundFrame{.send_id = 0, .is_close = is_close, .data = std::move(frame)});
  }

  bool HandleDecodedEvents(std::vector<rfc6455::DecodedEvent>& events,
                           bool& hb_waiting_pong,
                           SteadyClock::time_point& next_hb_ping,
                           SteadyClock::time_point& hb_pong_deadline) {
    for (auto& ev : events) {
      if (auto* msg = std::get_if<Message>(&ev)) {
        const bool pause = observer_->OnMessage(std::move(*msg));
        if (pause) {
          std::scoped_lock lock(mutex_);
          reads_paused_ = true;
        }
      } else if (auto* ping = std::get_if<rfc6455::PingFrame>(&ev)) {
        std::scoped_lock lock(mutex_);
        if (!aborted_ && !close_sent_) {
          QueueControlFrameLocked(rfc6455::EncodeClientPong(ping->payload));
        }
      } else if (auto* pong = std::get_if<rfc6455::PongFrame>(&ev)) {
        if (hb_waiting_pong) {
          hb_waiting_pong = false;
          if (heartbeat_.interval) {
            next_hb_ping = SteadyClock::now() + *heartbeat_.interval;
          }
          hb_pong_deadline = SteadyClock::time_point::max();
        }
        observer_->OnPong(std::move(pong->payload));
      } else if (auto* close_info = std::get_if<CloseInfo>(&ev)) {
        bool need_echo = false;
        {
          std::scoped_lock lock(mutex_);
          if (!close_sent_) {
            close_sent_ = true;
            need_echo = true;
            const std::uint16_t echo_code =
                (close_info->code == CloseCode::NoStatusReceived) ? CloseCode::Normal : close_info->code;
            QueueControlFrameLocked(rfc6455::EncodeClientClose(echo_code, {}), true);
          }
        }
        if (need_echo) {
          FlushOutboundBestEffort();
        }
        observer_->OnClose(*close_info);
        return false;
      }
    }
    return true;
  }

  void FlushOutboundBestEffort() {
    std::scoped_lock lock(mutex_);
    while (!outbound_.empty()) {
      auto& front = outbound_.front();
      bool wr = false;
      bool ww = false;
      int err = 0;
      const ssize_t n =
          io_->WriteSome(front.data.data() + front.offset, front.data.size() - front.offset, wr, ww, err);
      if (n <= 0) break;
      front.offset += static_cast<std::size_t>(n);
      if (front.offset == front.data.size()) {
        outbound_.pop_front();
      }
    }
  }

  void FailRemainingSends(const WebSocketError& error) {
    std::deque<OutboundFrame> leftover;
    {
      std::scoped_lock lock(mutex_);
      leftover.swap(outbound_);
    }
    for (auto& item : leftover) {
      if (item.send_id != 0) {
        observer_->OnSendCompleted(item.send_id, WebSocketResult<void>::Failure(error));
      }
    }
  }

  void RunLoop() {
    bool hb_waiting_pong = false;
    SteadyClock::time_point next_hb_ping =
        heartbeat_.interval ? (SteadyClock::now() + *heartbeat_.interval) : SteadyClock::time_point::max();
    SteadyClock::time_point hb_pong_deadline = SteadyClock::time_point::max();

    // Process any trailing frame bytes received immediately after HTTP 101 headers.
    if (!initial_bytes_.empty()) {
      std::vector<rfc6455::DecodedEvent> events;
      auto fed = decoder_.Feed(initial_bytes_, events);
      initial_bytes_.clear();
      if (!fed.Succeeded()) {
        auto err = std::move(fed).Error();
        if (err.close_code) {
          std::scoped_lock lock(mutex_);
          QueueControlFrameLocked(rfc6455::EncodeClientClose(*err.close_code, {}), true);
        }
        FlushOutboundBestEffort();
        observer_->OnError(err);
        FailRemainingSends(err);
        io_->Close();
        return;
      }
      if (!HandleDecodedEvents(events, hb_waiting_pong, next_hb_ping, hb_pong_deadline)) {
        FailRemainingSends(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "Connection closed."});
        io_->Close();
        return;
      }
    }

    std::vector<std::byte> recv_buf(64 * 1024);
    bool write_wants_read = false;
    bool read_wants_write = false;

    while (true) {
      bool aborted = false;
      bool paused = false;
      bool has_outbound = false;
      {
        std::scoped_lock lock(mutex_);
        aborted = aborted_;
        paused = reads_paused_;
        has_outbound = !outbound_.empty();
      }
      if (aborted) {
        const WebSocketError err{.code = WebSocketErrorCode::Closed, .message = "WebSocket aborted."};
        FailRemainingSends(err);
        io_->Close();
        return;
      }

      // Check protocol heartbeat timers.
      if (heartbeat_.interval) {
        const auto now = SteadyClock::now();
        if (hb_waiting_pong && now >= hb_pong_deadline) {
          const WebSocketError err{.code = WebSocketErrorCode::Timeout,
                                   .message = "Protocol heartbeat Pong timed out."};
          observer_->OnError(err);
          FailRemainingSends(err);
          io_->Close();
          return;
        }
        if (!hb_waiting_pong && now >= next_hb_ping) {
          hb_waiting_pong = true;
          hb_pong_deadline = now + heartbeat_.pong_timeout;
          {
            std::scoped_lock lock(mutex_);
            if (!close_sent_) {
              QueueControlFrameLocked(rfc6455::EncodeClientPing({}));
              has_outbound = true;
            }
          }
        }
      }

      // Compute poll timeout for heartbeat if active.
      int poll_timeout_ms = -1;
      if (heartbeat_.interval) {
        const auto target = hb_waiting_pong ? hb_pong_deadline : next_hb_ping;
        const auto now = SteadyClock::now();
        if (target <= now) {
          poll_timeout_ms = 0;
        } else {
          const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
          poll_timeout_ms = static_cast<int>(std::min<std::int64_t>(ms, 60000));
        }
      }

      // If Mbed TLS already has decrypted bytes buffered internally and reads aren't paused, read immediately.
      bool tls_pending = (!paused && io_->use_tls && mbedtls_ssl_get_bytes_avail(&io_->ssl) > 0);

      pollfd pfds[2]{};
      pfds[0].fd = io_->fd;
      pfds[0].events = 0;
      if (!paused || write_wants_read) {
        pfds[0].events |= POLLIN;
      }
      if (has_outbound || read_wants_write) {
        pfds[0].events |= POLLOUT;
      }
      pfds[1].fd = wakeup_pipe_[0];
      pfds[1].events = POLLIN;

      if (!tls_pending) {
        const int rc = poll(pfds, 2, poll_timeout_ms);
        if (rc < 0) {
          if (errno == EINTR) continue;
          const WebSocketError err{.code = WebSocketErrorCode::Io,
                                   .diagnostic_code = errno,
                                   .message = FormatErrno("poll() failed on WebSocket", errno)};
          observer_->OnError(err);
          FailRemainingSends(err);
          io_->Close();
          return;
        }
        if (pfds[1].revents & POLLIN) {
          DrainWakeupPipe();
        }
      }

      // 1. Flush outbound frames.
      write_wants_read = false;
      while (true) {
        std::uint64_t completed_id = 0;
        bool need_break = false;
        std::optional<WebSocketError> write_err;
        {
          std::scoped_lock lock(mutex_);
          if (aborted_ || outbound_.empty()) {
            break;
          }
          auto& front = outbound_.front();
          bool wr = false;
          bool ww = false;
          int err = 0;
          const ssize_t n =
              io_->WriteSome(front.data.data() + front.offset, front.data.size() - front.offset, wr, ww, err);
          if (n > 0) {
            front.offset += static_cast<std::size_t>(n);
            if (front.offset == front.data.size()) {
              completed_id = front.send_id;
              outbound_.pop_front();
            }
          } else if (n == 0) {
            write_wants_read = wr;
            need_break = true;
          } else {
            write_err = WebSocketError{
                .code = WebSocketErrorCode::Io,
                .diagnostic_code = err,
                .message = io_->use_tls ? FormatMbedTlsError("WebSocket TLS write failed", err)
                                        : FormatErrno("WebSocket socket write failed", err),
            };
          }
        }
        if (completed_id != 0) {
          observer_->OnSendCompleted(completed_id, WebSocketResult<void>::Success());
        }
        if (write_err) {
          observer_->OnError(*write_err);
          FailRemainingSends(*write_err);
          io_->Close();
          return;
        }
        if (need_break) {
          break;
        }
      }

      // 2. Read inbound frames if not paused.
      read_wants_write = false;
      while (true) {
        {
          std::scoped_lock lock(mutex_);
          if (aborted_ || reads_paused_) break;
        }
        bool wr = false;
        bool ww = false;
        int err = 0;
        const ssize_t n = io_->ReadSome(recv_buf.data(), recv_buf.size(), wr, ww, err);
        if (n > 0) {
          std::vector<rfc6455::DecodedEvent> events;
          auto fed = decoder_.Feed(std::span<const std::byte>(recv_buf.data(), static_cast<std::size_t>(n)), events);
          if (!fed.Succeeded()) {
            auto ferr = std::move(fed).Error();
            if (ferr.close_code) {
              std::scoped_lock lock(mutex_);
              QueueControlFrameLocked(rfc6455::EncodeClientClose(*ferr.close_code, {}), true);
            }
            FlushOutboundBestEffort();
            observer_->OnError(ferr);
            FailRemainingSends(ferr);
            io_->Close();
            return;
          }
          if (!HandleDecodedEvents(events, hb_waiting_pong, next_hb_ping, hb_pong_deadline)) {
            FailRemainingSends(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "Connection closed."});
            io_->Close();
            return;
          }
          continue;
        }
        if (n == 0) {
          read_wants_write = ww;
          break;
        }
        if (n == -2) {
          // EOF without close frame -> abnormal closure 1006.
          const CloseInfo info{.code = CloseCode::AbnormalClosure,
                               .reason = "Peer closed connection without a WebSocket Close frame.",
                               .was_clean = false};
          observer_->OnClose(info);
          FailRemainingSends(WebSocketError{.code = WebSocketErrorCode::Closed, .message = info.reason});
          io_->Close();
          return;
        }
        const WebSocketError rerr{
            .code = WebSocketErrorCode::Io,
            .diagnostic_code = err,
            .message = io_->use_tls ? FormatMbedTlsError("WebSocket TLS read failed", err)
                                    : FormatErrno("WebSocket socket read failed", err),
        };
        observer_->OnError(rerr);
        FailRemainingSends(rerr);
        io_->Close();
        return;
      }
    }
  }

  std::unique_ptr<SocketAndTls> io_;
  Limits limits_;
  ProtocolHeartbeat heartbeat_;
  Bytes initial_bytes_;
  std::shared_ptr<BackendObserver> observer_;
  rfc6455::FrameDecoder decoder_;
  int wakeup_pipe_[2] = {-1, -1};

  std::mutex mutex_;
  std::deque<OutboundFrame> outbound_;
  bool reads_paused_ = false;
  bool close_sent_ = false;
  bool aborted_ = false;
};

struct PreTlsStageResult {
  std::unique_ptr<SocketAndTls> io;
  std::vector<Bytes> peer_der_chain;
};

WebSocketResult<PreTlsStageResult> PerformTcpProxyAndTlsHandshake(
    const ParsedUrl& url,
    const ConnectOptions&,
    const std::optional<ParsedProxyUrl>& resolved_proxy,
    const std::optional<Bytes>& ca_bundle_pem,
    bool use_external_verifier,
    std::optional<SteadyClock::time_point> deadline,
    const std::atomic<bool>& canceled) {
  std::string dial_host = url.host;
  std::uint16_t dial_port = url.port;
  if (resolved_proxy) {
    dial_host = resolved_proxy->host;
    dial_port = resolved_proxy->port;
  }

  auto tcp = ConnectTcpNonBlocking(dial_host, dial_port, deadline, canceled);
  if (!tcp.Succeeded()) {
    return WebSocketResult<PreTlsStageResult>::Failure(std::move(tcp).Error());
  }

  auto io = std::make_unique<SocketAndTls>();
  io->fd = tcp.Value();

  // If connecting through an HTTP proxy, establish CONNECT tunnel first.
  if (resolved_proxy) {
    const std::string connect_req = rfc6455::BuildProxyConnectRequest(url, *resolved_proxy);
    auto sent = WriteAllBlockingUntil(*io, std::as_bytes(std::span(connect_req.data(), connect_req.size())), deadline,
                                      canceled);
    if (!sent.Succeeded()) {
      return WebSocketResult<PreTlsStageResult>::Failure(std::move(sent).Error());
    }
    Bytes proxy_buf;
    while (true) {
      auto chunk = ReadChunkUntil(*io, deadline, canceled);
      if (!chunk.Succeeded()) {
        return WebSocketResult<PreTlsStageResult>::Failure(std::move(chunk).Error());
      }
      proxy_buf.insert(proxy_buf.end(), chunk->begin(), chunk->end());
      auto parsed = rfc6455::ParseProxyConnectResponse(proxy_buf);
      if (parsed.error) {
        return WebSocketResult<PreTlsStageResult>::Failure(*parsed.error);
      }
      if (parsed.complete) {
        break;
      }
    }
  }

  std::vector<Bytes> peer_der_chain;
  if (url.secure) {
    io->InitTlsStructs();
    const char* pers = "huxerui_websocket_tls";
    int rc = mbedtls_ctr_drbg_seed(&io->ctr_drbg, mbedtls_entropy_func, &io->entropy,
                                   reinterpret_cast<const unsigned char*>(pers), std::strlen(pers));
    if (rc != 0) {
      return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
          .code = WebSocketErrorCode::TlsFailed,
          .diagnostic_code = rc,
          .message = FormatMbedTlsError("TLS DRBG initialization failed", rc),
      });
    }

    rc = mbedtls_ssl_config_defaults(&io->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
      return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
          .code = WebSocketErrorCode::TlsFailed,
          .diagnostic_code = rc,
          .message = FormatMbedTlsError("TLS config defaults failed", rc),
      });
    }

    mbedtls_ssl_conf_rng(&io->conf, mbedtls_ctr_drbg_random, &io->ctr_drbg);

    if (use_external_verifier) {
      // External platform verifier (Android X509TrustManagerExtensions) verifies peer_der_chain
      // immediately after handshake before any application/HTTP bytes are sent.
      mbedtls_ssl_conf_authmode(&io->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    } else {
      if (!ca_bundle_pem || ca_bundle_pem->empty()) {
        return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
            .code = WebSocketErrorCode::TlsFailed,
            .message = "System TLS CA bundle is unavailable.",
        });
      }
      rc = mbedtls_x509_crt_parse(&io->cacert,
                                  reinterpret_cast<const unsigned char*>(ca_bundle_pem->data()),
                                  ca_bundle_pem->size());
      if (rc < 0) {
        return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
            .code = WebSocketErrorCode::TlsFailed,
            .diagnostic_code = rc,
            .message = FormatMbedTlsError("Failed to parse system CA bundle", rc),
        });
      }
      mbedtls_ssl_conf_ca_chain(&io->conf, &io->cacert, nullptr);
      mbedtls_ssl_conf_authmode(&io->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    }

    rc = mbedtls_ssl_setup(&io->ssl, &io->conf);
    if (rc != 0) {
      return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
          .code = WebSocketErrorCode::TlsFailed,
          .diagnostic_code = rc,
          .message = FormatMbedTlsError("TLS ssl_setup failed", rc),
      });
    }

    // Set SNI & hostname check (only for DNS names, not raw IP literals).
    in_addr ipv4{};
    in6_addr ipv6{};
    const bool is_ip = (inet_pton(AF_INET, url.host.c_str(), &ipv4) == 1) ||
                       (inet_pton(AF_INET6, url.host.c_str(), &ipv6) == 1);
    if (!is_ip) {
      rc = mbedtls_ssl_set_hostname(&io->ssl, url.host.c_str());
      if (rc != 0) {
        return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
            .code = WebSocketErrorCode::TlsFailed,
            .diagnostic_code = rc,
            .message = FormatMbedTlsError("TLS set_hostname failed", rc),
        });
      }
    }

    mbedtls_ssl_set_bio(&io->ssl, &io->fd, BioSendCallback, BioRecvCallback, nullptr);
    io->use_tls = true;

    while (true) {
      rc = mbedtls_ssl_handshake(&io->ssl);
      if (rc == 0) break;
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        bool timed_out = false;
        const short ev = (rc == MBEDTLS_ERR_SSL_WANT_READ) ? POLLIN : POLLOUT;
        if (!WaitFdReady(io->fd, ev, deadline, canceled, timed_out)) {
          return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
              .code = timed_out ? WebSocketErrorCode::Timeout : WebSocketErrorCode::Closed,
              .message = timed_out ? "TLS handshake timed out." : "TLS handshake canceled.",
          });
        }
        continue;
      }
      return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
          .code = WebSocketErrorCode::TlsFailed,
          .diagnostic_code = rc,
          .message = FormatMbedTlsError("TLS handshake failed", rc),
      });
    }

    if (use_external_verifier) {
      const mbedtls_x509_crt* cert = mbedtls_ssl_get_peer_cert(&io->ssl);
      if (!cert) {
        return WebSocketResult<PreTlsStageResult>::Failure(WebSocketError{
            .code = WebSocketErrorCode::TlsFailed,
            .message = "TLS server did not present a certificate chain.",
        });
      }
      for (const mbedtls_x509_crt* cur = cert; cur != nullptr; cur = cur->next) {
        Bytes der(cur->raw.len);
        std::memcpy(der.data(), cur->raw.p, cur->raw.len);
        peer_der_chain.push_back(std::move(der));
      }
    }
  }

  return WebSocketResult<PreTlsStageResult>::Success(PreTlsStageResult{
      .io = std::move(io),
      .peer_der_chain = std::move(peer_der_chain),
  });
}

struct UpgradeStageResult {
  std::unique_ptr<SocketAndTls> io;
  HandshakeInfo handshake;
  Bytes trailing_bytes;
};

WebSocketResult<UpgradeStageResult> PerformWebSocketUpgrade(
    std::unique_ptr<SocketAndTls> io,
    const ParsedUrl& url,
    const ConnectOptions& options,
    std::optional<SteadyClock::time_point> deadline,
    const std::atomic<bool>& canceled) {
  const std::string key = rfc6455::GenerateWebSocketKey();
  const std::string expected_accept = rfc6455::ComputeAcceptKey(key);
  const std::string upgrade_req = rfc6455::BuildUpgradeRequest(url, options, key);

  auto sent =
      WriteAllBlockingUntil(*io, std::as_bytes(std::span(upgrade_req.data(), upgrade_req.size())), deadline, canceled);
  if (!sent.Succeeded()) {
    return WebSocketResult<UpgradeStageResult>::Failure(std::move(sent).Error());
  }

  Bytes response_buf;
  while (true) {
    auto chunk = ReadChunkUntil(*io, deadline, canceled);
    if (!chunk.Succeeded()) {
      return WebSocketResult<UpgradeStageResult>::Failure(std::move(chunk).Error());
    }
    response_buf.insert(response_buf.end(), chunk->begin(), chunk->end());
    auto parsed = rfc6455::ParseHandshakeResponse(response_buf, expected_accept, options.subprotocols, url);
    if (parsed.error) {
      return WebSocketResult<UpgradeStageResult>::Failure(std::move(*parsed.error));
    }
    if (parsed.complete) {
      Bytes trailing;
      if (parsed.bytes_consumed < response_buf.size()) {
        trailing.assign(response_buf.begin() + static_cast<std::ptrdiff_t>(parsed.bytes_consumed), response_buf.end());
      }
      return WebSocketResult<UpgradeStageResult>::Success(UpgradeStageResult{
          .io = std::move(io),
          .handshake = std::move(*parsed.handshake),
          .trailing_bytes = std::move(trailing),
      });
    }
  }
}

} // namespace

Task<WebSocketResult<BackendOpenResult>> ConnectPosixTlsWebSocketAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer,
    PosixTlsHooks hooks) {
  std::optional<ParsedProxyUrl> resolved_proxy;
  if (options.proxy.mode == HttpProxyMode::Custom) {
    auto parsed = ParseProxyUrl(options.proxy.url);
    if (!parsed.Succeeded()) {
      co_return WebSocketResult<BackendOpenResult>::Failure(std::move(parsed).Error());
    }
    resolved_proxy = std::move(parsed).Value();
  } else if (options.proxy.mode == HttpProxyMode::System) {
    resolved_proxy = hooks.system_proxy;
  }

  const std::optional<SteadyClock::time_point> deadline =
      options.connect_timeout ? std::optional<SteadyClock::time_point>(SteadyClock::now() + *options.connect_timeout)
                              : std::nullopt;
  const bool use_external_verifier = static_cast<bool>(hooks.verify_certificates);

  auto canceled = std::make_shared<std::atomic<bool>>(false);
  auto pre_stage = co_await AwaitCallback<WebSocketResult<PreTlsStageResult>>(
      [url, options, resolved_proxy, ca = std::move(hooks.ca_bundle_pem), use_external_verifier, deadline, canceled](
          CallbackCompletion<WebSocketResult<PreTlsStageResult>> completion) mutable {
        std::thread([url, options, resolved_proxy, ca = std::move(ca), use_external_verifier, deadline, canceled,
                     completion]() mutable {
          completion.Complete(PerformTcpProxyAndTlsHandshake(url, options, resolved_proxy, ca, use_external_verifier,
                                                             deadline, *canceled));
        }).detach();
        return std::function<void()>([canceled]() { canceled->store(true, std::memory_order_release); });
      });

  if (!pre_stage.Succeeded()) {
    co_return WebSocketResult<BackendOpenResult>::Failure(std::move(pre_stage).Error());
  }

  auto stage = std::move(pre_stage).Value();

  // Android external TLS verification happens here on the application thread via JavaPlatformModule
  // before any HTTP Upgrade request bytes are sent.
  if (url.secure && hooks.verify_certificates) {
    auto verified = co_await hooks.verify_certificates(std::move(stage.peer_der_chain), url.host);
    if (!verified.Succeeded()) {
      co_return WebSocketResult<BackendOpenResult>::Failure(std::move(verified).Error());
    }
  }

  auto io_holder = std::make_shared<std::unique_ptr<SocketAndTls>>(std::move(stage.io));
  auto upgrade_stage = co_await AwaitCallback<WebSocketResult<UpgradeStageResult>>(
      [io_holder, url, options, deadline, canceled](
          CallbackCompletion<WebSocketResult<UpgradeStageResult>> completion) mutable {
        std::thread([io_holder, url, options, deadline, canceled, completion]() mutable {
          completion.Complete(PerformWebSocketUpgrade(std::move(*io_holder), url, options, deadline, *canceled));
        }).detach();
        return std::function<void()>([canceled]() { canceled->store(true, std::memory_order_release); });
      });

  if (!upgrade_stage.Succeeded()) {
    co_return WebSocketResult<BackendOpenResult>::Failure(std::move(upgrade_stage).Error());
  }

  auto upgraded = std::move(upgrade_stage).Value();
  auto transport = std::make_shared<PosixWebSocketTransport>(
      std::move(upgraded.io), options.limits, options.heartbeat, std::move(upgraded.trailing_bytes),
      std::move(observer));
  transport->StartLoop();

  co_return WebSocketResult<BackendOpenResult>::Success(BackendOpenResult{
      .transport = std::move(transport),
      .handshake = std::move(upgraded.handshake),
  });
}

} // namespace huxerui::websocket::detail

#endif // defined(__linux__)
