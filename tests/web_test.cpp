#if defined(__EMSCRIPTEN__)

#include <huxerui/huxerui.h>
#include <huxerui/websocket.h>

#include <emscripten/bind.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

using namespace huxerui;
using namespace huxerui::websocket;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;
std::atomic<int> g_status{0}; // 0 = running, 1 = pass, -1 = fail

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n";              \
      ++g_failures;                                                                                \
    }                                                                                              \
  } while (false)

void RunPostedCallback(void* user_data) {
  auto* fn = static_cast<std::function<void()>*>(user_data);
  std::unique_ptr<std::function<void()>> owned(fn);
  if (*owned) {
    (*owned)();
  }
}

class WebTestRuntime final : public Runtime {
public:
  WebTestRuntime()
      : Runtime([](std::function<void()> fn) {
          auto* heap = new std::function<void()>(std::move(fn));
          emscripten_set_timeout(RunPostedCallback, 0, heap);
        }) {}

  ~WebTestRuntime() override {
    Retire();
  }

  void Start(const Application& app) {
    InitializeApplication(app, LaunchActivation{}, ApplicationLifecycleState::Active);
  }

protected:
  void OnRuntimeStopped() override {}
};

View EmptyApp() {
  return Text("WebSocket Web Test Host");
}

Task<void> RunWebTests(std::string base_url) {
  const Capabilities caps = GetCapabilities();
  CHECK(caps.client == CapabilityStatus::Available);
  CHECK(caps.custom_headers == CapabilityStatus::Unsupported);
  CHECK(caps.custom_proxy == CapabilityStatus::Unsupported);
  CHECK(caps.protocol_ping == CapabilityStatus::Unsupported);
  CHECK(caps.protocol_heartbeat == CapabilityStatus::Unsupported);
  CHECK(caps.response_headers == CapabilityStatus::Unsupported);
  CHECK(caps.http_failure_status == CapabilityStatus::Unsupported);

  auto bad_headers = co_await ConnectAsync({
      .url = base_url + "/echo",
      .headers = {{"Authorization", "Bearer nope"}},
  });
  CHECK(!bad_headers.Succeeded() && bad_headers.Error().code == WebSocketErrorCode::Unsupported);

  auto bad_proxy = co_await ConnectAsync({
      .url = base_url + "/echo",
      .proxy = {.mode = HttpProxyMode::Direct},
  });
  CHECK(!bad_proxy.Succeeded() && bad_proxy.Error().code == WebSocketErrorCode::Unsupported);

  auto bad_hb = co_await ConnectAsync({
      .url = base_url + "/echo",
      .heartbeat = {.interval = 10s},
  });
  CHECK(!bad_hb.Succeeded() && bad_hb.Error().code == WebSocketErrorCode::Unsupported);

  auto opened = co_await ConnectAsync({
      .url = base_url + "/echo",
      .subprotocols = {"chat.v1", "chat.v2"},
  });
  CHECK(opened.Succeeded());
  if (opened.Succeeded()) {
    WebSocket ws = std::move(opened).Value();
    CHECK(ws.IsOpen());
    CHECK(ws.Handshake().subprotocol == "chat.v2");

    const std::string utf8 = "Web \xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x9A\x80";
    CHECK((co_await ws.SendTextAsync(utf8)).Succeeded());
    auto rx_text = co_await ws.ReceiveAsync();
    CHECK(rx_text.Succeeded());
    CHECK(std::get<Message>(rx_text.Value()).TextView() == utf8);

    Bytes bin{std::byte{0x00}, std::byte{0x11}, std::byte{0x22}, std::byte{0xFF}};
    CHECK((co_await ws.SendBinaryAsync(bin)).Succeeded());
    auto rx_bin = co_await ws.ReceiveAsync();
    CHECK(rx_bin.Succeeded());
    CHECK(std::get<Message>(rx_bin.Value()).IsBinary());
    CHECK(std::get<Message>(rx_bin.Value()).Size() == bin.size());

    auto ping = co_await ws.PingAsync();
    CHECK(!ping.Succeeded() && ping.Error().code == WebSocketErrorCode::Unsupported);

    auto closed = co_await ws.CloseAsync(CloseCode::Normal, "web-done");
    CHECK(closed.Succeeded());
    CHECK(closed->code == CloseCode::Normal);
  }

  auto over_open = co_await ConnectAsync({
      .url = base_url + "/oversize",
      .limits = {.max_message_bytes = 512},
  });
  CHECK(over_open.Succeeded());
  if (over_open.Succeeded()) {
    WebSocket ws = std::move(over_open).Value();
    auto ev = co_await ws.ReceiveAsync();
    CHECK(!ev.Succeeded() && ev.Error().code == WebSocketErrorCode::MessageTooLarge);
  }

  ReconnectPolicy policy;
  policy.backoff = {.initial_delay = 20ms, .max_delay = 50ms, .jitter_ratio = 0.0};
  policy.pause_in_background = false;
  policy.app_heartbeat = ApplicationHeartbeat{
      .interval = 60ms,
      .timeout = 80ms,
      .make_ping = [] { return Message::Text("APP_PING"); },
      .is_pong = [](const Message& m) { return m.IsText() && m.TextView() == "APP_PONG"; },
  };
  auto session = CreateSession({.url = base_url + "/app-heartbeat"}, std::move(policy));
  auto e1 = co_await session.NextEventAsync();
  CHECK(e1.Succeeded() && std::holds_alternative<ConnectedEvent>(e1.Value()));
  auto e2 = co_await session.NextEventAsync();
  CHECK(e2.Succeeded() && std::get<Message>(e2.Value()).TextView() == "after-first-pong");
  auto e3 = co_await session.NextEventAsync();
  CHECK(e3.Succeeded() && std::holds_alternative<DisconnectedEvent>(e3.Value()));
  CHECK(std::get<DisconnectedEvent>(e3.Value()).will_reconnect);
  auto e4 = co_await session.NextEventAsync();
  CHECK(e4.Succeeded() && std::holds_alternative<ReconnectingEvent>(e4.Value()));
  auto e5 = co_await session.NextEventAsync();
  CHECK(e5.Succeeded() && std::holds_alternative<ConnectedEvent>(e5.Value()));
  auto e6 = co_await session.NextEventAsync();
  CHECK(e6.Succeeded() && std::get<Message>(e6.Value()).TextView() == "hb-recovered");
  co_await session.CloseAsync();
}

