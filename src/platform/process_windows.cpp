#include "core/exec/process.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cwctype>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/exec/text.h"

namespace kantoku::exec {
namespace {

std::wstring utf8_to_wide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                 static_cast<int>(utf8.size()), nullptr, 0);
  if (size <= 0) {
    return {};
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      wide.data(), size);
  return wide;
}

std::string wide_to_utf8(std::wstring_view wide) {
  if (wide.empty()) {
    return {};
  }
  int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                 static_cast<int>(wide.size()), nullptr, 0,
                                 nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string utf8(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                      utf8.data(), size, nullptr, nullptr);
  return utf8;
}

std::wstring lower_wide(std::wstring value) {
  std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) {
    return static_cast<wchar_t>(std::towlower(c));
  });
  return value;
}

std::string last_error_message(const char* stage) {
  const DWORD code = GetLastError();
  LPWSTR buffer = nullptr;
  const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                      FORMAT_MESSAGE_FROM_SYSTEM |
                      FORMAT_MESSAGE_IGNORE_INSERTS;
  const DWORD length = FormatMessageW(
      flags, nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
  std::string message = stage;
  message += " failed (";
  message += std::to_string(code);
  message += ")";
  if (length > 0 && buffer != nullptr) {
    std::wstring detail(buffer, length);
    while (!detail.empty() &&
           (detail.back() == L'\r' || detail.back() == L'\n')) {
      detail.pop_back();
    }
    message += ": ";
    message += wide_to_utf8(detail);
  }
  if (buffer != nullptr) {
    LocalFree(buffer);
  }
  return message;
}

std::wstring get_env_wide(const wchar_t* name) {
  DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0) {
    return {};
  }
  std::wstring buffer(size, L'\0');
  const DWORD written = GetEnvironmentVariableW(name, buffer.data(), size);
  if (written == 0) {
    return {};
  }
  buffer.resize(written);
  return buffer;
}

std::wstring quote_argument(std::wstring_view argument) {
  if (argument.empty()) {
    return L"\"\"";
  }
  if (argument.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(argument);
  }
  std::wstring result;
  result.push_back(L'"');
  std::size_t backslashes = 0;
  for (const wchar_t c : argument) {
    if (c == L'\\') {
      ++backslashes;
    } else if (c == L'"') {
      result.append(backslashes * 2 + 1, L'\\');
      result.push_back(L'"');
      backslashes = 0;
    } else {
      result.append(backslashes, L'\\');
      backslashes = 0;
      result.push_back(c);
    }
  }
  result.append(backslashes * 2, L'\\');
  result.push_back(L'"');
  return result;
}

std::wstring build_command_line(const std::vector<std::string>& argv) {
  std::wstring line;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i != 0) {
      line.push_back(L' ');
    }
    line += quote_argument(utf8_to_wide(argv[i]));
  }
  return line;
}

