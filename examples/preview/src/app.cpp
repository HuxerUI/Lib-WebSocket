#include <huxerui/huxerui.h>
#include <huxerui/websocket.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace huxerui;
using namespace huxerui::websocket;
using namespace std::chrono_literals;

std::string CapabilityLabel(CapabilityStatus status) {
  return status == CapabilityStatus::Available ? "Available" : "Unsupported";
}

std::string DescribeCapabilities() {
  const Capabilities caps = GetCapabilities();
  return "Client: " + CapabilityLabel(caps.client) +
         " | Custom Headers: " + CapabilityLabel(caps.custom_headers) +
         " | Custom Proxy: " + CapabilityLabel(caps.custom_proxy) +
         " | Ping: " + CapabilityLabel(caps.protocol_ping) +
         " | Heartbeat: " + CapabilityLabel(caps.protocol_heartbeat);
}

std::string DescribeCause(const std::variant<WebSocketError, CloseInfo>& cause) {
  if (const auto* close = std::get_if<CloseInfo>(&cause)) {
    return "Close(" + std::to_string(close->code) +
           (close->was_clean ? ", clean" : ", unclean") +
           (close->reason.empty() ? ")" : (", \"" + close->reason + "\")"));
  }
  const auto& err = std::get<WebSocketError>(cause);
  std::string out = err.message;
  if (err.http_status) {
    out += " [HTTP " + std::to_string(*err.http_status) + "]";
  }
  return out;
}

