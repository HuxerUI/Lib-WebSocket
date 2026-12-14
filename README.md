# Lib-WebSocket

Cross-platform C++20 WebSocket client library (`HuxerUI::WebSocket`) for HuxerUI applications.

## Features

- **Cross-platform native backends across 6 targets**:
  - **Windows**: WinHTTP WebSocket API (`winhttp`, zero extra third-party deps)
  - **macOS (12+)**: `NSURLSessionWebSocketTask` (`Foundation` / `CFNetwork`)
  - **iOS (15+)**: Independent `NSURLSessionWebSocketTask` implementation (`Foundation`)
  - **Linux**: Non-blocking POSIX sockets + Mbed TLS + RFC 6455 client engine + system CA trust & env proxy
  - **Android (API 23+)**: Non-blocking POSIX sockets + Mbed TLS + RFC 6455 client engine + Android `X509TrustManagerExtensions` & `ProxySelector` (zero external Maven dependencies)
  - **Web (Emscripten)**: Browser native `WebSocket` API
- **C++20 `huxerui::Task` coroutines & structured concurrency**: all operations are lazy, cancelable via `TaskScope`, and resume on the application thread.
- **Full-duplex I/O with real backpressure**:
  - Pull-based `ReceiveAsync()` pauses native socket reads when the bounded receive queue hits high water (`Limits::receive_queue_bytes` / `receive_queue_messages`).
  - `SendAsync()` suspends cleanly when outbound bytes reach `Limits::send_queue_bytes`; `TrySend()` offers non-blocking fail-fast submission.
- **Managed reconnection (`ReconnectingWebSocket`)**:
  - Exponential backoff with jitter, `prepare_connect` async hook for refreshing auth tokens, customizable `should_reconnect` predicate, `TriggerReconnect()`, HuxerUI `ApplicationLifecycleState` background pause, and cross-platform `ApplicationHeartbeat` (works identically on Web and native).
- **Explicit capability reporting (`GetCapabilities()`)** and structured `WebSocketError` (including HTTP handshake failure status codes and RFC 6455 close codes).

## Quick Start

### 1. Register `websocket::Install`

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/websocket.h>

const huxerui::Application application{
    App,
    {.application_hooks = {huxerui::websocket::Install}},
};
```

### 2. Single Connection (`WebSocket`)

```cpp
using namespace huxerui;
using namespace huxerui::websocket;

Task<void> RunEcho() {
  auto opened = co_await ConnectAsync({
      .url = "wss://echo.example.com/ws",
      .headers = {{"Authorization", "Bearer token"}},
      .subprotocols = {"chat.v1"},
  });
  if (!opened.Succeeded()) {
    co_return;
  }

  WebSocket ws = std::move(opened).Value();
  co_await ws.SendTextAsync("hello");

  while (true) {
    auto next = co_await ws.ReceiveAsync();
    if (!next.Succeeded()) break;
    if (auto* msg = std::get_if<Message>(&next.Value())) {
      if (msg->IsText()) {
        // Handle msg->TextView()
      }
    } else if (auto* closed = std::get_if<CloseInfo>(&next.Value())) {
      break;
    }
  }
}
```

### 3. Managed Reconnecting Session (`ReconnectingWebSocket`)

```cpp
auto session = websocket::CreateSession(
    {.url = "wss://stream.example.com/ws"},
    {
        .backoff = {.initial_delay = 500ms, .max_delay = 30s},
        .app_heartbeat = ApplicationHeartbeat{
            .interval = 25s,
            .timeout = 10s,
            .make_ping = [] { return Message::Text(R"({"type":"ping"})"); },
            .is_pong = [](const Message& m) { return m.IsText() && m.TextView() == R"({"type":"pong"})"; },
        },
    });

while (true) {
  auto event = co_await session.NextEventAsync();
  if (!event.Succeeded()) break;
  // Handle ConnectedEvent, Message, DisconnectedEvent, ReconnectingEvent
}
```

## Build Integration

- **CMake**: link `HuxerUI::WebSocket` via `huxerui_use_library(... TARGET HuxerUI::WebSocket ...)` and `#include <huxerui/websocket.h>`.
- **mcpp**: add `Lib-WebSocket` dependency and `import WebSocket;`.

See [docs/design.md](docs/design.md) for architecture details and the 6-platform capability matrix.

## License

MIT License. See [LICENSE](LICENSE).
