#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && !TARGET_OS_IPHONE

#import <CFNetwork/CFNetwork.h>
#import <Foundation/Foundation.h>

#include "../../../src/websocket_internal.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace huxerui::websocket::detail {
namespace {

class MacOSWebSocketTransport;

std::string NSStringToStd(NSString* value) {
  if (!value) return {};
  const char* utf8 = [value UTF8String];
  return utf8 ? std::string(utf8) : std::string{};
}

NSString* StdToNSString(std::string_view value) {
  if (value.empty()) return @"";
  return [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
}

WebSocketError MapNSError(NSError* error, NSURLResponse* response, const char* context) {
  if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
    NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
    const int status = static_cast<int>(http.statusCode);
    if (status > 0 && status != 101) {
      return WebSocketError{
          .code = WebSocketErrorCode::HandshakeFailed,
          .diagnostic_code = static_cast<int>(error ? error.code : 0),
          .http_status = status,
          .message = "WebSocket handshake rejected with HTTP status " + std::to_string(status) + ".",
      };
    }
  }

  const NSInteger code_val = error ? error.code : 0;
  WebSocketErrorCode mapped = WebSocketErrorCode::Io;
  if (error && [error.domain isEqualToString:NSURLErrorDomain]) {
    switch (code_val) {
      case NSURLErrorDNSLookupFailed:
      case NSURLErrorCannotFindHost:
        mapped = WebSocketErrorCode::ResolveFailed;
        break;
      case NSURLErrorTimedOut:
        mapped = WebSocketErrorCode::Timeout;
        break;
      case NSURLErrorSecureConnectionFailed:
      case NSURLErrorServerCertificateHasBadDate:
      case NSURLErrorServerCertificateUntrusted:
      case NSURLErrorServerCertificateHasUnknownRoot:
      case NSURLErrorServerCertificateNotYetValid:
      case NSURLErrorClientCertificateRejected:
      case NSURLErrorClientCertificateRequired:
        mapped = WebSocketErrorCode::TlsFailed;
        break;
      case NSURLErrorCannotConnectToHost:
      case NSURLErrorNetworkConnectionLost:
      case NSURLErrorNotConnectedToInternet:
        mapped = WebSocketErrorCode::ConnectionFailed;
        break;
      case NSURLErrorCancelled:
        mapped = WebSocketErrorCode::Closed;
        break;
      case NSURLErrorBadServerResponse:
      case NSURLErrorCannotDecodeRawData:
        mapped = WebSocketErrorCode::ProtocolError;
        break;
      default:
        mapped = WebSocketErrorCode::Io;
        break;
    }
  } else if (error && [error.domain isEqualToString:NSPOSIXErrorDomain] && code_val == EMSGSIZE) {
    mapped = WebSocketErrorCode::MessageTooLarge;
  }

  std::string desc = error ? NSStringToStd(error.localizedDescription) : std::string{};
  return WebSocketError{
      .code = mapped,
      .diagnostic_code = static_cast<int>(code_val),
      .message = desc.empty() ? std::string(context) : (std::string(context) + ": " + desc),
  };
}

std::vector<HttpHeader> ExtractResponseHeaders(NSURLResponse* response) {
  std::vector<HttpHeader> out;
  if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
    return out;
  }
  NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
  NSDictionary* fields = http.allHeaderFields;
  for (id key in fields) {
    if ([key isKindOfClass:[NSString class]]) {
      id val = fields[key];
      NSString* val_str = [val isKindOfClass:[NSString class]] ? (NSString*)val : [val description];
      out.push_back(HttpHeader{.name = NSStringToStd((NSString*)key), .value = NSStringToStd(val_str)});
    }
  }
  return out;
}

} // namespace
} // namespace huxerui::websocket::detail

@interface HuxerUIMacOSWebSocketDelegate : NSObject <NSURLSessionWebSocketDelegate>
- (instancetype)initWithOwner:(std::weak_ptr<huxerui::websocket::detail::MacOSWebSocketTransport>)owner;
@end

