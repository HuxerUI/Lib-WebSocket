#if defined(_WIN32)

#include "../../../src/websocket_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::websocket::detail {

namespace {

std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) return {};
  const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring wide(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
  return wide;
}

std::string WideToUtf8(std::wstring_view wide) {
  if (wide.empty()) return {};
  const int needed =
      WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
  if (needed <= 0) return {};
  std::string utf8(static_cast<std::size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
  return utf8;
}

std::string FormatWinHttpErrorMessage(const char* prefix, DWORD err) {
  LPWSTR buffer = nullptr;
  const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_FROM_HMODULE |
                      FORMAT_MESSAGE_IGNORE_INSERTS;
  HMODULE winhttp_mod = GetModuleHandleW(L"winhttp.dll");
  const DWORD len = FormatMessageW(flags, winhttp_mod, err, 0, reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
  std::string detail;
  if (len > 0 && buffer != nullptr) {
    detail = WideToUtf8(std::wstring_view(buffer, len));
    LocalFree(buffer);
    while (!detail.empty() && (detail.back() == '\r' || detail.back() == '\n' || detail.back() == ' ')) {
      detail.pop_back();
    }
  }
  if (detail.empty()) {
    return std::string(prefix) + " (WinHTTP error " + std::to_string(err) + ").";
  }
  return std::string(prefix) + ": " + detail + " (WinHTTP error " + std::to_string(err) + ").";
}

WebSocketError MapWinHttpError(const char* context, DWORD err) {
  WebSocketErrorCode code = WebSocketErrorCode::Io;
  switch (err) {
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
      code = WebSocketErrorCode::ResolveFailed;
      break;
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
      code = WebSocketErrorCode::ConnectionFailed;
      break;
    case ERROR_WINHTTP_TIMEOUT:
      code = WebSocketErrorCode::Timeout;
      break;
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
    case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE:
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:
      code = WebSocketErrorCode::TlsFailed;
      break;
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
    case ERROR_WINHTTP_HEADER_NOT_FOUND:
    case ERROR_WINHTTP_INCORRECT_HANDLE_STATE:
      code = WebSocketErrorCode::ProtocolError;
      break;
    case ERROR_WINHTTP_OPERATION_CANCELLED:
      code = WebSocketErrorCode::Closed;
      break;
    default:
      code = WebSocketErrorCode::Io;
      break;
  }
  return WebSocketError{
      .code = code,
      .diagnostic_code = static_cast<int>(err),
      .message = FormatWinHttpErrorMessage(context, err),
  };
}

std::string_view TrimAscii(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
  return sv;
}

std::vector<HttpHeader> ParseRawResponseHeaders(HINTERNET request, std::string& selected_subprotocol) {
  std::vector<HttpHeader> headers;
  DWORD size = 0;
  WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                      WINHTTP_NO_HEADER_INDEX);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
    return headers;
  }
  std::wstring raw(size / sizeof(wchar_t), L'\0');
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &size,
                           WINHTTP_NO_HEADER_INDEX)) {
    return headers;
  }
  const std::string utf8 = WideToUtf8(std::wstring_view(raw.data(), size / sizeof(wchar_t)));
  std::string_view remaining(utf8);
  // Skip status line.
  const std::size_t first_crlf = remaining.find("\r\n");
  if (first_crlf == std::string_view::npos) return headers;
  remaining.remove_prefix(first_crlf + 2);

  while (!remaining.empty()) {
    const std::size_t next = remaining.find("\r\n");
    const std::string_view line = (next == std::string_view::npos) ? remaining : remaining.substr(0, next);
    if (line.empty()) break;
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos && colon > 0) {
      const std::string_view name = line.substr(0, colon);
      const std::string_view val = TrimAscii(line.substr(colon + 1));
      headers.push_back(HttpHeader{.name = std::string(name), .value = std::string(val)});
      if (EqualsIgnoreCaseAscii(name, "sec-websocket-protocol")) {
        selected_subprotocol = std::string(val);
      }
    }
    if (next == std::string_view::npos) break;
    remaining.remove_prefix(next + 2);
  }
  return headers;
}

