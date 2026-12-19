// POSIX terminal host: openpty/forkpty + poll().
//
// The Windows backend uses ConPTY; on Linux/macOS the same ITerminalHost
// contract is implemented with a pseudo terminal allocated by forkpty().
// The child becomes a session leader (done by forkpty/login_tty), which gives
// us a process group/session to signal as the counterpart of the Windows Job
// Object.

#include "pty/terminal_host.h"

#ifndef _WIN32

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
#include <util.h>
#else
#include <pty.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace kantoku::pty {
namespace {

using Clock = std::chrono::steady_clock;

int decode_wait_status(int status) {
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return -1;
}

void signal_process_tree(pid_t leader, int signal_number) {
  if (leader <= 0) {
    return;
  }
  ::kill(-leader, signal_number);
  ::kill(leader, signal_number);
#ifdef __linux__
  // Job control can move descendants into other process groups; walk the
  // process table and signal anything left in the session.
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
    if (ec) {
      break;
    }
    const std::string name = entry.path().filename().string();
    if (name.empty() ||
        !std::all_of(name.begin(), name.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
      continue;
    }
    std::ifstream stat_file(entry.path() / "stat");
    std::string line;
    if (!stat_file || !std::getline(stat_file, line)) {
      continue;
    }
    const std::size_t close_paren = line.rfind(')');
    if (close_paren == std::string::npos) {
      continue;
    }
    std::vector<std::string> fields;
    std::string rest = line.substr(close_paren + 1);
    std::size_t start = 0;
    while (start < rest.size()) {
      while (start < rest.size() && rest[start] == ' ') {
        ++start;
      }
      const std::size_t end = rest.find(' ', start);
      fields.push_back(rest.substr(start, end == std::string::npos
                                             ? std::string::npos
                                             : end - start));
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
    // fields: state ppid pgrp session ...
    if (fields.size() < 4) {
      continue;
    }
    const pid_t session = static_cast<pid_t>(std::atoll(fields[3].c_str()));
    const pid_t process = static_cast<pid_t>(std::atoll(name.c_str()));
    if (session == leader && process != ::getpid()) {
      ::kill(process, signal_number);
    }
  }
#endif
}

std::size_t count_process_tree(pid_t leader) {
#ifdef __linux__
  std::size_t count = 0;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
    if (ec) {
      break;
    }
    const std::string name = entry.path().filename().string();
    if (name.empty() ||
        !std::all_of(name.begin(), name.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
      continue;
    }
    std::ifstream stat_file(entry.path() / "stat");
    std::string line;
    if (!stat_file || !std::getline(stat_file, line)) {
      continue;
    }
    const std::size_t close_paren = line.rfind(')');
    if (close_paren == std::string::npos) {
      continue;
    }
    std::vector<std::string> fields;
    std::string rest = line.substr(close_paren + 1);
    std::size_t start = 0;
    while (start < rest.size()) {
      while (start < rest.size() && rest[start] == ' ') {
        ++start;
      }
      const std::size_t end = rest.find(' ', start);
      fields.push_back(rest.substr(start, end == std::string::npos
                                             ? std::string::npos
                                             : end - start));
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
    if (fields.size() < 4) {
      continue;
    }
    const std::string& state = fields[0];
    const pid_t pgrp = static_cast<pid_t>(std::atoll(fields[2].c_str()));
    const pid_t session = static_cast<pid_t>(std::atoll(fields[3].c_str()));
    if (state == "Z") {
      continue;
    }
    if (pgrp == leader || session == leader) {
      ++count;
    }
  }
  return count;
#else
  if (leader > 0 && ::kill(-leader, 0) == 0) {
    return 1;
  }
  return 0;
#endif
}

class PosixPtyHost final : public ITerminalHost {
 public:
  PosixPtyHost() = default;
  ~PosixPtyHost() override { shutdown(); }

  PosixPtyHost(const PosixPtyHost&) = delete;
  PosixPtyHost& operator=(const PosixPtyHost&) = delete;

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
    close_descriptors();

    const int columns = std::max(1, options.size.columns);
    const int rows = std::max(1, options.size.rows);
    {
      std::lock_guard<std::mutex> lock(buffer_mutex_);
      vt_.resize(columns, rows);
      vt_.set_scrollback_limit(options.scrollback_limit);
      // xterm.js on the web side answers terminal queries (DA/DSR/CPR).
    }

    int wake_pipe[2] = {-1, -1};
    if (::pipe(wake_pipe) != 0) {
      *err = std::string("pipe failed: ") + std::strerror(errno);
      return false;
    }
    wake_read_ = wake_pipe[0];
    wake_write_ = wake_pipe[1];
    ::fcntl(wake_read_, F_SETFD, FD_CLOEXEC);
    ::fcntl(wake_write_, F_SETFD, FD_CLOEXEC);
    ::fcntl(wake_read_, F_SETFL, ::fcntl(wake_read_, F_GETFL, 0) | O_NONBLOCK);
    ::fcntl(wake_write_, F_SETFL, ::fcntl(wake_write_, F_GETFL, 0) | O_NONBLOCK);

    std::vector<std::string> exec_args;
    if (!options.args.empty() && !options.command.empty()) {
      exec_args.push_back(options.command);
      exec_args.insert(exec_args.end(), options.args.begin(),
                       options.args.end());
    }

    winsize window{};
    window.ws_col = static_cast<unsigned short>(columns);
    window.ws_row = static_cast<unsigned short>(rows);

    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &window);
    if (pid < 0) {
      *err = std::string("forkpty failed: ") + std::strerror(errno);
      close_descriptors();
      return false;
    }
    if (pid == 0) {
      // Child: forkpty already did setsid + TIOCSCTTY + dup2 of the slave.
      if (!options.working_directory.empty() &&
          ::chdir(options.working_directory.c_str()) != 0) {
        ::_exit(127);
      }
      if (!exec_args.empty()) {
        std::vector<char*> argv;
        argv.reserve(exec_args.size() + 1);
        for (auto& arg : exec_args) {
          argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
      }
      if (options.command.empty()) {
        ::execl("/bin/sh", "sh", static_cast<char*>(nullptr));
        ::_exit(127);
      }
      ::execl("/bin/sh", "sh", "-c", options.command.c_str(),
              static_cast<char*>(nullptr));
      ::_exit(127);
    }

    enable_vt_buffer_ = options.enable_vt_buffer;

    master_fd_ = master;
    ::fcntl(master_fd_, F_SETFL,
            ::fcntl(master_fd_, F_GETFL, 0) | O_NONBLOCK);
    child_pid_ = pid;
    requested_exit_.store(-1);
    child_reaped_.store(false);
    exit_code_.store(-1);
    {
      std::lock_guard<std::mutex> lock(event_mutex_);
      events_.clear();
    }
    {
      std::lock_guard<std::mutex> lock(write_mutex_);
      pending_writes_.clear();
    }
    running_.store(true);
    io_thread_ = std::thread(&PosixPtyHost::io_loop, this);
    return true;
  }

  bool write(std::string_view data) override {
    if (!running_.load() || data.empty()) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(write_mutex_);
      std::size_t queued = 0;
      for (const auto& item : pending_writes_) {
        queued += item.size();
      }
      if (queued + data.size() > kMaxPendingWriteBytes) {
        return false;
      }
      pending_writes_.emplace_back(data);
    }
    wake();
    return true;
  }

  bool resize(TerminalSize size) override {
    if (!running_.load() || master_fd_ < 0) {
      return false;
    }
    const int columns = std::max(1, size.columns);
    const int rows = std::max(1, size.rows);
    {
      std::lock_guard<std::mutex> lock(buffer_mutex_);
      vt_.resize(columns, rows);
    }
    winsize window{};
    window.ws_col = static_cast<unsigned short>(columns);
    window.ws_row = static_cast<unsigned short>(rows);
    return ::ioctl(master_fd_, TIOCSWINSZ, &window) == 0;
  }

  bool kill(int exit_code) override {
    if (!running_.load()) {
      return false;
    }
    requested_exit_.store(exit_code);
    signal_process_tree(child_pid_, SIGKILL);
    wake();
    return true;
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
    return count_process_tree(child_pid_);
  }

 private:
  void wake() {
    if (wake_write_ >= 0) {
      const char byte = 'w';
      const ssize_t ignored = ::write(wake_write_, &byte, 1);
      (void)ignored;
    }
  }

  static constexpr std::size_t kMaxEventQueue = 4096;
  static constexpr std::size_t kMaxPendingWriteBytes = 4u * 1024u * 1024u;

  void publish_output(std::string chunk) {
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

  void finalize(int code) {
    exit_code_.store(code);
    running_.store(false);
    {
      std::lock_guard<std::mutex> lock(event_mutex_);
      events_.push_back(TerminalEvent{TerminalEventType::Exit, std::string(),
                                      code});
    }
    event_cv_.notify_all();
  }

  void io_loop() {
    std::string current_write;
    std::size_t write_offset = 0;
    bool child_done = false;
    bool master_closed = false;
    int final_code = -1;
    std::optional<Clock::time_point> child_done_at;

    while (true) {
      if (!child_done) {
        int status = 0;
        const pid_t waited = ::waitpid(child_pid_, &status, WNOHANG);
        if (waited == child_pid_) {
          child_done = true;
          child_reaped_.store(true);
          const int requested = requested_exit_.load();
          final_code =
              requested >= 0 ? requested : decode_wait_status(status);
        } else if (waited < 0 && errno == ECHILD) {
          child_done = true;
          child_reaped_.store(true);
          final_code = requested_exit_.load() >= 0 ? requested_exit_.load()
                                                  : 0;
        }
      }

      if (child_done && !master_closed) {
        // Descendants may keep the slave side open forever; don't block the
        // exit event on them once the shell itself is gone.
        if (!child_done_at.has_value()) {
          child_done_at = Clock::now();
        } else if (Clock::now() - *child_done_at >
                   std::chrono::milliseconds(500)) {
          master_closed = true;
        }
      }

      if (child_done && master_closed) {
        finalize(final_code);
        return;
      }

      {
        std::lock_guard<std::mutex> lock(write_mutex_);
        if (write_offset >= current_write.size()) {
          current_write.clear();
          write_offset = 0;
          if (!pending_writes_.empty()) {
            current_write = std::move(pending_writes_.front());
            pending_writes_.pop_front();
          }
        }
      }

      const bool writing = write_offset < current_write.size();
      pollfd descriptors[2];
      descriptors[0].fd = master_fd_;
      descriptors[0].events = POLLIN | (writing ? POLLOUT : 0);
      descriptors[0].revents = 0;
      descriptors[1].fd = wake_read_;
      descriptors[1].events = POLLIN;
      descriptors[1].revents = 0;

      const int ready =
          ::poll(descriptors, 2, child_done ? 50 : 200);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        finalize(-1);
        return;
      }

      if (descriptors[1].revents & POLLIN) {
        char buffer[64];
        while (::read(wake_read_, buffer, sizeof(buffer)) > 0) {
        }
      }

      if (descriptors[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        while (true) {
          char buffer[16384];
          const ssize_t count = ::read(master_fd_, buffer, sizeof(buffer));
          if (count > 0) {
            publish_output(std::string(buffer, static_cast<std::size_t>(count)));
            continue;
          }
          if (count == 0) {
            master_closed = true;
            break;
          }
          if (errno == EINTR) {
            continue;
          }
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          }
          // EIO on Linux once the slave side is fully closed.
          master_closed = true;
          break;
        }
      }

      if (writing && (descriptors[0].revents & POLLOUT)) {
        const ssize_t written =
            ::write(master_fd_, current_write.data() + write_offset,
                    current_write.size() - write_offset);
        if (written > 0) {
          write_offset += static_cast<std::size_t>(written);
        } else if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                   errno != EINTR) {
          write_offset = current_write.size();  // discard unsendable data
        }
      }
    }
  }

