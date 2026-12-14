# Lib-WebSocket Design

`Lib-WebSocket` (`HuxerUI::WebSocket`, namespace `huxerui::websocket`) provides a cross-platform RFC 6455 WebSocket client library for HuxerUI applications.

## Responsibilities & Ecosystem Boundaries

- **vs. HuxerUI Core (`HttpClient` / `http.h`)**: `HttpClient` handles request/response HTTP(S) transfers with pull-based response streams and minimal OS dependencies. `Lib-WebSocket` owns long-lived full-duplex RFC 6455 message framing, ping/pong liveness, backpressure queues, and managed reconnection policies. It reuses Core's `HttpHeader`, `HttpProxy`, `Bytes`, `Result`, `Task`, `TaskScope`, and `ApplicationLifecycleState`.
- **vs. `HuxerUI/Lib-LocalNetwork`**: `Lib-LocalNetwork` handles LAN peer discovery (DNS-SD), Wi-Fi hotspot association, Android network route binding, device key pairing (`huxer-lan/2`), and byte-stream transport (including its private `/huxer-lan/v1` browser WSS bridge). `Lib-WebSocket` is a general-purpose RFC 6455 client without LAN discovery or Wi-Fi permission dependencies.

## Two-Layer API Architecture

1. **`WebSocket` (Single Connection)**:
   - Move-only, deterministic RFC 6455 connection (`Connecting -> Open -> Closing -> Closed`).
   - Full-duplex: 1 pending `ReceiveAsync()` can run concurrently with FIFO `SendAsync()` / `TrySend()`.
   - Bounded receive queue (`Limits::receive_queue_bytes`, `Limits::receive_queue_messages`): native backends pause reading when full to apply TCP flow-control backpressure; Web closes with `1000` (per WHATWG `WebSocket.close()` code restrictions) and surfaces `BackpressureExceeded` to prevent unbounded memory growth.
   - Bounded send queue (`Limits::send_queue_bytes`): `SendAsync()` suspends until outbound bytes drain below low water; `TrySend()` fails fast with `BackpressureExceeded`.
2. **`ReconnectingWebSocket` (Managed Session)**:
   - Built on `WebSocket` and driven by pull-based `NextEventAsync()`.
   - Exponential backoff with symmetric jitter, `prepare_connect` async hook for auth token refresh, customizable `should_reconnect`, immediate `TriggerReconnect()`, HuxerUI `ApplicationLifecycleState` background pause, and cross-platform `ApplicationHeartbeat`.

## Six-Platform Backend Matrix

| Platform | Backend | Custom Headers | Custom Proxy | Manual `PingAsync` | `ProtocolHeartbeat` | Response Headers & HTTP Error Status |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| **Windows** | WinHTTP WebSocket API | Yes | Yes | Unsupported (WinHTTP limitation) | Yes (`WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL`) | Yes |
| **macOS (12+)** | `NSURLSessionWebSocketTask` (independent) | Yes | Yes | Yes | Yes | Yes |
| **iOS (15+)** | `NSURLSessionWebSocketTask` (independent) | Yes | Yes | Yes | Yes | Yes |
| **Linux** | POSIX socket + Mbed TLS + RFC 6455 engine | Yes | Yes (HTTP CONNECT + env) | Yes | Yes | Yes |
| **Android (API 23+)** | POSIX socket + Mbed TLS + RFC 6455 + `X509TrustManagerExtensions` | Yes | Yes (HTTP CONNECT + `ProxySelector`) | Yes | Yes | Yes |
| **Web (Emscripten)** | Browser native `WebSocket` | Unsupported (fail-fast) | Unsupported (fail-fast) | Unsupported (fail-fast) | Unsupported (fail-fast; use `ApplicationHeartbeat`) | Unsupported (browser sandbox) |

## Web Sandbox Restrictions

On Web builds, passing non-empty `ConnectOptions::headers`, non-`System` `ConnectOptions::proxy`, or a non-empty `ProtocolHeartbeat::interval` fails immediately with `WebSocketErrorCode::Unsupported` instead of silently ignoring caller-supplied credentials or routing policies. Applications targeting Web should inspect `GetCapabilities()`, authenticate via subprotocols/query tokens/first-frame auth, and use `ReconnectingWebSocket`'s `ApplicationHeartbeat` for liveness detection.