class WindowsWebSocketTransport final : public BackendTransport,
                                        public std::enable_shared_from_this<WindowsWebSocketTransport> {
public:
  WindowsWebSocketTransport(HINTERNET session, HINTERNET connect, HINTERNET websocket, Limits limits,
                            std::shared_ptr<BackendObserver> observer)
      : session_(session),
        connect_(connect),
        ws_(websocket),
        limits_(limits),
        observer_(std::move(observer)) {}

  ~WindowsWebSocketTransport() override {
    CloseWsHandle();
    if (connect_) {
      WinHttpCloseHandle(connect_);
      connect_ = nullptr;
    }
    if (session_) {
      WinHttpCloseHandle(session_);
      session_ = nullptr;
    }
  }

  void StartLoops() {
    auto self_recv = shared_from_this();
    std::thread([self_recv]() { self_recv->ReceiveLoop(); }).detach();
    auto self_send = shared_from_this();
    std::thread([self_send]() { self_send->SendLoop(); }).detach();
  }

  void SubmitSend(std::uint64_t send_id, Message message) override {
    {
      std::scoped_lock lock(send_mutex_);
      if (stopped_) {
        observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(WebSocketError{
                                                .code = WebSocketErrorCode::Closed,
                                                .message = "WinHTTP WebSocket is closed.",
                                            }));
        return;
      }
      send_queue_.push_back(OutboundItem{.is_close = false, .send_id = send_id, .message = std::move(message)});
    }
    send_cv_.notify_one();
  }

  void ResumeReceive() override {
    {
      std::scoped_lock lock(read_mutex_);
      reads_paused_ = false;
    }
    read_cv_.notify_one();
  }

  WebSocketResult<void> SendPing(Bytes) override {
    return WebSocketResult<void>::Failure(WebSocketError{
        .code = WebSocketErrorCode::Unsupported,
        .message = "WinHTTP WebSocket does not expose manual Ping frames; use ProtocolHeartbeat or ApplicationHeartbeat.",
    });
  }

  void RequestClose(std::uint16_t code, std::string reason) override {
    {
      std::scoped_lock lock(send_mutex_);
      if (stopped_ || close_queued_) return;
      close_queued_ = true;
      send_queue_.push_back(OutboundItem{.is_close = true, .close_code = code, .close_reason = std::move(reason)});
    }
    send_cv_.notify_one();
  }

  void Abort() noexcept override {
    {
      std::scoped_lock lock(send_mutex_);
      stopped_ = true;
    }
    {
      std::scoped_lock lock(read_mutex_);
      read_stopped_ = true;
      reads_paused_ = false;
    }
    CloseWsHandle();
    send_cv_.notify_all();
    read_cv_.notify_all();
  }