[[huxerui::composable]]
View WebSocketPreviewPage() {
  auto client = UseService<WebSocketClient>();
  auto tasks = UseTaskScope();

  auto url = UseState(TextEditingValue::FromText("wss://echo.websocket.events"));
  auto subprotocol = UseState(TextEditingValue::FromText(""));
  auto outgoing = UseState(TextEditingValue::FromText("Hello from HuxerUI WebSocket!"));
  auto session = UseState(std::shared_ptr<ReconnectingWebSocket>{});
  auto pump_task = UseState(TaskHandle{});
  auto state_text = UseState(std::string{"Disconnected"});
  auto logs = UseState(std::string{"Ready. Enter a ws:// or wss:// URL and press Connect."});

  auto append_log = [=](std::string line) {
    std::string current = logs;
    if (!current.empty()) current += "\n";
    current += line;
    if (current.size() > 8192) {
      current.erase(0, current.size() - 8192);
    }
    logs = std::move(current);
  };

  const std::shared_ptr<ReconnectingWebSocket> active = session;

  auto start_session = [=] {
    const TextEditingValue url_val = url;
    const TextEditingValue proto_val = subprotocol;

    ConnectOptions options;
    options.url = url_val.text;
    if (!proto_val.text.empty()) {
      options.subprotocols.push_back(proto_val.text);
    }

    ReconnectPolicy policy;
    policy.backoff.initial_delay = 1s;
    policy.backoff.max_delay = 15s;

    auto created = std::make_shared<ReconnectingWebSocket>(client->CreateSession(std::move(options), std::move(policy)));
    session = created;
    state_text = "Connecting...";
    append_log("Starting session -> " + url_val.text);

    pump_task = tasks.Launch([=]() -> Task<void> {
      while (true) {
        auto next = co_await created->NextEventAsync();
        if (!next.Succeeded()) {
          state_text = "Closed";
          append_log("Session ended: " + next.Error().message);
          session = std::shared_ptr<ReconnectingWebSocket>{};
          co_return;
        }
        const auto& event = next.Value();
        if (const auto* connected = std::get_if<ConnectedEvent>(&event)) {
          state_text = "Connected";
          append_log("Connected (attempt " + std::to_string(connected->attempt) +
                     (connected->handshake.subprotocol.empty()
                          ? ")"
                          : (", protocol=" + connected->handshake.subprotocol + ")")));
        } else if (const auto* msg = std::get_if<Message>(&event)) {
          if (msg->IsText()) {
            append_log("RX [text]: " + std::string(msg->TextView()));
          } else {
            append_log("RX [binary]: " + std::to_string(msg->Size()) + " bytes");
          }
        } else if (const auto* disc = std::get_if<DisconnectedEvent>(&event)) {
          state_text = disc->will_reconnect ? "Reconnecting..." : "Disconnected";
          append_log("Disconnected: " + DescribeCause(disc->cause));
          if (!disc->will_reconnect) {
            session = std::shared_ptr<ReconnectingWebSocket>{};
            co_return;
          }
        } else if (const auto* reconn = std::get_if<ReconnectingEvent>(&event)) {
          state_text = "Reconnecting (attempt " + std::to_string(reconn->next_attempt) + ")...";
          append_log("Backoff " + std::to_string(reconn->delay.count()) + " ms before attempt " +
                     std::to_string(reconn->next_attempt));
        }
      }
    });
  };

  auto stop_session = [=] {
    if (!active) return;
    tasks.Launch([=]() -> Task<void> {
      co_await active->CloseAsync(CloseCode::Normal, "User closed preview");
      pump_task->Cancel();
      session = std::shared_ptr<ReconnectingWebSocket>{};
      state_text = "Disconnected";
      append_log("Closed by user.");
    });
  };

  auto send_text = [=] {
    if (!active) return;
    const TextEditingValue msg_val = outgoing;
    tasks.Launch([=, text = msg_val.text]() mutable -> Task<void> {
      auto sent = co_await active->SendTextAsync(text);
      if (sent.Succeeded()) {
        append_log("TX [text]: " + text);
      } else {
        append_log("TX failed: " + sent.Error().message);
      }
    });
  };

  auto send_binary = [=] {
    if (!active) return;
    Bytes sample{std::byte{0x48}, std::byte{0x55}, std::byte{0x58}, std::byte{0x01}};
    tasks.Launch([=, data = std::move(sample)]() mutable -> Task<void> {
      auto sent = co_await active->SendBinaryAsync(std::move(data));
      if (sent.Succeeded()) {
        append_log("TX [binary]: 4 bytes");
      } else {
        append_log("TX binary failed: " + sent.Error().message);
      }
    });
  };

  return Column {
    Text("HuxerUI::WebSocket Preview", TextRole::Title),
    Text(DescribeCapabilities()),
    Text("Status: " + std::string(state_text)),
    TextField(url).OnChanged([url](const TextEditingValue& v) { url = v; }),
    TextField(subprotocol).OnChanged([subprotocol](const TextEditingValue& v) { subprotocol = v; }),
    Flow {
      Button("Connect").OnClick(start_session).With(Enabled{!static_cast<bool>(active)}),
      Button("Reconnect Now").OnClick([active] {
        if (active) active->TriggerReconnect();
      }).With(Enabled{static_cast<bool>(active)}),
      Button("Disconnect").OnClick(stop_session).With(Enabled{static_cast<bool>(active)}),
    }.With(Spacing(8.0F)),
    TextField(outgoing).OnChanged([outgoing](const TextEditingValue& v) { outgoing = v; }),
    Flow {
      Button("Send Text").OnClick(send_text).With(Enabled{static_cast<bool>(active)}),
      Button("Send Binary").OnClick(send_binary).With(Enabled{static_cast<bool>(active)}),
      Button("Clear Log").OnClick([logs] { logs = std::string{}; }),
    }.With(Spacing(8.0F)),
    Text(logs),
  }.With(Padding(16.0F), Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

} // namespace

View App() {
  return MaterialTheme {
    ScrollView {
      WebSocketPreviewPage()
    }
  };
}

const Application application{
    App,
    {
        .window = {
            .title = "Lib-WebSocket Preview",
            .initial_size = {900.0F, 640.0F},
        },
        .application_hooks = {huxerui::websocket::Install},
    },
};
