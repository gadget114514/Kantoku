#include "core/rpc/rpc_server.h"

#include <utility>

namespace kantoku::rpc {

RpcLineServer::RpcLineServer(RpcDispatcher& dispatcher, std::istream& input,
                             std::ostream& output)
    : dispatcher_(dispatcher), input_(input), output_(output) {
  dispatcher_.set_event_sink(
      [this](const nlohmann::json& event) { write(event); });
}

RpcLineServer::~RpcLineServer() {
  // The dispatcher may outlive the server; drop the dangling sink.
  dispatcher_.set_event_sink(nullptr);
}

int RpcLineServer::run() {
  std::string line;
  while (!stop_ && std::getline(input_, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    process_line(line);
    if (dispatcher_.stop_requested()) {
      stop_ = true;
    }
  }
  return 0;
}

bool RpcLineServer::process_line(std::string_view line) {
  const auto response = dispatcher_.handle_line(line);
  if (response.has_value()) {
    write(*response);
  }
  if (dispatcher_.stop_requested()) {
    stop_ = true;
  }
  return !stop_;
}

void RpcLineServer::write(const nlohmann::json& message) {
  std::lock_guard<std::mutex> guard(write_mutex_);
  output_ << encode_line(message);
  output_.flush();
}

}  // namespace kantoku::rpc