private:
  struct OutboundItem {
    bool is_close = false;
    std::uint64_t send_id = 0;
    Message message;
    std::uint16_t close_code = CloseCode::Normal;
    std::string close_reason;
  };

  HINTERNET CurrentWsHandle() const noexcept {
    std::scoped_lock lock(handle_mutex_);
    return ws_;
  }

  void CloseWsHandle() noexcept {
    HINTERNET h = nullptr;
    {
      std::scoped_lock lock(handle_mutex_);
      h = std::exchange(ws_, nullptr);
    }
    if (h != nullptr) {
      WinHttpCloseHandle(h);
    }
  }

  void SendLoop() {
    while (true) {
      OutboundItem item;
      {
        std::unique_lock lock(send_mutex_);
        send_cv_.wait(lock, [this] { return stopped_ || !send_queue_.empty(); });
        if (stopped_ && send_queue_.empty()) {
          break;
        }
        if (stopped_) {
          while (!send_queue_.empty()) {
            auto dropped = std::move(send_queue_.front());
            send_queue_.pop_front();
            if (!dropped.is_close) {
              lock.unlock();
              observer_->OnSendCompleted(dropped.send_id, WebSocketResult<void>::Failure(WebSocketError{
                                                              .code = WebSocketErrorCode::Closed,
                                                              .message = "WinHTTP WebSocket closed before send.",
                                                          }));
              lock.lock();
            }
          }
          break;
        }
        item = std::move(send_queue_.front());
        send_queue_.pop_front();
      }

      HINTERNET ws = CurrentWsHandle();
      if (!ws) {
        if (!item.is_close) {
          observer_->OnSendCompleted(item.send_id, WebSocketResult<void>::Failure(WebSocketError{
                                                       .code = WebSocketErrorCode::Closed,
                                                       .message = "WinHTTP WebSocket handle closed.",
                                                   }));
        }
        continue;
      }

      if (item.is_close) {
        close_sent_.store(true, std::memory_order_release);
        void* reason_ptr = item.close_reason.empty() ? nullptr : item.close_reason.data();
        const DWORD reason_len = static_cast<DWORD>(item.close_reason.size());
        (void)WinHttpWebSocketShutdown(ws, item.close_code, reason_ptr, reason_len);
        continue;
      }

      DWORD status = NO_ERROR;
      if (item.message.IsText()) {
        const auto view = item.message.TextView();
        // WinHttpWebSocketSend accepts DWORD length; chunk if > 64 MiB.
        const std::size_t total = view.size();
        if (total == 0) {
          status = WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, nullptr, 0);
        } else {
          constexpr std::size_t kMaxChunk = 16 * 1024 * 1024;
          std::size_t offset = 0;
          while (offset < total && status == NO_ERROR) {
            const std::size_t chunk = std::min(kMaxChunk, total - offset);
            const bool final_chunk = (offset + chunk == total);
            const auto type = final_chunk ? WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE
                                          : WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
            status = WinHttpWebSocketSend(ws, type, const_cast<char*>(view.data() + offset),
                                          static_cast<DWORD>(chunk));
            offset += chunk;
          }
        }
      } else {
        const auto view = item.message.BinaryView();
        const std::size_t total = view.size();
        if (total == 0) {
          status = WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, nullptr, 0);
        } else {
          constexpr std::size_t kMaxChunk = 16 * 1024 * 1024;
          std::size_t offset = 0;
          while (offset < total && status == NO_ERROR) {
            const std::size_t chunk = std::min(kMaxChunk, total - offset);
            const bool final_chunk = (offset + chunk == total);
            const auto type = final_chunk ? WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE
                                          : WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE;
            status = WinHttpWebSocketSend(ws, type, const_cast<std::byte*>(view.data() + offset),
                                          static_cast<DWORD>(chunk));
            offset += chunk;
          }
        }
      }

      if (status == NO_ERROR) {
        observer_->OnSendCompleted(item.send_id, WebSocketResult<void>::Success());
      } else {
        auto err = MapWinHttpError("WinHTTP WebSocket send failed", status);
        observer_->OnSendCompleted(item.send_id, WebSocketResult<void>::Failure(err));
        observer_->OnError(std::move(err));
        Abort();
        break;
      }
    }
  }

  void ReceiveLoop() {
    std::vector<std::byte> chunk(64 * 1024);
    bool assembling = false;
    MessageKind assembling_kind = MessageKind::Binary;
    Bytes assembled;

    while (true) {
      {
        std::unique_lock lock(read_mutex_);
        read_cv_.wait(lock, [this] { return read_stopped_ || !reads_paused_; });
        if (read_stopped_) {
          break;
        }
      }

      HINTERNET ws = CurrentWsHandle();
      if (!ws) {
        break;
      }

      DWORD bytes_read = 0;
      WINHTTP_WEB_SOCKET_BUFFER_TYPE buf_type = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
      const DWORD status = WinHttpWebSocketReceive(ws, chunk.data(), static_cast<DWORD>(chunk.size()),
                                                   &bytes_read, &buf_type);
      if (status != NO_ERROR) {
        const bool was_stopped = [&] {
          std::scoped_lock lock(read_mutex_);
          return read_stopped_;
        }();
        if (!was_stopped) {
          observer_->OnError(MapWinHttpError("WinHTTP WebSocket receive failed", status));
        }
        Abort();
        break;
      }

      if (buf_type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
        USHORT close_code = CloseCode::NoStatusReceived;
        char reason_buf[128]{};
        DWORD reason_len = 0;
        const DWORD qstatus =
            WinHttpWebSocketQueryCloseStatus(ws, &close_code, reason_buf, sizeof(reason_buf), &reason_len);
        std::string reason;
        if (qstatus == NO_ERROR && reason_len > 0) {
          reason.assign(reason_buf, std::min<std::size_t>(reason_len, sizeof(reason_buf)));
          if (!IsValidUtf8(reason)) {
            observer_->OnError(WebSocketError{
                .code = WebSocketErrorCode::ProtocolError,
                .close_code = CloseCode::InvalidPayload,
                .message = "Received WebSocket close frame with invalid UTF-8 reason.",
            });
            Abort();
            break;
          }
        }
        if (!close_sent_.exchange(true, std::memory_order_acq_rel)) {
          (void)WinHttpWebSocketClose(ws, close_code == CloseCode::NoStatusReceived ? CloseCode::Normal : close_code,
                                      nullptr, 0);
        }
        observer_->OnClose(CloseInfo{.code = close_code, .reason = std::move(reason), .was_clean = true});
        Abort();
        break;
      }

      const bool is_text = (buf_type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                            buf_type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE);
      const bool is_final = (buf_type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                             buf_type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE);
      const MessageKind kind = is_text ? MessageKind::Text : MessageKind::Binary;

      if (!assembling) {
        assembling = true;
        assembling_kind = kind;
        assembled.clear();
      }

      if (bytes_read > limits_.max_message_bytes ||
          assembled.size() > limits_.max_message_bytes - bytes_read) {
        (void)WinHttpWebSocketClose(ws, CloseCode::MessageTooBig, nullptr, 0);
        observer_->OnError(WebSocketError{
            .code = WebSocketErrorCode::MessageTooLarge,
            .close_code = CloseCode::MessageTooBig,
            .message = "Incoming WebSocket message exceeded max_message_bytes limit.",
        });
        Abort();
        break;
      }

      if (bytes_read > 0) {
        assembled.insert(assembled.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(bytes_read));
      }

      if (!is_final) {
        continue;
      }

      assembling = false;
      Message msg;
      if (assembling_kind == MessageKind::Text) {
        std::string text(reinterpret_cast<const char*>(assembled.data()), assembled.size());
        assembled.clear();
        if (!IsValidUtf8(text)) {
          (void)WinHttpWebSocketClose(ws, CloseCode::InvalidPayload, nullptr, 0);
          observer_->OnError(WebSocketError{
              .code = WebSocketErrorCode::ProtocolError,
              .close_code = CloseCode::InvalidPayload,
              .message = "Received WebSocket text message with invalid UTF-8 payload.",
          });
          Abort();
          break;
        }
        msg = Message::Text(std::move(text));
      } else {
        msg = Message::Binary(std::move(assembled));
        assembled.clear();
      }

      const bool should_pause = observer_->OnMessage(std::move(msg));
      if (should_pause) {
        std::scoped_lock lock(read_mutex_);
        if (!read_stopped_) {
          reads_paused_ = true;
        }
      }
    }
  }

  mutable std::mutex handle_mutex_;
  HINTERNET session_ = nullptr;
  HINTERNET connect_ = nullptr;
  HINTERNET ws_ = nullptr;

  Limits limits_;
  std::shared_ptr<BackendObserver> observer_;

  std::mutex send_mutex_;
  std::condition_variable send_cv_;
  std::deque<OutboundItem> send_queue_;
  bool stopped_ = false;
  bool close_queued_ = false;
  std::atomic<bool> close_sent_{false};

  std::mutex read_mutex_;
  std::condition_variable read_cv_;
  bool reads_paused_ = false;
  bool read_stopped_ = false;
};

} // namespace

