#include "rfc6455.h"
#include "websocket_internal.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using namespace huxerui;
using namespace huxerui::websocket;
using namespace huxerui::websocket::detail;
using namespace huxerui::websocket::detail::rfc6455;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n";              \
      ++g_failures;                                                                                \
    }                                                                                              \
  } while (false)

Bytes MakeServerFrame(Opcode opcode, std::span<const std::byte> payload, bool fin = true, bool masked = false,
                      std::uint8_t rsv = 0) {
  Bytes out;
  out.push_back(static_cast<std::byte>((fin ? 0x80U : 0x00U) | ((rsv & 0x07U) << 4U) |
                                       (static_cast<std::uint8_t>(opcode) & 0x0FU)));
  const std::uint8_t mask_bit = masked ? 0x80U : 0x00U;
  if (payload.size() < 126) {
    out.push_back(static_cast<std::byte>(mask_bit | static_cast<std::uint8_t>(payload.size())));
  } else if (payload.size() <= 65535) {
    out.push_back(static_cast<std::byte>(mask_bit | 126U));
    out.push_back(static_cast<std::byte>((payload.size() >> 8U) & 0xFFU));
    out.push_back(static_cast<std::byte>(payload.size() & 0xFFU));
  } else {
    out.push_back(static_cast<std::byte>(mask_bit | 127U));
    const std::uint64_t len64 = payload.size();
    for (int shift = 56; shift >= 0; shift -= 8) {
      out.push_back(static_cast<std::byte>((len64 >> static_cast<unsigned int>(shift)) & 0xFFULL));
    }
  }
  if (masked) {
    for (int i = 0; i < 4; ++i) out.push_back(std::byte{0x11});
  }
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

void TestPlatformCapabilities() {
  const Capabilities caps = GetCapabilities();
#if defined(_WIN32)
  CHECK(caps.client == CapabilityStatus::Available);
  CHECK(caps.custom_headers == CapabilityStatus::Available);
  CHECK(caps.custom_proxy == CapabilityStatus::Available);
  CHECK(caps.protocol_ping == CapabilityStatus::Unsupported);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Available);
  CHECK(caps.response_headers == CapabilityStatus::Available);
  CHECK(caps.http_failure_status == CapabilityStatus::Available);
#elif defined(__EMSCRIPTEN__)
  CHECK(caps.custom_headers == CapabilityStatus::Unsupported);
  CHECK(caps.custom_proxy == CapabilityStatus::Unsupported);
  CHECK(caps.protocol_ping == CapabilityStatus::Unsupported);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Unsupported);
  CHECK(caps.response_headers == CapabilityStatus::Unsupported);
  CHECK(caps.http_failure_status == CapabilityStatus::Unsupported);
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  CHECK(caps.client == CapabilityStatus::Available);
  CHECK(caps.custom_headers == CapabilityStatus::Available);
  CHECK(caps.custom_proxy == CapabilityStatus::Available);
  CHECK(caps.protocol_ping == CapabilityStatus::Available);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Available);
  CHECK(caps.response_headers == CapabilityStatus::Available);
  CHECK(caps.http_failure_status == CapabilityStatus::Available);
#elif defined(__APPLE__)
  CHECK(caps.client == CapabilityStatus::Available);
  CHECK(caps.custom_headers == CapabilityStatus::Available);
  CHECK(caps.custom_proxy == CapabilityStatus::Available);
  CHECK(caps.protocol_ping == CapabilityStatus::Available);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Available);
  CHECK(caps.response_headers == CapabilityStatus::Available);
  CHECK(caps.http_failure_status == CapabilityStatus::Available);
#elif defined(__ANDROID__)
  CHECK(caps.client == CapabilityStatus::Available);
  CHECK(caps.custom_headers == CapabilityStatus::Available);
  CHECK(caps.custom_proxy == CapabilityStatus::Available);
  CHECK(caps.protocol_ping == CapabilityStatus::Available);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Available);
  CHECK(caps.response_headers == CapabilityStatus::Available);
  CHECK(caps.http_failure_status == CapabilityStatus::Available);
#elif defined(__linux__)
  CHECK(caps.client == CapabilityStatus::Available);
  CHECK(caps.custom_headers == CapabilityStatus::Available);
  CHECK(caps.custom_proxy == CapabilityStatus::Available);
  CHECK(caps.protocol_ping == CapabilityStatus::Available);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Available);
  CHECK(caps.response_headers == CapabilityStatus::Available);
  CHECK(caps.http_failure_status == CapabilityStatus::Available);
#endif
}

