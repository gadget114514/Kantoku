// POSIX implementation of the platform boundary (Linux / macOS / *BSD).
//
// This single translation unit provides everything the Windows backends
// provide across platform_windows.cpp, process_windows.cpp,
// child_process_windows.cpp and named_pipe_windows.cpp:
//
//   * UTF-8 path / environment helpers and XDG (Linux) or
//     ~/Library/Application Support (macOS) configuration paths
//   * flock()-based inter-process file locks
//   * a 0600 file-backed credential store (the POSIX counterpart of the
//     Windows Credential Manager)
//   * libcurl HTTP client (streaming + abort support)
//   * AF_UNIX byte streams for the "named pipe" IPC transport
//   * fork/exec child processes in their own process group
//   * the exec::IProcessRunner used by the supervisor and CLI

#include "platform/platform.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"
#include "core/exec/text.h"

extern char** environ;

namespace kantoku::platform {
namespace {

using Clock = std::chrono::steady_clock;

// Writing to a closed pipe/socket must surface EPIPE instead of killing the
// process, matching the Windows behavior where writes simply fail.
struct IgnoreSigpipe {
  IgnoreSigpipe() { ::signal(SIGPIPE, SIG_IGN); }
};
const IgnoreSigpipe g_ignore_sigpipe{};

#ifndef MSG_NOSIGNAL
constexpr int kSendFlags = 0;
#else
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

void set_cloexec(int fd) {
  if (fd >= 0) {
    const int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
      ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
  }
}

std::string errno_message(const char* stage, int code = errno) {
  std::string message = stage;
  message += " failed (";
  message += std::to_string(code);
  message += "): ";
  message += std::strerror(code);
  return message;
}

std::string to_lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::string replace_all(std::string haystack, std::string_view needle,
                        std::string_view replacement) {
  if (needle.empty()) {
    return haystack;
  }
  std::string out;
  out.reserve(haystack.size());
  std::size_t pos = 0;
  while (true) {
    const std::size_t found = haystack.find(needle, pos);
    if (found == std::string::npos) {
      out.append(haystack, pos, std::string::npos);
      break;
    }
    out.append(haystack, pos, found - pos);
    out.append(replacement);
    pos = found + needle.size();
  }
  return out;
}

std::string apply_secret_patterns(std::string text) {
  static const std::regex bearer_re(R"((Bearer\s+)[A-Za-z0-9._~+/=-]{8,})",
                                    std::regex::icase);
  static const std::regex sk_re(R"(sk-[A-Za-z0-9_-]{16,})");
  static const std::regex kv_re(
      R"(((?:api[_-]?key|apikey|secret|token|password)\s*[:=]\s*["']?)([A-Za-z0-9._~+/=-]{8,}))",
      std::regex::icase);

  text = std::regex_replace(text, bearer_re, "$1[REDACTED]");
  text = std::regex_replace(text, sk_re, "[REDACTED]");
  text = std::regex_replace(text, kv_re, "$1[REDACTED]");
  return text;
}

std::optional<std::string> get_env_string(const char* name) {
  const char* value = std::getenv(name);
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
}

Path home_directory() {
  if (const auto home = get_env_string("HOME"); home.has_value() && !home->empty()) {
    return Path(*home);
  }
  return std::filesystem::current_path();
}

// ---------------------------------------------------------------------------
// HTTP (libcurl)
// ---------------------------------------------------------------------------

void ensure_curl_global() {
  static std::once_flag flag;
  std::call_once(flag, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct TransferContext {
  HttpResponse* response = nullptr;
  const StreamCallback* on_chunk = nullptr;
  const AbortPredicate* is_cancelled = nullptr;
  bool streaming = false;
};

std::size_t curl_write_callback(char* data, std::size_t size,
                                std::size_t count, void* userdata) {
  auto* context = static_cast<TransferContext*>(userdata);
  const std::size_t total = size * count;
  if (total == 0) {
    return 0;
  }
  if (context->streaming) {
    if (context->on_chunk != nullptr && *context->on_chunk) {
      (*context->on_chunk)(std::string_view(data, total));
    }
  } else if (context->response != nullptr) {
    context->response->body.append(data, total);
  }
  return total;
}

std::size_t curl_header_callback(char* data, std::size_t size,
                                 std::size_t count, void* userdata) {
  auto* context = static_cast<TransferContext*>(userdata);
  const std::size_t total = size * count;
  if (context->response != nullptr) {
    context->response->headers.append(data, total);
  }
  return total;
}

int curl_progress_callback(void* clientp, curl_off_t, curl_off_t, curl_off_t,
                           curl_off_t) {
  auto* context = static_cast<TransferContext*>(clientp);
  if (context->is_cancelled != nullptr && *context->is_cancelled &&
      (*context->is_cancelled)()) {
    return 1;  // abort the transfer
  }
  return 0;
}

bool header_present(const HttpRequest& request, std::string_view name) {
  const std::string lower_name = to_lower_ascii(std::string(name));
  for (const auto& [header_name, value] : request.headers) {
    (void)value;
    if (to_lower_ascii(header_name) == lower_name) {
      return true;
    }
  }
  return false;
}

class CurlHttpClient final : public IHttpClient {
 public:
  HttpResponse send(const HttpRequest& request) override {
    return perform(request, {}, {}, false);
  }

  HttpResponse send_stream(const HttpRequest& request,
                           const StreamCallback& on_chunk,
                           const AbortPredicate& is_cancelled) override {
    return perform(request, on_chunk, is_cancelled, true);
  }

 private:
  HttpResponse perform(const HttpRequest& request, const StreamCallback& on_chunk,
                       const AbortPredicate& is_cancelled, bool streaming) {
    HttpResponse response;
    if (is_cancelled && is_cancelled()) {
      response.canceled = true;
      return response;
    }

    ensure_curl_global();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
      response.error = "curl_easy_init failed";
      return response;
    }

    TransferContext context;
    context.response = &response;
    context.on_chunk = &on_chunk;
    context.is_cancelled = &is_cancelled;
    context.streaming = streaming;

    const int timeout = request.timeout_ms > 0 ? request.timeout_ms : 30000;

    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(timeout));
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Kantoku/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curl_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &context);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &curl_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &context);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &curl_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &context);

