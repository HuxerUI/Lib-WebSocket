# Lib-WebSocket

Lib-WebSocket is a C++20 WebSocket client library for [HuxerUI](https://github.com/HuxerUI/HuxerUI). It provides
full-duplex RFC 6455 text and binary messaging, bounded send and receive backpressure, protocol-level and
application-level heartbeats, and managed automatic reconnection with exponential backoff and dynamic credential
refresh. Applications link `HuxerUI::WebSocket` and use the `huxerui::websocket` namespace.

## Integration

The project targets HuxerUI 0.7.0. CMake consumers use CMake 3.20 or later and C++20. The mcpp configuration uses
C++23 and exports the `WebSocket` module.

### CMake

Load the HuxerUI SDK with `find_package(HuxerUI CONFIG REQUIRED)` and create your application target with
`huxerui_add_app()`. Then add **one** of the following `huxerui_use_library()` declarations after creating your
target. Replace `my_app` with your target name.

#### Git tag

Set `LIB_WEBSOCKET_TAG` to an existing [Lib-WebSocket Git tag](https://github.com/HuxerUI/Lib-WebSocket/tags),
such as `v0.1.0`, without the `refs/tags/` prefix.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::WebSocket
    URL "https://github.com/HuxerUI/Lib-WebSocket.git"
    TAG "${LIB_WEBSOCKET_TAG}"
)
```

#### Git commit

Pin an exact 40-character commit SHA when consuming an untagged revision.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::WebSocket
    URL "https://github.com/HuxerUI/Lib-WebSocket.git"
    COMMIT "${LIB_WEBSOCKET_COMMIT}"
)
```

CMake consumers include `<huxerui/websocket.h>`. Linkage is private by default; pass `PUBLIC` if another library's
public headers expose `huxerui::websocket` types.

### mcpp

Declare `Lib-WebSocket` in your application's `mcpp.toml` and import the `WebSocket` module in C++23 sources.

```toml
[dependencies]
Lib-WebSocket = { git = "https://github.com/HuxerUI/Lib-WebSocket.git", tag = "v0.1.0" }
```

```cpp
import huxerui;
import WebSocket;
```

## Quick start

Register `huxerui::websocket::Install` once in `AppOptions::application_hooks`. Installation provides the shared
`WebSocketClient` service for `UseService<WebSocketClient>()`, registers Android's TLS trust and proxy module, and
aborts live connections cleanly on application shutdown.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/websocket.h>

using namespace huxerui;

View App() {
    return Text("WebSocket");
}

const Application application{
    App,
    {.application_hooks = {huxerui::websocket::Install}},
};
```

### Single connection

Use `UseService<WebSocketClient>()->ConnectAsync()` or the convenience free function `websocket::ConnectAsync()`
inside a HuxerUI Task launched from an event handler or `Lifecycle` setup. All continuations resume on the owning
application thread so `State` values can be updated directly.

```cpp
#include <huxerui/websocket.h>

#include <utility>

using namespace huxerui;
using namespace huxerui::websocket;

Task<void> RunEchoAsync(State<std::string> last_message) {
    auto opened = co_await ConnectAsync({
        .url = "wss://echo.example.com/ws",
        .headers = {{"Authorization", "Bearer token"}},
        .subprotocols = {"chat.v1"},
    });
    if (!opened.Succeeded()) {
        last_message = opened.Error().message;
        co_return;
    }

    WebSocket ws = std::move(opened).Value();
    if (auto sent = co_await ws.SendTextAsync("hello"); !sent.Succeeded()) {
        last_message = sent.Error().message;
        co_return;
    }

    while (true) {
        auto next = co_await ws.ReceiveAsync();
        if (!next.Succeeded()) {
            last_message = next.Error().message;
            break;
        }
        if (const auto* msg = std::get_if<Message>(&next.Value())) {
            if (msg->IsText()) {
                last_message = std::string(msg->TextView());
            }
        } else if (std::holds_alternative<CloseInfo>(next.Value())) {
            break;
        }
    }

    co_await ws.CloseAsync();
}
```

### Managed reconnection and application heartbeat

`ReconnectingWebSocket` builds on `WebSocket` to provide exponential backoff with jitter, an asynchronous
`prepare_connect` hook for refreshing credentials before each attempt, background lifecycle pausing, and a
cross-platform `ApplicationHeartbeat` that works identically on Web and native platforms.

```cpp
#include <huxerui/websocket.h>

#include <chrono>
#include <utility>

using namespace huxerui;
using namespace huxerui::websocket;
using namespace std::chrono_literals;

Task<void> StreamEventsAsync(State<std::string> status) {
    ReconnectPolicy policy;
    policy.backoff = {.initial_delay = 500ms, .max_delay = 30s, .multiplier = 2.0, .jitter_ratio = 0.2};
    policy.app_heartbeat = ApplicationHeartbeat{
        .interval = 25s,
        .timeout = 10s,
        .make_ping = [] { return Message::Text(R"({"type":"ping"})"); },
        .is_pong = [](const Message& msg) { return msg.IsText() && msg.TextView() == R"({"type":"pong"})"; },
    };

    auto session = CreateSession({.url = "wss://stream.example.com/ws"}, std::move(policy));
    while (true) {
        auto next = co_await session.NextEventAsync();
        if (!next.Succeeded()) {
            status = next.Error().message;
            break;
        }
        if (std::holds_alternative<ConnectedEvent>(next.Value())) {
            status = "Connected";
            co_await session.SendTextAsync(R"({"type":"subscribe"})");
        } else if (const auto* msg = std::get_if<Message>(&next.Value())) {
            if (msg->IsText()) status = std::string(msg->TextView());
        } else if (const auto* disc = std::get_if<DisconnectedEvent>(&next.Value())) {
            status = disc->will_reconnect ? "Reconnecting..." : "Disconnected";
            if (!disc->will_reconnect) break;
        }
    }
}
```

## Capabilities

| Use case | Public API |
| --- | --- |
| Query platform capabilities before connecting | `GetCapabilities()`, `Capabilities`. [Public header](include/huxerui/websocket.h) |
| Open a single RFC 6455 connection with custom headers, subprotocols, and proxy | `WebSocketClient::ConnectAsync()`, `ConnectAsync()`, `ConnectOptions`. [Public header](include/huxerui/websocket.h) |
| Full-duplex text/binary messaging with bounded send/receive backpressure | `WebSocket`, `Message`, `Limits`, `SendAsync()`, `TrySend()`, `ReceiveAsync()`. [Public header](include/huxerui/websocket.h) |
| Protocol keepalive, manual ping RTT, and orderly close handshake | `ProtocolHeartbeat`, `PingAsync()`, `CloseAsync()`, `CloseInfo`, `CloseCode`. [Public header](include/huxerui/websocket.h) |
| Automatic reconnect, backoff, token refresh, and cross-platform app heartbeat | `ReconnectingWebSocket`, `CreateSession()`, `ReconnectPolicy`, `ApplicationHeartbeat`. [Design notes](docs/design.md) |

## Platform support

| Platform | Backend | Custom headers & proxy | Manual `PingAsync` | `ProtocolHeartbeat` | Notes |
| --- | --- | --- | --- | --- | --- |
| Windows | WinHTTP WebSocket API | Yes | `Unsupported` | Yes | Uses system Schannel TLS, system CA store, and WinHTTP proxy settings. Zero extra third-party dependencies. |
| macOS (12+) | `NSURLSessionWebSocketTask` | Yes | Yes | Yes | Uses Foundation and CFNetwork with system TLS trust and proxy settings. |
| iOS (15+) | `NSURLSessionWebSocketTask` | Yes | Yes | Yes | Independent Foundation implementation supporting cellular/Wi-Fi handoff and ATS. |
| Linux | POSIX sockets + Mbed TLS + RFC 6455 engine | Yes | Yes | Yes | Uses system CA bundles (`SSL_CERT_FILE` or standard distro paths) and `http_proxy`/`https_proxy`/`no_proxy`. |
| Android (API 23+) | POSIX sockets + Mbed TLS + RFC 6455 engine | Yes | Yes | Yes | Verifies server certificates via `X509TrustManagerExtensions` and queries `ProxySelector` with zero external Maven dependencies. Requires `websocket::Install`. |
| Web (Emscripten) | Browser native `WebSocket` | `Unsupported` | `Unsupported` | `Unsupported` | Passing custom headers, non-`System` proxy, or `ProtocolHeartbeat::interval` fails immediately with `WebSocketErrorCode::Unsupported`. Use `ApplicationHeartbeat` for liveness checks. |

## Preview

The [preview app](examples/preview) demonstrates capability reporting, subprotocol negotiation, text and binary
transmission, and managed reconnection. Run it from a checkout with the SDK and target toolchain installed:

```sh
cd examples/preview
huxerui run windows
huxerui run macos
huxerui run linux
huxerui run android
huxerui run ios
huxerui run web
```

## Automated tests

Build and run the test suite from the library root with the installed HuxerUI SDK:

```sh
cmake -S . -B build/tests -G Ninja \
    -DHUXERUI_HOME=/path/to/huxerui-sdk \
    -DHUXERUI_WEBSOCKET_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

- **Windows, Linux, macOS**: runs `websocket_unit_tests`, `websocket_integration_tests`, and platform-specific checks (including `websocket_macos_tests` on macOS).
- **Web (Emscripten)**: configure with `emcmake cmake` and `-DHUXERUI_WEBSOCKET_BUILD_TESTS=ON` to build `websocket_unit_tests` and `websocket_web_tests`, and run `ctest` (Node 22+) or open `websocket_web_tests.html` in a browser.
- **Android**: configure with the Android NDK toolchain and `-DHUXERUI_WEBSOCKET_BUILD_TESTS=ON` to build the native test binaries, and run `./gradlew testDebugUnitTest` inside `platform/android` for `WebSocketPlatformModuleTest`.
- **iOS**: configure with the iOS CMake toolchain and `-DHUXERUI_WEBSOCKET_BUILD_TESTS=ON` to build `websocket_unit_tests`, `websocket_integration_tests`, and `websocket_ios_tests`.

## License

Lib-WebSocket is distributed under the [MIT License](LICENSE).