  void shutdown() {
    if (io_thread_.joinable()) {
      if (running_.load()) {
        requested_exit_.store(0);
        signal_process_tree(child_pid_, SIGKILL);
        wake();
      }
      io_thread_.join();
    }
    running_.store(false);
    close_descriptors();
  }

  void close_descriptors() {
    if (master_fd_ >= 0) {
      ::close(master_fd_);
      master_fd_ = -1;
    }
    if (wake_read_ >= 0) {
      ::close(wake_read_);
      wake_read_ = -1;
    }
    if (wake_write_ >= 0) {
      ::close(wake_write_);
      wake_write_ = -1;
    }
    child_pid_ = -1;
  }

  int master_fd_ = -1;
  int wake_read_ = -1;
  int wake_write_ = -1;
  pid_t child_pid_ = -1;

  std::atomic<bool> running_{false};
  std::atomic<int> exit_code_{-1};
  std::atomic<int> requested_exit_{-1};
  std::atomic<bool> child_reaped_{false};
  std::atomic<bool> attached_{true};
  bool enable_vt_buffer_ = true;

  std::thread io_thread_;

  std::mutex write_mutex_;
  std::deque<std::string> pending_writes_;

  std::mutex event_mutex_;
  std::condition_variable event_cv_;
  std::deque<TerminalEvent> events_;

  mutable std::mutex buffer_mutex_;
  VtBuffer vt_;
};

}  // namespace

std::unique_ptr<ITerminalHost> make_terminal_host() {
  return std::make_unique<PosixPtyHost>();
}

}  // namespace kantoku::pty

#endif  // !_WIN32