namespace huxerui::websocket::detail {
namespace {

class MacOSWebSocketTransport final : public BackendTransport,
                                      public std::enable_shared_from_this<MacOSWebSocketTransport> {
public:
  MacOSWebSocketTransport(ParsedUrl url,
                          ConnectOptions options,
                          std::shared_ptr<BackendObserver> observer,
                          CallbackCompletion<WebSocketResult<BackendOpenResult>> connect_completion)
      : url_(std::move(url)),
        options_(std::move(options)),
        observer_(std::move(observer)),
        connect_completion_(std::move(connect_completion)),
        queue_(dispatch_queue_create("org.huxerui.lib.websocket.macos", DISPATCH_QUEUE_SERIAL)) {}

  ~MacOSWebSocketTransport() override {
    CancelHeartbeatLocked();
    if (session_) {
      [session_ invalidateAndCancel];
      session_ = nil;
    }
  }

  void StartConnect() {
    auto self = shared_from_this();
    dispatch_async(queue_, ^{
      if (self->aborted_) return;

      NSURLSessionConfiguration* config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
      config.waitsForConnectivity = NO;
      if (self->options_.connect_timeout) {
        config.timeoutIntervalForRequest =
            static_cast<NSTimeInterval>(self->options_.connect_timeout->count()) / 1000.0;
      }

      if (self->options_.proxy.mode == HttpProxyMode::Direct) {
        config.connectionProxyDictionary = @{
          (id)kCFNetworkProxiesHTTPEnable : @NO,
          (id)kCFNetworkProxiesHTTPSEnable : @NO,
          (id)kCFNetworkProxiesProxyAutoConfigEnable : @NO,
        };
      } else if (self->options_.proxy.mode == HttpProxyMode::Custom) {
        auto parsed_proxy = ParseProxyUrl(self->options_.proxy.url);
        if (!parsed_proxy.Succeeded()) {
          self->FailConnect(std::move(parsed_proxy).Error());
          return;
        }
        NSString* proxy_host = StdToNSString(parsed_proxy->host);
        NSNumber* proxy_port = @(parsed_proxy->port);
        config.connectionProxyDictionary = @{
          (id)kCFNetworkProxiesHTTPEnable : @YES,
          (id)kCFNetworkProxiesHTTPProxy : proxy_host,
          (id)kCFNetworkProxiesHTTPPort : proxy_port,
          (id)kCFNetworkProxiesHTTPSEnable : @YES,
          (id)kCFNetworkProxiesHTTPSProxy : proxy_host,
          (id)kCFNetworkProxiesHTTPSPort : proxy_port,
        };
      }

      NSOperationQueue* op_queue = [[NSOperationQueue alloc] init];
      op_queue.underlyingQueue = self->queue_;
      op_queue.maxConcurrentOperationCount = 1;

      HuxerUIMacOSWebSocketDelegate* delegate = [[HuxerUIMacOSWebSocketDelegate alloc] initWithOwner:self];

      NSURL* ns_url = [NSURL URLWithString:StdToNSString(self->url_.normalized_url)];
      if (!ns_url) {
        self->FailConnect(WebSocketError{
            .code = WebSocketErrorCode::InvalidArgument,
            .message = "Invalid WebSocket URL for macOS NSURLSession.",
        });
        return;
      }

      NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:ns_url];
      if (self->options_.connect_timeout) {
        request.timeoutInterval = static_cast<NSTimeInterval>(self->options_.connect_timeout->count()) / 1000.0;
      }
      if (!self->options_.subprotocols.empty()) {
        std::string joined;
        for (std::size_t i = 0; i < self->options_.subprotocols.size(); ++i) {
          if (i > 0) joined += ", ";
          joined += self->options_.subprotocols[i];
        }
        [request setValue:StdToNSString(joined) forHTTPHeaderField:@"Sec-WebSocket-Protocol"];
      }
      for (const auto& h : self->options_.headers) {
        [request addValue:StdToNSString(h.value) forHTTPHeaderField:StdToNSString(h.name)];
      }

      self->session_ = [NSURLSession sessionWithConfiguration:config delegate:delegate delegateQueue:op_queue];
      self->task_ = [self->session_ webSocketTaskWithRequest:request];
      self->task_.maximumMessageSize = static_cast<NSInteger>(
          std::min<std::size_t>(self->options_.limits.max_message_bytes, static_cast<std::size_t>(NSIntegerMax)));

      if (self->options_.connect_timeout) {
        self->connect_timer_ = DeadlineTimer::Start(*self->options_.connect_timeout, [self]() {
          dispatch_async(self->queue_, ^{
            if (!self->opened_ && !self->closed_) {
              self->FailConnect(WebSocketError{
                  .code = WebSocketErrorCode::Timeout,
                  .message = "macOS WebSocket handshake timed out.",
              });
            }
          });
        });
      }

      [self->task_ resume];
    });
  }

