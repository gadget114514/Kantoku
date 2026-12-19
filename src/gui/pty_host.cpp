// Bridges the optional kantoku_pty terminal host to the plain IPtyHost
// interface used by the RPC dispatcher.  The core never sees ConPTY types.

#include "gui/pty_host.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "platform/platform.h"
#include "pty/terminal_host.h"

namespace kantoku::gui {
namespace {

std::string trim_trailing(std::string value) {
  while (!value.empty() && (value.back() == ' ' || value.back() == '\0')) {
    value.pop_back();
  }
  return value;
}

std::string lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) {
                   return static_cast<char>(std::tolower(ch));
                 });
  return value;
}

std::string env_value(const char* name);

bool regular_file(const std::string& path) {
  if (path.empty()) return false;
  std::error_code code;
  return std::filesystem::is_regular_file(
      kantoku::platform::path_from_utf8(path), code);
}

std::string windows_bash_command() {
  const std::string program_files = env_value("ProgramFiles");
  const std::string program_files_x86 = env_value("ProgramFiles(x86)");
  const std::string local_app_data = env_value("LOCALAPPDATA");
  std::vector<std::string> candidates;
  if (!program_files.empty()) {
    candidates.push_back(program_files + "\\Git\\bin\\bash.exe");
    candidates.push_back(program_files + "\\Git\\usr\\bin\\bash.exe");
  }
  if (!program_files_x86.empty()) {
    candidates.push_back(program_files_x86 + "\\Git\\bin\\bash.exe");
    candidates.push_back(program_files_x86 + "\\Git\\usr\\bin\\bash.exe");
  }
  if (!local_app_data.empty()) {
    candidates.push_back(local_app_data + "\\Programs\\Git\\bin\\bash.exe");
    candidates.push_back(local_app_data + "\\Programs\\Git\\usr\\bin\\bash.exe");
  }
  for (const auto& candidate : candidates) {
    if (regular_file(candidate)) {
      return '"' + candidate + "\" --login -i";
    }
  }
  return "bash.exe";
}

std::string env_value(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) {
    return {};
  }
  std::string result(value);
  std::free(value);
  return result;
#else
  const char* value = std::getenv(name);
  return value != nullptr ? std::string(value) : std::string();
#endif
}

std::string default_shell(std::string_view preferred) {
  const std::string requested = lowercase(std::string(preferred));
#ifdef _WIN32
  if (requested == "bash") {
    return windows_bash_command();
  }
  // CreateProcess does not search the PowerShell directory, so prefer the
  // absolute Windows PowerShell path and fall back to ComSpec.
  const std::string system_root = env_value("SystemRoot");
  if (!system_root.empty()) {
    const std::string powershell =
        system_root + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (regular_file(powershell)) {
      return '"' + powershell + "\" -NoLogo";
    }
  }
  const std::string comspec = env_value("ComSpec");
  return comspec.empty() ? std::string("cmd.exe") : comspec;
#else
  if (requested == "bash") {
    for (const char* candidate :
         {"/bin/bash", "/usr/bin/bash", "/usr/local/bin/bash"}) {
      std::error_code code;
      if (std::filesystem::exists(candidate, code)) {
        return candidate;
      }
    }
    return "bash";
  }
  if (requested == "powershell" || requested == "pwsh") {
    for (const char* candidate :
         {"/usr/bin/pwsh", "/usr/local/bin/pwsh"}) {
      std::error_code code;
      if (std::filesystem::exists(candidate, code)) {
        return candidate;
      }
    }
  }
  const std::string shell = env_value("SHELL");
  return shell.empty() ? std::string("/bin/sh") : shell;
#endif
}

class TerminalHostAdapter final : public rpc::IPtyHost {
 public:
  TerminalHostAdapter() : host_(pty::make_terminal_host()) {}

  bool start(const rpc::PtyLaunchOptions& options,
             std::string* error) override {
    pty::TerminalLaunchOptions launch;
    launch.command = options.command.empty() ? default_shell(options.shell)
                                              : options.command;
    launch.args = options.args;
    launch.working_directory = options.working_directory;
    launch.size = pty::TerminalSize{options.size.columns, options.size.rows};
    launch.scrollback_limit = options.scrollback_limit;
    launch.enable_vt_buffer = options.enable_vt_buffer;
    return host_->start(launch, error);
  }

  bool write(std::string_view data) override { return host_->write(data); }

  bool resize(rpc::PtySize size) override {
    return host_->resize(pty::TerminalSize{size.columns, size.rows});
  }

  bool kill(int exit_code) override { return host_->kill(exit_code); }
  bool running() const override { return host_->running(); }
  int exit_code() const override { return host_->exit_code(); }

  std::optional<rpc::PtyEvent> poll(int timeout_ms) override {
    const auto event = host_->poll(timeout_ms);
    if (!event.has_value()) {
      return std::nullopt;
    }
    rpc::PtyEvent result;
    result.type = event->type == pty::TerminalEventType::Exit
                      ? rpc::PtyEventType::Exit
                      : rpc::PtyEventType::Output;
    result.data = event->data;
    result.exit_code = event->exit_code;
    return result;
  }

  void attach() override { host_->attach(); }
  void detach() override { host_->detach(); }
  bool attached() const override { return host_->attached(); }

  rpc::PtyScreen snapshot() const override {
    const pty::TerminalSnapshot snapshot = host_->snapshot();
    rpc::PtyScreen screen;
    screen.columns = snapshot.columns;
    screen.rows = snapshot.rows;
    screen.cursor_row = snapshot.cursor_row;
    screen.cursor_column = snapshot.cursor_column;
    screen.cursor_visible = snapshot.cursor_visible;
    screen.scrollback_count = snapshot.scrollback_count;
    screen.visible.reserve(snapshot.visible.size());
    for (const auto& line : snapshot.visible) {
      screen.visible.push_back(line);
    }
    screen.scrollback.reserve(snapshot.scrollback.size());
    for (const auto& line : snapshot.scrollback) {
      screen.scrollback.push_back(trim_trailing(line));
    }
    screen.styled_visible.reserve(snapshot.styled_visible.size());
    for (const auto& row : snapshot.styled_visible) {
      std::vector<rpc::PtyStyledRun> converted_row;
      converted_row.reserve(row.size());
      for (const auto& run : row) {
        rpc::PtyStyledRun converted;
        converted.text = run.text;
        converted.cursor = run.cursor;
        converted.style.fg_default = run.style.fg_default;
        converted.style.fg_r = run.style.fg_r;
        converted.style.fg_g = run.style.fg_g;
        converted.style.fg_b = run.style.fg_b;
        converted.style.bg_default = run.style.bg_default;
        converted.style.bg_r = run.style.bg_r;
        converted.style.bg_g = run.style.bg_g;
        converted.style.bg_b = run.style.bg_b;
        converted.style.bold = run.style.bold;
        converted.style.dim = run.style.dim;
        converted.style.italic = run.style.italic;
        converted.style.underline = run.style.underline;
        converted.style.blink = run.style.blink;
        converted.style.strikethrough = run.style.strikethrough;
        converted_row.push_back(std::move(converted));
      }
      screen.styled_visible.push_back(std::move(converted_row));
    }
    return screen;
  }

 private:
  std::unique_ptr<pty::ITerminalHost> host_;
};

}  // namespace

std::unique_ptr<rpc::IPtyHost> make_pty_host() {
  return std::make_unique<TerminalHostAdapter>();
}

}  // namespace kantoku::gui