std::wstring build_environment_block(const ProcessRequest& request) {
  if (!request.filter_environment && request.env_extra.empty()) {
    return {};
  }

  std::map<std::wstring, std::wstring> entries;
  if (request.filter_environment) {
    std::vector<std::wstring> allow;
    allow.reserve(request.env_allowlist.size());
    for (const auto& name : request.env_allowlist) {
      allow.push_back(lower_wide(utf8_to_wide(name)));
    }

    wchar_t* raw = GetEnvironmentStringsW();
    if (raw != nullptr) {
      for (wchar_t* cursor = raw; *cursor != L'\0';) {
        const std::wstring entry(cursor);
        cursor += entry.size() + 1;
        const std::size_t equals = entry.find(L'=');
        if (equals == std::wstring::npos || equals == 0) {
          continue;
        }
        const std::wstring key = entry.substr(0, equals);
        const std::wstring lower_key = lower_wide(key);
        if (std::find(allow.begin(), allow.end(), lower_key) != allow.end()) {
          entries[lower_key] = entry;
        }
      }
      FreeEnvironmentStringsW(raw);
    }
  } else {
    wchar_t* raw = GetEnvironmentStringsW();
    if (raw != nullptr) {
      for (wchar_t* cursor = raw; *cursor != L'\0';) {
        const std::wstring entry(cursor);
        cursor += entry.size() + 1;
        const std::size_t equals = entry.find(L'=');
        if (equals == std::wstring::npos || equals == 0) {
          continue;
        }
        entries[lower_wide(entry.substr(0, equals))] = entry;
      }
      FreeEnvironmentStringsW(raw);
    }
  }

  for (const auto& [name, value] : request.env_extra) {
    const std::wstring wide_name = utf8_to_wide(name);
    if (wide_name.empty()) {
      continue;
    }
    entries[lower_wide(wide_name)] = wide_name + L"=" + utf8_to_wide(value);
  }

  std::wstring block;
  for (const auto& [key, entry] : entries) {
    (void)key;
    block += entry;
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

std::wstring resolve_application(const std::string& executable) {
  if (executable.empty()) {
    return {};
  }
  const std::wstring wide = utf8_to_wide(executable);
  const bool has_separator =
      executable.find('\\') != std::string::npos ||
      executable.find('/') != std::string::npos;
  const bool has_drive = executable.size() >= 2 &&
                         std::isalpha(static_cast<unsigned char>(executable[0])) &&
                         executable[1] == ':';
  if (has_separator || has_drive) {
    return wide;
  }
  const Path found = find_on_path(wide);
  if (!found.empty()) {
    return found.native();
  }
  return {};
}

void close_handle(HANDLE* handle) {
  if (*handle != nullptr && *handle != INVALID_HANDLE_VALUE) {
    CloseHandle(*handle);
    *handle = nullptr;
  }
}

HANDLE create_job_object() {
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job == nullptr) {
    return nullptr;
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                               sizeof(limits))) {
    CloseHandle(job);
    return nullptr;
  }
  return job;
}

std::vector<DWORD> collect_descendants(DWORD root_pid) {
  std::unordered_map<DWORD, std::vector<DWORD>> children;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return {};
  }
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      children[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);

  std::vector<DWORD> ordered;
  std::vector<DWORD> queue{root_pid};
  while (!queue.empty()) {
    const DWORD current = queue.back();
    queue.pop_back();
    const auto found = children.find(current);
    if (found == children.end()) {
      continue;
    }
    for (const DWORD child : found->second) {
      if (child == root_pid) {
        continue;
      }
      ordered.push_back(child);
      queue.push_back(child);
    }
  }
  return ordered;
}

void terminate_process_tree(DWORD root_pid) {
  const std::vector<DWORD> descendants = collect_descendants(root_pid);
  for (auto it = descendants.rbegin(); it != descendants.rend(); ++it) {
    HANDLE process =
        OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, *it);
    if (process == nullptr) {
      continue;
    }
    TerminateProcess(process, 1);
    CloseHandle(process);
  }
}

