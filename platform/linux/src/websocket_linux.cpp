#if defined(__linux__) && !defined(__ANDROID__)

#include "../../../src/posix_tls_transport.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace huxerui::websocket::detail {

namespace {

std::optional<Bytes> LoadLinuxCaBundle() {
  std::vector<std::string> paths;
  if (const char* env_file = std::getenv("SSL_CERT_FILE"); env_file && *env_file != '\0') {
    paths.emplace_back(env_file);
  }
  paths.emplace_back("/etc/ssl/certs/ca-certificates.crt");
  paths.emplace_back("/etc/pki/tls/certs/ca-bundle.crt");
  paths.emplace_back("/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem");
  paths.emplace_back("/var/lib/ca-certificates/ca-bundle.pem");
  paths.emplace_back("/etc/ssl/ca-bundle.pem");
  paths.emplace_back("/etc/ssl/cert.pem");

  for (const auto& path : paths) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) continue;
    const auto size = stream.tellg();
    if (size <= 0 || size > 16 * 1024 * 1024) continue;
    // Mbed TLS mbedtls_x509_crt_parse requires PEM input to be NUL-terminated.
    Bytes pem(static_cast<std::size_t>(size) + 1, std::byte{0});
    if (stream.seekg(0).read(reinterpret_cast<char*>(pem.data()), static_cast<std::streamsize>(size))) {
      return pem;
    }
  }
  return std::nullopt;
}

bool MatchesNoProxy(std::string_view host, std::string_view no_proxy_list) {
  while (!no_proxy_list.empty()) {
    const std::size_t comma = no_proxy_list.find(',');
    std::string_view entry = (comma == std::string_view::npos) ? no_proxy_list : no_proxy_list.substr(0, comma);
    while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t')) entry.remove_prefix(1);
    while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t')) entry.remove_suffix(1);
    if (entry == "*") return true;
    if (!entry.empty()) {
      const std::size_t colon = entry.rfind(':');
      if (colon != std::string_view::npos && entry.find(':') == colon) {
        entry = entry.substr(0, colon);
      }
      if (entry.front() == '.') entry.remove_prefix(1);
      if (EqualsIgnoreCaseAscii(host, entry)) return true;
      if (host.size() > entry.size() && host[host.size() - entry.size() - 1] == '.' &&
          EqualsIgnoreCaseAscii(host.substr(host.size() - entry.size()), entry)) {
        return true;
      }
    }
    if (comma == std::string_view::npos) break;
    no_proxy_list.remove_prefix(comma + 1);
  }
  return false;
}

std::optional<ParsedProxyUrl> ResolveLinuxEnvProxy(const ParsedUrl& url) {
  if (const char* np = std::getenv("no_proxy"); np && MatchesNoProxy(url.host, np)) {
    return std::nullopt;
  }
  if (const char* np = std::getenv("NO_PROXY"); np && MatchesNoProxy(url.host, np)) {
    return std::nullopt;
  }

  const char* candidates[4]{};
  if (url.secure) {
    candidates[0] = std::getenv("https_proxy");
    candidates[1] = std::getenv("HTTPS_PROXY");
    candidates[2] = std::getenv("all_proxy");
    candidates[3] = std::getenv("ALL_PROXY");
  } else {
    candidates[0] = std::getenv("http_proxy");
    candidates[1] = std::getenv("HTTP_PROXY");
    candidates[2] = std::getenv("all_proxy");
    candidates[3] = std::getenv("ALL_PROXY");
  }

  for (const char* raw : candidates) {
    if (!raw || *raw == '\0') continue;
    auto parsed = ParseProxyUrl(raw);
    if (parsed.Succeeded()) {
      return parsed.Value();
    }
  }
  return std::nullopt;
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

void InstallPlatformHooks(ApplicationContext&) {}

Task<WebSocketResult<BackendOpenResult>> PlatformConnectAsync(
    ParsedUrl url,
    ConnectOptions options,
    std::shared_ptr<BackendObserver> observer) {
  PosixTlsHooks hooks;
  if (url.secure) {
    hooks.ca_bundle_pem = LoadLinuxCaBundle();
  }
  if (options.proxy.mode == HttpProxyMode::System) {
    hooks.system_proxy = ResolveLinuxEnvProxy(url);
  }
  co_return co_await ConnectPosixTlsWebSocketAsync(std::move(url), std::move(options), std::move(observer),
                                                   std::move(hooks));
}

} // namespace huxerui::websocket::detail

#endif // defined(__linux__) && !defined(__ANDROID__)
