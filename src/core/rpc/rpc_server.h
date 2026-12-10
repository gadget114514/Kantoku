#pragma once

#include <atomic>
#include <istream>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "core/rpc/rpc_dispatcher.h"

namespace kantoku::rpc {

// Line-oriented JSONL transport for the dispatcher: reads one JSON document
// per line from `input`, dispatches it and writes responses plus event pushes
// to `output`.  This is the exact transport used by `kantoku-cli --mode rpc`
// (stdin/stdout) and by the in-process WebView bridge (string in / string out).
class RpcLineServer {
 public:
  RpcLineServer(RpcDispatcher& dispatcher, std::istream& input,
                std::ostream& output);
  ~RpcLineServer();

  RpcLineServer(const RpcLineServer&) = delete;
  RpcLineServer& operator=(const RpcLineServer&) = delete;

  // Reads until EOF or until a shutdown request / stop() is seen.
  int run();

  // Processes a single line.  Returns false when the server should stop.
  bool process_line(std::string_view line);

  // Writes one message as a JSONL line (thread-safe; used for event pushes).
  void write(const nlohmann::json& message);

  void stop() { stop_ = true; }
  bool stopped() const { return stop_; }

 private:
  RpcDispatcher& dispatcher_;
  std::istream& input_;
  std::ostream& output_;
  std::mutex write_mutex_;
  std::atomic<bool> stop_{false};
};

}  // namespace kantoku::rpc
