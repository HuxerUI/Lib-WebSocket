#include "websocket_internal.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <set>

namespace huxerui::websocket::detail {

namespace {

char LowerAscii(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

bool IsControlChar(unsigned char ch) noexcept {
  return ch < 0x20 || ch == 0x7F;
}

bool IsForbiddenUserHeader(std::string_view name) noexcept {
  return EqualsIgnoreCaseAscii(name, "sec-websocket-key") ||
         EqualsIgnoreCaseAscii(name, "sec-websocket-version") ||
         EqualsIgnoreCaseAscii(name, "sec-websocket-accept") ||
         EqualsIgnoreCaseAscii(name, "sec-websocket-protocol") ||
         EqualsIgnoreCaseAscii(name, "upgrade") ||
         EqualsIgnoreCaseAscii(name, "connection") ||
         EqualsIgnoreCaseAscii(name, "host");
}

WebSocketError MakeInvalidArgument(std::string message) {
  return WebSocketError{
      .code = WebSocketErrorCode::InvalidArgument,
      .diagnostic_code = 0,
      .http_status = std::nullopt,
      .close_code = std::nullopt,
      .message = std::move(message),
  };
}

} // namespace

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (LowerAscii(a[i]) != LowerAscii(b[i])) return false;
  }
  return true;
}

bool IsHttpToken(std::string_view token) noexcept {
  if (token.empty()) return false;
  for (unsigned char ch : token) {
    const bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    const bool digit = (ch >= '0' && ch <= '9');
    const bool symbol = ch == '!' || ch == '#' || ch == '$' || ch == '%' || ch == '&' || ch == '\'' ||
                        ch == '*' || ch == '+' || ch == '-' || ch == '.' || ch == '^' || ch == '_' ||
                        ch == '`' || ch == '|' || ch == '~';
    if (!alpha && !digit && !symbol) return false;
  }
  return true;
}