  void CancelConnect() {
    auto self = shared_from_this();
    dispatch_async(queue_, ^{
      if (!self->opened_ && !self->closed_) {
        self->FailConnect(WebSocketError{
            .code = WebSocketErrorCode::Closed,
            .message = "macOS WebSocket connection canceled.",
        });
      }
    });
  }

  void HandleDidOpen(NSString* protocol) {
    connect_timer_.Cancel();
    if (closed_ || opened_) return;

    const std::string negotiated = NSStringToStd(protocol);
    if (!negotiated.empty()) {
      const bool offered = std::find(options_.subprotocols.begin(), options_.subprotocols.end(), negotiated) !=
                           options_.subprotocols.end();
      if (!offered) {
        FailConnect(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .http_status = 101,
            .message = "Server selected an unrequested WebSocket subprotocol: " + negotiated,
        });
        return;
      }
    }

    opened_ = true;
    HandshakeInfo info{
        .url = url_.normalized_url,
        .subprotocol = negotiated,
        .headers = ExtractResponseHeaders(task_.response),
    };

    auto completion = std::exchange(connect_completion_, std::nullopt);
    if (completion) {
      completion->Complete(WebSocketResult<BackendOpenResult>::Success(BackendOpenResult{
          .transport = shared_from_this(),
          .handshake = std::move(info),
      }));
    }

    ScheduleNextReceiveLocked();
    ArmProtocolHeartbeatLocked();
  }

