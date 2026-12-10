#include "tui/terminal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "platform/platform.h"
#include "tui/input.h"

namespace kantoku::tui {
namespace {

KeyEvent make_key(KeyType type, bool ctrl = false, bool alt = false,
                  bool shift = false) {
  KeyEvent key;
  key.type = type;
  key.ctrl = ctrl;
  key.alt = alt;
  key.shift = shift;
  return key;
}

KeyEvent make_control(char letter, bool ctrl = true, bool alt = false) {
  KeyEvent key;
  key.type = KeyType::Control;
  key.control = letter;
  key.ctrl = ctrl;
  key.alt = alt;
  return key;
}

}  // namespace

class WindowsTerminal : public Terminal {
 public:
  bool start(std::string* error) override {
    output_ = GetStdHandle(STD_OUTPUT_HANDLE);
    input_ = GetStdHandle(STD_INPUT_HANDLE);
    if (output_ == INVALID_HANDLE_VALUE || input_ == INVALID_HANDLE_VALUE) {
      if (error) *error = "console handles are not available";
      return false;
    }
    if (!GetConsoleMode(output_, &saved_output_mode_)) {
      if (error) *error = "stdout is not a console (the TUI needs a terminal)";
      return false;
    }
    if (!GetConsoleMode(input_, &saved_input_mode_)) {
      if (error) *error = "stdin is not a console (the TUI needs a terminal)";
      return false;
    }

    DWORD output_mode = saved_output_mode_ | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                        DISABLE_NEWLINE_AUTO_RETURN;
    if (!SetConsoleMode(output_, output_mode)) {
      if (error) {
        *error = "unable to enable Virtual Terminal processing on stdout";
      }
      return false;
    }

    DWORD input_mode = saved_input_mode_;
    input_mode &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
                    ENABLE_PROCESSED_INPUT | ENABLE_QUICK_EDIT_MODE);
    input_mode |= ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    if (!SetConsoleMode(input_, input_mode)) {
      SetConsoleMode(output_, saved_output_mode_);
      if (error) *error = "unable to switch stdin into raw mode";
      return false;
    }
    running_ = true;
    return true;
  }

  void stop() override {
    if (!running_) {
      return;
    }
    SetConsoleMode(input_, saved_input_mode_);
    SetConsoleMode(output_, saved_output_mode_);
    running_ = false;
  }

  bool running() const override { return running_; }

  TerminalSize size() const override {
    TerminalSize result;
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (GetConsoleScreenBufferInfo(output_, &info)) {
      result.columns = std::max(1, static_cast<int>(info.srWindow.Right -
                                                   info.srWindow.Left + 1));
      result.rows = std::max(
          1, static_cast<int>(info.srWindow.Bottom - info.srWindow.Top + 1));
    }
    return result;
  }

