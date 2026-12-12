#include "core/hancho/hancho_client.h"

#include <algorithm>
#include <utility>

#include "platform/platform.h"

namespace kantoku::hancho {
namespace {

std::string number_arg(int value) { return std::to_string(value); }

HanchoCliResult failure_result(std::string error, std::string error_class) {
  HanchoCliResult result;
  result.ok = false;
  result.error = std::move(error);
  result.json = {{"ok", false},
                 {"error", result.error},
                 {"errorClass", std::move(error_class)}};
  return result;
}

}  // namespace

namespace {

HanchoCommandRunner make_cli_runner_impl(exec::IProcessRunner& runner,
                                         std::vector<std::string> cli_argv,
                                         std::filesystem::path data_dir) {
  return [&runner, cli_argv = std::move(cli_argv),
          data_dir = std::move(data_dir)](const std::vector<std::string>& args,
                                         int timeout_ms) {
    HanchoCliResult result;
    if (cli_argv.empty()) {
      return failure_result("hancho-cli was not found (set HANCHO_CLI)",
                            "hancho_unavailable");
    }
    exec::ProcessRequest request;
    request.argv = cli_argv;
    request.argv.push_back("--json");
    request.argv.push_back("--data-dir");
    request.argv.push_back(platform::path_to_utf8(data_dir));
    request.argv.insert(request.argv.end(), args.begin(), args.end());
    request.timeout_ms = std::max(1000, timeout_ms);
    request.create_no_window = true;

    exec::ProcessResult process = runner.run(request);
    result.exit_code = process.exit_code;
    result.raw_stdout = process.std_out;
    result.raw_stderr = process.std_err;
    if (!process.spawned()) {
      return failure_result(process.error.empty()
                                ? "failed to start hancho-cli"
                                : process.error,
                            "hancho_unavailable");
    }
    if (process.timed_out()) {
      result.timed_out = true;
      return failure_result("hancho-cli timed out after " +
                                std::to_string(request.timeout_ms) + " ms",
                            "hancho_timeout");
    }
    try {
      result.json = nlohmann::json::parse(process.std_out);
    } catch (const std::exception&) {
      if (process.exit_code == 0) {
        result.json = {{"ok", true}, {"output", process.std_out}};
      } else {
        std::string message = process.std_err.empty() ? process.std_out
                                                      : process.std_err;
        if (message.empty()) {
          message = "hancho-cli exited with code " +
                    std::to_string(process.exit_code);
        }
        return failure_result(message, "hancho_cli_error");
      }
    }
    if (!result.json.is_object()) {
      result.json = {{"ok", process.exit_code == 0}, {"result", result.json}};
    }
    if (!result.json.contains("ok")) {
      result.json["ok"] = process.exit_code == 0;
    }
    if (!process.std_err.empty()) {
      result.json["stderr"] = process.std_err;
    }
    result.ok = result.json.at("ok").is_boolean()
                    ? result.json.at("ok").get<bool>()
                    : process.exit_code == 0;
    if (!result.ok) {
      const HanchoError error = normalize_hancho_error(result.json);
      result.error = error.summary;
    }
    return result;
  };
}

}  // namespace

HanchoCommandRunner make_cli_runner(exec::IProcessRunner& runner,
                                    std::filesystem::path cli_path,
                                    std::filesystem::path data_dir) {
  if (cli_path.empty()) {
    return [](const std::vector<std::string>&, int) {
      return failure_result("hancho-cli was not found (set HANCHO_CLI)",
                            "hancho_unavailable");
    };
  }
  return make_cli_runner_impl(runner, {platform::path_to_utf8(cli_path)},
                             std::move(data_dir));
}

HanchoCommandRunner make_cli_runner(exec::IProcessRunner& runner,
                                    std::vector<std::string> cli_argv,
                                    std::filesystem::path data_dir) {
  return make_cli_runner_impl(runner, std::move(cli_argv),
                             std::move(data_dir));
}

std::filesystem::path find_hancho_cli() {
  if (const auto env = platform::get_env("HANCHO_CLI");
      env.has_value() && !env->empty()) {
    return platform::path_from_utf8(*env);
  }
  return exec::find_on_path(L"hancho-cli.exe");
}

HanchoClient::HanchoClient(HanchoCommandRunner runner,
                           std::filesystem::path data_dir)
    : runner_(std::move(runner)), data_dir_(std::move(data_dir)) {}

nlohmann::json HanchoClient::call(const std::vector<std::string>& args,
                                  int timeout_ms, HanchoError* error) const {
  if (error != nullptr) {
    *error = {};
  }
  if (!runner_) {
    nlohmann::json unavailable = {
        {"ok", false},
        {"error", "hancho-cli is not configured"},
        {"errorClass", "hancho_unavailable"},
        {"hint", "install Hancho or set HANCHO_CLI"}};
    if (error != nullptr) {
      *error = normalize_hancho_error(unavailable);
    }
    return unavailable;
  }
  HanchoCliResult result = runner_(args, timeout_ms);
  if (!result.ok) {
    nlohmann::json response = result.json.is_object() ? result.json
                                                      : nlohmann::json::object();
    if (response.empty()) {
      response = {{"ok", false},
                  {"error", result.error.empty() ? "hancho-cli failed"
                                                 : result.error}};
    }
    if (!response.contains("ok")) {
      response["ok"] = false;
    }
    if (error != nullptr) {
      *error = normalize_hancho_error(response);
    }
    return response;
  }
  return result.json;
}

nlohmann::json HanchoClient::status(int limit, int timeout_ms) const {
  std::vector<std::string> args = {"status", "--brief"};
  if (limit > 0) {
    args.push_back("--limit");
    args.push_back(number_arg(limit));
  }
  return call(args, timeout_ms);
}

nlohmann::json HanchoClient::taskqueue_list(const std::string& queue,
                                            int timeout_ms) const {
  std::vector<std::string> args = {"taskqueue", "list"};
  if (!queue.empty()) {
    args.push_back(queue);
  }
  return call(args, timeout_ms);
}

nlohmann::json HanchoClient::taskqueue_wait(const std::string& queue,
                                            int since_rev,
                                            int timeout_ms) const {
  std::vector<std::string> args = {"taskqueue", "wait", queue,
                                  "--timeout-ms", number_arg(timeout_ms)};
  if (since_rev > 0) {
    args.push_back("--since");
    args.push_back(number_arg(since_rev));
  }
  return call(args, timeout_ms + 5000);
}

nlohmann::json HanchoClient::bt_list(int timeout_ms) const {
  return call({"bt", "list"}, timeout_ms);
}

nlohmann::json HanchoClient::bt_get(const std::string& id,
                                    int timeout_ms) const {
  return call({"bt", "get", "--id", id}, timeout_ms);
}

nlohmann::json HanchoClient::bt_wait(const std::string& id, int since_version,
                                    int since_event_seq,
                                    int timeout_ms) const {
  std::vector<std::string> args = {"bt", "wait", "--id", id,
                                  "--timeout-ms", number_arg(timeout_ms)};
  if (since_version > 0) {
    args.push_back("--since-version");
    args.push_back(number_arg(since_version));
  }
  if (since_event_seq > 0) {
    args.push_back("--since-event-seq");
    args.push_back(number_arg(since_event_seq));
  }
  return call(args, timeout_ms + 5000);
}

nlohmann::json HanchoClient::triage_list(int timeout_ms) const {
  return call({"triage", "list"}, timeout_ms);
}

nlohmann::json HanchoClient::usage_stats(int timeout_ms) const {
  return call({"usage", "stats", "--json"}, timeout_ms);
}

nlohmann::json HanchoClient::memory_stats(int timeout_ms) const {
  return call({"memory", "stats"}, timeout_ms);
}

nlohmann::json HanchoClient::memory_search(const std::string& query, int limit,
                                           int timeout_ms) const {
  std::vector<std::string> args = {"memory", "search", query};
  if (limit > 0) {
    args.push_back("--limit");
    args.push_back(number_arg(limit));
  }
  return call(args, timeout_ms);
}

}  // namespace kantoku::hancho