    const std::string method =
        request.method.empty() ? std::string("GET") : request.method;
    if (method == "HEAD") {
      curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (method == "POST") {
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
    } else if (method != "GET") {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    }
    if (!request.body.empty()) {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                       static_cast<curl_off_t>(request.body.size()));
    } else if (method == "POST") {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, 0L);
    }

    struct curl_slist* headers = nullptr;
    for (const auto& [name, value] : request.headers) {
      headers = curl_slist_append(headers, (name + ": " + value).c_str());
    }
    // Avoid the 100-continue round trip unless the caller asked for it.
    if (!header_present(request, "Expect")) {
      headers = curl_slist_append(headers, "Expect:");
    }
    if (headers != nullptr) {
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    const CURLcode code = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    response.status_code = static_cast<int>(status);
    if (code == CURLE_ABORTED_BY_CALLBACK) {
      response.canceled = true;
    } else if (code != CURLE_OK) {
      response.error = curl_easy_strerror(code);
    }

    if (headers != nullptr) {
      curl_slist_free_all(headers);
    }
    curl_easy_cleanup(curl);
    return response;
  }
};

// ---------------------------------------------------------------------------
// AF_UNIX byte stream
// ---------------------------------------------------------------------------

// The Windows transports address servers as \\.\pipe\<name>.  On POSIX the
// same logical name maps to a Unix domain socket under the runtime directory
// unless the caller passed an explicit filesystem path.
std::string socket_path_for(std::string_view pipe_name) {
  std::string text(pipe_name);
  constexpr std::string_view kPipePrefix = "\\\\.\\pipe\\";
  constexpr std::string_view kSlashPipePrefix = "//./pipe/";
  std::string leaf;
  if (text.rfind(kPipePrefix, 0) == 0) {
    leaf = text.substr(kPipePrefix.size());
  } else if (text.rfind(kSlashPipePrefix, 0) == 0) {
    leaf = text.substr(kSlashPipePrefix.size());
  } else if (text.find('/') == std::string::npos &&
             text.find('\\') == std::string::npos) {
    leaf = text;
  } else {
    return text;
  }
  std::string sanitized;
  sanitized.reserve(leaf.size());
  for (const char c : leaf) {
    sanitized.push_back((c == '/' || c == '\\') ? '-' : c);
  }
  std::string runtime = "/tmp";
  if (const auto xdg = get_env_string("XDG_RUNTIME_DIR");
      xdg.has_value() && !xdg->empty()) {
    runtime = *xdg;
  }
  return runtime + "/kantoku-ipc/" + sanitized + ".sock";
}

class UnixSocketStream final : public IByteStream {
 public:
  explicit UnixSocketStream(int fd) : fd_(fd) {}

  ~UnixSocketStream() override { close(); }

  bool write(std::string_view data, std::string* error) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) {
      if (error != nullptr) {
        *error = "unix socket is closed";
      }
      return false;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
      const ssize_t written =
          ::send(fd_, data.data() + offset, data.size() - offset, kSendFlags);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (error != nullptr) {
          *error = errno_message("send(unix socket)");
        }
        return false;
      }
      offset += static_cast<std::size_t>(written);
    }
    return true;
  }

  int read(char* buffer, std::size_t size, std::string* error) override {
    while (true) {
      int fd = -1;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        fd = fd_;
      }
      if (fd < 0) {
        return 0;
      }
      const ssize_t count = ::recv(fd, buffer, size, 0);
      if (count > 0) {
        return static_cast<int>(count);
      }
      if (count == 0) {
        return 0;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == ECONNRESET || errno == EPIPE) {
        return 0;
      }
      if (error != nullptr) {
        *error = errno_message("recv(unix socket)");
      }
      return -1;
    }
  }

  void close() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ >= 0) {
      // shutdown() wakes a reader blocked in recv(); closing the descriptor
      // alone does not interrupt the blocked syscall on POSIX.
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
  }

  bool connected() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return fd_ >= 0;
  }

 private:
  int fd_ = -1;
  mutable std::mutex mutex_;
};

// ---------------------------------------------------------------------------
// Child process
// ---------------------------------------------------------------------------