  void HandleDidClose(NSURLSessionWebSocketCloseCode close_code, NSData* reason_data) {
    if (closed_) return;
    closed_ = true;
    connect_timer_.Cancel();
    CancelHeartbeatLocked();

    std::string reason;
    if (reason_data && reason_data.length > 0) {
      reason.assign(reinterpret_cast<const char*>(reason_data.bytes), reason_data.length);
    }
    const std::uint16_t code =
        (close_code == NSURLSessionWebSocketCloseCodeInvalid) ? CloseCode::NoStatusReceived
                                                              : static_cast<std::uint16_t>(close_code);
    FailPendingSendsLocked(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket closed."});
    if (session_) {
      [session_ finishTasksAndInvalidate];
      session_ = nil;
    }
    task_ = nil;
    observer_->OnClose(CloseInfo{.code = code, .reason = std::move(reason), .was_clean = true});
  }

  void HandleDidCompleteWithError(NSError* error) {
    connect_timer_.Cancel();
    if (closed_) return;

    if (!opened_) {
      FailConnect(MapNSError(error, task_.response, "macOS WebSocket handshake failed"));
      return;
    }

    closed_ = true;
    CancelHeartbeatLocked();
    if (!error) {
      FailPendingSendsLocked(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket closed."});
      if (session_) {
        [session_ finishTasksAndInvalidate];
        session_ = nil;
      }
      task_ = nil;
      observer_->OnClose(CloseInfo{.code = CloseCode::AbnormalClosure, .reason = {}, .was_clean = false});
      return;
    }

    const WebSocketError err = MapNSError(error, task_.response, "macOS WebSocket transport error");
    FailPendingSendsLocked(err);
    if (session_) {
      [session_ invalidateAndCancel];
      session_ = nil;
    }
    task_ = nil;
    observer_->OnError(err);
  }

  void SubmitSend(std::uint64_t send_id, Message message) override {
    auto self = shared_from_this();
    auto msg_ptr = std::make_shared<Message>(std::move(message));
    dispatch_async(queue_, ^{
      if (self->closed_ || !self->task_) {
        self->observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(WebSocketError{
                                                      .code = WebSocketErrorCode::Closed,
                                                      .message = "macOS WebSocket is closed.",
                                                  }));
        return;
      }
      self->outbound_.push_back(OutboundSend{.send_id = send_id, .message = std::move(*msg_ptr)});
      self->DrainSendQueueLocked();
    });
  }

  void ResumeReceive() override {
    auto self = shared_from_this();
    dispatch_async(queue_, ^{
      self->reads_paused_ = false;
      self->ScheduleNextReceiveLocked();
    });
  }

  WebSocketResult<void> SendPing(Bytes payload) override {
    auto self = shared_from_this();
    auto payload_ptr = std::make_shared<Bytes>(std::move(payload));
    dispatch_async(queue_, ^{
      if (self->closed_ || !self->task_) return;
      [self->task_ sendPingWithPongReceiveHandler:^(NSError* error) {
        if (!error) {
          self->observer_->OnPong(*payload_ptr);
        }
      }];
    });
    return WebSocketResult<void>::Success();
  }

  void RequestClose(std::uint16_t code, std::string reason) override {
    auto self = shared_from_this();
    auto reason_ptr = std::make_shared<std::string>(std::move(reason));
    dispatch_async(queue_, ^{
      if (self->closed_ || !self->task_) return;
      NSData* data = reason_ptr->empty()
                         ? nil
                         : [NSData dataWithBytes:reason_ptr->data() length:reason_ptr->size()];
      [self->task_ cancelWithCloseCode:static_cast<NSURLSessionWebSocketCloseCode>(code) reason:data];
    });
  }

  void Abort() noexcept override {
    aborted_ = true;
    auto self = shared_from_this();
    dispatch_async(queue_, ^{
      if (self->closed_) return;
      self->closed_ = true;
      self->connect_timer_.Cancel();
      self->CancelHeartbeatLocked();
      self->FailPendingSendsLocked(WebSocketError{.code = WebSocketErrorCode::Closed, .message = "WebSocket aborted."});
      if (self->task_) {
        [self->task_ cancel];
        self->task_ = nil;
      }
      if (self->session_) {
        [self->session_ invalidateAndCancel];
        self->session_ = nil;
      }
    });
  }

private:
  struct OutboundSend {
    std::uint64_t send_id = 0;
    Message message;
  };

  void FailConnect(WebSocketError error) {
    closed_ = true;
    connect_timer_.Cancel();
    CancelHeartbeatLocked();
    if (task_) {
      [task_ cancel];
      task_ = nil;
    }
    if (session_) {
      [session_ invalidateAndCancel];
      session_ = nil;
    }
    auto completion = std::exchange(connect_completion_, std::nullopt);
    if (completion) {
      completion->Complete(WebSocketResult<BackendOpenResult>::Failure(std::move(error)));
    }
  }

  void FailPendingSendsLocked(const WebSocketError& err) {
    while (!outbound_.empty()) {
      auto item = std::move(outbound_.front());
      outbound_.pop_front();
      observer_->OnSendCompleted(item.send_id, WebSocketResult<void>::Failure(err));
    }
  }

  void DrainSendQueueLocked() {
    if (send_in_flight_ || closed_ || !task_ || outbound_.empty()) return;
    send_in_flight_ = true;
    auto item = std::move(outbound_.front());
    outbound_.pop_front();

    NSURLSessionWebSocketMessage* ns_msg = nil;
    if (item.message.IsText()) {
      ns_msg = [[NSURLSessionWebSocketMessage alloc] initWithString:StdToNSString(item.message.TextView())];
    } else {
      const auto bytes = item.message.BinaryView();
      NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
      ns_msg = [[NSURLSessionWebSocketMessage alloc] initWithData:data];
    }

    auto self = shared_from_this();
    const std::uint64_t send_id = item.send_id;
    [task_ sendMessage:ns_msg
        completionHandler:^(NSError* error) {
          dispatch_async(self->queue_, ^{
            self->send_in_flight_ = false;
            if (!error) {
              self->observer_->OnSendCompleted(send_id, WebSocketResult<void>::Success());
              self->DrainSendQueueLocked();
            } else {
              const WebSocketError err = MapNSError(error, self->task_.response, "macOS WebSocket send failed");
              self->observer_->OnSendCompleted(send_id, WebSocketResult<void>::Failure(err));
              if (!self->closed_) {
                self->closed_ = true;
                self->CancelHeartbeatLocked();
                self->FailPendingSendsLocked(err);
                if (self->session_) {
                  [self->session_ invalidateAndCancel];
                  self->session_ = nil;
                }
                self->task_ = nil;
                self->observer_->OnError(err);
              }
            }
          });
        }];
  }

  void ScheduleNextReceiveLocked() {
    if (closed_ || !task_ || reads_paused_ || receive_in_flight_) return;
    receive_in_flight_ = true;
    auto self = shared_from_this();
    [task_ receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
      dispatch_async(self->queue_, ^{
        self->receive_in_flight_ = false;
        if (self->closed_) return;
        if (error) {
          // didCloseWithCode / didCompleteWithError handles orderly closure; report immediate receive error otherwise.
          if (self->task_ && self->task_.closeCode != NSURLSessionWebSocketCloseCodeInvalid) {
            return;
          }
          const WebSocketError err = MapNSError(error, self->task_.response, "macOS WebSocket receive failed");
          self->closed_ = true;
          self->CancelHeartbeatLocked();
          self->FailPendingSendsLocked(err);
          if (self->session_) {
            [self->session_ invalidateAndCancel];
            self->session_ = nil;
          }
          self->task_ = nil;
          self->observer_->OnError(err);
          return;
        }
        if (!message) return;

        Message decoded;
        if (message.type == NSURLSessionWebSocketMessageTypeString) {
          std::string text = NSStringToStd(message.string);
          if (!IsValidUtf8(text)) {
            [self->task_ cancelWithCloseCode:NSURLSessionWebSocketCloseCodeInvalidFramePayloadData reason:nil];
            self->closed_ = true;
            self->CancelHeartbeatLocked();
            self->observer_->OnError(WebSocketError{
                .code = WebSocketErrorCode::ProtocolError,
                .close_code = CloseCode::InvalidPayload,
                .message = "Received invalid UTF-8 text message on macOS WebSocket.",
            });
            return;
          }
          decoded = Message::Text(std::move(text));
        } else {
          NSData* data = message.data;
          Bytes bytes(data ? data.length : 0);
          if (data && data.length > 0) {
            std::memcpy(bytes.data(), data.bytes, data.length);
          }
          decoded = Message::Binary(std::move(bytes));
        }

        if (self->observer_->OnMessage(std::move(decoded))) {
          self->reads_paused_ = true;
        } else {
          self->ScheduleNextReceiveLocked();
        }
      });
    }];
  }

