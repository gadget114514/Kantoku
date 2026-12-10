#include "gui/native_bridge.h"

#include <utility>

#include <nlohmann/json.hpp>

#include "core/rpc/rpc_dispatcher.h"

namespace kantoku::gui {
namespace {
// Enough workers that a long `agent.prompt` never blocks UI requests such as
// `agent.steer`, `session.read` or `approval.decide`.
constexpr std::size_t kWorkerCount = 4;
}  // namespace

NativeBridge::NativeBridge(rpc::RpcDispatcher& dispatcher, HWND target,
                           UINT output_message, OutgoingObserver observer)
    : dispatcher_(dispatcher),
      target_(target),
      output_message_(output_message),
      observer_(std::move(observer)) {}

NativeBridge::~NativeBridge() { stop(); }

void NativeBridge::start() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (!workers_.empty()) {
    return;
  }
  stop_ = false;
  dispatcher_.set_event_sink(
      [this](const nlohmann::json& event) { post(event.dump()); });
  for (std::size_t i = 0; i < kWorkerCount; ++i) {
    workers_.emplace_back([this] { run(); });
  }
}

void NativeBridge::stop() {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (workers_.empty()) {
      return;
    }
    stop_ = true;
  }
  wakeup_.notify_all();
  for (auto& worker : workers_) {
    worker.join();
  }
  workers_.clear();
  dispatcher_.set_event_sink(nullptr);
}

void NativeBridge::submit(std::string message) {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (stop_) {
      return;
    }
    queue_.push_back(std::move(message));
  }
  wakeup_.notify_one();
}

void NativeBridge::run() {
  for (;;) {
    std::string message;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wakeup_.wait(lock, [this] { return stop_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stop_) {
          return;
        }
        continue;
      }
      message = std::move(queue_.front());
      queue_.pop_front();
    }

    const auto response = dispatcher_.handle_line(message);
    if (response.has_value()) {
      post(response->dump());
    }
  }
}

void NativeBridge::post(std::string message) {
  if (observer_) {
    observer_(message);
  }
  if (target_ == nullptr) {
    return;
  }
  auto* payload = new std::string(std::move(message));
  if (!PostMessageW(target_, output_message_, 0,
                    reinterpret_cast<LPARAM>(payload))) {
    delete payload;
  }
}

}  // namespace kantoku::gui
