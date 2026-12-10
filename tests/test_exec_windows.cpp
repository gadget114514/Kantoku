#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <nlohmann/json.hpp>

#include "core/exec/json_transfer.h"
#include "core/exec/process.h"
#include "core/exec/sandbox.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

using namespace kantoku::exec;

Path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return kantoku::platform::path_from_utf8(KANTOKU_TEST_TEMP_DIR);
#else
  return std::filesystem::current_path() / "test-tmp";
#endif
}

bool powershell_available() {
  return !find_pwsh().empty() || !find_powershell().empty();
}

void test_basic_execution() {
  const Path root = test_root();
  CHECK(kantoku::platform::ensure_directory(root));

  const auto runner = make_process_runner();
  CHECK(runner != nullptr);

  if (!powershell_available()) {
    return;
  }

  ProcessRequest echo = make_shell_request(
      "Write-Output 'kantoku-pipe-ok'", root, {}, 20000);
  echo.create_no_window = true;
  const ProcessResult echo_result = runner->run(echo);
  CHECK(echo_result.spawned());
  CHECK(!echo_result.timed_out());
  CHECK_EQ(echo_result.exit_code, 0);
  CHECK(echo_result.std_out.find("kantoku-pipe-ok") != std::string::npos);

  const Path cmd = find_on_path(L"cmd.exe");
  if (!cmd.empty()) {
    ProcessRequest exit_request;
    exit_request.argv = {kantoku::platform::path_to_utf8(cmd), "/d", "/c",
                         "exit 3"};
    exit_request.create_no_window = true;
    const ProcessResult exit_result = runner->run(exit_request);
    CHECK(exit_result.spawned());
    CHECK_EQ(exit_result.exit_code, 3);
  }
}

void test_stdin_and_utf8() {
  if (find_pwsh().empty()) {
    return;
  }
  const Path root = test_root();
  CHECK(kantoku::platform::ensure_directory(root));

  const auto runner = make_process_runner();
  ProcessRequest request = make_shell_request(
      "$raw=[Console]::In.ReadToEnd(); Write-Output $raw", root,
      find_pwsh(), 20000);
  request.stdin_data = "stdin-payload-日本語\nsecond-line\n";
  const ProcessResult result = runner->run(request);
  CHECK(result.spawned());
  CHECK_EQ(result.exit_code, 0);
  CHECK(result.std_out.find("stdin-payload-日本語") != std::string::npos);
  CHECK(result.std_out.find("second-line") != std::string::npos);
  CHECK(result.std_out.find('\r') == std::string::npos);
}

void test_json_stdin() {
  const Path pwsh = find_pwsh();
  if (pwsh.empty()) {
    return;
  }
  const Path root = test_root();
  CHECK(kantoku::platform::ensure_directory(root));

  const auto runner = make_process_runner();
  const nlohmann::json payload = {{"id", "stdin-json-ok"}, {"n", 7}};
  ProcessRequest request =
      make_json_stdin_request(
          "$raw=[Console]::In.ReadToEnd(); "
          "$o=$raw | ConvertFrom-Json; "
          "Write-Output ($o.id + ':' + $o.n)",
          payload, root, pwsh, 20000);
  const ProcessResult result = runner->run(request);
  CHECK(result.spawned());
  CHECK_EQ(result.exit_code, 0);
  CHECK(result.std_out.find("stdin-json-ok:7") != std::string::npos);
}

void test_environment_filter() {
  if (!powershell_available()) {
    return;
  }
  const Path root = test_root();
  CHECK(kantoku::platform::ensure_directory(root));

  _putenv_s("KANTOKU_EXEC_SECRET_TEST", "top-secret-value-123");
  _putenv_s("KANTOKU_EXEC_ALLOWED_TEST", "allowed-value-456");

  const auto runner = make_process_runner();
  ProcessRequest request = make_shell_request(
      "Write-Output ($env:KANTOKU_EXEC_SECRET_TEST + '|' + "
      "$env:KANTOKU_EXEC_ALLOWED_TEST + '|' + $env:KANTOKU_EXTRA_TEST)",
      root, {}, 20000);

  const SandboxProfile profile = SandboxProfile::host_guarded(root);
  request = apply_sandbox(profile, request);
  request.env_extra.emplace_back("KANTOKU_EXTRA_TEST", "extra-value-789");

  const ProcessResult result = runner->run(request);
  CHECK(result.spawned());
  CHECK_EQ(result.exit_code, 0);
  CHECK(result.std_out.find("top-secret-value-123") == std::string::npos);
  CHECK(result.std_out.find("allowed-value-456") == std::string::npos);
  CHECK(result.std_out.find("extra-value-789") != std::string::npos);

  _putenv_s("KANTOKU_EXEC_SECRET_TEST", "");
  _putenv_s("KANTOKU_EXEC_ALLOWED_TEST", "");
}