std::string resolve_executable(const std::string& name) {
  if (name.empty()) {
    return {};
  }
  if (name.find('/') != std::string::npos) {
    return name;
  }
  const auto path_env = get_env_string("PATH");
  if (!path_env.has_value()) {
    return name;
  }
  std::size_t start = 0;
  while (start <= path_env->size()) {
    const std::size_t end = path_env->find(':', start);
    const std::string_view entry =
        end == std::string::npos
            ? std::string_view(*path_env).substr(start)
            : std::string_view(*path_env).substr(start, end - start);
    const std::string directory = entry.empty() ? "." : std::string(entry);
    const std::string candidate = directory + "/" + name;
    if (::access(candidate.c_str(), X_OK) == 0) {
      return candidate;
    }
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return name;
}

using EnvMap = std::map<std::string, std::string>;

EnvMap current_environment() {
  EnvMap entries;
  for (char** cursor = environ; cursor != nullptr && *cursor != nullptr;
       ++cursor) {
    const std::string entry(*cursor);
    const std::size_t equals = entry.find('=');
    if (equals == std::string::npos || equals == 0) {
      continue;
    }
    entries[entry.substr(0, equals)] = entry.substr(equals + 1);
  }
  return entries;
}

std::vector<std::string> build_environment_strings(
    bool filter_environment, const std::vector<std::string>& allowlist,
    const std::vector<std::pair<std::string, std::string>>& extra) {
  EnvMap entries = current_environment();
  if (filter_environment) {
    EnvMap filtered;
    for (const auto& name : allowlist) {
      const auto found = entries.find(name);
      if (found != entries.end()) {
        filtered.insert(*found);
      }
    }
    entries = std::move(filtered);
  }
  for (const auto& [name, value] : extra) {
    if (!name.empty()) {
      entries[name] = value;
    }
  }
  std::vector<std::string> strings;
  strings.reserve(entries.size());
  for (const auto& [name, value] : entries) {
    strings.push_back(name + "=" + value);
  }
  return strings;
}

struct ChildLaunchPlan {
  std::string executable;
  std::vector<std::string> argv;
  std::vector<std::string> env;
  Path working_directory;
};

int spawn_child(const ChildLaunchPlan& plan, int stdin_read, int stdout_write,
                int stderr_write, std::string* error) {
  if (plan.argv.empty()) {
    if (error != nullptr) {
      *error = "empty argv";
    }
    return -1;
  }

  std::vector<char*> argv;
  argv.reserve(plan.argv.size() + 1);
  for (const auto& argument : plan.argv) {
    argv.push_back(const_cast<char*>(argument.c_str()));
  }
  argv.push_back(nullptr);

  std::vector<char*> envp;
  envp.reserve(plan.env.size() + 1);
  for (const auto& entry : plan.env) {
    envp.push_back(const_cast<char*>(entry.c_str()));
  }
  envp.push_back(nullptr);

  const std::string executable = resolve_executable(plan.executable);

  const pid_t pid = ::fork();
  if (pid < 0) {
    if (error != nullptr) {
      *error = errno_message("fork");
    }
    return -1;
  }
  if (pid == 0) {
    // Child: new process group so the whole tree can be signalled at once.
    ::setpgid(0, 0);
    if (stdin_read >= 0 && stdin_read != STDIN_FILENO) {
      ::dup2(stdin_read, STDIN_FILENO);
    }
    if (stdout_write >= 0 && stdout_write != STDOUT_FILENO) {
      ::dup2(stdout_write, STDOUT_FILENO);
    }
    if (stderr_write >= 0 && stderr_write != STDERR_FILENO) {
      ::dup2(stderr_write, STDERR_FILENO);
    }
    if (stdin_read > STDERR_FILENO) {
      ::close(stdin_read);
    }
    if (stdout_write > STDERR_FILENO) {
      ::close(stdout_write);
    }
    if (stderr_write > STDERR_FILENO) {
      ::close(stderr_write);
    }

    // Only async-signal-safe calls from here on: other threads may hold
    // locks in the parent's address space. In particular no heap allocation.
    if (!plan.working_directory.empty() &&
        ::chdir(plan.working_directory.c_str()) != 0) {
      char message[96];
      const int length =
          std::snprintf(message, sizeof(message),
                        "kantoku: chdir failed (%d)\n", errno);
      if (length > 0) {
        const ssize_t ignored = ::write(STDERR_FILENO, message,
                                       static_cast<std::size_t>(length));
        (void)ignored;
      }
      ::_exit(127);
    }
    ::execve(executable.c_str(), argv.data(), envp.data());
    char message[96];
    const int length = std::snprintf(message, sizeof(message),
                                    "kantoku: exec failed (%d)\n", errno);
    if (length > 0) {
      const ssize_t ignored = ::write(STDERR_FILENO, message,
                                     static_cast<std::size_t>(length));
      (void)ignored;
    }
    ::_exit(127);
  }

  // Also set the group in the parent to close the race with kill().
  ::setpgid(pid, pid);
  return static_cast<int>(pid);
}

void close_fd(int* fd) {
  if (*fd >= 0) {
    ::close(*fd);
    *fd = -1;
  }
}

int decode_wait_status(int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return -1;
}

class PosixChildProcess final : public IChildProcess {
 public:
  ~PosixChildProcess() override {
    close_stdin();
    if (running()) {
      terminate(1);
    }
    if (pid_ > 0 && !reaped_.load()) {
      int status = 0;
      while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
      }
    }
    close_fd(&stdin_write_);
    close_fd(&stdout_read_);
    close_fd(&stderr_read_);
  }

  bool start(const ChildProcessRequest& request, std::string* error) override {
    if (request.argv.empty()) {
      if (error != nullptr) {
        *error = "empty argv";
      }
      return false;
    }

    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    if (::pipe(stdin_pipe) != 0 || ::pipe(stdout_pipe) != 0 ||
        ::pipe(stderr_pipe) != 0) {
      if (error != nullptr) {
        *error = errno_message("pipe");
      }
      for (int* fd : {&stdin_pipe[0], &stdin_pipe[1], &stdout_pipe[0],
                      &stdout_pipe[1], &stderr_pipe[0], &stderr_pipe[1]}) {
        close_fd(fd);
      }
      return false;
    }

    // The child must not inherit the parent's ends of the pipes, otherwise
    // EOF never arrives while the child is alive.
    set_cloexec(stdin_pipe[1]);
    set_cloexec(stdout_pipe[0]);
    set_cloexec(stderr_pipe[0]);

    ChildLaunchPlan plan;
    plan.executable = request.argv.front();
    plan.argv = request.argv;
    plan.env = build_environment_strings(
        request.filter_environment, request.env_allowlist, request.env_extra);
    plan.working_directory = request.working_directory;

    const int pid = spawn_child(plan, stdin_pipe[0], stdout_pipe[1],
                                stderr_pipe[1], error);
    close_fd(&stdin_pipe[0]);
    close_fd(&stdout_pipe[1]);
    close_fd(&stderr_pipe[1]);
    if (pid < 0) {
      close_fd(&stdin_pipe[1]);
      close_fd(&stdout_pipe[0]);
      close_fd(&stderr_pipe[0]);
      return false;
    }

    pid_ = pid;
    stdin_write_ = stdin_pipe[1];
    stdout_read_ = stdout_pipe[0];
    stderr_read_ = stderr_pipe[0];
    exit_status_.store(-1);
    reaped_.store(false);
    return true;
  }

  bool write_stdin(std::string_view data, std::string* error) override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (stdin_write_ < 0) {
      if (error != nullptr) {
        *error = "stdin is closed";
      }
      return false;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
      const ssize_t written =
          ::write(stdin_write_, data.data() + offset, data.size() - offset);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (error != nullptr) {
          *error = errno_message("write(stdin)");
        }
        return false;
      }
      offset += static_cast<std::size_t>(written);
    }
    return true;
  }

  void close_stdin() override {
    std::lock_guard<std::mutex> lock(write_mutex_);
    close_fd(&stdin_write_);
  }

  int read_stdout(char* buffer, std::size_t size, std::string* error) override {
    return read_fd(&stdout_read_, buffer, size, error);
  }

  int read_stderr(char* buffer, std::size_t size, std::string* error) override {
    return read_fd(&stderr_read_, buffer, size, error);
  }

  bool running() const override {
    std::lock_guard<std::mutex> lock(wait_mutex_);
    if (pid_ <= 0 || reaped_.load()) {
      return false;
    }
    int status = 0;
    const pid_t result = ::waitpid(pid_, &status, WNOHANG);
    if (result == pid_) {
      exit_status_.store(decode_wait_status(status));
      reaped_.store(true);
      return false;
    }
    if (result < 0 && errno == ECHILD) {
      reaped_.store(true);
      return false;
    }
    return result == 0;
  }

  int wait_exit(int timeout_ms) override {
    std::lock_guard<std::mutex> lock(wait_mutex_);
    if (pid_ <= 0) {
      return -1;
    }
    if (reaped_.load()) {
      return exit_status_.load();
    }
    const auto deadline =
        timeout_ms < 0 ? Clock::time_point::max()
                       : Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
      int status = 0;
      const pid_t result = ::waitpid(pid_, &status, WNOHANG);
      if (result == pid_) {
        const int code = decode_wait_status(status);
        exit_status_.store(code);
        reaped_.store(true);
        return code;
      }
      if (result < 0) {
        if (errno == EINTR) {
          continue;
        }
        reaped_.store(true);
        return exit_status_.load();
      }
      if (Clock::now() >= deadline) {
        return -1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  void terminate(unsigned int exit_code) override {
    (void)exit_code;
    std::lock_guard<std::mutex> lock(wait_mutex_);
    if (pid_ > 0 && !reaped_.load()) {
      ::kill(-pid_, SIGKILL);
      ::kill(pid_, SIGKILL);
      int status = 0;
      pid_t waited = -1;
      do {
        waited = ::waitpid(pid_, &status, 0);
      } while (waited < 0 && errno == EINTR);
      if (waited == pid_) {
        exit_status_.store(decode_wait_status(status));
      }
      reaped_.store(true);
    }
    close_stdin();
  }

  unsigned int pid() const override { return static_cast<unsigned int>(pid_); }

 private:
  static int read_fd(int* fd, char* buffer, std::size_t size,
                     std::string* error) {
    while (true) {
      int descriptor = -1;
      {
        descriptor = *fd;
      }
      if (descriptor < 0) {
        return 0;
      }
      const ssize_t count = ::read(descriptor, buffer, size);
      if (count >= 0) {
        return static_cast<int>(count);
      }
      if (errno == EINTR) {
        continue;
      }
      if (error != nullptr) {
        *error = errno_message("read");
      }
      return -1;
    }
  }

  int pid_ = -1;
  int stdin_write_ = -1;
  int stdout_read_ = -1;
  int stderr_read_ = -1;
  mutable std::atomic<int> exit_status_{-1};
  mutable std::atomic<bool> reaped_{false};
  mutable std::mutex wait_mutex_;
  std::mutex write_mutex_;
};

// ---------------------------------------------------------------------------
// Synchronous process runner
// ---------------------------------------------------------------------------

class PosixProcessRunner final : public kantoku::exec::IProcessRunner {
 public:
  kantoku::exec::ProcessResult run(
      const kantoku::exec::ProcessRequest& request) override {
    using kantoku::exec::ProcessOutcome;
    using kantoku::exec::ProcessResult;

    ProcessResult result;
    if (request.argv.empty()) {
      result.error = "empty argv";
      return result;
    }

    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    if (::pipe(stdin_pipe) != 0 || ::pipe(stdout_pipe) != 0 ||
        ::pipe(stderr_pipe) != 0) {
      result.error = errno_message("pipe");
      for (int* fd : {&stdin_pipe[0], &stdin_pipe[1], &stdout_pipe[0],
                      &stdout_pipe[1], &stderr_pipe[0], &stderr_pipe[1]}) {
        close_fd(fd);
      }
      return result;
    }

    set_cloexec(stdin_pipe[1]);
    set_cloexec(stdout_pipe[0]);
    set_cloexec(stderr_pipe[0]);

    ChildLaunchPlan plan;
    plan.executable = request.argv.front();
    plan.argv = request.argv;
    plan.env = build_environment_strings(
        request.filter_environment, request.env_allowlist, request.env_extra);
    plan.working_directory = request.working_directory;

    std::string spawn_error;
    const int pid = spawn_child(plan, stdin_pipe[0], stdout_pipe[1],
                                stderr_pipe[1], &spawn_error);
    close_fd(&stdin_pipe[0]);
    close_fd(&stdout_pipe[1]);
    close_fd(&stderr_pipe[1]);
    if (pid < 0) {
      result.error = spawn_error;
      close_fd(&stdin_pipe[1]);
      close_fd(&stdout_pipe[0]);
      close_fd(&stderr_pipe[0]);
      return result;
    }

    result.pid = static_cast<std::uint32_t>(pid);
    result.outcome = ProcessOutcome::Exited;

    std::atomic<int> readers_done{0};
    std::atomic<bool> stop_readers{false};

    std::thread out_reader([&] {
      drain(stdout_pipe[0], &result.std_out, &stop_readers, &readers_done);
    });
    std::thread err_reader([&] {
      drain(stderr_pipe[0], &result.std_err, &stop_readers, &readers_done);
    });
    std::thread stdin_writer([&] {
      if (!request.stdin_data.empty()) {
        std::size_t offset = 0;
        while (offset < request.stdin_data.size()) {
          const ssize_t written =
              ::write(stdin_pipe[1], request.stdin_data.data() + offset,
                      request.stdin_data.size() - offset);
          if (written < 0) {
            if (errno == EINTR) {
              continue;
            }
            break;
          }
          offset += static_cast<std::size_t>(written);
        }
      }
      if (request.close_stdin) {
        close_fd(&stdin_pipe[1]);
      }
    });

    int status = 0;
    bool timed_out = false;
    const auto deadline =
        request.timeout_ms > 0
            ? Clock::now() + std::chrono::milliseconds(request.timeout_ms)
            : Clock::time_point::max();
    while (true) {
      const pid_t waited = ::waitpid(pid, &status, WNOHANG);
      if (waited == pid) {
        break;
      }
      if (waited < 0 && errno != EINTR) {
        break;
      }
      if (Clock::now() >= deadline) {
        timed_out = true;
        ::kill(-pid, SIGKILL);
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (timed_out) {
      result.outcome = ProcessOutcome::TimedOut;
      result.exit_code = -1;
    } else {
      result.exit_code = decode_wait_status(status);
    }

    // Give the readers a moment to drain, then unblock them: a grandchild
    // that escaped the process group could otherwise hold the pipe open.
    const auto drain_deadline = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < drain_deadline) {
      if (readers_done.load() == 2) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop_readers.store(true);
    out_reader.join();
    err_reader.join();
    stdin_writer.join();
    close_fd(&stdout_pipe[0]);
    close_fd(&stderr_pipe[0]);
    close_fd(&stdin_pipe[1]);

    result.std_out = kantoku::exec::normalize_utf8_output(result.std_out);
    result.std_err = kantoku::exec::normalize_utf8_output(result.std_err);
    return result;
  }

 private:
  static void drain(int fd, std::string* output, std::atomic<bool>* stop,
                    std::atomic<int>* done) {
    char buffer[8192];
    while (!stop->load()) {
      pollfd descriptor{};
      descriptor.fd = fd;
      descriptor.events = POLLIN;
      const int ready = ::poll(&descriptor, 1, 100);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (ready == 0) {
        continue;
      }
      const ssize_t count = ::read(fd, buffer, sizeof(buffer));
      if (count > 0) {
        output->append(buffer, static_cast<std::size_t>(count));
        continue;
      }
      if (count < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    done->fetch_add(1);
  }
};

// ---------------------------------------------------------------------------
// Credential store (file backed, 0600)
// ---------------------------------------------------------------------------

Path credential_directory() { return resolve_config_dir() / "credentials"; }

std::string credential_file_name(std::string_view target) {
  static const char kHex[] = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(target.size() * 2);
  for (const unsigned char c : target) {
    encoded.push_back(kHex[c >> 4]);
    encoded.push_back(kHex[c & 0x0F]);
  }
  return encoded + ".secret";
}

}  // namespace

// ---------------------------------------------------------------------------
// UTF-8 <-> wide
// ---------------------------------------------------------------------------

std::wstring utf8_to_wide(std::string_view utf8) {
  std::wstring wide;
  wide.reserve(utf8.size());
  std::size_t index = 0;
  while (index < utf8.size()) {
    const unsigned char lead = static_cast<unsigned char>(utf8[index]);
    std::uint32_t codepoint = 0;
    int extra = 0;
    if (lead < 0x80) {
      codepoint = lead;
    } else if ((lead & 0xE0) == 0xC0) {
      codepoint = lead & 0x1F;
      extra = 1;
    } else if ((lead & 0xF0) == 0xE0) {
      codepoint = lead & 0x0F;
      extra = 2;
    } else if ((lead & 0xF8) == 0xF0) {
      codepoint = lead & 0x07;
      extra = 3;
    } else {
      ++index;
      continue;
    }
    if (index + static_cast<std::size_t>(extra) >= utf8.size()) {
      break;
    }
    bool valid = true;
    for (int offset = 1; offset <= extra; ++offset) {
      const unsigned char continuation =
          static_cast<unsigned char>(utf8[index + offset]);
      if ((continuation & 0xC0) != 0x80) {
        valid = false;
        break;
      }
      codepoint = (codepoint << 6) | (continuation & 0x3F);
    }
    if (valid) {
      wide.push_back(static_cast<wchar_t>(codepoint));
    }
    index += static_cast<std::size_t>(extra) + 1;
  }
  return wide;
}

std::string wide_to_utf8(std::wstring_view wide) {
  std::string utf8;
  utf8.reserve(wide.size());
  for (const wchar_t character : wide) {
    const std::uint32_t codepoint = static_cast<std::uint32_t>(character);
    if (codepoint < 0x80) {
      utf8.push_back(static_cast<char>(codepoint));
    } else if (codepoint < 0x800) {
      utf8.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
      utf8.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint < 0x10000) {
      utf8.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
      utf8.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
      utf8.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else {
      utf8.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
      utf8.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
      utf8.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
      utf8.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
  }
  return utf8;
}

std::string path_to_utf8(const Path& path) { return path.string(); }

Path path_from_utf8(std::string_view utf8) { return Path(std::string(utf8)); }

Path resolve_config_dir() {
  if (const auto xdg = get_env_string("XDG_CONFIG_HOME");
      xdg.has_value() && !xdg->empty()) {
    return Path(*xdg) / "Kantoku";
  }
#if defined(__APPLE__)
  return home_directory() / "Library" / "Application Support" / "Kantoku";
#else
  return home_directory() / ".config" / "Kantoku";
#endif
}

Path executable_dir() {
#if defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
    return Path();
  }
  buffer.resize(std::strlen(buffer.c_str()));
  std::error_code ec;
  const Path canonical = std::filesystem::weakly_canonical(buffer, ec);
  return (ec ? Path(buffer) : canonical).parent_path();
#else
  std::string buffer(4096, '\0');
  const ssize_t length =
      readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length <= 0) {
    return Path();
  }
  buffer.resize(static_cast<std::size_t>(length));
  return Path(buffer).parent_path();
#endif
}

Path resolve_data_dir(const Path& workspace) {
  Path base = workspace;
  if (base.empty()) {
    base = std::filesystem::current_path();
  }
  const Path data_dir = base / ".kantoku";
  std::error_code ec;
  const Path absolute = std::filesystem::absolute(data_dir, ec);
  if (ec) {
    return data_dir.lexically_normal();
  }
  return absolute.lexically_normal();
}

bool ensure_directory(const Path& path) {
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    return std::filesystem::is_directory(path, ec);
  }
  return std::filesystem::create_directories(path, ec) || !ec;
}

bool path_exists(const Path& path) {
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

bool reveal_in_file_manager(const Path& path, std::string* error) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (error != nullptr) {
      *error = "path does not exist: " + path.string();
    }
    return false;
  }
  const Path target =
      std::filesystem::is_directory(path, ec) ? path : path.parent_path();
  return open_in_default_app(target.empty() ? path : target, error);
}

bool open_in_default_app(const Path& path, std::string* error) {
  const std::string target = path.string();
  const pid_t pid = fork();
  if (pid < 0) {
    if (error != nullptr) {
      *error = "fork failed while opening " + target;
    }
    return false;
  }
  if (pid == 0) {
#if defined(__APPLE__)
    execlp("open", "open", target.c_str(), static_cast<char*>(nullptr));
#else
    execlp("xdg-open", "xdg-open", target.c_str(),
           static_cast<char*>(nullptr));
#endif
    _exit(127);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    if (error != nullptr) {
      *error = "failed to open " + target;
    }
    return false;
  }
  return true;
}

std::string os_name() {
#if defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
  return "bsd";
#else
  return "posix";
#endif
}

// ---------------------------------------------------------------------------
// File locks (flock)
// ---------------------------------------------------------------------------

FileLock::~FileLock() { release(); }

FileLock::FileLock(FileLock&& other) noexcept : handle_(other.handle_) {
  other.handle_ = nullptr;
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
  if (this != &other) {
    release();
    handle_ = other.handle_;
    other.handle_ = nullptr;
  }
  return *this;
}

bool FileLock::acquire(const Path& path, Mode mode, bool blocking) {
  release();

  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }

  int operation = mode == Mode::Exclusive ? LOCK_EX : LOCK_SH;
  if (!blocking) {
    operation |= LOCK_NB;
  }
  while (::flock(fd, operation) != 0) {
    if (errno == EINTR) {
      continue;
    }
    ::close(fd);
    return false;
  }

  // fd 0 must still look non-null in held(), hence the +1 encoding.
  handle_ = reinterpret_cast<void*>(static_cast<intptr_t>(fd) + 1);
  return true;
}

void FileLock::release() {
  if (handle_ == nullptr) {
    return;
  }
  const int fd = static_cast<int>(reinterpret_cast<intptr_t>(handle_)) - 1;
  ::flock(fd, LOCK_UN);
  ::close(fd);
  handle_ = nullptr;
}

// ---------------------------------------------------------------------------
// Environment and secrets
// ---------------------------------------------------------------------------

std::optional<std::string> get_env(std::string_view name) {
  const std::string key(name);
  const char* value = std::getenv(key.c_str());
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
}

std::string expand_env_references(std::string_view text, bool* missing) {
  if (missing != nullptr) {
    *missing = false;
  }
  std::string result;
  result.reserve(text.size());
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t start = text.find("${", pos);
    if (start == std::string_view::npos) {
      result.append(text.substr(pos));
      break;
    }
    result.append(text.substr(pos, start - pos));
    const std::size_t end = text.find('}', start + 2);
    if (end == std::string_view::npos) {
      result.append(text.substr(start));
      break;
    }
    const std::string_view name = text.substr(start + 2, end - start - 2);
    const auto value = get_env(name);
    if (value.has_value()) {
      result.append(*value);
    } else {
      result.append(text.substr(start, end - start + 1));
      if (missing != nullptr) {
        *missing = true;
      }
    }
    pos = end + 1;
  }
  return result;
}

