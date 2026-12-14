#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && !TARGET_OS_IPHONE

#import <Foundation/Foundation.h>

#include <huxerui/huxerui.h>
#include <huxerui/websocket.h>

#include "rfc6455.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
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
    for (auto& fn : batch) fn();
  }
};

class MacOSTestRuntime final : public Runtime {
public:
  explicit MacOSTestRuntime(std::shared_ptr<PumpQueue> queue)
      : Runtime([queue](std::function<void()> fn) { queue->Post(std::move(fn)); }) {}
  ~MacOSTestRuntime() override { Retire(); }
  void Start(const Application& app) {
    InitializeApplication(app, LaunchActivation{}, ApplicationLifecycleState::Active);
  }

protected:
  void OnRuntimeStopped() override {}
};

View EmptyApp() { return Text("macOS WebSocket Test"); }

bool SendAll(int fd, const void* data, std::size_t len) {
  const auto* p = static_cast<const char*>(data);
  std::size_t off = 0;
  while (off < len) {
    const ssize_t n = send(fd, p + off, len - off, 0);
    if (n <= 0) return false;
    off += static_cast<std::size_t>(n);
  }
  return true;
}

bool RecvExact(int fd, void* data, std::size_t len) {
  auto* p = static_cast<char*>(data);
  std::size_t off = 0;
  while (off < len) {
    const ssize_t n = recv(fd, p + off, len - off, 0);
    if (n <= 0) return false;
    off += static_cast<std::size_t>(n);
  }
  return true;
}

void SendServerFrame(int fd, std::uint8_t opcode, const void* payload, std::size_t len) {
  std::vector<std::uint8_t> hdr;
  hdr.push_back(static_cast<std::uint8_t>(0x80U | (opcode & 0x0FU)));
  hdr.push_back(static_cast<std::uint8_t>(len));
  if (!SendAll(fd, hdr.data(), hdr.size())) return;
  if (len > 0) SendAll(fd, payload, len);
}

int StartMacOSLoopbackServer(std::atomic<bool>& stop, std::thread& thread_out) {
  const int lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  int yes = 1;
  setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t len = sizeof(addr);
  getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len);
  const int port = ntohs(addr.sin_port);
  listen(lfd, 8);

  thread_out = std::thread([lfd, &stop]() {
    while (!stop.load()) {
      const int cfd = accept(lfd, nullptr, nullptr);
      if (cfd < 0) break;
      std::thread([cfd]() {
        std::string req;
        char buf[2048];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
          const ssize_t n = recv(cfd, buf, sizeof(buf), 0);
          if (n <= 0) {
            close(cfd);
            return;
          }
          req.append(buf, static_cast<std::size_t>(n));
        }
        std::string key;
        const std::size_t kpos = req.find("Sec-WebSocket-Key:");
        if (kpos != std::string::npos) {
          std::size_t s = kpos + 18;
          while (s < req.size() && req[s] == ' ') ++s;
          const std::size_t e = req.find("\r\n", s);
          key = req.substr(s, e - s);
        }
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + ComputeAcceptKey(key) + "\r\n"
            "Sec-WebSocket-Protocol: macos.v1\r\n\r\n";
        if (!SendAll(cfd, resp.data(), resp.size())) {
          close(cfd);
          return;
        }
        while (true) {
          std::uint8_t h[2]{};
          if (!RecvExact(cfd, h, 2)) break;
          const std::uint8_t op = h[0] & 0x0FU;
          const bool masked = (h[1] & 0x80U) != 0;
          const std::size_t plen = h[1] & 0x7FU;
          std::uint8_t mask[4]{};
          if (masked && !RecvExact(cfd, mask, 4)) break;
          std::vector<std::uint8_t> data(plen);
          if (plen > 0 && !RecvExact(cfd, data.data(), plen)) break;
          if (masked) {
            for (std::size_t i = 0; i < plen; ++i) data[i] ^= mask[i & 3U];
          }
          if (op == 0x9) {
            SendServerFrame(cfd, 0xA, data.data(), data.size());
          } else if (op == 0x8) {
            SendServerFrame(cfd, 0x8, data.data(), data.size());
            break;
          } else if (op == 0x1 || op == 0x2) {
            SendServerFrame(cfd, op, data.data(), data.size());
          }
        }
        close(cfd);
      }).detach();
    }
    close(lfd);
  });
  return port;
}

} // namespace

int main() {
  @autoreleasepool {
    const Capabilities caps = GetCapabilities();
    CHECK(caps.client == CapabilityStatus::Available);
    CHECK(caps.custom_headers == CapabilityStatus::Available);
    CHECK(caps.custom_proxy == CapabilityStatus::Available);
    CHECK(caps.protocol_ping == CapabilityStatus::Available);
    CHECK(caps.protocol_heartbeat == CapabilityStatus::Available);

    std::atomic<bool> stop{false};
    std::thread server_thread;
    const int port = StartMacOSLoopbackServer(stop, server_thread);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/macos";

    auto done = std::make_shared<std::atomic<bool>>(false);
    auto queue = std::make_shared<PumpQueue>();
    Application app(
        EmptyApp,
        {
            .application_hooks = {
                websocket::Install,
                [done, queue, url](ApplicationContext&) {
                  auto tasks = UseApplicationTaskScope();
                  tasks.Launch([done, queue, url]() -> Task<void> {
                    auto opened = co_await ConnectAsync({
                        .url = url,
                        .headers = {{"X-Platform", "macOS"}},
                        .subprotocols = {"macos.v1"},
                        .proxy = {.mode = HttpProxyMode::Direct},
                    });
                    CHECK(opened.Succeeded());
                    if (opened.Succeeded()) {
                      WebSocket ws = std::move(opened).Value();
                      CHECK(ws.Handshake().subprotocol == "macos.v1");
                      auto ping = co_await ws.PingAsync({std::byte{0x4D}}, 2s);
                      CHECK(ping.Succeeded());
                      CHECK((co_await ws.SendTextAsync("macos-ok")).Succeeded());
                      auto rx = co_await ws.ReceiveAsync();
                      CHECK(rx.Succeeded() && std::get<Message>(rx.Value()).TextView() == "macos-ok");
                      auto closed = co_await ws.CloseAsync(CloseCode::Normal, "bye");
                      CHECK(closed.Succeeded());
                    }
                    done->store(true, std::memory_order_release);
                    queue->Post([] {});
                  });
                },
            },
        });

    MacOSTestRuntime runtime(queue);
    runtime.Start(app);
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done->load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
      queue->DrainSome(20ms);
    }
    CHECK(done->load(std::memory_order_acquire));
    stop.store(true);
    if (server_thread.joinable()) server_thread.detach();
  }

  if (g_failures > 0) {
    std::cerr << g_failures << " macOS WebSocket test check(s) failed.\n";
    return 1;
  }
  std::cout << "All Lib-WebSocket macOS tests passed.\n";
  return 0;
}

#endif
