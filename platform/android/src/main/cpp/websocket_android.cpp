#if defined(__ANDROID__)

#include <huxerui/android/platform_registry.h>
#include <huxerui/app.h>

#include "../../../../../src/posix_tls_transport.h"

#include <utility>

namespace huxerui::websocket::detail {

namespace {

constexpr char kAndroidModuleName[] = "websocket/PlatformHelper";

class AndroidWebSocketHelper final {
public:
  explicit AndroidWebSocketHelper(PlatformChannel channel) : channel_(std::move(channel)) {}
  ~AndroidWebSocketHelper() { channel_.Close(); }

  Task<PlatformResult<PlatformPayload>> InvokeAsync(std::string method, PlatformPayload payload) {
    return AwaitCallback<PlatformResult<PlatformPayload>>(
        [channel = channel_, method = std::move(method), payload = std::move(payload)](auto completion) mutable {
          const auto request = channel.Invoke(
              method, std::move(payload),
              [completion](PlatformResult<PlatformPayload> result) { completion.Complete(std::move(result)); });
          return [channel, request] {
            if (!channel.Cancel(request)) {
              return;
            }
          };
        });
  }

private:
  PlatformChannel channel_;
};

Task<WebSocketResult<void>> VerifyAndroidTlsChain(std::vector<Bytes> certificates, std::string server_name) {
  std::shared_ptr<AndroidWebSocketHelper> helper;
  try {
    helper = OpenPlatformModule<std::shared_ptr<AndroidWebSocketHelper>>(kAndroidModuleName);
  } catch (const std::exception& ex) {
    co_return WebSocketResult<void>::Failure(WebSocketError{
        .code = WebSocketErrorCode::TlsFailed,
        .message = std::string("Android WebSocket TLS helper unavailable (ensure websocket::Install is registered): ") +
                   ex.what(),
    });
  }

  PlatformPayload::List chain;
  chain.reserve(certificates.size());
  for (auto& cert : certificates) {
    chain.emplace_back(std::move(cert));
  }
  PlatformPayload request = PlatformPayload::Object{
      {"host", std::move(server_name)},
      {"chain", std::move(chain)},
  };

  auto verified = co_await helper->InvokeAsync("verifyTls", std::move(request));
  if (const auto* err = std::get_if<PlatformError>(&verified)) {
    const auto code = (err->code == "websocket/busy") ? WebSocketErrorCode::Busy : WebSocketErrorCode::TlsFailed;
    co_return WebSocketResult<void>::Failure(WebSocketError{
        .code = code,
        .message = err->message,
    });
  }
  co_return WebSocketResult<void>::Success();
}

Task<std::optional<ParsedProxyUrl>> ResolveAndroidSystemProxy(const ParsedUrl& url) {
  std::shared_ptr<AndroidWebSocketHelper> helper;
  try {
    helper = OpenPlatformModule<std::shared_ptr<AndroidWebSocketHelper>>(kAndroidModuleName);
  } catch (...) {
    co_return std::nullopt;
  }

  const std::string http_scheme = url.secure ? "https://" : "http://";
  PlatformPayload request = PlatformPayload::Object{
      {"url", http_scheme + url.host_header + url.target},
  };

  auto resolved = co_await helper->InvokeAsync("resolveProxy", std::move(request));
  const auto* payload = std::get_if<PlatformPayload>(&resolved);
  if (!payload || payload->Kind() != PlatformPayloadKind::Object) co_return std::nullopt;
  const auto& obj = payload->AsObject();

  auto host_it = obj.find("host");
  auto port_it = obj.find("port");
  if (host_it == obj.end() || port_it == obj.end()) co_return std::nullopt;
  if (host_it->second.Kind() != PlatformPayloadKind::String ||
      port_it->second.Kind() != PlatformPayloadKind::Integer) {
    co_return std::nullopt;
  }
  const std::string_view host = host_it->second.AsString();
  const std::int64_t port = port_it->second.AsInteger();
  if (host.empty() || port <= 0 || port > 65535) co_return std::nullopt;

  co_return ParsedProxyUrl{
      .secure = false,
      .host = std::string(host),
      .port = static_cast<std::uint16_t>(port),
  };
}

} // namespace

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

void InstallPlatformHooks(ApplicationContext& context) {
  android::JavaPlatformModuleFactory<std::shared_ptr<AndroidWebSocketHelper>> factory;
  factory.class_name = "org.huxerui.lib.websocket.WebSocketPlatformModule";
  factory.create = [](PlatformChannel channel) {
    return std::make_shared<AndroidWebSocketHelper>(std::move(channel));
  };
  context.RegisterPlatformModule<std::shared_ptr<AndroidWebSocketHelper>>(kAndroidModuleName, std::move(factory));
}

Task<WebSocketResult<BackendOpenResult>> PlatformConnectAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer) {
  PosixTlsHooks hooks;
  if (url.secure) {
    hooks.verify_certificates = [](std::vector<Bytes> chain, std::string host) {
      return VerifyAndroidTlsChain(std::move(chain), std::move(host));
    };
  }
  if (options.proxy.mode == HttpProxyMode::System) {
    hooks.system_proxy = co_await ResolveAndroidSystemProxy(url);
  }
  co_return co_await ConnectPosixTlsWebSocketAsync(std::move(url), std::move(options), std::move(observer),
                                                   std::move(hooks));
}

} // namespace huxerui::websocket::detail

#endif // defined(__ANDROID__)
