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

  // Keeps the worker threads (and any running agent turn) alive but stops
  // delivering messages to the host and drops queued requests. Used when the
  // window switches to another workspace while a run is still in progress.
  void detach();

  // Re-enables host delivery for a detached bridge (switching back to the
  // workspace while its run is still in progress).
  void reattach(HWND target, OutgoingObserver observer);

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
  bool detached_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace kantoku::gui
