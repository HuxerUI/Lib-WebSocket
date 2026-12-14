#pragma once

#if defined(__linux__)

#include "websocket_internal.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace huxerui::websocket::detail {

struct PosixTlsHooks {
  /// Optional PEM CA bundle loaded directly into Mbed TLS (used on Linux).
  std::optional<Bytes> ca_bundle_pem;
  /// Optional external certificate verifier invoked on the UI thread after TLS handshake
  /// before sending HTTP Upgrade (used on Android with X509TrustManagerExtensions).
  std::function<Task<WebSocketResult<void>>(std::vector<Bytes> der_chain, std::string server_name)>
      verify_certificates;
  /// Optional resolved proxy when options.proxy.mode == HttpProxyMode::System.
  std::optional<ParsedProxyUrl> system_proxy;
};

Task<WebSocketResult<BackendOpenResult>> ConnectPosixTlsWebSocketAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer,
    PosixTlsHooks hooks);

} // namespace huxerui::websocket::detail

#endif // defined(__linux__)
