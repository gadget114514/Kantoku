#include "platform/platform.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>

namespace kantoku::platform {
namespace {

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

std::wstring lower_wide(std::wstring value) {
  std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) {
    return static_cast<wchar_t>(std::towlower(c));
  });
  return value;
}

std::wstring build_environment_block(const ChildProcessRequest& request) {
  if (!request.filter_environment && request.env_extra.empty()) {
    return {};
  }

  std::map<std::wstring, std::wstring> entries;
  wchar_t* raw = GetEnvironmentStringsW();
  if (raw != nullptr) {
    std::vector<std::wstring> allowed;
    if (request.filter_environment) {
      allowed.reserve(request.env_allowlist.size());
      for (const auto& name : request.env_allowlist) {
        allowed.push_back(lower_wide(utf8_to_wide(name)));
      }
    }
    for (wchar_t* cursor = raw; *cursor != L'\0';) {
      const std::wstring entry(cursor);
      cursor += entry.size() + 1;
      const std::size_t equals = entry.find(L'=');
      if (equals == std::wstring::npos || equals == 0) {
        continue;
      }
      const std::wstring key = entry.substr(0, equals);
      if (!request.filter_environment ||
          std::find(allowed.begin(), allowed.end(), lower_wide(key)) !=
              allowed.end()) {
        entries[lower_wide(key)] = entry;
      }
    }
    FreeEnvironmentStringsW(raw);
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

Path resolve_application(const std::string& executable) {
  const std::wstring wide = utf8_to_wide(executable);
  const bool has_separator = executable.find('\\') != std::string::npos ||
                             executable.find('/') != std::string::npos;
  const bool has_drive = executable.size() >= 2 &&
                         std::isalpha(static_cast<unsigned char>(executable[0])) &&
                         executable[1] == ':';
  if (has_separator || has_drive) {
    return Path(wide);
  }
  wchar_t buffer[MAX_PATH * 8];
  DWORD length = SearchPathW(nullptr, wide.c_str(), L".exe",
                             static_cast<DWORD>(std::size(buffer)), buffer,
                             nullptr);
  if (length == 0) {
    length = SearchPathW(nullptr, wide.c_str(), nullptr,
                         static_cast<DWORD>(std::size(buffer)), buffer, nullptr);
  }
  if (length == 0 || length >= std::size(buffer)) {
    return {};
  }
  return Path(std::wstring(buffer, length));
}

std::string last_error_message(const char* stage) {
  const DWORD code = GetLastError();
  std::string message = stage;
  message += " failed (";
  message += std::to_string(code);
  message += ")";
  LPWSTR buffer = nullptr;
  const DWORD length = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
  if (length > 0 && buffer != nullptr) {
    std::wstring detail(buffer, length);
    while (!detail.empty() && (detail.back() == L'\r' || detail.back() == L'\n')) {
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

void close_handle(HANDLE* handle) {
  if (*handle != nullptr && *handle != INVALID_HANDLE_VALUE) {
    CloseHandle(*handle);
    *handle = nullptr;
  }
}

class WindowsChildProcess final : public IChildProcess {
 public:
  ~WindowsChildProcess() override {
    close_stdin();
    if (running()) {
      terminate(1);
    }
    if (process_ != nullptr) {
      WaitForSingleObject(process_, 5000);
    }
    close_handle(&stdout_read_);
    close_handle(&stderr_read_);
    close_handle(&process_);
    close_handle(&thread_);
    close_handle(&job_);
  }

  bool start(const ChildProcessRequest& request, std::string* error) override {
    if (request.argv.empty()) {
      if (error != nullptr) {
        *error = "empty argv";
      }
      return false;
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
      if (error != nullptr) {
        *error = last_error_message("CreatePipe");
      }
      close_handle(&stdin_read);
      close_handle(&stdin_write);
      close_handle(&stdout_read);
      close_handle(&stdout_write);
      close_handle(&stderr_read);
      close_handle(&stderr_write);
      return false;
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

    const Path application = resolve_application(request.argv.front());
    std::wstring command_line = build_command_line(request.argv);
    const std::wstring working_directory =
        request.working_directory.empty() ? std::wstring()
                                          : request.working_directory.native();
    std::wstring environment = build_environment_block(request);

    DWORD creation_flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
    if (request.create_no_window) {
      creation_flags |= CREATE_NO_WINDOW;
    }

    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(
        application.empty() ? nullptr : application.native().c_str(),
        command_line.data(), nullptr, nullptr, TRUE, creation_flags,
        environment.empty() ? nullptr : environment.data(),
        working_directory.empty() ? nullptr : working_directory.c_str(),
        &startup, &process);

    close_handle(&stdin_read);
    close_handle(&stdout_write);
    close_handle(&stderr_write);

    if (!created) {
      if (error != nullptr) {
        *error = last_error_message("CreateProcessW");
      }
      close_handle(&stdin_write);
      close_handle(&stdout_read);
      close_handle(&stderr_read);
      return false;
    }

    stdin_write_ = stdin_write;
    stdout_read_ = stdout_read;
    stderr_read_ = stderr_read;
    process_ = process.hProcess;
    thread_ = process.hThread;
    pid_ = process.dwProcessId;

    job_ = CreateJobObjectW(nullptr, nullptr);
    if (job_ != nullptr) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
      limits.BasicLimitInformation.LimitFlags =
          JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation,
                                   &limits, sizeof(limits)) ||
          !AssignProcessToJobObject(job_, process_)) {
        close_handle(&job_);
      }
    }

    if (ResumeThread(thread_) == static_cast<DWORD>(-1)) {
      if (error != nullptr) {
        *error = last_error_message("ResumeThread");
      }
      terminate(1);
      return false;
    }
    return true;
  }

  bool write_stdin(std::string_view data, std::string* error) override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (stdin_write_ == nullptr) {
      if (error != nullptr) {
        *error = "stdin is closed";
      }
      return false;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(data.size() - offset, 32768));
      DWORD written = 0;
      if (!WriteFile(stdin_write_, data.data() + offset, chunk, &written,
                     nullptr)) {
        if (error != nullptr) {
          *error = last_error_message("WriteFile(stdin)");
        }
        return false;
      }
      offset += written;
    }
    return true;
  }

  void close_stdin() override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    close_handle(&stdin_write_);
  }

  int read_stdout(char* buffer, std::size_t size, std::string* error) override {
    return read_pipe(&stdout_read_, buffer, size, error);
  }

  int read_stderr(char* buffer, std::size_t size, std::string* error) override {
    return read_pipe(&stderr_read_, buffer, size, error);
  }

  bool running() const override {
    return process_ != nullptr && WaitForSingleObject(process_, 0) ==
                                      WAIT_TIMEOUT;
  }

  int wait_exit(int timeout_ms) override {
    if (process_ == nullptr) {
      return -1;
    }
    const DWORD timeout = timeout_ms < 0 ? INFINITE
                                        : static_cast<DWORD>(timeout_ms);
    if (WaitForSingleObject(process_, timeout) != WAIT_OBJECT_0) {
      return -1;
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(process_, &code)) {
      return -1;
    }
    return static_cast<int>(code);
  }

  void terminate(unsigned int exit_code) override {
    if (job_ != nullptr) {
      TerminateJobObject(job_, exit_code);
    } else if (process_ != nullptr) {
      TerminateProcess(process_, exit_code);
    }
    if (process_ != nullptr) {
      WaitForSingleObject(process_, 5000);
    }
    close_stdin();
  }

  unsigned int pid() const override { return pid_; }

 private:
  static int read_pipe(HANDLE* pipe, char* buffer, std::size_t size,
                       std::string* error) {
    if (*pipe == nullptr) {
      return 0;
    }
    DWORD read = 0;
    if (!ReadFile(*pipe, buffer, static_cast<DWORD>(size), &read, nullptr)) {
      const DWORD code = GetLastError();
      if (code == ERROR_BROKEN_PIPE || code == ERROR_HANDLE_EOF) {
        return 0;
      }
      if (error != nullptr) {
        *error = last_error_message("ReadFile");
      }
      return -1;
    }
    return static_cast<int>(read);
  }

  HANDLE stdin_write_ = nullptr;
  HANDLE stdout_read_ = nullptr;
  HANDLE stderr_read_ = nullptr;
  HANDLE process_ = nullptr;
  HANDLE thread_ = nullptr;
  HANDLE job_ = nullptr;
  unsigned int pid_ = 0;
  std::mutex write_mutex_;
};

}  // namespace

std::unique_ptr<IChildProcess> make_child_process() {
  return std::make_unique<WindowsChildProcess>();
}

}  // namespace kantoku::platform
