#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kantoku::tui {

enum class KeyType {
  Unknown,
  Character,
  Enter,
  Escape,
  Backspace,
  Tab,
  BackTab,
  Up,
  Down,
  Left,
  Right,
  Home,
  End,
  PageUp,
  PageDown,
  Delete,
  Insert,
  Control,
  Resize,
};

struct KeyEvent {
  KeyType type = KeyType::Unknown;
  // UTF-8 text for Character keys.
  std::string text;
  // Uppercase letter for Control keys ('A'..'Z').
  char control = 0;
  bool alt = false;
  bool shift = false;
  bool ctrl = false;
  // Dimensions for Resize keys.
  int width = 0;
  int height = 0;
};

bool is_control(const KeyEvent& key, char letter);
std::string key_name(const KeyEvent& key);

// Incremental parser for terminal input bytes.  Escape sequences split across
// reads are kept in an internal buffer until their final byte arrives.
class KeyParser {
 public:
  std::vector<KeyEvent> feed(std::string_view bytes);
  // Interprets a lone Escape (e.g. the Escape key) without waiting for more
  // bytes.  Only flushes when the pending buffer is exactly one ESC.
  std::vector<KeyEvent> flush_lone_escape();
  bool has_pending() const { return !pending_.empty(); }
  void reset() { pending_.clear(); }

 private:
  std::string pending_;
};

// Convenience for tests: parses a complete byte sequence.
std::vector<KeyEvent> parse_keys(std::string_view bytes);

}  // namespace kantoku::tui
