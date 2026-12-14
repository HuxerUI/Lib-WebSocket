#include "rfc6455.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <random>

namespace huxerui::websocket::detail::rfc6455 {

namespace {

constexpr std::string_view kWebSocketGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::size_t kMaxHandshakeHeaderBytes = 64 * 1024;

std::string_view TrimOws(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
  return sv;
}

bool HeaderContainsToken(std::string_view value, std::string_view expected_token) noexcept {
  while (!value.empty()) {
    const std::size_t comma = value.find(',');
    const std::string_view part = (comma == std::string_view::npos) ? value : value.substr(0, comma);
    if (EqualsIgnoreCaseAscii(TrimOws(part), expected_token)) {
      return true;
    }
    if (comma == std::string_view::npos) break;
    value.remove_prefix(comma + 1);
  }
  return false;
}

std::uint32_t Rol32(std::uint32_t value, unsigned int bits) noexcept {
  return (value << bits) | (value >> (32U - bits));
}

void FillRandomBytes(std::span<std::byte> out) {
  std::random_device rd;
  std::size_t i = 0;
  while (i < out.size()) {
    const unsigned int word = rd();
    for (int b = 0; b < 4 && i < out.size(); ++b, ++i) {
      out[i] = static_cast<std::byte>((word >> (b * 8)) & 0xFFU);
    }
  }
}

std::size_t FindHeaderTerminator(std::span<const std::byte> buffer) noexcept {
  if (buffer.size() < 4) return std::string_view::npos;
  const std::string_view sv(reinterpret_cast<const char*>(buffer.data()), buffer.size());
  return sv.find("\r\n\r\n");
}

} // namespace

std::string Base64Encode(std::span<const std::byte> data) {
  static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);

  std::size_t i = 0;
  while (i + 3 <= data.size()) {
    const std::uint32_t triple = (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[i])) << 16U) |
                                 (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[i + 1])) << 8U) |
                                 static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[i + 2]));
    out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
    out.push_back(kAlphabet[(triple >> 6U) & 0x3FU]);
    out.push_back(kAlphabet[triple & 0x3FU]);
    i += 3;
  }

  const std::size_t rem = data.size() - i;
  if (rem == 1) {
    const std::uint32_t v = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[i])) << 16U;
    out.push_back(kAlphabet[(v >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(v >> 12U) & 0x3FU]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const std::uint32_t v = (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[i])) << 16U) |
                            (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[i + 1])) << 8U);
    out.push_back(kAlphabet[(v >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(v >> 12U) & 0x3FU]);
    out.push_back(kAlphabet[(v >> 6U) & 0x3FU]);
    out.push_back('=');
  }
  return out;
}

std::array<std::byte, 20> Sha1(std::string_view input) {
  std::uint32_t h0 = 0x67452301U;
  std::uint32_t h1 = 0xEFCDAB89U;
  std::uint32_t h2 = 0x98BADCFEU;
  std::uint32_t h3 = 0x10325476U;
  std::uint32_t h4 = 0xC3D2E1F0U;

  const std::uint64_t bit_len = static_cast<std::uint64_t>(input.size()) * 8ULL;
  std::vector<std::uint8_t> msg(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    msg[i] = static_cast<std::uint8_t>(input[i]);
  }
  msg.push_back(0x80U);
  while ((msg.size() % 64U) != 56U) {
    msg.push_back(0x00U);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    msg.push_back(static_cast<std::uint8_t>((bit_len >> static_cast<unsigned int>(shift)) & 0xFFULL));
  }

  for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64U) {
    std::uint32_t w[80]{};
    for (std::size_t i = 0; i < 16U; ++i) {
      w[i] = (static_cast<std::uint32_t>(msg[chunk + i * 4U]) << 24U) |
             (static_cast<std::uint32_t>(msg[chunk + i * 4U + 1U]) << 16U) |
             (static_cast<std::uint32_t>(msg[chunk + i * 4U + 2U]) << 8U) |
             static_cast<std::uint32_t>(msg[chunk + i * 4U + 3U]);
    }
    for (std::size_t i = 16U; i < 80U; ++i) {
      w[i] = Rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1U);
    }

    std::uint32_t a = h0;
    std::uint32_t b = h1;
    std::uint32_t c = h2;
    std::uint32_t d = h3;
    std::uint32_t e = h4;

    for (std::size_t i = 0; i < 80U; ++i) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (i < 20U) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999U;
      } else if (i < 40U) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1U;
      } else if (i < 60U) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCU;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6U;
      }
      const std::uint32_t temp = Rol32(a, 5U) + f + e + k + w[i];
      e = d;
      d = c;
      c = Rol32(b, 30U);
      b = a;
      a = temp;
    }

    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }

  std::array<std::byte, 20> digest{};
  const std::uint32_t words[5] = {h0, h1, h2, h3, h4};
  for (std::size_t i = 0; i < 5U; ++i) {
    digest[i * 4U + 0U] = static_cast<std::byte>((words[i] >> 24U) & 0xFFU);
    digest[i * 4U + 1U] = static_cast<std::byte>((words[i] >> 16U) & 0xFFU);
    digest[i * 4U + 2U] = static_cast<std::byte>((words[i] >> 8U) & 0xFFU);
    digest[i * 4U + 3U] = static_cast<std::byte>(words[i] & 0xFFU);
  }
  return digest;
}

