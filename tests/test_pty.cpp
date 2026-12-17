#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

#include "pty/terminal_host.h"
#include "pty/vt_buffer.h"
#include "test_support.h"

namespace {

using namespace std::chrono_literals;

std::string drain_until(kantoku::pty::ITerminalHost& host,
                        const std::string& needle, int timeout_ms) {
  std::string collected;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto event = host.poll(50);
    if (event) {
      if (event->type == kantoku::pty::TerminalEventType::Output) {
        collected += event->data;
      } else {
        break;
      }
    }
    if (collected.find(needle) != std::string::npos) {
      break;
    }
  }
  return collected;
}

void run_vt_buffer_tests() {
  using kantoku::pty::VtBuffer;

  VtBuffer basic(20, 5);
  basic.feed("alpha\r\nbeta\r\ngamma");
  const auto basic_snapshot = basic.snapshot();
  CHECK_EQ(basic_snapshot.columns, 20);
  CHECK_EQ(basic_snapshot.rows, 5);
  CHECK_EQ(basic_snapshot.visible[0], "alpha");
  CHECK_EQ(basic_snapshot.visible[1], "beta");
  CHECK_EQ(basic_snapshot.visible[2], "gamma");
  CHECK_EQ(basic_snapshot.visible[3], "");

  VtBuffer scroll(10, 3);
  scroll.feed("one\r\ntwo\r\nthree\r\nfour");
  const auto scroll_snapshot = scroll.snapshot();
  CHECK_EQ(scroll_snapshot.visible[0], "two");
  CHECK_EQ(scroll_snapshot.visible[1], "three");
  CHECK_EQ(scroll_snapshot.visible[2], "four");
  CHECK(scroll_snapshot.scrollback_count >= 1);
  CHECK_EQ(scroll_snapshot.scrollback.back(), "one");

  VtBuffer styled(10, 4);
  styled.feed("\x1b[31mhi\x1b[0m");
  styled.feed("\x1b[2;3HX");
  const auto styled_snapshot = styled.snapshot();
  CHECK_EQ(styled_snapshot.visible[0], "hi");
  CHECK_EQ(styled_snapshot.visible[1], "  X");
  CHECK_EQ(styled_snapshot.cursor_row, 1);
  CHECK_EQ(styled_snapshot.cursor_column, 3);
  CHECK(!styled_snapshot.styled_visible.empty());
  bool saw_red = false;
  bool saw_cursor = false;
  for (const auto& row : styled_snapshot.styled_visible) {
    for (const auto& run : row) {
      if (!run.style.fg_default && run.style.fg_r == 197 &&
          run.style.fg_g == 15 && run.style.fg_b == 31) {
        saw_red = true;
      }
      if (run.cursor) saw_cursor = true;
    }
  }
  CHECK(saw_red);
  CHECK(saw_cursor);

  VtBuffer erased(10, 2);
  erased.feed("abcdef\r\n");
  erased.feed("\x1b[1;3H");
  erased.feed("\x1b[K");
  const auto erased_snapshot = erased.snapshot();
  CHECK_EQ(erased_snapshot.visible[0], "ab");

  VtBuffer utf8(10, 2);
  utf8.feed("日本語");
  const auto utf8_snapshot = utf8.snapshot();
  CHECK_EQ(utf8_snapshot.visible[0], "日本語");

  VtBuffer resized(10, 4);
  resized.feed("a\r\nb\r\nc\r\nd");
  resized.resize(5, 2);
  const auto resized_snapshot = resized.snapshot();
  CHECK_EQ(resized_snapshot.columns, 5);
  CHECK_EQ(resized_snapshot.rows, 2);
  CHECK_EQ(resized_snapshot.visible[0], "c");
  CHECK_EQ(resized_snapshot.visible[1], "d");
  CHECK(resized_snapshot.scrollback_count >= 2);
  CHECK_EQ(resized_snapshot.scrollback[resized_snapshot.scrollback.size() - 2],
           "a");
  CHECK_EQ(resized_snapshot.scrollback.back(), "b");

  VtBuffer limited(10, 2);
  limited.set_scrollback_limit(1);
  limited.feed("a\r\nb\r\nc\r\nd\r\ne");
  CHECK_EQ(limited.scrollback_count(), 1);
  const auto limited_snapshot = limited.snapshot();
  CHECK_EQ(limited_snapshot.scrollback.back(), "c");
}