  void ArmProtocolHeartbeatLocked() {
    if (!options_.heartbeat.interval || closed_ || !task_) return;
    CancelHeartbeatLocked();
    auto self = shared_from_this();
    hb_ping_timer_ = DeadlineTimer::Start(*options_.heartbeat.interval, [self]() {
      dispatch_async(self->queue_, ^{
        if (self->closed_ || !self->task_) return;
        self->hb_waiting_pong_ = true;
        self->hb_pong_timer_ = DeadlineTimer::Start(self->options_.heartbeat.pong_timeout, [self]() {
          dispatch_async(self->queue_, ^{
            if (self->closed_ || !self->hb_waiting_pong_) return;
            self->closed_ = true;
            self->CancelHeartbeatLocked();
            const WebSocketError err{.code = WebSocketErrorCode::Timeout,
                                     .message = "macOS WebSocket protocol heartbeat timed out."};
            self->FailPendingSendsLocked(err);
            if (self->task_) {
              [self->task_ cancel];
              self->task_ = nil;
            }
            if (self->session_) {
              [self->session_ invalidateAndCancel];
              self->session_ = nil;
            }
            self->observer_->OnError(err);
          });
        });
        [self->task_ sendPingWithPongReceiveHandler:^(NSError* error) {
          dispatch_async(self->queue_, ^{
            if (self->closed_) return;
            self->hb_waiting_pong_ = false;
            self->hb_pong_timer_.Cancel();
            if (!error) {
              self->ArmProtocolHeartbeatLocked();
            }
          });
        }];
      });
    });
  }