std::string GenerateWebSocketKey() {
  std::array<std::byte, 16> raw{};
  FillRandomBytes(raw);
  return Base64Encode(raw);
}

std::array<std::byte, 4> GenerateMaskKey() {
  std::array<std::byte, 4> mask{};
  FillRandomBytes(mask);
  return mask;
}

std::string ComputeAcceptKey(std::string_view key) {
  std::string combined;
  combined.reserve(key.size() + kWebSocketGuid.size());
  combined.append(key);
  combined.append(kWebSocketGuid);
  const auto digest = Sha1(combined);
  return Base64Encode(digest);
}

std::string BuildUpgradeRequest(const ParsedUrl& url, const ConnectOptions& options, std::string_view key) {
  std::string req;
  req.reserve(512);
  req += "GET " + url.target + " HTTP/1.1\r\n";
  req += "Host: " + url.host_header + "\r\n";
  req += "Upgrade: websocket\r\n";
  req += "Connection: Upgrade\r\n";
  req += "Sec-WebSocket-Key: ";
  req.append(key);
  req += "\r\n";
  req += "Sec-WebSocket-Version: 13\r\n";

  if (!options.subprotocols.empty()) {
    req += "Sec-WebSocket-Protocol: ";
    for (std::size_t i = 0; i < options.subprotocols.size(); ++i) {
      if (i > 0) req += ", ";
      req += options.subprotocols[i];
    }
    req += "\r\n";
  }

  for (const auto& header : options.headers) {
    req += header.name + ": " + header.value + "\r\n";
  }
  req += "\r\n";
  return req;
}

std::string BuildProxyConnectRequest(const ParsedUrl& target, const ParsedProxyUrl& proxy) {
  const bool ipv6 = target.host.find(':') != std::string::npos;
  const std::string authority =
      (ipv6 ? ("[" + target.host + "]") : target.host) + ":" + std::to_string(target.port);

  std::string req;
  req += "CONNECT " + authority + " HTTP/1.1\r\n";
  req += "Host: " + authority + "\r\n";
  req += "Proxy-Connection: Keep-Alive\r\n";
  if (!proxy.username.empty() || !proxy.password.empty()) {
    const std::string creds = proxy.username + ":" + proxy.password;
    const auto bytes = std::as_bytes(std::span(creds.data(), creds.size()));
    req += "Proxy-Authorization: Basic " + Base64Encode(bytes) + "\r\n";
  }
  req += "\r\n";
  return req;
}

ProxyConnectParseResult ParseProxyConnectResponse(std::span<const std::byte> buffer) {
  const std::size_t end = FindHeaderTerminator(buffer);
  if (end == std::string_view::npos) {
    if (buffer.size() > kMaxHandshakeHeaderBytes) {
      return ProxyConnectParseResult{
          .complete = true,
          .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                  .message = "HTTP proxy CONNECT response headers exceeded size limit."},
      };
    }
    return ProxyConnectParseResult{.complete = false};
  }

  const std::string_view block(reinterpret_cast<const char*>(buffer.data()), end);
  const std::size_t first_crlf = block.find("\r\n");
  const std::string_view status_line = (first_crlf == std::string_view::npos) ? block : block.substr(0, first_crlf);

  const std::size_t sp1 = status_line.find(' ');
  if (sp1 == std::string_view::npos || !status_line.starts_with("HTTP/1.")) {
    return ProxyConnectParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{.code = WebSocketErrorCode::ConnectionFailed,
                                .message = "Malformed HTTP proxy CONNECT status line."},
    };
  }
  const std::string_view after_sp1 = status_line.substr(sp1 + 1);
  const std::size_t sp2 = after_sp1.find(' ');
  const std::string_view code_sv = (sp2 == std::string_view::npos) ? after_sp1 : after_sp1.substr(0, sp2);

  int status_code = 0;
  const auto [ptr, ec] = std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), status_code);
  if (ec != std::errc{} || ptr != code_sv.data() + code_sv.size()) {
    return ProxyConnectParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{.code = WebSocketErrorCode::ConnectionFailed,
                                .message = "Invalid HTTP status code from proxy CONNECT."},
    };
  }

  if (status_code < 200 || status_code >= 300) {
    return ProxyConnectParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{.code = WebSocketErrorCode::ConnectionFailed,
                                .http_status = status_code,
                                .message = "HTTP proxy rejected CONNECT tunnel with status " +
                                           std::to_string(status_code) + "."},
    };
  }

  return ProxyConnectParseResult{.complete = true, .bytes_consumed = end + 4};
}