void TestUrlParsing() {
  {
    auto r = ParseWebSocketUrl("ws://example.com/chat?room=1");
    CHECK(r.Succeeded());
    CHECK(!r->secure);
    CHECK(r->host == "example.com");
    CHECK(r->port == 80);
    CHECK(r->host_header == "example.com");
    CHECK(r->target == "/chat?room=1");
  }
  {
    auto r = ParseWebSocketUrl("WSS://Example.COM:8443");
    CHECK(r.Succeeded());
    CHECK(r->secure);
    CHECK(r->port == 8443);
    CHECK(r->host_header == "Example.COM:8443");
    CHECK(r->target == "/");
  }
  {
    auto r = ParseWebSocketUrl("ws://[::1]:9000?token=abc");
    CHECK(r.Succeeded());
    CHECK(r->host == "::1");
    CHECK(r->port == 9000);
    CHECK(r->host_header == "[::1]:9000");
    CHECK(r->target == "/?token=abc");
  }
  CHECK(!ParseWebSocketUrl("https://example.com").Succeeded());
  CHECK(!ParseWebSocketUrl("ws://example.com/a#frag").Succeeded());
  CHECK(!ParseWebSocketUrl("ws://user:pass@example.com").Succeeded());
  CHECK(!ParseWebSocketUrl("ws://example.com:0").Succeeded());
  CHECK(!ParseWebSocketUrl("ws://example.com:70000").Succeeded());
  CHECK(!ParseWebSocketUrl("ws://example.com/bad path").Succeeded());
}

void TestValidation() {
  CHECK(IsValidUtf8(""));
  CHECK(IsValidUtf8("hello world"));
  CHECK(IsValidUtf8("\xE4\xBD\xA0\xE5\xA5\xBD\xF0\x9F\x9A\x80"));
  CHECK(!IsValidUtf8(std::string_view("\xC0\xAF", 2)));
  CHECK(!IsValidUtf8(std::string_view("\xED\xA0\x80", 3)));
  CHECK(!IsValidUtf8(std::string_view("\xF4\x90\x80\x80", 4)));
  CHECK(!IsValidUtf8(std::string_view("\xE4\xBD", 2)));

  ConnectOptions bad_header;
  bad_header.url = "wss://example.com/ws";
  bad_header.headers = {{"Sec-WebSocket-Key", "override"}};
  CHECK(!ValidateConnectOptions(bad_header).Succeeded());

  ConnectOptions dup_proto;
  dup_proto.url = "wss://example.com/ws";
  dup_proto.subprotocols = {"chat", "chat"};
  CHECK(!ValidateConnectOptions(dup_proto).Succeeded());

  CHECK(ValidateCloseArguments(CloseCode::Normal, "bye").Succeeded());
  CHECK(ValidateCloseArguments(4001, "custom").Succeeded());
  CHECK(!ValidateCloseArguments(1006, "forbidden").Succeeded());
  CHECK(!ValidateCloseArguments(1000, std::string(124, 'a')).Succeeded());
}