bool IsValidUtf8(std::string_view text) noexcept {
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  const std::size_t len = text.size();
  std::size_t i = 0;
  while (i < len) {
    const unsigned char c0 = bytes[i];
    if (c0 <= 0x7F) {
      ++i;
      continue;
    }
    if (c0 >= 0xC2 && c0 <= 0xDF) {
      if (i + 1 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      if ((c1 & 0xC0) != 0x80) return false;
      i += 2;
      continue;
    }
    if (c0 == 0xE0) {
      if (i + 2 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      if (c1 < 0xA0 || c1 > 0xBF || (c2 & 0xC0) != 0x80) return false;
      i += 3;
      continue;
    }
    if ((c0 >= 0xE1 && c0 <= 0xEC) || (c0 >= 0xEE && c0 <= 0xEF)) {
      if (i + 2 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
      i += 3;
      continue;
    }
    if (c0 == 0xED) {
      // Exclude UTF-16 surrogates U+D800..U+DFFF.
      if (i + 2 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      if (c1 < 0x80 || c1 > 0x9F || (c2 & 0xC0) != 0x80) return false;
      i += 3;
      continue;
    }
    if (c0 == 0xF0) {
      if (i + 3 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      const unsigned char c3 = bytes[i + 3];
      if (c1 < 0x90 || c1 > 0xBF || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      i += 4;
      continue;
    }
    if (c0 >= 0xF1 && c0 <= 0xF3) {
      if (i + 3 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      const unsigned char c3 = bytes[i + 3];
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      i += 4;
      continue;
    }
    if (c0 == 0xF4) {
      // Maximum Unicode scalar value is U+10FFFF.
      if (i + 3 >= len) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      const unsigned char c3 = bytes[i + 3];
      if (c1 < 0x80 || c1 > 0x8F || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

WebSocketResult<ParsedUrl> ParseWebSocketUrl(std::string_view url) {
  if (url.empty()) {
    return WebSocketResult<ParsedUrl>::Failure(MakeInvalidArgument("WebSocket URL must not be empty."));
  }
  for (unsigned char ch : url) {
    if (IsControlChar(ch) || ch == ' ') {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket URL must not contain whitespace or control characters."));
    }
  }
  if (url.find('#') != std::string_view::npos) {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("WebSocket URL must not contain a fragment ('#')."));
  }

  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("WebSocket URL must be absolute and use ws:// or wss://."));
  }

  const std::string_view raw_scheme = url.substr(0, scheme_end);
  ParsedUrl result;
  if (EqualsIgnoreCaseAscii(raw_scheme, "ws")) {
    result.secure = false;
    result.scheme = "ws";
    result.port = 80;
  } else if (EqualsIgnoreCaseAscii(raw_scheme, "wss")) {
    result.secure = true;
    result.scheme = "wss";
    result.port = 443;
  } else {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("WebSocket URL scheme must be ws or wss."));
  }

  const std::string_view rest = url.substr(scheme_end + 3);
  const std::size_t path_pos = rest.find_first_of("/?");
  const std::string_view authority = (path_pos == std::string_view::npos) ? rest : rest.substr(0, path_pos);
  const std::string_view tail = (path_pos == std::string_view::npos) ? std::string_view{} : rest.substr(path_pos);

  if (authority.empty()) {
    return WebSocketResult<ParsedUrl>::Failure(MakeInvalidArgument("WebSocket URL is missing a host."));
  }
  if (authority.find('@') != std::string_view::npos) {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("WebSocket URL must not contain userinfo ('@')."));
  }

  std::string_view host_part;
  std::string_view port_part;
  bool ipv6_literal = false;
  if (authority.front() == '[') {
    const std::size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos || close_bracket == 1) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket URL has a malformed IPv6 host literal."));
    }
    ipv6_literal = true;
    host_part = authority.substr(1, close_bracket - 1);
    const std::string_view after_bracket = authority.substr(close_bracket + 1);
    if (!after_bracket.empty()) {
      if (after_bracket.front() != ':') {
        return WebSocketResult<ParsedUrl>::Failure(
            MakeInvalidArgument("WebSocket URL has invalid characters after IPv6 literal."));
      }
      port_part = after_bracket.substr(1);
      if (port_part.empty()) {
        return WebSocketResult<ParsedUrl>::Failure(MakeInvalidArgument("WebSocket URL port must not be empty."));
      }
    }
  } else {
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':') != colon) {
        return WebSocketResult<ParsedUrl>::Failure(
            MakeInvalidArgument("IPv6 literals in WebSocket URLs must be enclosed in brackets."));
      }
      host_part = authority.substr(0, colon);
      port_part = authority.substr(colon + 1);
      if (port_part.empty()) {
        return WebSocketResult<ParsedUrl>::Failure(MakeInvalidArgument("WebSocket URL port must not be empty."));
      }
    } else {
      host_part = authority;
    }
  }

  if (host_part.empty()) {
    return WebSocketResult<ParsedUrl>::Failure(MakeInvalidArgument("WebSocket URL host must not be empty."));
  }

  const std::uint16_t default_port = result.secure ? 443 : 80;
  if (!port_part.empty()) {
    unsigned int parsed_port = 0;
    const auto [ptr, ec] = std::from_chars(port_part.data(), port_part.data() + port_part.size(), parsed_port);
    if (ec != std::errc{} || ptr != port_part.data() + port_part.size() || parsed_port == 0 || parsed_port > 65535) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket URL port must be an integer between 1 and 65535."));
    }
    result.port = static_cast<std::uint16_t>(parsed_port);
  }

  result.host = std::string(host_part);
  if (ipv6_literal) {
    result.host_header = "[" + result.host + "]";
  } else {
    result.host_header = result.host;
  }
  if (result.port != default_port) {
    result.host_header += ":" + std::to_string(result.port);
  }

  if (tail.empty()) {
    result.target = "/";
  } else if (tail.front() == '?') {
    result.target = "/" + std::string(tail);
  } else {
    result.target = std::string(tail);
  }

  result.normalized_url = result.scheme + "://" + result.host_header + result.target;
  return WebSocketResult<ParsedUrl>::Success(std::move(result));
}