std::optional<std::string> read_opencode_auth_key(const Path& auth_path,
                                                 std::string_view provider) {
  std::error_code code;
  if (auth_path.empty() || !std::filesystem::exists(auth_path, code)) {
    return std::nullopt;
  }
  std::ifstream stream(auth_path, std::ios::binary);
  if (!stream) {
    return std::nullopt;
  }
  try {
    const auto document = nlohmann::json::parse(stream);
    if (!document.is_object()) {
      return std::nullopt;
    }
    const std::string key_name(provider);
    if (!document.contains(key_name) || !document.at(key_name).is_object()) {
      return std::nullopt;
    }
    const auto& entry = document.at(key_name);
    if (entry.contains("key") && entry.at("key").is_string()) {
      const auto secret = entry.at("key").get<std::string>();
      if (!secret.empty()) {
        return secret;
      }
    }
  } catch (const std::exception&) {
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> resolve_opencode_secret(std::string_view provider) {
  if (provider.empty()) {
    provider = "opencode";
  }
  if (provider == "opencode-go") {
    if (const auto env_key = get_env("OPENCODE_GO_API_KEY");
        env_key.has_value() && !env_key->empty()) {
      return env_key;
    }
  }
  if (provider == "opencode") {
    if (const auto env_key = get_env("OPENCODE_API_KEY");
        env_key.has_value() && !env_key->empty()) {
      return env_key;
    }
  }
  std::vector<Path> candidates;
  if (const auto xdg = get_env("XDG_DATA_HOME");
      xdg.has_value() && !xdg->empty()) {
    candidates.push_back(path_from_utf8(*xdg) / "opencode" / "auth.json");
  }
  if (const auto home = get_env("HOME"); home.has_value() && !home->empty()) {
    candidates.push_back(path_from_utf8(*home) / ".local" / "share" /
                         "opencode" / "auth.json");
  }
  for (const auto& candidate : candidates) {
    if (const auto secret = read_opencode_auth_key(candidate, provider);
        secret.has_value()) {
      return secret;
    }
  }
  return std::nullopt;
}

std::optional<std::string> resolve_secret(std::string_view spec) {
  if (spec.rfind("env:", 0) == 0) {
    return get_env(spec.substr(4));
  }
  if (spec.rfind("cred:", 0) == 0) {
    return credential_store_read(spec.substr(5));
  }
  if (spec == "opencode") {
    return resolve_opencode_secret("opencode");
  }
  if (spec.rfind("opencode:", 0) == 0) {
    return resolve_opencode_secret(spec.substr(9));
  }
  if (spec.size() >= 4 && spec.substr(0, 2) == "${" && spec.back() == '}') {
    return get_env(spec.substr(2, spec.size() - 3));
  }
  if (!spec.empty()) {
    return get_env(spec);
  }
  return std::nullopt;
}

bool credential_store_write(std::string_view target, std::string_view secret) {
  if (target.empty()) {
    return false;
  }
  const Path directory = credential_directory();
  if (!ensure_directory(directory)) {
    return false;
  }
  const Path path = directory / credential_file_name(target);
  const Path temporary = path.string() + ".tmp";

  const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    return false;
  }
  std::size_t offset = 0;
  bool ok = true;
  while (offset < secret.size()) {
    const ssize_t written =
        ::write(fd, secret.data() + offset, secret.size() - offset);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      ok = false;
      break;
    }
    offset += static_cast<std::size_t>(written);
  }
  if (::fsync(fd) != 0) {
    ok = false;
  }
  ::close(fd);
  if (!ok) {
    ::unlink(temporary.c_str());
    return false;
  }
  ::chmod(temporary.c_str(), 0600);
  if (::rename(temporary.c_str(), path.c_str()) != 0) {
    ::unlink(temporary.c_str());
    return false;
  }
  return true;
}

