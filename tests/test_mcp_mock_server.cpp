#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct SlowState {
  std::atomic<bool> cancelled{false};
};

class MockMcpServer {
 public:
  explicit MockMcpServer(std::vector<std::string> arguments) {
    for (std::size_t i = 0; i < arguments.size(); ++i) {
      const std::string& argument = arguments[i];
      const auto next = [&]() -> std::string {
        if (i + 1 < arguments.size()) {
          return arguments[++i];
        }
        return {};
      };
      if (argument == "--cancel-log") {
        cancel_log_ = next();
      } else if (argument == "--pid-log") {
        pid_log_ = next();
      } else if (argument == "--crash-marker") {
        crash_marker_ = next();
      }
    }
  }

  int run() {
    if (!pid_log_.empty()) {
      std::ofstream stream(pid_log_, std::ios::binary | std::ios::trunc);
#ifdef _WIN32
      stream << GetCurrentProcessId();
#else
      stream << getpid();
#endif
    }

    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.empty()) {
        continue;
      }
      json message;
      try {
        message = json::parse(line);
      } catch (const json::exception&) {
        continue;
      }
      handle(message);
    }
    for (auto& thread : threads_) {
      if (thread.joinable()) {
        thread.join();
      }
    }
    return 0;
  }

 private:
  void send(const json& message) {
    std::lock_guard<std::mutex> lock(output_mutex_);
    std::cout << message.dump() << "\n";
    std::cout.flush();
  }

  void respond(const json& id, json result) {
    send({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}});
  }

  void respond_error(const json& id, int code, const std::string& message) {
    send({{"jsonrpc", "2.0"},
          {"id", id},
          {"error", {{"code", code}, {"message", message}}}});
  }

  json tool_definitions() {
    json tools = json::array();
    const auto add = [&](const std::string& name, const std::string& description,
                         bool read_only, json schema = json::object()) {
      json tool = {{"name", name},
                   {"description", description},
                   {"inputSchema", schema},
                   {"annotations", {{"readOnlyHint", read_only}}}};
      tools.push_back(std::move(tool));
    };
    add("echo", "Echo the arguments back", true,
        {{"type", "object"}, {"additionalProperties", true}});
    add("slow", "Wait for a while, sending progress notifications", false,
        {{"type", "object"},
         {"properties",
          {{"durationMs", {{"type", "number"}}},
           {"steps", {{"type", "number"}}}}}});
    add("big_output", "Return a large text output", true);
    add("structured", "Return structured content", true);
    add("fail", "Always fail", true);
    add("list_changed", "Announce a tool list change", true);
    add("crash_once", "Crash the server on the first call", true);
    if (extra_tool_.load()) {
      add("echo_extra", "A tool that appeared after list_changed", true);
    }
    return tools;
  }

  void handle(const json& message) {
    if (!message.is_object()) {
      return;
    }
    const std::string method = message.value("method", std::string());
    const bool has_id = message.contains("id");

    if (method == "initialize") {
      respond(message.at("id"),
              {{"protocolVersion", "2024-11-05"},
               {"capabilities", {{"tools", {{"listChanged", true}}}}},
               {"serverInfo", {{"name", "mock-mcp"}, {"version", "1.0"}}}});
      return;
    }
    if (method == "notifications/initialized") {
      return;
    }
    if (method == "notifications/cancelled") {
      handle_cancelled(message);
      return;
    }
    if (method == "tools/list") {
      respond(message.at("id"), {{"tools", tool_definitions()}});
      return;
    }
    if (method == "tools/call") {
      handle_tool_call(message);
      return;
    }
    if (method == "ping") {
      respond(message.at("id"), json::object());
      return;
    }
    if (has_id) {
      respond_error(message.at("id"), -32601, "method not found: " + method);
    }
  }

  void handle_cancelled(const json& message) {
    if (!cancel_log_.empty()) {
      std::ofstream stream(cancel_log_, std::ios::binary | std::ios::app);
      stream << message.dump() << "\n";
    }
    const json params = message.value("params", json::object());
    const json request_id = params.value("requestId", json());
    if (!request_id.is_number_integer()) {
      return;
    }
    std::lock_guard<std::mutex> lock(slow_mutex_);
    const auto found = slow_.find(request_id.get<std::int64_t>());
    if (found != slow_.end()) {
      found->second->cancelled.store(true);
    }
  }

  void handle_tool_call(const json& message) {
    const json params = message.value("params", json::object());
    const std::string name = params.value("name", std::string());
    const json arguments = params.value("arguments", json::object());
    const json id = message.at("id");

    if (name == "echo") {
      respond(id, {{"content",
                    {{{"type", "text"},
                      {"text", "echo: " + arguments.dump()}}}}});
      return;
    }
    if (name == "slow") {
      start_slow(id, params, arguments);
      return;
    }
    if (name == "big_output") {
      std::string text;
      for (int i = 0; i < 600; ++i) {
        text += "line " + std::to_string(i) +
                ": abcdefghijklmnopqrstuvwxyz0123456789\n";
      }
      respond(id, {{"content", {{{"type", "text"}, {"text", text}}}}});
      return;
    }
    if (name == "structured") {
      const json structured = {{"id", "T-1"},
                               {"state", "done"},
                               {"exitCode", 0},
                               {"summary", "all good"},
                               {"error", nullptr},
                               {"extra", {{"ignored", true}}}};
      respond(id, {{"content",
                    {{{"type", "text"}, {"text", structured.dump()}}}},
                   {"structuredContent", structured}});
      return;
    }
    if (name == "fail") {
      respond(id, {{"isError", true},
                   {"content", {{{"type", "text"}, {"text", "boom"}}}}});
      return;
    }
    if (name == "list_changed") {
      extra_tool_.store(true);
      send({{"jsonrpc", "2.0"},
            {"method", "notifications/tools/list_changed"},
            {"params", json::object()}});
      respond(id, {{"content", {{{"type", "text"}, {"text", "changed"}}}}});
      return;
    }
    if (name == "crash_once") {
      std::error_code code;
      if (!crash_marker_.empty() &&
          !std::filesystem::exists(crash_marker_, code)) {
        std::ofstream marker(crash_marker_, std::ios::binary | std::ios::trunc);
        marker << "crashed";
        marker.flush();
#ifdef _WIN32
        ExitProcess(1);
#else
        std::_Exit(1);
#endif
      }
      respond(id, {{"content", {{{"type", "text"}, {"text", "recovered"}}}}});
      return;
    }
    respond_error(id, -32602, "unknown tool: " + name);
  }

  void start_slow(const json& id, const json& params,
                  const json& arguments) {
    auto state = std::make_shared<SlowState>();
    const std::int64_t key = id.get<std::int64_t>();
    {
      std::lock_guard<std::mutex> lock(slow_mutex_);
      slow_[key] = state;
    }

    json progress_token;
    if (params.contains("_meta") && params.at("_meta").is_object() &&
        params.at("_meta").contains("progressToken")) {
      progress_token = params.at("_meta").at("progressToken");
    }
    const int duration =
        (std::max)(1, arguments.value("durationMs", 500));
    const int steps = (std::max)(1, arguments.value("steps", 5));
    const int step_delay = (std::max)(1, duration / steps);

    threads_.emplace_back([this, id, state, progress_token, steps, step_delay] {
      for (int step = 1; step <= steps; ++step) {
        std::this_thread::sleep_for(std::chrono::milliseconds(step_delay));
        if (state->cancelled.load()) {
          break;
        }
        if (!progress_token.is_null()) {
          send({{"jsonrpc", "2.0"},
                {"method", "notifications/progress"},
                {"params",
                 {{"progressToken", progress_token},
                  {"progress", step},
                  {"total", steps},
                  {"message", "step " + std::to_string(step)}}}});
        }
      }
      {
        std::lock_guard<std::mutex> lock(slow_mutex_);
        slow_.erase(id.get<std::int64_t>());
      }
      if (state->cancelled.load()) {
        respond_error(id, -32800, "request cancelled");
      } else {
        respond(id,
                {{"content", {{{"type", "text"}, {"text", "slow complete"}}}}});
      }
    });
  }

  std::mutex output_mutex_;
  std::mutex slow_mutex_;
  std::map<std::int64_t, std::shared_ptr<SlowState>> slow_;
  std::vector<std::thread> threads_;
  std::atomic<bool> extra_tool_{false};
  std::string cancel_log_;
  std::string pid_log_;
  std::string crash_marker_;
};

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> arguments;
  for (int i = 1; i < argc; ++i) {
    arguments.emplace_back(argv[i]);
  }
  MockMcpServer server(std::move(arguments));
  return server.run();
}