WebSocketResult<ParsedProxyUrl> ParseProxyUrl(std::string_view url) {
  if (url.empty()) {
    return WebSocketResult<ParsedProxyUrl>::Failure(
        MakeInvalidArgument("Custom proxy URL must not be empty."));
  }
  for (unsigned char ch : url) {
    if (IsControlChar(ch) || ch == ' ') {
      return WebSocketResult<ParsedProxyUrl>::Failure(
          MakeInvalidArgument("Proxy URL must not contain whitespace or control characters."));
    }
  }

  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return WebSocketResult<ParsedProxyUrl>::Failure(
        MakeInvalidArgument("Proxy URL must use http:// or https://."));
  }

  ParsedProxyUrl proxy;
  const std::string_view scheme = url.substr(0, scheme_end);
  if (EqualsIgnoreCaseAscii(scheme, "http")) {
    proxy.secure = false;
    proxy.port = 80;
  } else if (EqualsIgnoreCaseAscii(scheme, "https")) {
    proxy.secure = true;
    proxy.port = 443;
  } else {
    return WebSocketResult<ParsedProxyUrl>::Failure(
        MakeInvalidArgument("Proxy URL scheme must be http or https."));
  }

  std::string_view rest = url.substr(scheme_end + 3);
  const std::size_t slash = rest.find('/');
  if (slash != std::string_view::npos) {
    const std::string_view path = rest.substr(slash);
    if (path != "/") {
      return WebSocketResult<ParsedProxyUrl>::Failure(
          MakeInvalidArgument("Proxy URL must not contain a non-root path."));
    }
    rest = rest.substr(0, slash);
  }

  const std::size_t at = rest.rfind('@');
  std::string_view hostport = rest;
  if (at != std::string_view::npos) {
    const std::string_view userinfo = rest.substr(0, at);
    hostport = rest.substr(at + 1);
    const std::size_t colon = userinfo.find(':');
    if (colon == std::string_view::npos) {
      proxy.username = std::string(userinfo);
    } else {
      proxy.username = std::string(userinfo.substr(0, colon));
      proxy.password = std::string(userinfo.substr(colon + 1));
    }
  }

  if (hostport.empty()) {
    return WebSocketResult<ParsedProxyUrl>::Failure(MakeInvalidArgument("Proxy URL is missing host."));
  }

  std::string_view host_part;
  std::string_view port_part;
  if (hostport.front() == '[') {
    const std::size_t close = hostport.find(']');
    if (close == std::string_view::npos || close == 1) {
      return WebSocketResult<ParsedProxyUrl>::Failure(MakeInvalidArgument("Malformed IPv6 proxy host."));
    }
    host_part = hostport.substr(1, close - 1);
    const std::string_view after = hostport.substr(close + 1);
    if (!after.empty()) {
      if (after.front() != ':' || after.size() == 1) {
        return WebSocketResult<ParsedProxyUrl>::Failure(MakeInvalidArgument("Malformed proxy port."));
      }
      port_part = after.substr(1);
    }
  } else {
    const std::size_t colon = hostport.rfind(':');
    if (colon != std::string_view::npos) {
      host_part = hostport.substr(0, colon);
      port_part = hostport.substr(colon + 1);
      if (port_part.empty()) {
        return WebSocketResult<ParsedProxyUrl>::Failure(MakeInvalidArgument("Proxy port must not be empty."));
      }
    } else {
      host_part = hostport;
    }
  }

  if (host_part.empty()) {
    return WebSocketResult<ParsedProxyUrl>::Failure(MakeInvalidArgument("Proxy host must not be empty."));
  }
  proxy.host = std::string(host_part);

  if (!port_part.empty()) {
    unsigned int parsed = 0;
    const auto [ptr, ec] = std::from_chars(port_part.data(), port_part.data() + port_part.size(), parsed);
    if (ec != std::errc{} || ptr != port_part.data() + port_part.size() || parsed == 0 || parsed > 65535) {
      return WebSocketResult<ParsedProxyUrl>::Failure(
          MakeInvalidArgument("Proxy port must be between 1 and 65535."));
    }
    proxy.port = static_cast<std::uint16_t>(parsed);
  }

  return WebSocketResult<ParsedProxyUrl>::Success(std::move(proxy));
}