HandshakeParseResult ParseHandshakeResponse(std::span<const std::byte> buffer,
                                            std::string_view expected_accept,
                                            const std::vector<std::string>& requested_subprotocols,
                                            const ParsedUrl& url) {
  const std::size_t end = FindHeaderTerminator(buffer);
  if (end == std::string_view::npos) {
    if (buffer.size() > kMaxHandshakeHeaderBytes) {
      return HandshakeParseResult{
          .complete = true,
          .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                  .message = "WebSocket handshake response headers exceeded 64 KiB limit."},
      };
    }
    return HandshakeParseResult{.complete = false};
  }

  const std::string_view block(reinterpret_cast<const char*>(buffer.data()), end);
  const std::size_t first_crlf = block.find("\r\n");
  const std::string_view status_line = (first_crlf == std::string_view::npos) ? block : block.substr(0, first_crlf);

  const std::size_t sp1 = status_line.find(' ');
  if (sp1 == std::string_view::npos || !status_line.starts_with("HTTP/1.1")) {
    return HandshakeParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                .message = "Invalid HTTP/1.1 status line in WebSocket handshake response."},
    };
  }

  const std::string_view after_sp1 = status_line.substr(sp1 + 1);
  const std::size_t sp2 = after_sp1.find(' ');
  const std::string_view code_sv = (sp2 == std::string_view::npos) ? after_sp1 : after_sp1.substr(0, sp2);

  int status_code = 0;
  const auto [ptr, ec] = std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), status_code);
  if (ec != std::errc{} || ptr != code_sv.data() + code_sv.size() || status_code < 100 || status_code > 999) {
    return HandshakeParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                .message = "Malformed HTTP status code in WebSocket handshake response."},
    };
  }

  if (status_code != 101) {
    return HandshakeParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{
            .code = WebSocketErrorCode::HandshakeFailed,
            .http_status = status_code,
            .message = "WebSocket handshake rejected with HTTP status " + std::to_string(status_code) + ".",
        },
    };
  }

  std::vector<HttpHeader> headers;
  bool has_upgrade = false;
  bool has_connection = false;
  std::optional<std::string> accept_value;
  std::optional<std::string> selected_protocol;

  if (first_crlf != std::string_view::npos) {
    std::string_view lines = block.substr(first_crlf + 2);
    while (!lines.empty()) {
      const std::size_t next = lines.find("\r\n");
      const std::string_view line = (next == std::string_view::npos) ? lines : lines.substr(0, next);
      const std::size_t colon = line.find(':');
      if (colon == std::string_view::npos || colon == 0) {
        return HandshakeParseResult{
            .complete = true,
            .bytes_consumed = end + 4,
            .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                    .message = "Malformed HTTP header in WebSocket 101 response."},
        };
      }
      const std::string_view name = line.substr(0, colon);
      const std::string_view val = TrimOws(line.substr(colon + 1));
      headers.push_back(HttpHeader{.name = std::string(name), .value = std::string(val)});

      if (EqualsIgnoreCaseAscii(name, "upgrade") && HeaderContainsToken(val, "websocket")) {
        has_upgrade = true;
      } else if (EqualsIgnoreCaseAscii(name, "connection") && HeaderContainsToken(val, "upgrade")) {
        has_connection = true;
      } else if (EqualsIgnoreCaseAscii(name, "sec-websocket-accept")) {
        if (accept_value.has_value()) {
          return HandshakeParseResult{
              .complete = true,
              .bytes_consumed = end + 4,
              .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                      .message = "Duplicate Sec-WebSocket-Accept header in 101 response."},
          };
        }
        accept_value = std::string(val);
      } else if (EqualsIgnoreCaseAscii(name, "sec-websocket-protocol")) {
        if (selected_protocol.has_value()) {
          return HandshakeParseResult{
              .complete = true,
              .bytes_consumed = end + 4,
              .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                      .message = "Duplicate Sec-WebSocket-Protocol header in 101 response."},
          };
        }
        selected_protocol = std::string(val);
      }

      if (next == std::string_view::npos) break;
      lines.remove_prefix(next + 2);
    }
  }

  if (!has_upgrade || !has_connection || !accept_value || *accept_value != expected_accept) {
    return HandshakeParseResult{
        .complete = true,
        .bytes_consumed = end + 4,
        .error = WebSocketError{.code = WebSocketErrorCode::HandshakeFailed,
                                .http_status = 101,
                                .message = "WebSocket 101 response failed RFC 6455 Upgrade/Accept validation."},
    };
  }

  if (selected_protocol) {
    const bool offered = std::find(requested_subprotocols.begin(), requested_subprotocols.end(),
                                   *selected_protocol) != requested_subprotocols.end();
    if (!offered) {
      return HandshakeParseResult{
          .complete = true,
          .bytes_consumed = end + 4,
          .error = WebSocketError{.code = WebSocketErrorCode::ProtocolError,
                                  .http_status = 101,
                                  .message = "Server selected an unrequested WebSocket subprotocol: " +
                                             *selected_protocol},
      };
    }
  }

  HandshakeInfo info;
  info.url = url.normalized_url;
  info.subprotocol = selected_protocol.value_or(std::string{});
  info.headers = std::move(headers);
  return HandshakeParseResult{
      .complete = true,
      .bytes_consumed = end + 4,
      .handshake = std::move(info),
  };
}

