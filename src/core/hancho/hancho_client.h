#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"
#include "core/hancho/hancho.h"

namespace kantoku::hancho {

// Result of one Hancho CLI invocation.
struct HanchoCliResult {
  bool ok = false;
  int exit_code = -1;
  bool timed_out = false;
  nlohmann::json json = nlohmann::json::object();
  std::string raw_stdout;
  std::string raw_stderr;
  std::string error;
};

// Runs `hancho-cli <args...>` (args excludes the executable and the global
// --json/--data-dir options).  Injected so tests never spawn a real process.
using HanchoCommandRunner =
    std::function<HanchoCliResult(const std::vector<std::string>& args,
                                  int timeout_ms)>;

HanchoCommandRunner make_cli_runner(exec::IProcessRunner& runner,
                                    std::filesystem::path cli_path,
                                    std::filesystem::path data_dir);

// Variant for a CLI launched through an interpreter or wrapper: cli_argv is
// the full command prefix (for example {"python", "fake_hancho_cli.py"}).
// The global --json/--data-dir options and the per-call arguments are appended
// exactly as in the executable-path overload.
HanchoCommandRunner make_cli_runner(exec::IProcessRunner& runner,
                                    std::vector<std::string> cli_argv,
                                    std::filesystem::path data_dir);

// Locates hancho-cli.exe via HANCHO_CLI or PATH (empty when not installed).
std::filesystem::path find_hancho_cli();

// Thin typed wrapper over the Hancho CLI JSON protocol.  Every call returns
// the raw JSON object; ok:false responses are also normalized into
// HanchoError (design §3.4).
class HanchoClient {
 public:
  HanchoClient(HanchoCommandRunner runner, std::filesystem::path data_dir);

  bool available() const { return static_cast<bool>(runner_); }
  const std::filesystem::path& data_dir() const { return data_dir_; }

  nlohmann::json call(const std::vector<std::string>& args, int timeout_ms,
                      HanchoError* error = nullptr) const;

  nlohmann::json status(int limit = 0, int timeout_ms = 30000) const;
  nlohmann::json taskqueue_list(const std::string& queue = {},
                                int timeout_ms = 30000) const;
  nlohmann::json taskqueue_wait(const std::string& queue, int since_rev,
                                int timeout_ms) const;
  nlohmann::json bt_list(int timeout_ms = 30000) const;
  nlohmann::json bt_get(const std::string& id, int timeout_ms = 30000) const;
  nlohmann::json bt_wait(const std::string& id, int since_version,
                         int since_event_seq, int timeout_ms) const;
  nlohmann::json triage_list(int timeout_ms = 30000) const;
  nlohmann::json usage_stats(int timeout_ms = 30000) const;
  nlohmann::json memory_stats(int timeout_ms = 30000) const;
  nlohmann::json memory_search(const std::string& query, int limit,
                               int timeout_ms = 30000) const;

 private:
  HanchoCommandRunner runner_;
  std::filesystem::path data_dir_;
};

}  // namespace kantoku::hancho
