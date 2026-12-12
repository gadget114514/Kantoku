#pragma once

#include <windows.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace kantoku::rpc {
class RpcDispatcher;
}

namespace kantoku::gui {

// Serializes WebView messages through a small worker pool and dispatches them
// with RpcDispatcher.  A pool (not a single thread) is required because
// `agent.prompt` keeps running for the whole agent turn while `agent.steer`
// must still be delivered from another worker.  RpcDispatcher::handle is
// documented as safe to call from multiple threads.  Responses and event
// pushes are posted back to the UI thread as heap-owned UTF-8 strings carrying
// `output_message`.
class NativeBridge {
 public:
  // Called on the worker thread for every message headed to the WebView.
  using OutgoingObserver = std::function<void(const std::string&)>;
  // Optional worker-thread handler for GUI-specific RPCs that do not require
  // an HWND (disk I/O, directory listing, HTTP model listing, etc.).
  using AsyncMessageHandler =
      std::function<std::optional<std::string>(const std::string&)>;

  NativeBridge(rpc::RpcDispatcher& dispatcher, HWND target,
               UINT output_message, OutgoingObserver observer = {},
               AsyncMessageHandler async_handler = {});
  ~NativeBridge();

  NativeBridge(const NativeBridge&) = delete;
  NativeBridge& operator=(const NativeBridge&) = delete;

  void start();
  void stop();

  // Queues one UTF-8 JSON document from the WebView.  Thread-safe.
  void submit(std::string message);

 private:
  void run();
  void post(std::string message);

  rpc::RpcDispatcher& dispatcher_;
  HWND target_ = nullptr;
  UINT output_message_ = 0;
  OutgoingObserver observer_;
  AsyncMessageHandler async_handler_;

  std::mutex mutex_;
  std::condition_variable wakeup_;
  std::deque<std::string> queue_;
  bool stop_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace kantoku::gui