WebSocketResult<ParsedUrl> ValidateConnectOptions(const ConnectOptions& options) {
  auto parsed_url = ParseWebSocketUrl(options.url);
  if (!parsed_url.Succeeded()) {
    return parsed_url;
  }

  for (const auto& header : options.headers) {
    if (!IsHttpToken(header.name)) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket header name is not a valid HTTP token: " + header.name));
    }
    if (IsForbiddenUserHeader(header.name)) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket handshake header cannot be overridden by caller: " + header.name));
    }
    for (unsigned char ch : header.value) {
      if (ch == '\0' || ch == '\r' || ch == '\n') {
        return WebSocketResult<ParsedUrl>::Failure(
            MakeInvalidArgument("WebSocket header value contains forbidden CR, LF, or NUL bytes."));
      }
    }
  }

  std::set<std::string> seen_subprotocols;
  for (const auto& proto : options.subprotocols) {
    if (!IsHttpToken(proto)) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket subprotocol is not a valid HTTP token: " + proto));
    }
    if (!seen_subprotocols.insert(proto).second) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("Duplicate WebSocket subprotocol: " + proto));
    }
  }

  if (options.connect_timeout && options.connect_timeout->count() <= 0) {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("WebSocket connect_timeout must be positive."));
  }

  if (options.proxy.mode == HttpProxyMode::Custom) {
    auto proxy_check = ParseProxyUrl(options.proxy.url);
    if (!proxy_check.Succeeded()) {
      return WebSocketResult<ParsedUrl>::Failure(std::move(proxy_check).Error());
    }
  } else if (!options.proxy.url.empty()) {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("Proxy URL may only be specified when HttpProxyMode::Custom is selected."));
  }

  if (options.limits.max_message_bytes == 0 || options.limits.receive_queue_bytes == 0 ||
      options.limits.receive_queue_messages == 0 || options.limits.send_queue_bytes == 0) {
    return WebSocketResult<ParsedUrl>::Failure(
        MakeInvalidArgument("All WebSocket Limits fields must be positive."));
  }

  if (options.heartbeat.interval) {
    if (options.heartbeat.interval->count() <= 0 || options.heartbeat.pong_timeout.count() <= 0) {
      return WebSocketResult<ParsedUrl>::Failure(
          MakeInvalidArgument("WebSocket heartbeat interval and pong_timeout must be positive."));
    }
  }

  return parsed_url;
}

WebSocketResult<void> ValidateCloseArguments(std::uint16_t code, std::string_view reason) {
  const bool valid_code = (code == CloseCode::Normal) || (code >= 3000 && code <= 4999);
  if (!valid_code) {
    return WebSocketResult<void>::Failure(
        MakeInvalidArgument("Client close code must be 1000 or in the range 3000..4999."));
  }
  if (reason.size() > 123) {
    return WebSocketResult<void>::Failure(
        MakeInvalidArgument("WebSocket close reason must not exceed 123 UTF-8 bytes."));
  }
  if (!IsValidUtf8(reason)) {
    return WebSocketResult<void>::Failure(
        MakeInvalidArgument("WebSocket close reason must be valid UTF-8."));
  }
  return WebSocketResult<void>::Success();
}

bool IsValidWireCloseCode(std::uint16_t code) noexcept {
  if (code >= 1000 && code <= 1011) {
    return code != 1004 && code != 1005 && code != 1006;
  }
  return code >= 3000 && code <= 4999;
}

} // namespace huxerui::websocket::detail