void test_workspace_fixed() {
  if (!powershell_available()) {
    return;
  }
  const Path root = test_root() / "workspace-fixed";
  CHECK(kantoku::platform::ensure_directory(root));

  const auto runner = make_process_runner();
  ProcessRequest request =
      make_shell_request("Write-Output (Get-Location).Path", root, {}, 20000);
  const SandboxProfile profile = SandboxProfile::host_guarded(root);
  request = apply_sandbox(profile, request);

  const ProcessResult result = runner->run(request);
  CHECK(result.spawned());
  CHECK_EQ(result.exit_code, 0);
  CHECK(result.std_out.find("workspace-fixed") != std::string::npos);
}

void test_timeout_termination() {
  if (!powershell_available()) {
    return;
  }
  const Path root = test_root();
  CHECK(kantoku::platform::ensure_directory(root));

  const auto runner = make_process_runner();
  ProcessRequest request =
      make_shell_request("Start-Sleep -Seconds 30; Write-Output never", root,
                         {}, 600);
  const auto start = std::chrono::steady_clock::now();
  const ProcessResult result = runner->run(request);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);

  CHECK(result.timed_out());
  CHECK(elapsed.count() < 15000);
  CHECK(result.std_out.find("never") == std::string::npos);
}

void test_tree_kill() {
  const Path cmd = find_on_path(L"cmd.exe");
  if (cmd.empty() || !powershell_available()) {
    return;
  }

  const Path root = test_root() / "tree-kill";
  CHECK(kantoku::platform::ensure_directory(root));
  const Path pid_file = root / "child.pid";
  std::error_code ec;
  std::filesystem::remove(pid_file, ec);

  std::string script =
      "$child = Start-Process -FilePath '" +
      kantoku::platform::path_to_utf8(cmd) +
      "' -ArgumentList '/d /c ping -n 60 127.0.0.1 > nul' -PassThru "
      "-WindowStyle Hidden; "
      "Set-Content -Path '" +
      kantoku::platform::path_to_utf8(pid_file) +
      "' -Value $child.Id; "
      "Start-Sleep -Seconds 60";

  const auto runner = make_process_runner();
  ProcessRequest request =
      make_shell_request(script, root, {}, 2500);
  const ProcessResult result = runner->run(request);
  CHECK(result.timed_out());

  if (!kantoku::platform::path_exists(pid_file)) {
    return;
  }

  std::ifstream stream(pid_file);
  unsigned long pid = 0;
  stream >> pid;
  CHECK(pid != 0);
  if (pid == 0) {
    return;
  }

  HANDLE process =
      OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                  static_cast<DWORD>(pid));
  if (process == nullptr) {
    CHECK(GetLastError() == ERROR_INVALID_PARAMETER);
    return;
  }

  const DWORD wait = WaitForSingleObject(process, 5000);
  CHECK_EQ(wait, WAIT_OBJECT_0);
  CloseHandle(process);
}

void test_shell_metadata() {
  const Path shell = find_default_shell();
  CHECK(!shell.empty());
  const Path pwsh = find_pwsh();
  if (!pwsh.empty()) {
    CHECK_EQ(shell.filename(), pwsh.filename());
  }

  const std::vector<std::string> argv = make_shell_argv("Write-Output hi");
  CHECK(!argv.empty());
  CHECK(argv.size() >= 2);
}

void run_exec_windows_tests() {
  test_basic_execution();
  test_stdin_and_utf8();
  test_json_stdin();
  test_environment_filter();
  test_workspace_fixed();
  test_timeout_termination();
  test_tree_kill();
  test_shell_metadata();
}

struct ExecWindowsTestRegistrar {
  ExecWindowsTestRegistrar() { run_exec_windows_tests(); }
};

ExecWindowsTestRegistrar g_exec_windows_test_registrar;

}  // namespace