std::optional<std::string> credential_store_read(std::string_view target) {
  if (target.empty()) {
    return std::nullopt;
  }
  const Path path = credential_directory() / credential_file_name(target);
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return std::nullopt;
  }
  std::string secret;
  char buffer[4096];
  while (true) {
    const ssize_t count = ::read(fd, buffer, sizeof(buffer));
    if (count > 0) {
      secret.append(buffer, static_cast<std::size_t>(count));
      continue;
    }
    if (count < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  ::close(fd);
  return secret;
}

bool credential_store_delete(std::string_view target) {
  if (target.empty()) {
    return false;
  }
  const Path path = credential_directory() / credential_file_name(target);
  return ::unlink(path.c_str()) == 0;
}

std::string redact_secrets(std::string_view text,
                           const std::vector<std::string>& known_secrets) {
  std::string result(text);
  for (const auto& secret : known_secrets) {
    if (!secret.empty()) {
      result = replace_all(std::move(result), secret, "[REDACTED]");
    }
  }
  return apply_secret_patterns(std::move(result));
}

bool contains_secret_like_value(std::string_view text) {
  return redact_secrets(text) != text;
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------

std::unique_ptr<IHttpClient> make_http_client() {
  return std::make_unique<CurlHttpClient>();
}

// ---------------------------------------------------------------------------
// AF_UNIX byte stream
// ---------------------------------------------------------------------------

std::unique_ptr<IByteStream> connect_named_pipe(std::string_view pipe_name,
                                               int timeout_ms,
                                               std::string* error) {
  const std::string path = socket_path_for(pipe_name);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof(address.sun_path)) {
    if (error != nullptr) {
      *error = "invalid unix socket path: " + path;
    }
    return nullptr;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);

  const auto deadline = Clock::now() + std::chrono::milliseconds(
                                         timeout_ms <= 0 ? 5000 : timeout_ms);

  while (true) {
    // A failed connect cannot be retried on the same descriptor, so each
    // attempt gets a fresh socket.
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
      if (error != nullptr) {
        *error = errno_message("socket(AF_UNIX)");
      }
      return nullptr;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    bool connected = false;
    bool retryable = false;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address),
                  sizeof(address)) == 0) {
      connected = true;
    } else if (errno == EINPROGRESS || errno == EAGAIN || errno == EINTR) {
      pollfd descriptor{};
      descriptor.fd = fd;
      descriptor.events = POLLOUT;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - Clock::now());
      const int ready =
          remaining.count() <= 0
              ? 0
              : ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
      if (ready > 0) {
        int socket_error = 0;
        socklen_t length = sizeof(socket_error);
        ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &length);
        if (socket_error == 0) {
          connected = true;
        } else if (socket_error == ECONNREFUSED || socket_error == ENOENT) {
          retryable = true;
        } else {
          if (error != nullptr) {
            *error = errno_message("connect(AF_UNIX)", socket_error);
          }
          ::close(fd);
          return nullptr;
        }
      } else {
        retryable = true;
      }
    } else if (errno == ENOENT || errno == ECONNREFUSED) {
      // Server not listening yet; retry until the deadline.
      retryable = true;
    } else {
      if (error != nullptr) {
        *error = errno_message("connect(AF_UNIX)");
      }
      ::close(fd);
      return nullptr;
    }

    if (connected) {
      ::fcntl(fd, F_SETFL, flags);
      return std::make_unique<UnixSocketStream>(fd);
    }
    ::close(fd);
    (void)retryable;

    if (Clock::now() >= deadline) {
      if (error != nullptr) {
        *error = "timed out connecting to unix socket: " + path;
      }
      return nullptr;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

std::unique_ptr<IChildProcess> make_child_process() {
  return std::make_unique<PosixChildProcess>();
}

// Internal hook used by the exec::IProcessRunner factory below; the runner
// implementation lives in this translation unit's anonymous namespace.
std::unique_ptr<kantoku::exec::IProcessRunner> make_posix_process_runner() {
  return std::make_unique<PosixProcessRunner>();
}

}  // namespace kantoku::platform

