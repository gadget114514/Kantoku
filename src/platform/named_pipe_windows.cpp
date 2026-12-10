#include "platform/platform.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>

namespace kantoku::platform {
namespace {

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

std::string normalize_pipe_name(std::string_view name) {
  std::string text(name);
  const std::string prefix = "\\\\.\\pipe\\";
  if (text.rfind(prefix, 0) == 0) {
    return text;
  }
  if (text.rfind("//./pipe/", 0) == 0) {
    return prefix + text.substr(9);
  }
  if (text.rfind("\\\\.\\", 0) == 0 || text.rfind("//./", 0) == 0) {
    return prefix + text.substr(4);
  }
  return prefix + text;
}

class NamedPipeStream final : public IByteStream {
 public:
  explicit NamedPipeStream(HANDLE handle) : handle_(handle) {}

  ~NamedPipeStream() override { close(); }

  bool write(std::string_view data, std::string* error) override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (handle_ == INVALID_HANDLE_VALUE) {
      if (error != nullptr) {
        *error = "named pipe is closed";
      }
      return false;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(data.size() - offset, 32768));
      DWORD written = 0;
      if (!WriteFile(handle_, data.data() + offset, chunk, &written, nullptr)) {
        if (error != nullptr) {
          *error = last_error_message("WriteFile(named pipe)");
        }
        return false;
      }
      offset += written;
    }
    return true;
  }

  int read(char* buffer, std::size_t size, std::string* error) override {
    // Do not leave a blocking ReadFile pending: on a synchronous duplex pipe
    // that can stall WriteFile from another thread. Poll for available data
    // with PeekNamedPipe and only then issue the read.
    while (true) {
      HANDLE handle = INVALID_HANDLE_VALUE;
      {
        std::lock_guard<std::mutex> lock(write_mutex_);
        handle = handle_;
      }
      if (handle == INVALID_HANDLE_VALUE) {
        return 0;
      }
      DWORD available = 0;
      if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr)) {
        const DWORD code = GetLastError();
        if (code == ERROR_BROKEN_PIPE || code == ERROR_HANDLE_EOF ||
            code == ERROR_PIPE_NOT_CONNECTED || code == ERROR_INVALID_HANDLE) {
          return 0;
        }
        if (error != nullptr) {
          *error = last_error_message("PeekNamedPipe");
        }
        return -1;
      }
      if (available == 0) {
        Sleep(2);
        continue;
      }
      DWORD read = 0;
      if (!ReadFile(handle, buffer, static_cast<DWORD>(size), &read, nullptr)) {
        const DWORD code = GetLastError();
        if (code == ERROR_BROKEN_PIPE || code == ERROR_HANDLE_EOF ||
            code == ERROR_PIPE_NOT_CONNECTED ||
            code == ERROR_OPERATION_ABORTED ||
            code == ERROR_INVALID_HANDLE) {
          return 0;
        }
        if (error != nullptr) {
          *error = last_error_message("ReadFile(named pipe)");
        }
        return -1;
      }
      return static_cast<int>(read);
    }
  }

  void close() override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
    }
  }

  bool connected() const override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return handle_ != INVALID_HANDLE_VALUE;
  }

 private:
  HANDLE handle_ = INVALID_HANDLE_VALUE;
  mutable std::mutex write_mutex_;
};

}  // namespace

std::unique_ptr<IByteStream> connect_named_pipe(std::string_view pipe_name,
                                               int timeout_ms,
                                               std::string* error) {
  const std::string normalized = normalize_pipe_name(pipe_name);
  const std::wstring wide = utf8_to_wide(normalized);
  if (wide.empty()) {
    if (error != nullptr) {
      *error = "empty named pipe name";
    }
    return nullptr;
  }

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms <= 0
                                                     ? 5000
                                                     : timeout_ms);

  while (true) {
    HANDLE handle = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      DWORD mode = PIPE_READMODE_BYTE | PIPE_WAIT;
      SetNamedPipeHandleState(handle, &mode, nullptr, nullptr);
      return std::make_unique<NamedPipeStream>(handle);
    }

    const DWORD code = GetLastError();
    if (code != ERROR_PIPE_BUSY) {
      if (error != nullptr) {
        *error = last_error_message("CreateFileW(named pipe)");
      }
      return nullptr;
    }

    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) {
      if (error != nullptr) {
        *error = "timed out waiting for named pipe: " + normalized;
      }
      return nullptr;
    }

    if (!WaitNamedPipeW(wide.c_str(), static_cast<DWORD>(remaining.count()))) {
      if (GetLastError() == ERROR_SEM_TIMEOUT) {
        if (error != nullptr) {
          *error = "timed out waiting for named pipe: " + normalized;
        }
        return nullptr;
      }
      // The pipe may have become available between CreateFile and
      // WaitNamedPipe; retry the loop.
    }
  }
}

}  // namespace kantoku::platform
