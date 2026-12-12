// Regression probe: drives one real C++ component and prints a JSON result.
//
// Only the Hancho work backend is probed so far. It is dispatched exactly as
// the supervisor does it, but the hancho-cli runner points at the fake CLI
// (tests/regression/fake_hancho_cli.py) so the argv the backend emits can be
// checked without a live Hancho installation.
//
//   kantoku_regress_probe hancho-dispatch --request <json file> --cli <cmd...>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"
#include "core/hancho/hancho.h"
#include "core/hancho/hancho_bridge.h"
#include "core/hancho/hancho_client.h"
#include "core/supervisor/hancho_work_backend.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/work_backend.h"
#include "platform/platform.h"

namespace fs = std::filesystem;

namespace {

int usage() {
  std::cerr << "usage: kantoku_regress_probe hancho-dispatch "
               "--request <json file> --cli <command...>\n";
  return 2;
}

std::string string_value(const nlohmann::json& value, const char* key) {
  if (value.contains(key) && value.at(key).is_string()) {
    return value.at(key).get<std::string>();
  }
  return {};
}

std::vector<std::string> string_list(const nlohmann::json& value,
                                    const char* key) {
  std::vector<std::string> out;
  if (value.contains(key) && value.at(key).is_array()) {
    for (const auto& item : value.at(key)) {
      if (item.is_string()) {
        out.push_back(item.get<std::string>());
      }
    }
  }
  return out;
}

int hancho_dispatch(const fs::path& request_file,
                    const std::vector<std::string>& cli) {
  nlohmann::json request_json = nlohmann::json::object();
  {
    std::ifstream in(request_file, std::ios::binary);
    if (!in) {
      std::cerr << "cannot open request file: "
                << kantoku::platform::path_to_utf8(request_file) << "\n";
      return 2;
    }
    try {
      in >> request_json;
    } catch (const std::exception& error) {
      std::cerr << "invalid request JSON: " << error.what() << "\n";
      return 2;
    }
  }

  const fs::path data_dir = request_file.parent_path() / "hancho-data";
  std::error_code ec;
  fs::create_directories(data_dir, ec);

  kantoku::hancho::HanchoSettings settings;
  settings.mode = kantoku::hancho::HanchoMode::On;
  settings.enabled = true;
  settings.detected = true;
  settings.data_dir = data_dir;
  settings.data_dir_source = "option";
  settings.poll_interval_ms = 10;

  std::unique_ptr<kantoku::exec::IProcessRunner> process =
      kantoku::exec::make_process_runner();
  if (process == nullptr) {
    std::cerr << "unable to create the process runner\n";
    return 2;
  }
  kantoku::hancho::HanchoCommandRunner runner =
      kantoku::hancho::make_cli_runner(*process, cli, data_dir);
  kantoku::hancho::HanchoBridge bridge(settings, runner);

  kantoku::supervisor::DispatchRequest request;
  request.task_ids = string_list(request_json, "taskIds");
  request.worker = string_value(request_json, "worker");
  request.model = string_value(request_json, "model");
  request.backend = string_value(request_json, "backend");
  request.goal = string_value(request_json, "goal");
  request.title = string_value(request_json, "title");
  request.queue = string_value(request_json, "queue");
  request.bt = string_value(request_json, "bt");
  request.session_id = string_value(request_json, "sessionId");

  kantoku::supervisor::HanchoWorkBackend backend(bridge, runner);
  std::string error;
  const kantoku::supervisor::WorkRef ref = backend.dispatch(request, &error);

  nlohmann::json output = {
      {"ok", !ref.id.empty()},
      {"ref", ref.id.empty()
                  ? nlohmann::json()
                  : nlohmann::json{{"backend", ref.backend}, {"id", ref.id}}},
      {"error", error}};
  std::cout << output.dump() << "\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  if (args.empty() || args.front() != "hancho-dispatch") {
    return usage();
  }

  fs::path request_file;
  std::vector<std::string> cli;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--request") {
      if (++i >= args.size()) {
        return usage();
      }
      request_file = kantoku::platform::path_from_utf8(args[i]);
    } else if (args[i] == "--cli") {
      for (++i; i < args.size(); ++i) {
        cli.push_back(args[i]);
      }
    } else {
      return usage();
    }
  }
  if (request_file.empty() || cli.empty()) {
    return usage();
  }
  return hancho_dispatch(request_file, cli);
}