class WindowsProcessRunner final : public IProcessRunner {
 public:
  ProcessResult run(const ProcessRequest& request) override {
    ProcessResult result;

    if (request.argv.empty()) {
      result.error = "empty argv";
      return result;
    }

    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;

    HANDLE stdin_read = nullptr;
    HANDLE stdin_write = nullptr;
    HANDLE stdout_read = nullptr;
    HANDLE stdout_write = nullptr;
    HANDLE stderr_read = nullptr;
    HANDLE stderr_write = nullptr;

    if (!CreatePipe(&stdin_read, &stdin_write, &security, 0) ||
        !CreatePipe(&stdout_read, &stdout_write, &security, 0) ||
        !CreatePipe(&stderr_read, &stderr_write, &security, 0)) {
      result.error = last_error_message("CreatePipe");
      close_handle(&stdin_read);
      close_handle(&stdin_write);
      close_handle(&stdout_read);
      close_handle(&stdout_write);
      close_handle(&stderr_read);
      close_handle(&stderr_write);
      return result;
    }

    SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    if (request.create_no_window) {
      startup.dwFlags |= STARTF_USESHOWWINDOW;
      startup.wShowWindow = SW_HIDE;
    }
    startup.hStdInput = stdin_read;
    startup.hStdOutput = stdout_write;
    startup.hStdError = stderr_write;

    const std::wstring application = resolve_application(request.argv.front());
    std::wstring command_line = build_command_line(request.argv);
    const std::wstring working_directory =
        request.working_directory.empty() ? std::wstring()
                                          : request.working_directory.native();
    const std::wstring environment = build_environment_block(request);
    std::wstring environment_copy = environment;

    DWORD creation_flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
    if (request.create_no_window) {
      creation_flags |= CREATE_NO_WINDOW;
    }

    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(
        application.empty() ? nullptr : application.c_str(),
        command_line.data(), nullptr, nullptr, TRUE, creation_flags,
        environment_copy.empty() ? nullptr : environment_copy.data(),
        working_directory.empty() ? nullptr : working_directory.c_str(),
        &startup, &process);

    if (!created) {
      result.error = last_error_message("CreateProcessW");
    }

    close_handle(&stdin_read);
    close_handle(&stdout_write);
    close_handle(&stderr_write);

    if (!created) {
      close_handle(&stdin_write);
      close_handle(&stdout_read);
      close_handle(&stderr_read);
      return result;
    }

    result.pid = process.dwProcessId;
    result.outcome = ProcessOutcome::Exited;

    HANDLE job = create_job_object();
    if (job != nullptr) {
      if (!AssignProcessToJobObject(job, process.hProcess)) {
        close_handle(&job);
      }
    }

    std::atomic<int> readers_remaining{2};
    std::atomic<bool> stdin_closed{false};

    std::thread out_reader([this, &result, stdout_read, &readers_remaining] {
      drain_pipe(stdout_read, &result.std_out, &readers_remaining);
    });
    std::thread err_reader([this, &result, stderr_read, &readers_remaining] {
      drain_pipe(stderr_read, &result.std_err, &readers_remaining);
    });
    std::thread stdin_writer([&request, stdin_write, &stdin_closed] {
      std::size_t offset = 0;
      while (offset < request.stdin_data.size()) {
        const std::size_t remaining = request.stdin_data.size() - offset;
        const DWORD chunk = static_cast<DWORD>(
            remaining > 32768 ? 32768 : remaining);
        DWORD written = 0;
        if (!WriteFile(stdin_write, request.stdin_data.data() + offset, chunk,
                       &written, nullptr)) {
          break;
        }
        offset += written;
      }
      if (request.close_stdin) {
        CloseHandle(stdin_write);
        stdin_closed.store(true);
      }
    });

    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
      result.error = last_error_message("ResumeThread");
      if (job != nullptr) {
        TerminateJobObject(job, 1);
      } else {
        TerminateProcess(process.hProcess, 1);
      }
      terminate_process_tree(process.dwProcessId);
    }

    const DWORD wait_result =
        WaitForSingleObject(process.hProcess,
                            request.timeout_ms > 0
                                ? static_cast<DWORD>(request.timeout_ms)
                                : INFINITE);
    if (wait_result == WAIT_TIMEOUT) {
      result.outcome = ProcessOutcome::TimedOut;
      terminate_process_tree(process.dwProcessId);
      if (job != nullptr) {
        TerminateJobObject(job, 1);
      } else {
        TerminateProcess(process.hProcess, 1);
      }
      WaitForSingleObject(process.hProcess, 5000);
    } else if (wait_result == WAIT_FAILED) {
      result.outcome = ProcessOutcome::TimedOut;
      result.error = last_error_message("WaitForSingleObject");
    }

    if (!drain_readers(&readers_remaining, 2000)) {
      terminate_process_tree(process.dwProcessId);
      if (job != nullptr) {
        TerminateJobObject(job, 0);
      }
    }

    out_reader.join();
    err_reader.join();
    stdin_writer.join();

    if (!stdin_closed.load()) {
      CloseHandle(stdin_write);
    }

    DWORD exit_code = 1;
    if (GetExitCodeProcess(process.hProcess, &exit_code)) {
      result.exit_code = static_cast<int>(exit_code);
    }

    if (result.outcome == ProcessOutcome::TimedOut) {
      result.exit_code = -1;
    }

    close_handle(&stdout_read);
    close_handle(&stderr_read);
    close_handle(&process.hThread);
    close_handle(&process.hProcess);
    close_handle(&job);