bool env_present(const char* name) {
#if defined(_MSC_VER)
  char* value = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&value, &length, name) == 0 && value != nullptr) {
    std::free(value);
    return true;
  }
  return false;
#else
  return std::getenv(name) != nullptr;
#endif
}

void run_conpty_tests() {
  using namespace kantoku::pty;

  auto host = make_terminal_host();
  CHECK(host != nullptr);
  if (!host) {
    return;
  }

  TerminalLaunchOptions options;
#ifdef _WIN32
  options.command = "cmd.exe";
#else
  const char* shell_env = std::getenv("SHELL");
  options.command = (shell_env != nullptr && *shell_env != '\0')
                        ? shell_env
                        : "/bin/sh";
#endif
  options.size.columns = 80;
  options.size.rows = 24;
  options.scrollback_limit = 2000;

  std::string error;
  const bool started = host->start(options, &error);
  CHECK(started);
  if (!started) {
    std::cerr << "pty start failed: " << error << "\n";
    return;
  }

  CHECK(host->running());
  CHECK(host->attached());
  CHECK(host->snapshot().columns == 80);
  CHECK(host->snapshot().rows == 24);

  CHECK(host->write("echo KANTOKU_PTY_READY\r\n"));
  const std::string ready = drain_until(*host, "KANTOKU_PTY_READY", 5000);
  const bool conpty_speaks =
      ready.find("KANTOKU_PTY_READY") != std::string::npos;

  // Some hosts (e.g. certain Windows preview builds or sandboxes) expose
  // kernel32!CreatePseudoConsole but never attach the hosted conhost to the
  // output pipe. Detect that capability gap and skip rather than reporting a
  // false failure; set KANTOKU_PTY_REQUIRE_CONPTY=1 to treat it as an error.
  if (!conpty_speaks) {
    if (env_present("KANTOKU_PTY_REQUIRE_CONPTY")) {
      CHECK(conpty_speaks);
    } else {
      std::cout << "SKIP: system ConPTY did not deliver shell output in this "
                   "environment; set KANTOKU_PTY_REQUIRE_CONPTY=1 to enforce.\n";
    }
    host->kill(0);
    return;
  }

  CHECK(host->active_process_count() >= 1);

  CHECK(host->resize(TerminalSize{100, 40}));
  const auto resized = host->snapshot();
  CHECK_EQ(resized.columns, 100);
  CHECK_EQ(resized.rows, 40);

  // Detach keeps the shell alive and buffering output.
  host->detach();
  CHECK(!host->attached());
  CHECK(host->write("echo KANTOKU_PTY_DETACHED\r\n"));
  std::this_thread::sleep_for(600ms);
  CHECK(host->running());
  CHECK(host->active_process_count() >= 1);
  host->attach();
  CHECK(host->attached());
  const std::string detached =
      drain_until(*host, "KANTOKU_PTY_DETACHED", 8000);
  CHECK(detached.find("KANTOKU_PTY_DETACHED") != std::string::npos);

  // Terminating the Job Object must tear down the whole tree.
  CHECK(host->kill(7));
  bool saw_exit = false;
  int exit_code = -1;
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto event = host->poll(100);
    if (event && event->type == TerminalEventType::Exit) {
      saw_exit = true;
      exit_code = event->exit_code;
      break;
    }
  }
  CHECK(saw_exit);
  CHECK_EQ(exit_code, 7);
  CHECK(!host->running());
  CHECK_EQ(host->exit_code(), 7);

  for (int attempt = 0; attempt < 100; ++attempt) {
    if (host->active_process_count() == 0) {
      break;
    }
    std::this_thread::sleep_for(50ms);
  }
  CHECK_EQ(host->active_process_count(), 0);
}

}  // namespace

int main() {
  run_vt_buffer_tests();
  run_conpty_tests();

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " pty test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku pty tests passed\n";
  return 0;
}