std::unique_ptr<Application> g_app;
std::unique_ptr<WebTestRuntime> g_runtime;

void StartWebSocketTests(std::string base_url) {
  g_failures = 0;
  g_status.store(0, std::memory_order_release);

  g_app = std::make_unique<Application>(
      EmptyApp,
      AppOptions{
          .application_hooks = {
              websocket::Install,
              [base_url](ApplicationContext&) {
                auto tasks = UseApplicationTaskScope();
                tasks.Launch([base_url]() -> Task<void> {
                  try {
                    co_await RunWebTests(base_url);
                  } catch (const std::exception& ex) {
                    std::cerr << "[FAIL] Unhandled exception: " << ex.what() << "\n";
                    ++g_failures;
                  }
                  if (g_failures == 0) {
                    std::cout << "All Lib-WebSocket Web tests passed.\n";
                    g_status.store(1, std::memory_order_release);
                  } else {
                    std::cerr << g_failures << " Web test check(s) failed.\n";
                    g_status.store(-1, std::memory_order_release);
                  }
                });
              },
          },
      });

  g_runtime = std::make_unique<WebTestRuntime>();
  g_runtime->Start(*g_app);
}

int WebSocketTestStatus() {
  return g_status.load(std::memory_order_acquire);
}

void ShutdownWebSocketTests() {
  g_runtime.reset();
  g_app.reset();
}

} // namespace

EMSCRIPTEN_BINDINGS(huxerui_websocket_web_tests) {
  emscripten::function("startWebSocketTests", &StartWebSocketTests);
  emscripten::function("webSocketTestStatus", &WebSocketTestStatus);
  emscripten::function("shutdownWebSocketTests", &ShutdownWebSocketTests);
}

#endif // defined(__EMSCRIPTEN__)