Capabilities QueryPlatformCapabilities() noexcept {
  return Capabilities{
      .client = CapabilityStatus::Available,
      .custom_headers = CapabilityStatus::Available,
      .custom_proxy = CapabilityStatus::Available,
      .protocol_ping = CapabilityStatus::Unsupported,
      .protocol_heartbeat = CapabilityStatus::Available,
      .response_headers = CapabilityStatus::Available,
      .http_failure_status = CapabilityStatus::Available,
      .permessage_deflate = CapabilityStatus::Unsupported,
  };
}

void InstallPlatformHooks(ApplicationContext&) {}

Task<WebSocketResult<BackendOpenResult>> PlatformConnectAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer) {
  struct ConnectGuard {
    std::mutex mutex;
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    bool canceled = false;
    bool timed_out = false;

    void CancelAll(bool is_timeout) {
      HINTERNET req = nullptr;
      {
        std::scoped_lock lock(mutex);
        if (canceled) return;
        canceled = true;
        timed_out = is_timeout;
        req = std::exchange(request, nullptr);
      }
      if (req != nullptr) {
        WinHttpCloseHandle(req);
      }
    }
  };

  auto guard = std::make_shared<ConnectGuard>();
  auto url_ptr = std::make_shared<ParsedUrl>(std::move(url));
  auto opts_ptr = std::make_shared<ConnectOptions>(std::move(options));

  co_return co_await AwaitCallback<WebSocketResult<BackendOpenResult>>(
      [guard, url_ptr, opts_ptr, observer = std::move(observer)](
          CallbackCompletion<WebSocketResult<BackendOpenResult>> completion) mutable {
        auto timer = std::make_shared<DeadlineTimer>();
        if (opts_ptr->connect_timeout) {
          *timer = DeadlineTimer::Start(*opts_ptr->connect_timeout, [guard]() { guard->CancelAll(true); });
        }

        std::thread([guard, url_ptr, opts_ptr, observer = std::move(observer), completion, timer]() mutable {
          auto finish = [&](WebSocketResult<BackendOpenResult> res) {
            timer->Cancel();
            completion.Complete(std::move(res));
          };

          DWORD access_type = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
          std::wstring proxy_wide;
          LPCWSTR proxy_name = WINHTTP_NO_PROXY_NAME;
          if (opts_ptr->proxy.mode == HttpProxyMode::Direct) {
            access_type = WINHTTP_ACCESS_TYPE_NO_PROXY;
          } else if (opts_ptr->proxy.mode == HttpProxyMode::Custom) {
            access_type = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            auto parsed_proxy = ParseProxyUrl(opts_ptr->proxy.url);
            if (!parsed_proxy.Succeeded()) {
              finish(WebSocketResult<BackendOpenResult>::Failure(std::move(parsed_proxy).Error()));
              return;
            }
            const bool ipv6 = parsed_proxy->host.find(':') != std::string::npos;
            const std::string hostport =
                (ipv6 ? ("[" + parsed_proxy->host + "]") : parsed_proxy->host) + ":" +
                std::to_string(parsed_proxy->port);
            proxy_wide = Utf8ToWide(hostport);
            proxy_name = proxy_wide.c_str();
          }

          HINTERNET session = WinHttpOpen(L"HuxerUI-WebSocket/1.0", access_type, proxy_name, WINHTTP_NO_PROXY_BYPASS, 0);
          if (!session && access_type == WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY) {
            session = WinHttpOpen(L"HuxerUI-WebSocket/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
          }
          if (!session) {
            finish(WebSocketResult<BackendOpenResult>::Failure(MapWinHttpError("WinHttpOpen failed", GetLastError())));
            return;
          }

          const int timeout_ms =
              opts_ptr->connect_timeout
                  ? static_cast<int>(std::min<std::int64_t>(opts_ptr->connect_timeout->count(), 600000))
                  : 0;
          WinHttpSetTimeouts(session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

          const std::wstring host_w = Utf8ToWide(url_ptr->host);
          HINTERNET connect = WinHttpConnect(session, host_w.c_str(), url_ptr->port, 0);
          if (!connect) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(session);
            finish(WebSocketResult<BackendOpenResult>::Failure(MapWinHttpError("WinHttpConnect failed", err)));
            return;
          }

          const std::wstring target_w = Utf8ToWide(url_ptr->target);
          const DWORD req_flags = url_ptr->secure ? WINHTTP_FLAG_SECURE : 0;
          HINTERNET request = WinHttpOpenRequest(connect, L"GET", target_w.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
          if (!request) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
            finish(WebSocketResult<BackendOpenResult>::Failure(MapWinHttpError("WinHttpOpenRequest failed", err)));
            return;
          }

          {
            std::scoped_lock lock(guard->mutex);
            if (guard->canceled) {
              WinHttpCloseHandle(request);
              WinHttpCloseHandle(connect);
              WinHttpCloseHandle(session);
              finish(WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
                  .code = guard->timed_out ? WebSocketErrorCode::Timeout : WebSocketErrorCode::Closed,
                  .message = guard->timed_out ? "WebSocket connection timed out." : "WebSocket connection canceled.",
              }));
              return;
            }
            guard->session = session;
            guard->connect = connect;
            guard->request = request;
          }

          auto cleanup_request_handles = [&]() {
            HINTERNET req = nullptr;
            {
              std::scoped_lock lock(guard->mutex);
              req = std::exchange(guard->request, nullptr);
            }
            if (req) WinHttpCloseHandle(req);
            WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
          };

          if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
            const DWORD err = GetLastError();
            cleanup_request_handles();
            finish(WebSocketResult<BackendOpenResult>::Failure(
                MapWinHttpError("Failed to enable WinHTTP WebSocket upgrade", err)));
            return;
          }

          // Disable automatic redirects on WebSocket upgrade so caller sees explicit HandshakeFailed.
          DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
          WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

          if (!opts_ptr->subprotocols.empty()) {
            std::string joined;
            for (std::size_t i = 0; i < opts_ptr->subprotocols.size(); ++i) {
              if (i > 0) joined += ", ";
              joined += opts_ptr->subprotocols[i];
            }
            const std::wstring header = Utf8ToWide("Sec-WebSocket-Protocol: " + joined + "\r\n");
            WinHttpAddRequestHeaders(request, header.c_str(), static_cast<DWORD>(header.size()),
                                     WINHTTP_ADDREQ_FLAG_ADD);
          }

          for (const auto& h : opts_ptr->headers) {
            const std::wstring line = Utf8ToWide(h.name + ": " + h.value + "\r\n");
            if (!WinHttpAddRequestHeaders(request, line.c_str(), static_cast<DWORD>(line.size()),
                                          WINHTTP_ADDREQ_FLAG_ADD)) {
              const DWORD err = GetLastError();
              cleanup_request_handles();
              finish(WebSocketResult<BackendOpenResult>::Failure(
                  MapWinHttpError("Failed to add WebSocket request header", err)));
              return;
            }
          }

          if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
              !WinHttpReceiveResponse(request, nullptr)) {
            const DWORD err = GetLastError();
            bool was_timeout = false;
            {
              std::scoped_lock lock(guard->mutex);
              was_timeout = guard->timed_out;
            }
            cleanup_request_handles();
            if (was_timeout) {
              finish(WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
                  .code = WebSocketErrorCode::Timeout,
                  .message = "WebSocket connection handshake timed out.",
              }));
            } else {
              finish(WebSocketResult<BackendOpenResult>::Failure(
                  MapWinHttpError("WebSocket opening handshake failed", err)));
            }
            return;
          }

          DWORD http_status = 0;
          DWORD status_size = sizeof(http_status);
          if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                   WINHTTP_HEADER_NAME_BY_INDEX, &http_status, &status_size, WINHTTP_NO_HEADER_INDEX)) {
            const DWORD err = GetLastError();
            cleanup_request_handles();
            finish(WebSocketResult<BackendOpenResult>::Failure(
                MapWinHttpError("Failed to query HTTP handshake status", err)));
            return;
          }

          if (http_status != 101) {
            cleanup_request_handles();
            finish(WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
                .code = WebSocketErrorCode::HandshakeFailed,
                .http_status = static_cast<int>(http_status),
                .message = "WebSocket handshake rejected with HTTP status " + std::to_string(http_status) + ".",
            }));
            return;
          }

          std::string selected_subprotocol;
          auto response_headers = ParseRawResponseHeaders(request, selected_subprotocol);
          if (!selected_subprotocol.empty()) {
            const bool offered = std::find(opts_ptr->subprotocols.begin(), opts_ptr->subprotocols.end(),
                                           selected_subprotocol) != opts_ptr->subprotocols.end();
            if (!offered) {
              cleanup_request_handles();
              finish(WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
                  .code = WebSocketErrorCode::ProtocolError,
                  .http_status = 101,
                  .message = "Server selected an unrequested WebSocket subprotocol: " + selected_subprotocol,
              }));
              return;
            }
          }

          HINTERNET ws = WinHttpWebSocketCompleteUpgrade(request, 0);
          if (!ws) {
            const DWORD err = GetLastError();
            cleanup_request_handles();
            finish(WebSocketResult<BackendOpenResult>::Failure(
                MapWinHttpError("WinHttpWebSocketCompleteUpgrade failed", err)));
            return;
          }

          // Request handle is no longer needed after upgrade.
          {
            std::scoped_lock lock(guard->mutex);
            HINTERNET req = std::exchange(guard->request, nullptr);
            if (req) WinHttpCloseHandle(req);
            if (guard->canceled) {
              WinHttpCloseHandle(ws);
              WinHttpCloseHandle(connect);
              WinHttpCloseHandle(session);
              finish(WebSocketResult<BackendOpenResult>::Failure(WebSocketError{
                  .code = guard->timed_out ? WebSocketErrorCode::Timeout : WebSocketErrorCode::Closed,
                  .message = guard->timed_out ? "WebSocket connection timed out." : "WebSocket connection canceled.",
              }));
              return;
            }
          }

          // Disable finite receive timeout once upgraded so idle connections stay open indefinitely.
          DWORD zero_timeout = 0;
          WinHttpSetOption(ws, WINHTTP_OPTION_RECEIVE_TIMEOUT, &zero_timeout, sizeof(zero_timeout));
          WinHttpSetOption(session, WINHTTP_OPTION_RECEIVE_TIMEOUT, &zero_timeout, sizeof(zero_timeout));

#ifdef WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL
          if (opts_ptr->heartbeat.interval) {
            DWORD keepalive_ms = static_cast<DWORD>(std::max<std::int64_t>(15000, opts_ptr->heartbeat.interval->count()));
            WinHttpSetOption(ws, WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL, &keepalive_ms, sizeof(keepalive_ms));
          }
#endif

          auto transport = std::make_shared<WindowsWebSocketTransport>(session, connect, ws, opts_ptr->limits,
                                                                       std::move(observer));
          transport->StartLoops();

          HandshakeInfo handshake{
              .url = url_ptr->normalized_url,
              .subprotocol = std::move(selected_subprotocol),
              .headers = std::move(response_headers),
          };
          finish(WebSocketResult<BackendOpenResult>::Success(BackendOpenResult{
              .transport = std::move(transport),
              .handshake = std::move(handshake),
          }));
        }).detach();

        return std::function<void()>([guard, timer]() {
          timer->Cancel();
          guard->CancelAll(false);
        });
      });
}

} // namespace huxerui::websocket::detail

#endif // defined(_WIN32)