Bytes EncodeClientFrame(Opcode opcode, std::span<const std::byte> payload, bool fin,
                        std::optional<std::array<std::byte, 4>> mask_override) {
  const auto mask = mask_override.value_or(GenerateMaskKey());
  const std::size_t len = payload.size();

  std::size_t header_len = 2 + 4;
  if (len >= 126 && len <= 65535) {
    header_len += 2;
  } else if (len > 65535) {
    header_len += 8;
  }

  Bytes frame(header_len + len);
  std::size_t pos = 0;

  frame[pos++] = static_cast<std::byte>((fin ? 0x80U : 0x00U) | (static_cast<std::uint8_t>(opcode) & 0x0FU));
  if (len < 126) {
    frame[pos++] = static_cast<std::byte>(0x80U | static_cast<std::uint8_t>(len));
  } else if (len <= 65535) {
    frame[pos++] = static_cast<std::byte>(0x80U | 126U);
    frame[pos++] = static_cast<std::byte>((len >> 8U) & 0xFFU);
    frame[pos++] = static_cast<std::byte>(len & 0xFFU);
  } else {
    frame[pos++] = static_cast<std::byte>(0x80U | 127U);
    const std::uint64_t len64 = static_cast<std::uint64_t>(len);
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame[pos++] = static_cast<std::byte>((len64 >> static_cast<unsigned int>(shift)) & 0xFFULL);
    }
  }

  for (std::size_t i = 0; i < 4; ++i) {
    frame[pos++] = mask[i];
  }
  for (std::size_t i = 0; i < len; ++i) {
    frame[pos + i] = payload[i] ^ mask[i & 3U];
  }
  return frame;
}

Bytes EncodeClientMessage(const Message& message) {
  if (message.IsText()) {
    const auto text = message.TextView();
    return EncodeClientFrame(Opcode::Text, std::as_bytes(std::span(text.data(), text.size())));
  }
  return EncodeClientFrame(Opcode::Binary, message.BinaryView());
}

Bytes EncodeClientPing(std::span<const std::byte> payload) {
  return EncodeClientFrame(Opcode::Ping, payload);
}

Bytes EncodeClientPong(std::span<const std::byte> payload) {
  return EncodeClientFrame(Opcode::Pong, payload);
}

Bytes EncodeClientClose(std::uint16_t code, std::string_view reason) {
  Bytes payload(2 + reason.size());
  payload[0] = static_cast<std::byte>((code >> 8U) & 0xFFU);
  payload[1] = static_cast<std::byte>(code & 0xFFU);
  if (!reason.empty()) {
    std::memcpy(payload.data() + 2, reason.data(), reason.size());
  }
  return EncodeClientFrame(Opcode::Close, payload);
}

