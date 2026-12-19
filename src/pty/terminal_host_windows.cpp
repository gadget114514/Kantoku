#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pty/terminal_host.h"

namespace kantoku::pty {
namespace {

std::string win_error(const char* stage);

using ConPtyCreateFn = HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD, HPCON*);
using ConPtyResizeFn = HRESULT(WINAPI*)(HPCON, COORD);
using ConPtyCloseFn = VOID(WINAPI*)(HPCON);

// Resolves the ConPTY entry points. By default the in-box kernel32
// implementation is used; setting KANTOKU_CONPTY_DLL to a conpty.dll (for
// example from Windows Terminal or a bundled OpenConsole) opts into that
// implementation, which is useful when the in-box ConPTY on a given Windows
// build does not deliver output.
class ConPtyApi {
 public:
  ConPtyApi() = default;
  ~ConPtyApi() {
    if (module_ != nullptr) {
      FreeLibrary(module_);
    }
  }

  ConPtyApi(const ConPtyApi&) = delete;
  ConPtyApi& operator=(const ConPtyApi&) = delete;

  bool load(std::string* error) {
    if (create_ != nullptr && resize_ != nullptr && close_ != nullptr) {
      return true;
    }

#ifndef NDEBUG
    wchar_t configured[MAX_PATH];
    const DWORD length =
        GetEnvironmentVariableW(L"KANTOKU_CONPTY_DLL", configured, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
      module_ = LoadLibraryExW(configured, nullptr,
                               LOAD_WITH_ALTERED_SEARCH_PATH);
      if (module_ == nullptr) {
        *error = win_error("LoadLibrary(conpty.dll)");
        return false;
      }
      create_ = reinterpret_cast<ConPtyCreateFn>(
          GetProcAddress(module_, "ConptyCreatePseudoConsole"));
      resize_ = reinterpret_cast<ConPtyResizeFn>(
          GetProcAddress(module_, "ConptyResizePseudoConsole"));
      close_ = reinterpret_cast<ConPtyCloseFn>(
          GetProcAddress(module_, "ConptyClosePseudoConsole"));
      if (create_ == nullptr || resize_ == nullptr || close_ == nullptr) {
        FreeLibrary(module_);
        module_ = nullptr;
        *error = "KANTOKU_CONPTY_DLL is missing Conpty* exports";
        return false;
      }
      return true;
    }
#endif

    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (kernel == nullptr) {
      *error = "GetModuleHandle(kernel32) failed";
      return false;
    }
    create_ = reinterpret_cast<ConPtyCreateFn>(
        GetProcAddress(kernel, "CreatePseudoConsole"));
    resize_ = reinterpret_cast<ConPtyResizeFn>(
        GetProcAddress(kernel, "ResizePseudoConsole"));
    close_ = reinterpret_cast<ConPtyCloseFn>(
        GetProcAddress(kernel, "ClosePseudoConsole"));
    if (create_ == nullptr || resize_ == nullptr || close_ == nullptr) {
      *error = "ConPTY is not available on this system";
      return false;
    }
    return true;
  }

  HRESULT create(COORD size, HANDLE input, HANDLE output, DWORD flags,
                 HPCON* handle) const {
    return create_(size, input, output, flags, handle);
  }
  HRESULT resize(HPCON handle, COORD size) const {
    return resize_(handle, size);
  }
  void close(HPCON handle) const {
    if (handle != nullptr) {
      close_(handle);
    }
  }

 private:
  HMODULE module_ = nullptr;
  ConPtyCreateFn create_ = nullptr;
  ConPtyResizeFn resize_ = nullptr;
  ConPtyCloseFn close_ = nullptr;
};

std::wstring utf8_to_wide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int length = MultiByteToWideChar(
      CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring wide(static_cast<std::size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      wide.data(), length);
  return wide;
}

std::string win_error(const char* stage) {
  std::string message = stage;
  message += " failed (error ";
  message += std::to_string(GetLastError());
  message += ")";
  return message;
}

std::string hresult_error(const char* stage, HRESULT result) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "0x%08lX",
                static_cast<unsigned long>(result));
  std::string message = stage;
  message += " failed (hr=";
  message += buffer;
  message += ")";
  return message;
}