  void CancelHeartbeatLocked() noexcept {
    hb_waiting_pong_ = false;
    hb_ping_timer_.Cancel();
    hb_pong_timer_.Cancel();
  }

  ParsedUrl url_;
  ConnectOptions options_;
  std::shared_ptr<BackendObserver> observer_;
  std::optional<CallbackCompletion<WebSocketResult<BackendOpenResult>>> connect_completion_;
  dispatch_queue_t queue_;
  NSURLSession* session_ = nil;
  NSURLSessionWebSocketTask* task_ = nil;

  std::deque<OutboundSend> outbound_;
  bool send_in_flight_ = false;
  bool receive_in_flight_ = false;
  bool reads_paused_ = false;
  bool opened_ = false;
  bool closed_ = false;
  std::atomic<bool> aborted_{false};
  DeadlineTimer connect_timer_;
  DeadlineTimer hb_ping_timer_;
  DeadlineTimer hb_pong_timer_;
  bool hb_waiting_pong_ = false;
};

} // namespace
} // namespace huxerui::websocket::detail

@implementation HuxerUIMacOSWebSocketDelegate {
  std::weak_ptr<huxerui::websocket::detail::MacOSWebSocketTransport> _owner;
}

- (instancetype)initWithOwner:(std::weak_ptr<huxerui::websocket::detail::MacOSWebSocketTransport>)owner {
  self = [super init];
  if (self) {
    _owner = std::move(owner);
  }
  return self;
}

- (void)URLSession:(NSURLSession*)session
          webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didOpenWithProtocol:(NSString*)protocol {
  (void)session;
  (void)webSocketTask;
  if (auto owner = _owner.lock()) {
    owner->HandleDidOpen(protocol);
  }
}

- (void)URLSession:(NSURLSession*)session
       webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
              reason:(NSData*)reason {
  (void)session;
  (void)webSocketTask;
  if (auto owner = _owner.lock()) {
    owner->HandleDidClose(closeCode, reason);
  }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
  (void)session;
  (void)task;
  if (auto owner = _owner.lock()) {
    owner->HandleDidCompleteWithError(error);
  }
}

@end

namespace huxerui::websocket::detail {

Capabilities QueryPlatformCapabilities() noexcept {
  return Capabilities{
      .client = CapabilityStatus::Available,
      .custom_headers = CapabilityStatus::Available,
      .custom_proxy = CapabilityStatus::Available,
      .protocol_ping = CapabilityStatus::Available,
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
  auto url_ptr = std::make_shared<ParsedUrl>(std::move(url));
  auto opts_ptr = std::make_shared<ConnectOptions>(std::move(options));
  co_return co_await AwaitCallback<WebSocketResult<BackendOpenResult>>(
      [url_ptr, opts_ptr, observer = std::move(observer)](
          CallbackCompletion<WebSocketResult<BackendOpenResult>> completion) mutable {
        auto transport = std::make_shared<MacOSWebSocketTransport>(std::move(*url_ptr), std::move(*opts_ptr),
                                                                   std::move(observer), std::move(completion));
        transport->StartConnect();
        return std::function<void()>([transport]() { transport->CancelConnect(); });
      });
}

} // namespace huxerui::websocket::detail

#endif // defined(__APPLE__) && !TARGET_OS_IPHONE
