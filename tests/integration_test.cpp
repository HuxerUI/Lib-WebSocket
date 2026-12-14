#include <huxerui/huxerui.h>
#include <huxerui/websocket.h>

#include "rfc6455.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketFd = SOCKET;
constexpr SocketFd kInvalidSocket = INVALID_SOCKET;
inline void CloseSock(SocketFd s) { if (s != kInvalidSocket) closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketFd = int;
constexpr SocketFd kInvalidSocket = -1;
inline void CloseSock(SocketFd s) { if (s >= 0) close(s); }
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace huxerui;
using namespace huxerui::websocket;
using namespace huxerui::websocket::detail::rfc6455;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n";              \
      ++g_failures;                                                                                \
    }                                                                                              \
  } while (false)

bool SendAll(SocketFd fd, const void* data, std::size_t len) {
  const auto* ptr = static_cast<const char*>(data);
  std::size_t sent = 0;
  while (sent < len) {
    const int n = static_cast<int>(send(fd, ptr + sent, static_cast<int>(len - sent), 0));
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

bool RecvExact(SocketFd fd, void* data, std::size_t len) {
  auto* ptr = static_cast<char*>(data);
  std::size_t got = 0;
  while (got < len) {
    const int n = static_cast<int>(recv(fd, ptr + got, static_cast<int>(len - got), 0));
    if (n <= 0) return false;
    got += static_cast<std::size_t>(n);
  }
  return true;
}

void SendUnmaskedFrame(SocketFd fd, std::uint8_t opcode, const void* payload, std::size_t len, bool fin = true) {
  std::vector<std::uint8_t> hdr;
  hdr.push_back(static_cast<std::uint8_t>((fin ? 0x80U : 0x00U) | (opcode & 0x0FU)));
  if (len < 126) {
    hdr.push_back(static_cast<std::uint8_t>(len));
  } else if (len <= 65535) {
    hdr.push_back(126U);
    hdr.push_back(static_cast<std::uint8_t>((len >> 8U) & 0xFFU));
    hdr.push_back(static_cast<std::uint8_t>(len & 0xFFU));
  } else {
    hdr.push_back(127U);
    const std::uint64_t l64 = len;
    for (int s = 56; s >= 0; s -= 8) {
      hdr.push_back(static_cast<std::uint8_t>((l64 >> static_cast<unsigned int>(s)) & 0xFFULL));
    }
  }
  if (!SendAll(fd, hdr.data(), hdr.size())) return;
  if (len > 0) {
    SendAll(fd, payload, len);
  }
}

struct ReceivedClientFrame {
  bool fin = true;
  std::uint8_t opcode = 0;
  std::vector<std::uint8_t> payload;
};

bool RecvClientFrame(SocketFd fd, ReceivedClientFrame& out) {
  std::uint8_t hdr[2]{};
  if (!RecvExact(fd, hdr, 2)) return false;
  out.fin = (hdr[0] & 0x80U) != 0;
  out.opcode = hdr[0] & 0x0FU;
  const bool masked = (hdr[1] & 0x80U) != 0;
  std::uint64_t len = hdr[1] & 0x7FU;
  if (len == 126) {
    std::uint8_t ext[2]{};
    if (!RecvExact(fd, ext, 2)) return false;
    len = (static_cast<std::uint64_t>(ext[0]) << 8U) | ext[1];
  } else if (len == 127) {
    std::uint8_t ext[8]{};
    if (!RecvExact(fd, ext, 8)) return false;
    len = 0;
    for (int i = 0; i < 8; ++i) len = (len << 8U) | ext[i];
  }
  std::uint8_t mask[4]{};
  if (masked && !RecvExact(fd, mask, 4)) return false;
  out.payload.resize(static_cast<std::size_t>(len));
  if (len > 0 && !RecvExact(fd, out.payload.data(), static_cast<std::size_t>(len))) return false;
  if (masked) {
    for (std::size_t i = 0; i < out.payload.size(); ++i) {
      out.payload[i] ^= mask[i & 3U];
    }
  }
  return true;
}

class LoopbackWebSocketServer final {
public:
  LoopbackWebSocketServer() {
#if defined(_WIN32)
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    listen_fd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int yes = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t addr_len = sizeof(addr);
    getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &addr_len);
    port_ = ntohs(addr.sin_port);
    listen(listen_fd_, 16);
    thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~LoopbackWebSocketServer() {
    Stop();
  }

  std::string Url(const std::string& path) const {
    return "ws://127.0.0.1:" + std::to_string(port_) + path;
  }

  void Stop() {
    if (stopped_.exchange(true)) return;
    CloseSock(listen_fd_);
    listen_fd_ = kInvalidSocket;
    if (thread_.joinable()) thread_.join();
  }

  std::atomic<int> reconnect_hits{0};
  std::atomic<int> app_pings_seen{0};

private:
  void AcceptLoop() {
    while (!stopped_.load()) {
      SocketFd client = accept(listen_fd_, nullptr, nullptr);
      if (client == kInvalidSocket) {
        if (stopped_.load()) break;
        continue;
      }
      std::thread([this, client]() { HandleClient(client); }).detach();
    }
  }

  void HandleClient(SocketFd fd) {
    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 32768) {
      const int n = static_cast<int>(recv(fd, buf, sizeof(buf), 0));
      if (n <= 0) {
        CloseSock(fd);
        return;
      }
      req.append(buf, static_cast<std::size_t>(n));
    }

    const std::size_t line_end = req.find("\r\n");
    const std::string request_line = req.substr(0, line_end);
    std::string path = "/";
    if (request_line.starts_with("GET ")) {
      const std::size_t sp = request_line.find(' ', 4);
      if (sp != std::string::npos) path = request_line.substr(4, sp - 4);
    }

    std::map<std::string, std::string> headers;
    std::size_t pos = line_end + 2;
    while (pos < req.size()) {
      const std::size_t next = req.find("\r\n", pos);
      if (next == std::string::npos || next == pos) break;
      const std::string line = req.substr(pos, next - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string key = line.substr(0, colon);
        for (char& c : key) {
          if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
        std::string val = line.substr(colon + 1);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
        headers[key] = val;
      }
      pos = next + 2;
    }

    if (path == "/reject-401") {
      const std::string resp = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      SendAll(fd, resp.data(), resp.size());
      CloseSock(fd);
      return;
    }

    if (path == "/auth-refresh") {
      auto it = headers.find("authorization");
      if (it == headers.end() || it->second != "Bearer fresh-token") {
        const std::string resp = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        SendAll(fd, resp.data(), resp.size());
        CloseSock(fd);
        return;
      }
    }

    const std::string key = headers["sec-websocket-key"];
    const std::string accept = ComputeAcceptKey(key);

    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n"
        "X-Server-Tag: huxerui-loopback\r\n";

    if (auto it = headers.find("sec-websocket-protocol"); it != headers.end()) {
      if (it->second.find("chat.v2") != std::string::npos) {
        resp += "Sec-WebSocket-Protocol: chat.v2\r\n";
      }
    }
    resp += "\r\n";
    if (!SendAll(fd, resp.data(), resp.size())) {
      CloseSock(fd);
      return;
    }

    if (path == "/oversize") {
      std::vector<std::uint8_t> big(2048, 0xAB);
      SendUnmaskedFrame(fd, 0x2, big.data(), big.size(), true);
      std::this_thread::sleep_for(50ms);
      CloseSock(fd);
      return;
    }

    if (path == "/fragmented") {
      const char* p1 = "Hello, ";
      const char* p2 = "\xE4\xBD\xA0\xE5\xA5\xBD ";
      const char* p3 = "HuxerUI!";
      SendUnmaskedFrame(fd, 0x1, p1, std::strlen(p1), false);
      SendUnmaskedFrame(fd, 0x0, p2, std::strlen(p2), false);
      SendUnmaskedFrame(fd, 0x0, p3, std::strlen(p3), true);
      const std::uint8_t close_payload[2] = {0x03, 0xE8};
      SendUnmaskedFrame(fd, 0x8, close_payload, 2, true);
      std::this_thread::sleep_for(50ms);
      CloseSock(fd);
      return;
    }

    if (path == "/burst") {
      for (int i = 0; i < 12; ++i) {
        const std::string m = "burst-" + std::to_string(i);
        SendUnmaskedFrame(fd, 0x1, m.data(), m.size(), true);
      }
      const std::uint8_t close_payload[2] = {0x03, 0xE8};
      SendUnmaskedFrame(fd, 0x8, close_payload, 2, true);
      std::this_thread::sleep_for(100ms);
      CloseSock(fd);
      return;
    }

    if (path == "/silent") {
      ReceivedClientFrame frame;
      while (RecvClientFrame(fd, frame)) {
        if (frame.opcode == 0x8) break;
      }
      CloseSock(fd);
      return;
    }

    if (path == "/drop-once") {
      const int hit = ++reconnect_hits;
      if (hit == 1) {
        const char* first_msg = "before-drop";
        SendUnmaskedFrame(fd, 0x1, first_msg, std::strlen(first_msg), true);
        std::this_thread::sleep_for(30ms);
        CloseSock(fd);
        return;
      }
      const char* recovered = "after-reconnect";
      SendUnmaskedFrame(fd, 0x1, recovered, std::strlen(recovered), true);
      std::this_thread::sleep_for(200ms);
      CloseSock(fd);
      return;
    }

    if (path == "/app-heartbeat") {
      const int hit = ++reconnect_hits;
      if (hit == 2) {
        const char* msg = "hb-recovered";
        SendUnmaskedFrame(fd, 0x1, msg, std::strlen(msg), true);
      }
      ReceivedClientFrame frame;
      while (RecvClientFrame(fd, frame)) {
        if (frame.opcode == 0x8) {
          SendUnmaskedFrame(fd, 0x8, frame.payload.data(), frame.payload.size(), true);
          break;
        }
        if (frame.opcode == 0x1) {
          std::string txt(frame.payload.begin(), frame.payload.end());
          if (txt == "APP_PING") {
            const int count = ++app_pings_seen;
            if (count == 1) {
              const char* pong = "APP_PONG";
              SendUnmaskedFrame(fd, 0x1, pong, std::strlen(pong), true);
              const char* data = "after-first-pong";
              SendUnmaskedFrame(fd, 0x1, data, std::strlen(data), true);
            }
          }
        }
      }
      CloseSock(fd);
      return;
    }

    if (path == "/echo-header") {
      const std::string val = headers["x-test-header"];
      SendUnmaskedFrame(fd, 0x1, val.data(), val.size(), true);
    }

    std::vector<std::uint8_t> assembled;
    std::uint8_t assembled_opcode = 0;
    ReceivedClientFrame frame;
    while (RecvClientFrame(fd, frame)) {
      if (frame.opcode == 0x9) {
        SendUnmaskedFrame(fd, 0xA, frame.payload.data(), frame.payload.size(), true);
        continue;
      }
      if (frame.opcode == 0x8) {
        SendUnmaskedFrame(fd, 0x8, frame.payload.data(), frame.payload.size(), true);
        break;
      }
      if (frame.opcode == 0x1 || frame.opcode == 0x2) {
        assembled_opcode = frame.opcode;
        assembled = std::move(frame.payload);
      } else if (frame.opcode == 0x0) {
        assembled.insert(assembled.end(), frame.payload.begin(), frame.payload.end());
      }
      if (frame.fin && (assembled_opcode == 0x1 || assembled_opcode == 0x2)) {
        SendUnmaskedFrame(fd, assembled_opcode, assembled.data(), assembled.size(), true);
        assembled.clear();
        assembled_opcode = 0;
      }
    }
    CloseSock(fd);
  }

  SocketFd listen_fd_ = kInvalidSocket;
  std::uint16_t port_ = 0;
  std::atomic<bool> stopped_{false};
  std::thread thread_;
};

View EmptyApp() {
  return Text("WebSocket Test Host");
}

struct PumpQueue {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::function<void()>> items;

  void Post(std::function<void()> fn) {
    {
      std::scoped_lock lock(mutex);
      items.push_back(std::move(fn));
    }
    cv.notify_one();
  }

  void DrainSome(std::chrono::milliseconds wait_budget) {
    std::deque<std::function<void()>> batch;
    {
      std::unique_lock lock(mutex);
      if (items.empty()) {
        cv.wait_for(lock, wait_budget, [this] { return !items.empty(); });
      }
      batch.swap(items);
    }
    for (auto& fn : batch) {
      fn();
    }
  }
};

class HeadlessTestRuntime final : public Runtime {
public:
  explicit HeadlessTestRuntime(std::shared_ptr<PumpQueue> queue)
      : Runtime([queue](std::function<void()> fn) { queue->Post(std::move(fn)); }) {}

  ~HeadlessTestRuntime() override {
    Retire();
  }

  void Start(const Application& app) {
    InitializeApplication(app, LaunchActivation{}, ApplicationLifecycleState::Active);
  }

protected:
  void OnRuntimeStopped() override {}
};

template <class Coro>
void RunInTestRuntime(Coro&& coro) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  auto failure = std::make_shared<std::string>();
  auto queue = std::make_shared<PumpQueue>();

  Application app(
      EmptyApp,
      {
          .application_hooks = {
              websocket::Install,
              [done, failure, queue, fn = std::forward<Coro>(coro)](ApplicationContext&) mutable {
                auto tasks = UseApplicationTaskScope();
                tasks.Launch([done, failure, queue, fn = std::move(fn)]() mutable -> Task<void> {
                  try {
                    co_await fn();
                  } catch (const std::exception& ex) {
                    *failure = ex.what();
                  }
                  done->store(true, std::memory_order_release);
                  queue->Post([] {});
                });
              },
          },
      });

  HeadlessTestRuntime runtime(queue);
  runtime.Start(app);

  const auto deadline = std::chrono::steady_clock::now() + 15s;
  while (!done->load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    queue->DrainSome(20ms);
  }
  CHECK(done->load(std::memory_order_acquire));
  if (!failure->empty()) {
    std::cerr << "[FAIL] Unhandled exception in coroutine: " << *failure << "\n";
    ++g_failures;
  }
}

} // namespace

int main() {
  LoopbackWebSocketServer server;

  RunInTestRuntime([&]() -> Task<void> {
    auto client = UseService<WebSocketClient>();
    ConnectOptions opts;
    opts.url = server.Url("/echo-header");
    opts.headers = {{"X-Test-Header", "secret-42"}};
    opts.subprotocols = {"chat.v1", "chat.v2"};
    auto opened = co_await client->ConnectAsync(std::move(opts));
    CHECK(opened.Succeeded());
    if (!opened.Succeeded()) co_return;

    WebSocket ws = std::move(opened).Value();
    CHECK(ws.IsOpen());
    CHECK(ws.Handshake().subprotocol == "chat.v2");

    bool saw_server_tag = false;
    for (const auto& h : ws.Handshake().headers) {
      if (h.value == "huxerui-loopback") saw_server_tag = true;
    }
    CHECK(saw_server_tag);

    auto first = co_await ws.ReceiveAsync();
    CHECK(first.Succeeded());
    CHECK(std::get<Message>(first.Value()).TextView() == "secret-42");

    const std::string utf8 = "Hello \xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x9A\x80";
    CHECK((co_await ws.SendTextAsync(utf8)).Succeeded());
    auto rx_text = co_await ws.ReceiveAsync();
    CHECK(rx_text.Succeeded());
    CHECK(std::get<Message>(rx_text.Value()).TextView() == utf8);

    Bytes big(128 * 1024);
    for (std::size_t i = 0; i < big.size(); ++i) {
      big[i] = static_cast<std::byte>(i & 0xFFU);
    }
    CHECK((co_await ws.SendBinaryAsync(big)).Succeeded());
    auto rx_bin = co_await ws.ReceiveAsync();
    CHECK(rx_bin.Succeeded());
    CHECK(std::get<Message>(rx_bin.Value()).IsBinary());
    CHECK(std::get<Message>(rx_bin.Value()).Size() == big.size());

    Bytes ping_payload{std::byte{0x01}, std::byte{0x02}};
    auto ping = co_await ws.PingAsync(std::move(ping_payload), 2s);
    if (GetCapabilities().protocol_ping == CapabilityStatus::Available) {
      CHECK(ping.Succeeded());
    } else {
      CHECK(!ping.Succeeded());
      CHECK(ping.Error().code == WebSocketErrorCode::Unsupported);
    }

    auto closed = co_await ws.CloseAsync(CloseCode::Normal, "done");
    CHECK(closed.Succeeded());
    CHECK(closed->code == CloseCode::Normal);
    CHECK(closed->was_clean);
  });

  RunInTestRuntime([&]() -> Task<void> {
    ConnectOptions reject_opts;
    reject_opts.url = server.Url("/reject-401");
    auto denied = co_await websocket::ConnectAsync(std::move(reject_opts));
    CHECK(!denied.Succeeded());
    if (!denied.Succeeded()) {
      CHECK(denied.Error().code == WebSocketErrorCode::HandshakeFailed);
      CHECK(denied.Error().http_status == 401);
    }

    ConnectOptions frag_opts;
    frag_opts.url = server.Url("/fragmented");
    auto frag_open = co_await websocket::ConnectAsync(std::move(frag_opts));
    CHECK(frag_open.Succeeded());
    if (frag_open.Succeeded()) {
      WebSocket ws = std::move(frag_open).Value();
      auto ev1 = co_await ws.ReceiveAsync();
      CHECK(ev1.Succeeded());
      CHECK(std::get<Message>(ev1.Value()).TextView() == "Hello, \xE4\xBD\xA0\xE5\xA5\xBD HuxerUI!");
      auto ev2 = co_await ws.ReceiveAsync();
      CHECK(ev2.Succeeded());
      CHECK(std::holds_alternative<CloseInfo>(ev2.Value()));
      CHECK(std::get<CloseInfo>(ev2.Value()).code == CloseCode::Normal);
    }

    ConnectOptions over_opts;
    over_opts.url = server.Url("/oversize");
    over_opts.limits.max_message_bytes = 512;
    auto over_open = co_await websocket::ConnectAsync(std::move(over_opts));
    CHECK(over_open.Succeeded());
    if (over_open.Succeeded()) {
      WebSocket ws = std::move(over_open).Value();
      auto ev = co_await ws.ReceiveAsync();
      CHECK(!ev.Succeeded());
      CHECK(ev.Error().code == WebSocketErrorCode::MessageTooLarge);
    }
  });

  // Receive backpressure pause/resume and Abort wakeup.
  RunInTestRuntime([&]() -> Task<void> {
    ConnectOptions burst_opts;
    burst_opts.url = server.Url("/burst");
    burst_opts.limits.receive_queue_bytes = 256;
    burst_opts.limits.receive_queue_messages = 4;
    auto opened = co_await websocket::ConnectAsync(std::move(burst_opts));
    CHECK(opened.Succeeded());
    if (!opened.Succeeded()) co_return;

    WebSocket ws = std::move(opened).Value();
    co_await Delay(60ms);
    for (int i = 0; i < 12; ++i) {
      auto ev = co_await ws.ReceiveAsync();
      CHECK(ev.Succeeded());
      CHECK(std::holds_alternative<Message>(ev.Value()));
      CHECK(std::get<Message>(ev.Value()).TextView() == "burst-" + std::to_string(i));
    }
    auto end = co_await ws.ReceiveAsync();
    CHECK(end.Succeeded() && std::holds_alternative<CloseInfo>(end.Value()));

    ConnectOptions silent_opts;
    silent_opts.url = server.Url("/silent");
    auto silent = co_await websocket::ConnectAsync(std::move(silent_opts));
    CHECK(silent.Succeeded());
    if (silent.Succeeded()) {
      auto shared_ws = std::make_shared<WebSocket>(std::move(silent).Value());
      auto tasks = UseApplicationTaskScope();
      tasks.Launch([shared_ws]() -> Task<void> {
        co_await Delay(40ms);
        shared_ws->Abort();
      });
      auto rx = co_await shared_ws->ReceiveAsync();
      CHECK(!rx.Succeeded());
      CHECK(rx.Error().code == WebSocketErrorCode::Closed);
    }
  });

  // ReconnectingWebSocket: drop recovery + TriggerReconnect skipping long backoff.
  server.reconnect_hits = 0;
  RunInTestRuntime([&]() -> Task<void> {
    auto session = std::make_shared<ReconnectingWebSocket>(websocket::CreateSession(
        {.url = server.Url("/drop-once")},
        {
            .backoff = {.initial_delay = 10s, .max_delay = 10s, .jitter_ratio = 0.0},
            .pause_in_background = false,
        }));

    auto e1 = co_await session->NextEventAsync();
    CHECK(e1.Succeeded() && std::holds_alternative<ConnectedEvent>(e1.Value()));
    auto e2 = co_await session->NextEventAsync();
    CHECK(e2.Succeeded() && std::get<Message>(e2.Value()).TextView() == "before-drop");
    auto e3 = co_await session->NextEventAsync();
    CHECK(e3.Succeeded() && std::holds_alternative<DisconnectedEvent>(e3.Value()));
    CHECK(std::get<DisconnectedEvent>(e3.Value()).will_reconnect);
    auto e4 = co_await session->NextEventAsync();
    CHECK(e4.Succeeded() && std::holds_alternative<ReconnectingEvent>(e4.Value()));

    auto tasks = UseApplicationTaskScope();
    tasks.Launch([session]() -> Task<void> {
      co_await Delay(30ms);
      session->TriggerReconnect();
    });

    const auto start = std::chrono::steady_clock::now();
    auto e5 = co_await session->NextEventAsync();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < 2s);
    CHECK(e5.Succeeded() && std::holds_alternative<ConnectedEvent>(e5.Value()));
    CHECK(std::get<ConnectedEvent>(e5.Value()).attempt == 1);
    auto e6 = co_await session->NextEventAsync();
    CHECK(e6.Succeeded() && std::get<Message>(e6.Value()).TextView() == "after-reconnect");
    co_await session->CloseAsync();
  });

  // ReconnectingWebSocket: prepare_connect token refresh after 401.
  RunInTestRuntime([&]() -> Task<void> {
    ReconnectPolicy policy;
    policy.backoff = {.initial_delay = 20ms, .max_delay = 50ms, .jitter_ratio = 0.0};
    policy.pause_in_background = false;
    policy.prepare_connect = [&](std::size_t attempt) -> Task<WebSocketResult<ConnectOptions>> {
      ConnectOptions opts;
      opts.url = server.Url("/auth-refresh");
      opts.headers = {{"Authorization", attempt == 0 ? "Bearer expired" : "Bearer fresh-token"}};
      co_return WebSocketResult<ConnectOptions>::Success(std::move(opts));
    };

    auto session = websocket::CreateSession({.url = server.Url("/auth-refresh")}, std::move(policy));
    auto e1 = co_await session.NextEventAsync();
    CHECK(e1.Succeeded() && std::holds_alternative<DisconnectedEvent>(e1.Value()));
    CHECK(std::get<DisconnectedEvent>(e1.Value()).will_reconnect);
    auto e2 = co_await session.NextEventAsync();
    CHECK(e2.Succeeded() && std::holds_alternative<ReconnectingEvent>(e2.Value()));
    auto e3 = co_await session.NextEventAsync();
    CHECK(e3.Succeeded() && std::holds_alternative<ConnectedEvent>(e3.Value()));
    co_await session.CloseAsync();
  });

  // ReconnectingWebSocket: ApplicationHeartbeat pong swallow and timeout recovery.
  server.reconnect_hits = 0;
  server.app_pings_seen = 0;
  RunInTestRuntime([&]() -> Task<void> {
    ReconnectPolicy policy;
    policy.backoff = {.initial_delay = 20ms, .max_delay = 50ms, .jitter_ratio = 0.0};
    policy.pause_in_background = false;
    policy.app_heartbeat = ApplicationHeartbeat{
        .interval = 60ms,
        .timeout = 80ms,
        .make_ping = [] { return Message::Text("APP_PING"); },
        .is_pong = [](const Message& m) { return m.IsText() && m.TextView() == "APP_PONG"; },
    };

    auto session = websocket::CreateSession({.url = server.Url("/app-heartbeat")}, std::move(policy));
    auto e1 = co_await session.NextEventAsync();
    CHECK(e1.Succeeded() && std::holds_alternative<ConnectedEvent>(e1.Value()));

    auto e2 = co_await session.NextEventAsync();
    CHECK(e2.Succeeded() && std::holds_alternative<Message>(e2.Value()));
    CHECK(std::get<Message>(e2.Value()).TextView() == "after-first-pong");

    auto e3 = co_await session.NextEventAsync();
    CHECK(e3.Succeeded() && std::holds_alternative<DisconnectedEvent>(e3.Value()));
    const auto& disc = std::get<DisconnectedEvent>(e3.Value());
    CHECK(disc.will_reconnect);
    CHECK(std::holds_alternative<WebSocketError>(disc.cause));
    CHECK(std::get<WebSocketError>(disc.cause).code == WebSocketErrorCode::Timeout);

    auto e4 = co_await session.NextEventAsync();
    CHECK(e4.Succeeded() && std::holds_alternative<ReconnectingEvent>(e4.Value()));
    auto e5 = co_await session.NextEventAsync();
    CHECK(e5.Succeeded() && std::holds_alternative<ConnectedEvent>(e5.Value()));
    auto e6 = co_await session.NextEventAsync();
    CHECK(e6.Succeeded() && std::get<Message>(e6.Value()).TextView() == "hb-recovered");
    co_await session.CloseAsync();
  });

  server.Stop();
  if (g_failures > 0) {
    std::cerr << g_failures << " integration test check(s) failed.\n";
    return 1;
  }
  std::cout << "All Lib-WebSocket integration tests passed.\n";
  return 0;
}