    result.std_out = normalize_utf8_output(result.std_out);
    result.std_err = normalize_utf8_output(result.std_err);
    return result;
  }

 private:
  static void drain_pipe(HANDLE pipe, std::string* output,
                         std::atomic<int>* remaining) {
    char buffer[8192];
    DWORD read = 0;
    while (ReadFile(pipe, buffer, static_cast<DWORD>(sizeof(buffer)), &read,
                    nullptr) &&
           read > 0) {
      output->append(buffer, read);
    }
    remaining->fetch_sub(1);
  }

  static bool drain_readers(std::atomic<int>* remaining, int timeout_ms) {
    const int iterations = timeout_ms / 10;
    for (int i = 0; i < iterations; ++i) {
      if (remaining->load() == 0) {
        return true;
      }
      Sleep(10);
    }
    return remaining->load() == 0;
  }
};

}  // namespace

std::unique_ptr<IProcessRunner> make_process_runner() {
  return std::make_unique<WindowsProcessRunner>();
}

std::vector<std::string> default_env_allowlist() {
  return {
      "ALLUSERSPROFILE",
      "APPDATA",
      "COMSPEC",
      "HOME",
      "HOMEDRIVE",
      "HOMEPATH",
      "LANG",
      "LC_ALL",
      "LOCALAPPDATA",
      "NUMBER_OF_PROCESSORS",
      "OS",
      "PATH",
      "PATHEXT",
      "PROCESSOR_ARCHITECTURE",
      "PROGRAMDATA",
      "PROGRAMFILES",
      "PROGRAMFILES(X86)",
      "PROGRAMW6432",
      "SYSTEMDRIVE",
      "SYSTEMROOT",
      "TEMP",
      "TERM",
      "TMP",
      "USERDOMAIN",
      "USERNAME",
      "USERPROFILE",
      "WINDIR",
  };
}

Path find_on_path(const std::wstring& name) {
  if (name.empty()) {
    return {};
  }
  std::vector<wchar_t> buffer(MAX_PATH * 8);
  DWORD length = SearchPathW(nullptr, name.c_str(), L".exe",
                             static_cast<DWORD>(buffer.size()), buffer.data(),
                             nullptr);
  if (length == 0) {
    length = SearchPathW(nullptr, name.c_str(), nullptr,
                         static_cast<DWORD>(buffer.size()), buffer.data(),
                         nullptr);
  }
  if (length == 0 || length >= buffer.size()) {
    return {};
  }
  return Path(std::wstring(buffer.data(), length));
}

Path find_pwsh() { return find_on_path(L"pwsh.exe"); }

Path find_powershell() { return find_on_path(L"powershell.exe"); }

Path find_default_shell() {
  Path shell = find_pwsh();
  if (!shell.empty()) {
    return shell;
  }
  shell = find_powershell();
  if (!shell.empty()) {
    return shell;
  }
  const std::wstring comspec = get_env_wide(L"ComSpec");
  if (!comspec.empty()) {
    return Path(comspec);
  }
  return find_on_path(L"cmd.exe");
}

std::vector<std::string> make_shell_argv(std::string_view script,
                                         const Path& shell) {
  Path shell_path = shell.empty() ? find_default_shell() : shell;
  std::string name = shell_path.filename().string();
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });

  std::vector<std::string> argv;
  argv.push_back(shell_path.empty() ? std::string("cmd.exe")
                                    : wide_to_utf8(shell_path.native()));
  if (name.find("pwsh") != std::string::npos ||
      name.find("powershell") != std::string::npos) {
    const std::string utf8_setup =
        "try { [Console]::InputEncoding=[System.Text.Encoding]::UTF8 } "
        "catch {}; "
        "try { [Console]::OutputEncoding=[System.Text.Encoding]::UTF8 } "
        "catch {}; "
        "$OutputEncoding=[System.Text.Encoding]::UTF8; ";
    argv.push_back("-NoLogo");
    argv.push_back("-NoProfile");
    argv.push_back("-NonInteractive");
    argv.push_back("-ExecutionPolicy");
    argv.push_back("Bypass");
    argv.push_back("-Command");
    argv.push_back(utf8_setup + std::string(script));
  } else {
    argv.push_back("/d");
    argv.push_back("/s");
    argv.push_back("/c");
    argv.push_back(std::string(script));
  }
  return argv;
}

ProcessRequest make_shell_request(std::string_view script,
                                  const Path& working_directory,
                                  const Path& shell, int timeout_ms) {
  ProcessRequest request;
  request.argv = make_shell_argv(script, shell);
  request.use_shell = true;
  request.working_directory = working_directory;
  request.timeout_ms = timeout_ms;
  return request;
}

}  // namespace kantoku::exec