  bool write(std::string_view data) override {
    const std::wstring wide = kantoku::platform::utf8_to_wide(data);
    std::size_t offset = 0;
    while (offset < wide.size()) {
      DWORD written = 0;
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(wide.size() - offset, 8192));
      if (!WriteConsoleW(output_, wide.c_str() + offset, chunk, &written,
                         nullptr)) {
        // Redirected output: fall back to raw bytes.
        DWORD bytes_written = 0;
        return WriteFile(output_, data.data(),
                         static_cast<DWORD>(data.size()), &bytes_written,
                         nullptr) != 0;
      }
      offset += written;
      if (written == 0) {
        break;
      }
    }
    return true;
  }

  std::optional<KeyEvent> read_key(int timeout_ms) override {
    if (!pending_.empty()) {
      KeyEvent key = std::move(pending_.front());
      pending_.pop_front();
      return key;
    }
    if (!running_) {
      return std::nullopt;
    }
    const DWORD wait = WaitForSingleObject(
        input_, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
    if (wait != WAIT_OBJECT_0) {
      return std::nullopt;
    }

    std::vector<INPUT_RECORD> records(64);
    DWORD read = 0;
    if (!ReadConsoleInputW(input_, records.data(),
                           static_cast<DWORD>(records.size()), &read)) {
      return std::nullopt;
    }
    for (DWORD i = 0; i < read; ++i) {
      const INPUT_RECORD& record = records[i];
      if (record.EventType == WINDOW_BUFFER_SIZE_EVENT) {
        const TerminalSize current = size();
        KeyEvent key;
        key.type = KeyType::Resize;
        key.width = current.columns;
        key.height = current.rows;
        pending_.push_back(std::move(key));
      } else if (record.EventType == KEY_EVENT) {
        if (record.Event.KeyEvent.bKeyDown) {
          auto key = translate(record.Event.KeyEvent);
          if (key.has_value()) {
            pending_.push_back(std::move(*key));
          }
        }
      }
    }
    if (pending_.empty()) {
      return std::nullopt;
    }
    KeyEvent key = std::move(pending_.front());
    pending_.pop_front();
    return key;
  }

 private:
  std::optional<KeyEvent> translate(const KEY_EVENT_RECORD& record) {
    const bool ctrl = (record.dwControlKeyState &
                       (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    const bool alt =
        (record.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
    const bool shift = (record.dwControlKeyState & SHIFT_PRESSED) != 0;
    const WORD virtual_key = record.wVirtualKeyCode;
    const wchar_t character = record.uChar.UnicodeChar;

    switch (virtual_key) {
      case VK_RETURN:
        return make_key(KeyType::Enter, ctrl, alt, shift);
      case VK_ESCAPE:
        return make_key(KeyType::Escape, ctrl, alt, shift);
      case VK_BACK:
        return make_key(KeyType::Backspace, ctrl, alt, shift);
      case VK_TAB:
        return make_key(shift ? KeyType::BackTab : KeyType::Tab, ctrl, alt,
                        shift);
      case VK_UP:
        return make_key(KeyType::Up, ctrl, alt, shift);
      case VK_DOWN:
        return make_key(KeyType::Down, ctrl, alt, shift);
      case VK_LEFT:
        return make_key(KeyType::Left, ctrl, alt, shift);
      case VK_RIGHT:
        return make_key(KeyType::Right, ctrl, alt, shift);
      case VK_HOME:
        return make_key(KeyType::Home, ctrl, alt, shift);
      case VK_END:
        return make_key(KeyType::End, ctrl, alt, shift);
      case VK_PRIOR:
        return make_key(KeyType::PageUp, ctrl, alt, shift);
      case VK_NEXT:
        return make_key(KeyType::PageDown, ctrl, alt, shift);
      case VK_DELETE:
        return make_key(KeyType::Delete, ctrl, alt, shift);
      case VK_INSERT:
        return make_key(KeyType::Insert, ctrl, alt, shift);
      default:
        break;
    }

    if (ctrl && virtual_key >= 'A' && virtual_key <= 'Z') {
      return make_control(static_cast<char>(virtual_key), true, alt);
    }

    if (character == 0) {
      return std::nullopt;
    }

    // Combine UTF-16 surrogate halves from consecutive records.
    if (character >= 0xD800 && character <= 0xDBFF) {
      pending_high_surrogate_ = character;
      return std::nullopt;
    }
    char32_t codepoint = character;
    if (character >= 0xDC00 && character <= 0xDFFF) {
      if (pending_high_surrogate_ == 0) {
        return std::nullopt;
      }
      codepoint = 0x10000 +
                  ((static_cast<char32_t>(pending_high_surrogate_) - 0xD800)
                   << 10) +
                  (static_cast<char32_t>(character) - 0xDC00);
      pending_high_surrogate_ = 0;
    }

    if (codepoint < 0x20 || codepoint == 0x7F) {
      if (codepoint == '\r') {
        return make_key(KeyType::Enter, ctrl, alt, shift);
      }
      if (codepoint == '\n') {
        return make_control('J', true, alt);
      }
      if (codepoint == '\t') {
        return make_key(KeyType::Tab, ctrl, alt, shift);
      }
      if (codepoint == 0x08) {
        return make_key(KeyType::Backspace, ctrl, alt, shift);
      }
      if (codepoint >= 1 && codepoint <= 26) {
        return make_control(static_cast<char>('A' + codepoint - 1), true, alt);
      }
      return std::nullopt;
    }

    KeyEvent key;
    key.type = KeyType::Character;
    key.text = kantoku::platform::wide_to_utf8(
        std::wstring(1, static_cast<wchar_t>(character)));
    if (codepoint > 0xFFFF) {
      // Encode the combined surrogate pair ourselves.
      std::string encoded;
      encoded.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
      encoded.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
      encoded.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
      encoded.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
      key.text = std::move(encoded);
    }
    key.ctrl = ctrl;
    key.alt = alt;
    key.shift = shift;
    return key;
  }

  HANDLE input_ = INVALID_HANDLE_VALUE;
  HANDLE output_ = INVALID_HANDLE_VALUE;
  DWORD saved_input_mode_ = 0;
  DWORD saved_output_mode_ = 0;
  bool running_ = false;
  std::deque<KeyEvent> pending_;
  wchar_t pending_high_surrogate_ = 0;
};

std::unique_ptr<Terminal> make_terminal() {
  return std::make_unique<WindowsTerminal>();
}

}  // namespace kantoku::tui
