#pragma once

#include "websocket_internal.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace huxerui::websocket::detail::rfc6455 {

enum class Opcode : std::uint8_t {
  Continuation = 0x0,
  Text = 0x1,
  Binary = 0x2,
  Close = 0x8,
  Ping = 0x9,
  Pong = 0xA,
};

struct PingFrame {
  Bytes payload;
};

struct PongFrame {
  Bytes payload;
};

using DecodedEvent = std::variant<Message, PingFrame, PongFrame, CloseInfo>;

/// Base64 encoding (RFC 4648).
std::string Base64Encode(std::span<const std::byte> data);

/// SHA-1 digest (RFC 3174) used by RFC 6455 handshake accept computation.
std::array<std::byte, 20> Sha1(std::string_view input);

/// Generates a random 16-byte Base64-encoded Sec-WebSocket-Key.
std::string GenerateWebSocketKey();

/// Generates a random 4-byte client masking key.
std::array<std::byte, 4> GenerateMaskKey();

/// Computes the expected Sec-WebSocket-Accept header value for a given key.
std::string ComputeAcceptKey(std::string_view key);

/// Builds the RFC 6455 HTTP/1.1 Upgrade request bytes.
std::string BuildUpgradeRequest(const ParsedUrl& url, const ConnectOptions& options, std::string_view key);

/// Builds an HTTP/1.1 CONNECT tunnel request for an HTTP proxy.
std::string BuildProxyConnectRequest(const ParsedUrl& target, const ParsedProxyUrl& proxy);

struct ProxyConnectParseResult {
  bool complete = false;
  std::size_t bytes_consumed = 0;
  std::optional<WebSocketError> error{};
};

/// Parses an HTTP CONNECT proxy response header block.
ProxyConnectParseResult ParseProxyConnectResponse(std::span<const std::byte> buffer);

struct HandshakeParseResult {
  bool complete = false;
  std::size_t bytes_consumed = 0;
  std::optional<HandshakeInfo> handshake{};
  std::optional<WebSocketError> error{};
};

/// Parses and validates an RFC 6455 HTTP/1.1 101 Switching Protocols response.
HandshakeParseResult ParseHandshakeResponse(std::span<const std::byte> buffer,
                                            std::string_view expected_accept,
                                            const std::vector<std::string>& requested_subprotocols,
                                            const ParsedUrl& url);

/// Encodes one masked client-to-server RFC 6455 frame.
Bytes EncodeClientFrame(Opcode opcode, std::span<const std::byte> payload, bool fin = true,
                        std::optional<std::array<std::byte, 4>> mask_override = std::nullopt);

Bytes EncodeClientMessage(const Message& message);
Bytes EncodeClientPing(std::span<const std::byte> payload);
Bytes EncodeClientPong(std::span<const std::byte> payload);
Bytes EncodeClientClose(std::uint16_t code, std::string_view reason);

/// Stateful incremental RFC 6455 server-to-client frame decoder with message reassembly.
class FrameDecoder final {
public:
  explicit FrameDecoder(std::size_t max_message_bytes);

  /// Feeds raw bytes from the transport and appends decoded events to `out`.
  /// Returns an error if a protocol violation or MessageTooLarge occurs.
  WebSocketResult<void> Feed(std::span<const std::byte> data, std::vector<DecodedEvent>& out);

private:
  WebSocketResult<void> ProcessFrame(bool fin, std::uint8_t rsv, std::uint8_t opcode_raw,
                                     std::span<const std::byte> payload,
                                     std::vector<DecodedEvent>& out);

  std::size_t max_message_bytes_;
  Bytes buffer_;
  std::size_t read_offset_ = 0;

  bool in_fragmented_ = false;
  MessageKind fragmented_kind_ = MessageKind::Binary;
  Bytes fragmented_payload_;
};

} // namespace huxerui::websocket::detail::rfc6455