// -----------------------------------------------------------------------------
// FrameDecoder
// -----------------------------------------------------------------------------

FrameDecoder::FrameDecoder(std::size_t max_message_bytes) : max_message_bytes_(max_message_bytes) {}

WebSocketResult<void> FrameDecoder::Feed(std::span<const std::byte> data, std::vector<DecodedEvent>& out) {
  if (!data.empty()) {
    if (read_offset_ > 0 && read_offset_ == buffer_.size()) {
      buffer_.clear();
      read_offset_ = 0;
    } else if (read_offset_ > 65536 && read_offset_ * 2 >= buffer_.size()) {
      buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
      read_offset_ = 0;
    }
    buffer_.insert(buffer_.end(), data.begin(), data.end());
  }

  while (true) {
    const std::size_t available = buffer_.size() - read_offset_;
    if (available < 2) {
      break;
    }

    const std::uint8_t b0 = std::to_integer<std::uint8_t>(buffer_[read_offset_]);
    const std::uint8_t b1 = std::to_integer<std::uint8_t>(buffer_[read_offset_ + 1]);

    const bool fin = (b0 & 0x80U) != 0;
    const std::uint8_t rsv = static_cast<std::uint8_t>((b0 >> 4U) & 0x07U);
    const std::uint8_t opcode = static_cast<std::uint8_t>(b0 & 0x0FU);
    const bool masked = (b1 & 0x80U) != 0;
    std::uint64_t payload_len = static_cast<std::uint64_t>(b1 & 0x7FU);

    if (rsv != 0) {
      return WebSocketResult<void>::Failure(WebSocketError{
          .code = WebSocketErrorCode::ProtocolError,
          .message = "Received WebSocket frame with non-zero reserved bits.",
      });
    }
    if (masked) {
      return WebSocketResult<void>::Failure(WebSocketError{
          .code = WebSocketErrorCode::ProtocolError,
          .message = "Received masked WebSocket frame from server (forbidden by RFC 6455).",
      });
    }

    std::size_t header_size = 2;
    if (payload_len == 126) {
      if (available < 4) break;
      payload_len = (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(buffer_[read_offset_ + 2])) << 8U) |
                    static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(buffer_[read_offset_ + 3]));
      header_size = 4;
    } else if (payload_len == 127) {
      if (available < 10) break;
      payload_len = 0;
      for (std::size_t i = 0; i < 8; ++i) {
        payload_len = (payload_len << 8U) |
                      static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(buffer_[read_offset_ + 2 + i]));
      }
      if ((payload_len & (1ULL << 63U)) != 0) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .message = "Received WebSocket frame with invalid 64-bit length MSB set.",
        });
      }
      header_size = 10;
    }

    const bool is_control = (opcode & 0x08U) != 0;
    if (is_control) {
      if (!fin || payload_len > 125) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .message = "Received fragmented or oversized WebSocket control frame.",
        });
      }
    } else {
      const std::size_t existing = in_fragmented_ ? fragmented_payload_.size() : 0;
      if (payload_len > max_message_bytes_ ||
          static_cast<std::size_t>(payload_len) > max_message_bytes_ - existing) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::MessageTooLarge,
            .close_code = CloseCode::MessageTooBig,
            .message = "Incoming WebSocket message exceeded max_message_bytes limit.",
        });
      }
    }

    if (available - header_size < payload_len) {
      break;
    }

    const std::span<const std::byte> payload(buffer_.data() + read_offset_ + header_size,
                                             static_cast<std::size_t>(payload_len));
    read_offset_ += header_size + static_cast<std::size_t>(payload_len);

    auto processed = ProcessFrame(fin, rsv, opcode, payload, out);
    if (!processed.Succeeded()) {
      return processed;
    }
  }

  if (read_offset_ == buffer_.size()) {
    buffer_.clear();
    read_offset_ = 0;
  }
  return WebSocketResult<void>::Success();
}