namespace kantoku::exec {

namespace {

using kantoku::platform::get_env;

std::string lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

}  // namespace

std::unique_ptr<IProcessRunner> make_process_runner() {
  return kantoku::platform::make_posix_process_runner();
}

std::vector<std::string> default_env_allowlist() {
  return {
      "DISPLAY",
      "HOME",
      "LANG",
      "LC_ALL",
      "LC_CTYPE",
      "LOGNAME",
      "PATH",
      "PWD",
      "SHELL",
      "SSH_AUTH_SOCK",
      "TERM",
      "TMPDIR",
      "TZ",
      "USER",
      "WAYLAND_DISPLAY",
      "XDG_CACHE_HOME",
      "XDG_CONFIG_HOME",
      "XDG_DATA_HOME",
      "XDG_RUNTIME_DIR",
  };
}

Path find_on_path(const std::wstring& name) {
  std::string executable = kantoku::platform::wide_to_utf8(name);
  if (executable.empty()) {
    return {};
  }
  std::vector<std::string> candidates{executable};
#ifndef _WIN32
  if (executable.size() > 4 &&
      lower_ascii(executable.substr(executable.size() - 4)) == ".exe") {
    candidates.push_back(executable.substr(0, executable.size() - 4));
  }
#endif
  const auto path_env = get_env("PATH");
  if (!path_env.has_value()) {
    return {};
  }
  std::size_t start = 0;
  while (start <= path_env->size()) {
    const std::size_t end = path_env->find(':', start);
    const std::string_view entry =
        end == std::string::npos
            ? std::string_view(*path_env).substr(start)
            : std::string_view(*path_env).substr(start, end - start);
    const std::string directory = entry.empty() ? "." : std::string(entry);
    for (const auto& candidate : candidates) {
      const Path path = Path(directory) / candidate;
      if (::access(path.c_str(), X_OK) == 0) {
        std::error_code ec;
        if (!std::filesystem::is_directory(path, ec)) {
          return path;
        }
      }
    }
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return {};
}

Path find_pwsh() { return find_on_path(L"pwsh"); }

Path find_powershell() { return find_on_path(L"powershell"); }

Path find_default_shell() {
  if (const auto shell = get_env("SHELL"); shell.has_value() && !shell->empty()) {
    return Path(*shell);
  }
  return Path("/bin/sh");
}

std::vector<std::string> make_shell_argv(std::string_view script,
                                         const Path& shell) {
  const Path shell_path = shell.empty() ? find_default_shell() : shell;
  const std::string name = lower_ascii(shell_path.filename().string());

  std::vector<std::string> argv;
  argv.push_back(shell_path.empty() ? std::string("/bin/sh")
                                    : shell_path.string());
  if (name.find("pwsh") != std::string::npos ||
      name.find("powershell") != std::string::npos) {
    argv.push_back("-NoLogo");
    argv.push_back("-NoProfile");
    argv.push_back("-NonInteractive");
    argv.push_back("-Command");
    argv.push_back(std::string(script));
  } else {
    argv.push_back("-c");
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