// Creates a byte-mode named pipe pair. When server_reads is true the server
// handle is used for OVERLAPPED reads (ConPTY output); otherwise it is used
// for OVERLAPPED writes (ConPTY input).
bool create_pipe_pair(bool server_reads, HANDLE* server, HANDLE* client,
                      std::string* error) {
  static std::atomic<unsigned long long> sequence{0};
  LARGE_INTEGER qpc{};
  QueryPerformanceCounter(&qpc);
  const unsigned long long token =
      (static_cast<unsigned long long>(GetTickCount64()) << 32) ^
      static_cast<unsigned long long>(qpc.QuadPart) ^
      (static_cast<unsigned long long>(GetCurrentThreadId()) << 16);
  wchar_t name[192];
  std::swprintf(name, 192, L"\\\\.\\pipe\\kantoku-pty-%lu-%llu-%llx-%s",
                static_cast<unsigned long>(GetCurrentProcessId()),
                sequence.fetch_add(1), token, server_reads ? L"out" : L"in");

  const DWORD server_access =
      server_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND;
  HANDLE server_handle = CreateNamedPipeW(
      name, server_access | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
          PIPE_REJECT_REMOTE_CLIENTS,
      1, 64 * 1024, 64 * 1024, 0, nullptr);
  if (server_handle == INVALID_HANDLE_VALUE) {
    *error = win_error("CreateNamedPipeW");
    return false;
  }

  HANDLE connect_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (connect_event == nullptr) {
    *error = win_error("CreateEventW(pipe)");
    CloseHandle(server_handle);
    return false;
  }

  OVERLAPPED overlapped{};
  overlapped.hEvent = connect_event;
  BOOL connect_result = ConnectNamedPipe(server_handle, &overlapped);
  DWORD connect_error = connect_result ? ERROR_SUCCESS : GetLastError();
  const bool connect_pending =
      !connect_result && connect_error == ERROR_IO_PENDING;

  const DWORD client_access = server_reads ? GENERIC_WRITE : GENERIC_READ;
  HANDLE client_handle =
      CreateFileW(name, client_access, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (client_handle == INVALID_HANDLE_VALUE) {
    *error = win_error("CreateFileW(pipe)");
    if (connect_pending) {
      CancelIo(server_handle);
    }
    CloseHandle(connect_event);
    CloseHandle(server_handle);
    return false;
  }

  bool connected = connect_result || connect_error == ERROR_PIPE_CONNECTED;
  if (connect_pending) {
    if (WaitForSingleObject(connect_event, 5000) == WAIT_OBJECT_0) {
      DWORD transferred = 0;
      connected =
          GetOverlappedResult(server_handle, &overlapped, &transferred, FALSE) !=
          0;
      if (!connected) {
        const DWORD code = GetLastError();
        connected = code == ERROR_PIPE_CONNECTED || code == ERROR_SUCCESS;
      }
    }
  }

  CloseHandle(connect_event);
  if (!connected) {
    *error = "ConnectNamedPipe failed";
    CloseHandle(client_handle);
    CloseHandle(server_handle);
    return false;
  }

  *server = server_handle;
  *client = client_handle;
  return true;
}

class ConPtyHost final : public ITerminalHost {
 public:
  ConPtyHost() = default;
  ~ConPtyHost() override { shutdown(); }

  ConPtyHost(const ConPtyHost&) = delete;
  ConPtyHost& operator=(const ConPtyHost&) = delete;

  bool start(const TerminalLaunchOptions& options,
             std::string* error) override {
    std::string local_error;
    std::string* err = error != nullptr ? error : &local_error;

    if (running_.load()) {
      *err = "terminal already running";
      return false;
    }
    if (io_thread_.joinable()) {
      io_thread_.join();
    }
    close_handles();

    const int columns = std::max(1, options.size.columns);
    const int rows = std::max(1, options.size.rows);
    {
      std::lock_guard<std::mutex> lock(buffer_mutex_);
      vt_.resize(columns, rows);
      vt_.set_scrollback_limit(options.scrollback_limit);
      // The browser-side xterm.js emulator owns terminal replies (DA/DSR/CPR)
      // so the backend must not answer the same queries a second time.
    }

    if (!conpty_.load(err)) {
      return false;
    }

    HANDLE input_server = nullptr;
    HANDLE input_client = nullptr;
    if (!create_pipe_pair(false, &input_server, &input_client, err)) {
      return false;
    }
    HANDLE output_server = nullptr;
    HANDLE output_client = nullptr;
    if (!create_pipe_pair(true, &output_server, &output_client, err)) {
      CloseHandle(input_server);
      CloseHandle(input_client);
      return false;
    }

    auto close_console_pipes = [&]() {
      if (input_client != nullptr) {
        CloseHandle(input_client);
        input_client = nullptr;
      }
      if (output_client != nullptr) {
        CloseHandle(output_client);
        output_client = nullptr;
      }
    };

    HPCON pseudo_console = nullptr;
    const COORD dimensions{static_cast<SHORT>(columns),
                           static_cast<SHORT>(rows)};
    const HRESULT create_hr =
        conpty_.create(dimensions, input_client, output_client, 0,
                       &pseudo_console);
    if (FAILED(create_hr)) {
      *err = hresult_error("CreatePseudoConsole", create_hr);
      close_console_pipes();
      CloseHandle(input_server);
      CloseHandle(output_server);
      return false;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    // Route the child's standard handles to the pseudoconsole instead of
    // inheriting this process's redirected stdio. Without this, cmd writes to
    // the host's stdout and ConPTY never receives any output.
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<unsigned char> attribute_storage(attribute_size);
    startup.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0,
                                           &attribute_size)) {
      *err = win_error("InitializeProcThreadAttributeList");
      close_console_pipes();
      conpty_.close(pseudo_console);
      CloseHandle(input_server);
      CloseHandle(output_server);
      return false;
    }
    HPCON attribute_value = pseudo_console;
    // PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE takes the HPCON value itself as
    // lpValue (not a pointer to the HPCON), matching the Windows sample.
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                   PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   attribute_value, sizeof(attribute_value),
                                   nullptr, nullptr)) {
      *err = win_error("UpdateProcThreadAttribute");
      DeleteProcThreadAttributeList(startup.lpAttributeList);
      close_console_pipes();
      conpty_.close(pseudo_console);
      CloseHandle(input_server);
      CloseHandle(output_server);
      return false;
    }

    std::string command_text =
        options.command.empty() ? std::string("cmd.exe") : options.command;
    for (const auto& arg : options.args) {
      if (!command_text.empty()) {
        command_text += ' ';
      }
      const bool quote = arg.find_first_of(" \t\"") != std::string::npos;
      if (!quote) {
        command_text += arg;
        continue;
      }
      command_text += '"';
      for (const char ch : arg) {
        if (ch == '"') {
          command_text += '\\';
        }
        command_text += ch;
      }
      command_text += '"';
    }
    std::wstring command = utf8_to_wide(command_text);
    std::vector<wchar_t> command_buffer(command.begin(), command.end());
    command_buffer.push_back(L'\0');
    std::wstring working_directory =
        utf8_to_wide(options.working_directory);

    PROCESS_INFORMATION process_info{};
    const BOOL created = CreateProcessW(
        nullptr, command_buffer.data(), nullptr, nullptr, FALSE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, nullptr,
        working_directory.empty() ? nullptr : working_directory.c_str(),
        &startup.StartupInfo, &process_info);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    close_console_pipes();

    if (!created) {
      *err = win_error("CreateProcessW");
      conpty_.close(pseudo_console);
      CloseHandle(input_server);
      CloseHandle(output_server);
      return false;
    }
    CloseHandle(process_info.hThread);

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
      limit.BasicLimitInformation.LimitFlags =
          JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit,
                              sizeof(limit));
      AssignProcessToJobObject(job, process_info.hProcess);
    }

    read_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    write_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    write_request_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (read_event_ == nullptr || write_event_ == nullptr ||
        write_request_event_ == nullptr || stop_event_ == nullptr) {
      *err = win_error("CreateEventW");
      if (job != nullptr) {
        TerminateJobObject(job, 1);
      } else {
        TerminateProcess(process_info.hProcess, 1);
      }
      WaitForSingleObject(process_info.hProcess, 2000);
      if (read_event_ != nullptr) CloseHandle(read_event_);
      if (write_event_ != nullptr) CloseHandle(write_event_);
      if (write_request_event_ != nullptr) CloseHandle(write_request_event_);
      if (stop_event_ != nullptr) CloseHandle(stop_event_);
      read_event_ = write_event_ = write_request_event_ = stop_event_ = nullptr;
      conpty_.close(pseudo_console);
      CloseHandle(input_server);
      CloseHandle(output_server);
      if (job != nullptr) CloseHandle(job);
      CloseHandle(process_info.hProcess);
      return false;
    }

    pseudo_console_ = pseudo_console;
    process_ = process_info.hProcess;
    job_ = job;
    input_pipe_ = input_server;
    output_pipe_ = output_server;
    enable_vt_buffer_ = options.enable_vt_buffer;
    exit_code_.store(-1);
    running_.store(true);
    io_thread_ = std::thread(&ConPtyHost::io_loop, this);
    return true;
  }

  bool write(std::string_view data) override {
    if (!running_.load() || data.empty() || input_pipe_ == nullptr) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(write_mutex_);
      if (pending_write_bytes_ + data.size() > kMaxPendingWriteBytes) {
        return false;
      }
      pending_write_bytes_ += data.size();
      pending_writes_.emplace_back(data);
    }
    SetEvent(write_request_event_);
    return true;
  }

  bool resize(TerminalSize size) override {
    if (!running_.load() || pseudo_console_ == nullptr) {
      return false;
    }
    const int columns = std::max(1, size.columns);
    const int rows = std::max(1, size.rows);
    {
      std::lock_guard<std::mutex> lock(buffer_mutex_);
      vt_.resize(columns, rows);
    }
    const COORD dimensions{static_cast<SHORT>(columns),
                           static_cast<SHORT>(rows)};
    return SUCCEEDED(conpty_.resize(pseudo_console_, dimensions));
  }

  bool kill(int exit_code) override {
    if (!running_.load()) {
      return false;
    }
    if (job_ != nullptr) {
      return TerminateJobObject(job_, static_cast<UINT>(exit_code)) != 0;
    }
    if (process_ != nullptr) {
      return TerminateProcess(process_, static_cast<UINT>(exit_code)) != 0;
    }
    return false;
  }

  bool running() const override { return running_.load(); }

  int exit_code() const override { return exit_code_.load(); }

  std::optional<TerminalEvent> poll(int timeout_ms) override {
    std::unique_lock<std::mutex> lock(event_mutex_);
    if (events_.empty()) {
      if (timeout_ms < 0) {
        event_cv_.wait(lock, [this] { return !events_.empty(); });
      } else {
        event_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                           [this] { return !events_.empty(); });
      }
    }
    if (events_.empty()) {
      return std::nullopt;
    }
    TerminalEvent event = std::move(events_.front());
    events_.pop_front();
    return event;
  }

  void detach() override { attached_.store(false); }
  void attach() override { attached_.store(true); }
  bool attached() const override { return attached_.load(); }

  TerminalSnapshot snapshot() const override {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    return vt_.snapshot();
  }

  void set_scrollback_limit(std::size_t limit) override {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    vt_.set_scrollback_limit(limit);
  }

  std::size_t active_process_count() const override {
    if (job_ == nullptr) {
      return 0;
    }
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    if (!QueryInformationJobObject(job_, JobObjectBasicAccountingInformation,
                                   &info, sizeof(info), nullptr)) {
      return 0;
    }
    return static_cast<std::size_t>(info.ActiveProcesses);
  }

 private:
  static constexpr std::size_t kMaxEventQueue = 4096;
  static constexpr std::size_t kMaxPendingWriteBytes = 4u * 1024u * 1024u;

  void publish_output(DWORD size) {
    std::string chunk(read_buffer_, read_buffer_ + size);
    if (enable_vt_buffer_) {
      std::lock_guard<std::mutex> lock(buffer_mutex_);
      vt_.feed(chunk);
    }
    {
      std::lock_guard<std::mutex> lock(event_mutex_);
      if (events_.size() >= kMaxEventQueue) {
        events_.pop_front();
      }
      events_.push_back(
          TerminalEvent{TerminalEventType::Output, std::move(chunk), -1});
    }
    event_cv_.notify_all();
  }

  void complete_write(DWORD written) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (pending_write_bytes_ >= written) {
      pending_write_bytes_ -= written;
    } else {
      pending_write_bytes_ = 0;
    }
    write_offset_ += written;
    if (write_offset_ >= current_write_.size()) {
      current_write_.clear();
      write_offset_ = 0;
    }
  }

  void discard_writes() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    current_write_.clear();
    write_offset_ = 0;
    pending_writes_.clear();
  }

  void io_loop() {
    bool read_pending = false;
    bool read_closed = false;
    bool write_pending = false;
    bool process_signaled = false;
    bool exit_reported = false;
    int reported_code = -1;

    auto finalize = [&](int code) {
      if (exit_reported) {
        return;
      }
      exit_reported = true;
      reported_code = code;
      exit_code_.store(code);
      running_.store(false);
      {
        std::lock_guard<std::mutex> lock(event_mutex_);
        events_.push_back(
            TerminalEvent{TerminalEventType::Exit, std::string(), code});
      }
      event_cv_.notify_all();
    };

    while (true) {
      if (!read_pending && !read_closed) {
        ResetEvent(read_event_);
        ZeroMemory(&read_overlapped_, sizeof(read_overlapped_));
        read_overlapped_.hEvent = read_event_;
        DWORD received = 0;
        if (ReadFile(output_pipe_, read_buffer_,
                     static_cast<DWORD>(sizeof(read_buffer_)), &received,
                     &read_overlapped_)) {
          if (received > 0) {
            publish_output(received);
          }
        } else {
          const DWORD code = GetLastError();
          if (code == ERROR_IO_PENDING) {
            read_pending = true;
          } else {
            read_closed = true;
          }
        }
      }

      if (!write_pending) {
        bool have_data = false;
        {
          std::lock_guard<std::mutex> lock(write_mutex_);
          if (write_offset_ >= current_write_.size()) {
            current_write_.clear();
            write_offset_ = 0;
            if (!pending_writes_.empty()) {
              current_write_ = std::move(pending_writes_.front());
              pending_writes_.pop_front();
            }
          }
          have_data = write_offset_ < current_write_.size();
        }
        if (have_data) {
          ResetEvent(write_event_);
          ZeroMemory(&write_overlapped_, sizeof(write_overlapped_));
          write_overlapped_.hEvent = write_event_;
          const DWORD remaining =
              static_cast<DWORD>(current_write_.size() - write_offset_);
          DWORD written = 0;
          if (WriteFile(input_pipe_, current_write_.data() + write_offset_,
                        remaining, &written, &write_overlapped_)) {
            complete_write(written);
          } else {
            const DWORD code = GetLastError();
            if (code == ERROR_IO_PENDING) {
              write_pending = true;
            } else {
              discard_writes();
            }
          }
        }
      }

      if (process_signaled && read_closed) {
        finalize(reported_code >= 0 ? reported_code : 0);
        break;
      }

      HANDLE handles[5];
      int index_read = -1;
      int index_write = -1;
      int index_request = -1;
      int index_stop = -1;
      int index_process = -1;
      int count = 0;
      if (read_pending) {
        index_read = count;
        handles[count++] = read_event_;
      }
      if (write_pending) {
        index_write = count;
        handles[count++] = write_event_;
      }
      index_request = count;
      handles[count++] = write_request_event_;
      index_stop = count;
      handles[count++] = stop_event_;
      if (!process_signaled && process_ != nullptr) {
        index_process = count;
        handles[count++] = process_;
      }

      const DWORD wait = WaitForMultipleObjects(static_cast<DWORD>(count),
                                                handles, FALSE, INFINITE);
      if (wait == WAIT_FAILED) {
        finalize(-1);
        break;
      }
      if (wait < WAIT_OBJECT_0 || wait >= WAIT_OBJECT_0 + count) {
        continue;
      }
      const int which = static_cast<int>(wait - WAIT_OBJECT_0);

      if (which == index_stop) {
        if (read_pending) {
          CancelIoEx(output_pipe_, &read_overlapped_);
          DWORD ignored = 0;
          GetOverlappedResult(output_pipe_, &read_overlapped_, &ignored, TRUE);
          read_pending = false;
        }
        if (write_pending) {
          CancelIoEx(input_pipe_, &write_overlapped_);
          DWORD ignored = 0;
          GetOverlappedResult(input_pipe_, &write_overlapped_, &ignored, TRUE);
          write_pending = false;
        }
        finalize(exit_code_.load());
        break;
      }
      if (which == index_process) {
        process_signaled = true;
        DWORD code = 0;
        if (!GetExitCodeProcess(process_, &code)) {
          code = 0;
        }
        reported_code = static_cast<int>(code);
        // Conhost may keep the output pipe open after the client exits, so a
        // pending read would never complete on its own. Give it a brief
        // window to flush the final frame, then finalize regardless.
        if (read_pending) {
          if (WaitForSingleObject(read_event_, 300) == WAIT_OBJECT_0) {
            DWORD received = 0;
            if (GetOverlappedResult(output_pipe_, &read_overlapped_, &received,
                                    FALSE) &&
                received > 0) {
              publish_output(received);
            }
          } else {
            CancelIoEx(output_pipe_, &read_overlapped_);
            DWORD ignored = 0;
            GetOverlappedResult(output_pipe_, &read_overlapped_, &ignored,
                                TRUE);
          }
          read_pending = false;
        }
        if (write_pending) {
          CancelIoEx(input_pipe_, &write_overlapped_);
          DWORD ignored = 0;
          GetOverlappedResult(input_pipe_, &write_overlapped_, &ignored, TRUE);
          write_pending = false;
        }
        finalize(reported_code);
        break;
      }
      if (which == index_read) {
        DWORD received = 0;
        if (GetOverlappedResult(output_pipe_, &read_overlapped_, &received,
                                FALSE)) {
          if (received > 0) {
            publish_output(received);
          }
        } else {
          read_closed = true;
        }
        read_pending = false;
        continue;
      }
      if (which == index_write) {
        DWORD written = 0;
        if (GetOverlappedResult(input_pipe_, &write_overlapped_, &written,
                                FALSE)) {
          complete_write(written);
        } else {
          discard_writes();
        }
        write_pending = false;
        continue;
      }
      // index_request: the loop top will drain the write queue.
      (void)index_request;
    }
  }

  void shutdown() {
    if (io_thread_.joinable()) {
      if (running_.load()) {
        if (job_ != nullptr) {
          TerminateJobObject(job_, 0);
        } else if (process_ != nullptr) {
          TerminateProcess(process_, 0);
        }
      }
      if (process_ != nullptr) {
        WaitForSingleObject(process_, 3000);
      }
      if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
      }
      io_thread_.join();
    }
    running_.store(false);
    close_handles();
  }

  void close_handles() {
    auto close = [](HANDLE& handle) {
      if (handle != nullptr) {
        CloseHandle(handle);
        handle = nullptr;
      }
    };
    close(stop_event_);
    close(write_request_event_);
    close(write_event_);
    close(read_event_);
    close(output_pipe_);
    close(input_pipe_);
    if (pseudo_console_ != nullptr) {
      conpty_.close(pseudo_console_);
      pseudo_console_ = nullptr;
    }
    close(job_);
    close(process_);
  }

  std::atomic<bool> running_{false};
  std::atomic<int> exit_code_{-1};
  std::atomic<bool> attached_{true};
  bool enable_vt_buffer_ = true;
  std::size_t pending_write_bytes_ = 0;

  std::thread io_thread_;

  HPCON pseudo_console_ = nullptr;
  ConPtyApi conpty_;
  HANDLE process_ = nullptr;
  HANDLE job_ = nullptr;
  HANDLE input_pipe_ = nullptr;
  HANDLE output_pipe_ = nullptr;
  HANDLE read_event_ = nullptr;
  HANDLE write_event_ = nullptr;
  HANDLE write_request_event_ = nullptr;
  HANDLE stop_event_ = nullptr;
  OVERLAPPED read_overlapped_{};
  OVERLAPPED write_overlapped_{};
  char read_buffer_[16 * 1024]{};

  std::mutex write_mutex_;
  std::deque<std::string> pending_writes_;
  std::string current_write_;
  std::size_t write_offset_ = 0;

  std::mutex event_mutex_;
  std::condition_variable event_cv_;
  std::deque<TerminalEvent> events_;

  mutable std::mutex buffer_mutex_;
  VtBuffer vt_;
};

}  // namespace

std::unique_ptr<ITerminalHost> make_terminal_host() {
  return std::make_unique<ConPtyHost>();
}

}  // namespace kantoku::pty
