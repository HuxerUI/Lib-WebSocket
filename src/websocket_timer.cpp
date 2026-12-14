#include "websocket_internal.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#if defined(__EMSCRIPTEN__)
#include <emscripten/html5.h>
#endif

namespace huxerui::websocket::detail {

DeadlineTimer::DeadlineTimer(DeadlineTimer&& other) noexcept : cancel_(std::exchange(other.cancel_, {})) {}

DeadlineTimer& DeadlineTimer::operator=(DeadlineTimer&& other) noexcept {
  if (this != &other) {
    Cancel();
    cancel_ = std::exchange(other.cancel_, {});
  }
  return *this;
}

DeadlineTimer::~DeadlineTimer() {
  Cancel();
}

void DeadlineTimer::Cancel() noexcept {
  if (auto cancel = std::exchange(cancel_, {})) {
    cancel();
  }
}

#if defined(__EMSCRIPTEN__)

namespace {

struct WebTimerState {
  std::function<void()> callback;
  long timeout_id = -1;
  bool canceled = false;
};

void OnWebTimeout(void* user_data) {
  auto* holder = static_cast<std::shared_ptr<WebTimerState>*>(user_data);
  std::shared_ptr<WebTimerState> state = std::move(*holder);
  delete holder;
  if (!state || state->canceled) return;
  auto cb = std::move(state->callback);
  state->timeout_id = -1;
  if (cb) {
    cb();
  }
}

} // namespace

DeadlineTimer DeadlineTimer::Start(std::chrono::milliseconds delay, std::function<void()> callback) {
  if (!callback) return {};
  auto state = std::make_shared<WebTimerState>();
  state->callback = std::move(callback);
  const double ms = delay.count() > 0 ? static_cast<double>(delay.count()) : 0.0;
  auto* holder = new std::shared_ptr<WebTimerState>(state);
  state->timeout_id = emscripten_set_timeout(OnWebTimeout, ms, holder);
  return DeadlineTimer([state]() mutable {
    if (state->canceled) return;
    state->canceled = true;
    state->callback = {};
    if (state->timeout_id >= 0) {
      emscripten_clear_timeout(state->timeout_id);
      state->timeout_id = -1;
    }
  });
}

#else

namespace {

class NativeTimerScheduler final {
public:
  struct Entry {
    std::uint64_t id = 0;
    std::function<void()> callback;
    bool canceled = false;
  };

  static NativeTimerScheduler& Instance() {
    static NativeTimerScheduler scheduler;
    return scheduler;
  }

  std::function<void()> Schedule(std::chrono::milliseconds delay, std::function<void()> callback) {
    auto entry = std::make_shared<Entry>();
    entry->callback = std::move(callback);
    const auto due = std::chrono::steady_clock::now() + (delay.count() > 0 ? delay : std::chrono::milliseconds(0));

    {
      std::scoped_lock lock(mutex_);
      if (stopping_) {
        return {};
      }
      entry->id = next_id_++;
      entries_.emplace(due, entry);
      if (!worker_started_) {
        worker_started_ = true;
        worker_ = std::thread([this] { RunLoop(); });
      }
    }
    cv_.notify_one();

    return [this, entry]() {
      std::function<void()> discard;
      {
        std::scoped_lock lock(mutex_);
        if (entry->canceled) return;
        entry->canceled = true;
        discard = std::move(entry->callback);
      }
      cv_.notify_one();
    };
  }

private:
  NativeTimerScheduler() = default;

  ~NativeTimerScheduler() {
    {
      std::scoped_lock lock(mutex_);
      stopping_ = true;
      entries_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  void RunLoop() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      if (entries_.empty()) {
        cv_.wait(lock, [this] { return stopping_ || !entries_.empty(); });
        continue;
      }
      const auto now = std::chrono::steady_clock::now();
      auto it = entries_.begin();
      if (it->first > now) {
        cv_.wait_until(lock, it->first);
        continue;
      }
      auto entry = std::move(it->second);
      entries_.erase(it);
      std::function<void()> cb;
      if (!entry->canceled) {
        entry->canceled = true;
        cb = std::move(entry->callback);
      }
      lock.unlock();
      if (cb) {
        try {
          cb();
        } catch (...) {
          // Deadline callbacks must never terminate the shared timer thread.
        }
      }
      lock.lock();
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::multimap<std::chrono::steady_clock::time_point, std::shared_ptr<Entry>> entries_;
  std::uint64_t next_id_ = 1;
  bool worker_started_ = false;
  bool stopping_ = false;
  std::thread worker_;
};

} // namespace

DeadlineTimer DeadlineTimer::Start(std::chrono::milliseconds delay, std::function<void()> callback) {
  if (!callback) return {};
  return DeadlineTimer(NativeTimerScheduler::Instance().Schedule(delay, std::move(callback)));
}

#endif

} // namespace huxerui::websocket::detail
