#include "gui/native_bridge.h"

#include <utility>

#include <nlohmann/json.hpp>

#include "core/rpc/rpc_agent.h"
#include "core/rpc/rpc_dispatcher.h"

namespace kantoku::gui {
namespace {
// Enough workers that a long `agent.prompt` never blocks UI requests such as
// `agent.steer`, `session.read` or `approval.decide`.
constexpr std::size_t kWorkerCount = 8;
}  // namespace

NativeBridge::NativeBridge(rpc::RpcDispatcher& dispatcher, HWND target,
                           UINT output_message, OutgoingObserver observer,
                           AsyncMessageHandler async_handler)
    : dispatcher_(dispatcher),
      target_(target),
      output_message_(output_message),
      observer_(std::move(observer)),
      async_handler_(std::move(async_handler)) {}

NativeBridge::~NativeBridge() { stop(); }

void NativeBridge::start() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (!workers_.empty()) {
    return;
  }
  stop_ = false;
  dispatcher_.set_event_sink(
      [this](const nlohmann::json& event) {
        post(event.dump(-1, ' ', false,
                        nlohmann::json::error_handler_t::replace));
      });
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
  dispatcher_.request_stop();
  if (auto* agent = dispatcher_.agent_service()) {
    const nlohmann::json status = agent->status();
    if (status.contains("activeRuns") && status.at("activeRuns").is_array()) {
      for (const auto& run : status.at("activeRuns")) {
        const std::string active_session =
            run.value("sessionId", std::string());
        if (active_session.empty()) {
          continue;
        }
        std::string cancel_error;
        agent->cancel(active_session, &cancel_error);
      }
    } else {
      const std::string active_session =
          status.value("sessionId", std::string());
      std::string cancel_error;
      agent->cancel(active_session, &cancel_error);
    }
    if (status.contains("backgroundRuns") &&
        status.at("backgroundRuns").is_array()) {
      for (const auto& run : status.at("backgroundRuns")) {
        const std::string bg_id = run.value("backgroundId", std::string());
        if (bg_id.empty()) {
          continue;
        }
        std::string cancel_error;
        agent->cancel_background(bg_id, &cancel_error);
      }
    }
  }
  wakeup_.notify_all();
  for (auto& worker : workers_) {
    worker.join();
  }
  workers_.clear();
  dispatcher_.set_event_sink(nullptr);
}

void NativeBridge::detach() {
  std::lock_guard<std::mutex> guard(mutex_);
  detached_ = true;
  target_ = nullptr;
  observer_ = {};
}

void NativeBridge::reattach(HWND target, OutgoingObserver observer) {
  std::lock_guard<std::mutex> guard(mutex_);
  detached_ = false;
  target_ = target;
  observer_ = std::move(observer);
}

void NativeBridge::submit(std::string message) {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (stop_ || detached_) {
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

    if (async_handler_) {
      if (auto handled = async_handler_(message); handled.has_value()) {
        post(std::move(*handled));
        continue;
      }
    }

    const auto response = dispatcher_.handle_line(message);
    if (response.has_value()) {
      post(response->dump(-1, ' ', false,
                          nlohmann::json::error_handler_t::replace));
    }
  }
}

void NativeBridge::post(std::string message) {
  OutgoingObserver observer;
  HWND target = nullptr;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (detached_) {
      return;
    }
    observer = observer_;
    target = target_;
  }
  if (observer) {
    observer(message);
  }
  if (target == nullptr) {
    return;
  }
  auto* payload = new std::string(std::move(message));
  if (!PostMessageW(target, output_message_, 0,
                    reinterpret_cast<LPARAM>(payload))) {
    delete payload;
  }
}

}  // namespace kantoku::gui
