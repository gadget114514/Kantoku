#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kantoku::exec {

using Path = std::filesystem::path;

enum class ProcessOutcome {
  Exited,
  TimedOut,
  SpawnFailed,
};

struct ProcessRequest {
  std::vector<std::string> argv;
  std::string stdin_data;
  bool close_stdin = true;

  bool filter_environment = false;
  std::vector<std::string> env_allowlist;
  std::vector<std::pair<std::string, std::string>> env_extra;

  Path working_directory;
  int timeout_ms = 0;
  bool use_shell = false;
  bool create_no_window = true;
};

struct ProcessResult {
  ProcessOutcome outcome = ProcessOutcome::SpawnFailed;
  int exit_code = -1;
  std::string std_out;
  std::string std_err;
  std::uint32_t pid = 0;
  std::string error;

  bool timed_out() const { return outcome == ProcessOutcome::TimedOut; }
  bool spawned() const { return outcome != ProcessOutcome::SpawnFailed; }
  bool ok() const {
    return outcome == ProcessOutcome::Exited && exit_code == 0;
  }
};

class IProcessRunner {
 public:
  virtual ~IProcessRunner() = default;
  virtual ProcessResult run(const ProcessRequest& request) = 0;
};

std::unique_ptr<IProcessRunner> make_process_runner();

std::vector<std::string> default_env_allowlist();

Path find_on_path(const std::wstring& name);
Path find_pwsh();
Path find_powershell();
Path find_default_shell();

std::vector<std::string> make_shell_argv(std::string_view script,
                                         const Path& shell = {});
ProcessRequest make_shell_request(std::string_view script,
                                  const Path& working_directory = {},
                                  const Path& shell = {},
                                  int timeout_ms = 0);

}  // namespace kantoku::exec