void TestRfc6455HandshakeAndAcceptVector() {
  const std::string accept = ComputeAcceptKey("dGhlIHNhbXBsZSBub25jZQ==");
  CHECK(accept == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

  auto url = ParseWebSocketUrl("wss://echo.example.com/socket").Value();
  ConnectOptions opts;
  opts.url = url.normalized_url;
  opts.subprotocols = {"chat", "superchat"};
  opts.headers = {{"Authorization", "Bearer abc"}};
  const std::string req = BuildUpgradeRequest(url, opts, "dGhlIHNhbXBsZSBub25jZQ==");
  CHECK(req.find("GET /socket HTTP/1.1\r\n") == 0);
  CHECK(req.find("Host: echo.example.com\r\n") != std::string::npos);
  CHECK(req.find("Sec-WebSocket-Protocol: chat, superchat\r\n") != std::string::npos);
  CHECK(req.find("Authorization: Bearer abc\r\n") != std::string::npos);

  const std::string resp =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
      "Sec-WebSocket-Protocol: superchat\r\n"
      "X-Server: test\r\n\r\nEXTRA";
  auto parsed = ParseHandshakeResponse(std::as_bytes(std::span(resp.data(), resp.size())), accept, opts.subprotocols,
                                       url);
  CHECK(parsed.complete);
  CHECK(!parsed.error.has_value());
  CHECK(parsed.handshake.has_value());
  CHECK(parsed.handshake->subprotocol == "superchat");
  CHECK(resp.size() - parsed.bytes_consumed == 5);

  const std::string unauthorized = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n";
  auto denied = ParseHandshakeResponse(std::as_bytes(std::span(unauthorized.data(), unauthorized.size())), accept,
                                       opts.subprotocols, url);
  CHECK(denied.complete);
  CHECK(denied.error.has_value());
  CHECK(denied.error->code == WebSocketErrorCode::HandshakeFailed);
  CHECK(denied.error->http_status == 401);
}

void TestClientEncodingAndDecoder() {
  const std::array<std::byte, 4> mask{std::byte{0x37}, std::byte{0xFA}, std::byte{0x21}, std::byte{0x3D}};
  const std::string text = "Hello";
  Bytes encoded = EncodeClientFrame(Opcode::Text, std::as_bytes(std::span(text.data(), text.size())), true, mask);
  CHECK(encoded.size() == 2 + 4 + 5);
  CHECK(std::to_integer<std::uint8_t>(encoded[0]) == 0x81U);
  CHECK(std::to_integer<std::uint8_t>(encoded[1]) == (0x80U | 5U));

  FrameDecoder decoder(1024);
  std::vector<DecodedEvent> events;
  const std::string part1 = "Hel";
  const std::string ping_data = "p!";
  const std::string part2 = "lo!";
  Bytes stream;
  auto f1 = MakeServerFrame(Opcode::Text, std::as_bytes(std::span(part1.data(), part1.size())), false);
  auto fp = MakeServerFrame(Opcode::Ping, std::as_bytes(std::span(ping_data.data(), ping_data.size())), true);
  auto f2 = MakeServerFrame(Opcode::Continuation, std::as_bytes(std::span(part2.data(), part2.size())), true);
  stream.insert(stream.end(), f1.begin(), f1.end());
  stream.insert(stream.end(), fp.begin(), fp.end());
  stream.insert(stream.end(), f2.begin(), f2.end());

  for (std::size_t i = 0; i < stream.size(); ++i) {
    auto res = decoder.Feed(std::span<const std::byte>(&stream[i], 1), events);
    CHECK(res.Succeeded());
  }
  CHECK(events.size() == 2);
  CHECK(std::holds_alternative<PingFrame>(events[0]));
  CHECK(std::holds_alternative<Message>(events[1]));
  CHECK(std::get<Message>(events[1]).TextView() == "Hello!");

  FrameDecoder small_decoder(4);
  std::vector<DecodedEvent> small_events;
  const std::string big = "12345";
  auto fbig = MakeServerFrame(Opcode::Binary, std::as_bytes(std::span(big.data(), big.size())), true);
  auto big_res = small_decoder.Feed(fbig, small_events);
  CHECK(!big_res.Succeeded());
  CHECK(big_res.Error().code == WebSocketErrorCode::MessageTooLarge);

  FrameDecoder mask_decoder(1024);
  std::vector<DecodedEvent> mask_events;
  auto fmasked = MakeServerFrame(Opcode::Binary, std::as_bytes(std::span(part1.data(), part1.size())), true, true);
  auto mask_res = mask_decoder.Feed(fmasked, mask_events);
  CHECK(!mask_res.Succeeded());
  CHECK(mask_res.Error().code == WebSocketErrorCode::ProtocolError);
}

void TestProxyConnectParsing() {
  auto proxy = ParseProxyUrl("http://alice:secret@127.0.0.1:8080").Value();
  auto url = ParseWebSocketUrl("wss://target.example.com:443/ws").Value();
  const std::string req = BuildProxyConnectRequest(url, proxy);
  CHECK(req.find("CONNECT target.example.com:443 HTTP/1.1\r\n") == 0);
  CHECK(req.find("Proxy-Authorization: Basic ") != std::string::npos);

  const std::string ok_resp = "HTTP/1.1 200 Connection Established\r\n\r\n";
  auto ok = ParseProxyConnectResponse(std::as_bytes(std::span(ok_resp.data(), ok_resp.size())));
  CHECK(ok.complete && !ok.error.has_value());

  const std::string err_resp = "HTTP/1.1 407 Proxy Authentication Required\r\n\r\n";
  auto err = ParseProxyConnectResponse(std::as_bytes(std::span(err_resp.data(), err_resp.size())));
  CHECK(err.complete && err.error.has_value());
  CHECK(err.error->http_status == 407);
}

} // namespace

#if defined(__EMSCRIPTEN__)
#include <emscripten/bind.h>
#endif

int RunAllUnitTests() {
  g_failures = 0;
  TestPlatformCapabilities();
  TestUrlParsing();
  TestValidation();
  TestRfc6455HandshakeAndAcceptVector();
  TestClientEncodingAndDecoder();
  TestProxyConnectParsing();
  if (g_failures > 0) {
    std::cerr << g_failures << " unit test check(s) failed.\n";
    return 1;
  }
  std::cout << "All Lib-WebSocket unit tests passed.\n";
  return 0;
}

#if defined(__EMSCRIPTEN__)
EMSCRIPTEN_BINDINGS(huxerui_websocket_unit_tests) {
  emscripten::function("runUnitTests", &RunAllUnitTests);
}
#else
int main() {
  return RunAllUnitTests();
}
#endif