WebSocketResult<void> FrameDecoder::ProcessFrame(bool fin, std::uint8_t, std::uint8_t opcode_raw,
                                                 std::span<const std::byte> payload,
                                                 std::vector<DecodedEvent>& out) {
  switch (opcode_raw) {
    case static_cast<std::uint8_t>(Opcode::Ping): {
      out.emplace_back(PingFrame{Bytes(payload.begin(), payload.end())});
      return WebSocketResult<void>::Success();
    }
    case static_cast<std::uint8_t>(Opcode::Pong): {
      out.emplace_back(PongFrame{Bytes(payload.begin(), payload.end())});
      return WebSocketResult<void>::Success();
    }
    case static_cast<std::uint8_t>(Opcode::Close): {
      if (payload.empty()) {
        out.emplace_back(CloseInfo{.code = CloseCode::NoStatusReceived, .reason = {}, .was_clean = true});
        return WebSocketResult<void>::Success();
      }
      if (payload.size() == 1) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .close_code = CloseCode::ProtocolError,
            .message = "Received WebSocket Close frame with 1-byte payload.",
        });
      }
      const std::uint16_t code =
          static_cast<std::uint16_t>((static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(payload[0])) << 8U) |
                                     static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(payload[1])));
      if (!IsValidWireCloseCode(code)) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .close_code = CloseCode::ProtocolError,
            .message = "Received WebSocket Close frame with invalid status code.",
        });
      }
      std::string reason(reinterpret_cast<const char*>(payload.data() + 2), payload.size() - 2);
      if (!IsValidUtf8(reason)) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .close_code = CloseCode::InvalidPayload,
            .message = "Received WebSocket Close frame with invalid UTF-8 reason.",
        });
      }
      out.emplace_back(CloseInfo{.code = code, .reason = std::move(reason), .was_clean = true});
      return WebSocketResult<void>::Success();
    }
    case static_cast<std::uint8_t>(Opcode::Text):
    case static_cast<std::uint8_t>(Opcode::Binary): {
      if (in_fragmented_) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .close_code = CloseCode::ProtocolError,
            .message = "Received new WebSocket data frame before previous fragmented message finished.",
        });
      }
      const MessageKind kind = (opcode_raw == static_cast<std::uint8_t>(Opcode::Text))
                                   ? MessageKind::Text
                                   : MessageKind::Binary;
      if (fin) {
        if (kind == MessageKind::Text) {
          std::string text(reinterpret_cast<const char*>(payload.data()), payload.size());
          if (!IsValidUtf8(text)) {
            return WebSocketResult<void>::Failure(WebSocketError{
                .code = WebSocketErrorCode::ProtocolError,
                .close_code = CloseCode::InvalidPayload,
                .message = "Received WebSocket text frame with invalid UTF-8 payload.",
            });
          }
          out.emplace_back(Message::Text(std::move(text)));
        } else {
          out.emplace_back(Message::Binary(Bytes(payload.begin(), payload.end())));
        }
        return WebSocketResult<void>::Success();
      }
      in_fragmented_ = true;
      fragmented_kind_ = kind;
      fragmented_payload_.assign(payload.begin(), payload.end());
      return WebSocketResult<void>::Success();
    }
    case static_cast<std::uint8_t>(Opcode::Continuation): {
      if (!in_fragmented_) {
        return WebSocketResult<void>::Failure(WebSocketError{
            .code = WebSocketErrorCode::ProtocolError,
            .close_code = CloseCode::ProtocolError,
            .message = "Received unexpected WebSocket continuation frame.",
        });
      }
      fragmented_payload_.insert(fragmented_payload_.end(), payload.begin(), payload.end());
      if (!fin) {
        return WebSocketResult<void>::Success();
      }
      in_fragmented_ = false;
      Bytes assembled = std::move(fragmented_payload_);
      fragmented_payload_.clear();
      if (fragmented_kind_ == MessageKind::Text) {
        std::string text(reinterpret_cast<const char*>(assembled.data()), assembled.size());
        if (!IsValidUtf8(text)) {
          return WebSocketResult<void>::Failure(WebSocketError{
              .code = WebSocketErrorCode::ProtocolError,
              .close_code = CloseCode::InvalidPayload,
              .message = "Received fragmented WebSocket text message with invalid UTF-8 payload.",
          });
        }
        out.emplace_back(Message::Text(std::move(text)));
      } else {
        out.emplace_back(Message::Binary(std::move(assembled)));
      }
      return WebSocketResult<void>::Success();
    }
    default:
      return WebSocketResult<void>::Failure(WebSocketError{
          .code = WebSocketErrorCode::ProtocolError,
          .close_code = CloseCode::ProtocolError,
          .message = "Received unsupported WebSocket frame opcode.",
      });
  }
}

} // namespace huxerui::websocket::detail::rfc6455
