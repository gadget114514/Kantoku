#include "tui/input.h"

#include <algorithm>
#include <cctype>
#include <optional>

#include "tui/screen.h"

namespace kantoku::tui {
namespace {

enum class ParseResult { Ok, Incomplete, Invalid };

KeyEvent make_character(std::string text, bool alt = false) {
  KeyEvent key;
  key.type = KeyType::Character;
  key.text = std::move(text);
  key.alt = alt;
  return key;
}

KeyEvent make_control(char letter, bool alt = false, bool ctrl = true) {
  KeyEvent key;
  key.type = KeyType::Control;
  key.control = static_cast<char>(std::toupper(static_cast<unsigned char>(letter)));
  key.alt = alt;
  key.ctrl = ctrl;
  return key;
}

void apply_modifier(KeyEvent& key, int modifier) {
  if (modifier < 2) {
    return;
  }
  const int bits = modifier - 1;
  key.shift = (bits & 1) != 0;
  key.alt = (bits & 2) != 0;
  key.ctrl = (bits & 4) != 0;
}

std::vector<int> parse_parameters(std::string_view text) {
  std::vector<int> values;
  int current = 0;
  bool has_digits = false;
  for (char ch : text) {
    if (ch >= '0' && ch <= '9') {
      current = current * 10 + (ch - '0');
      has_digits = true;
    } else if (ch == ';') {
      values.push_back(has_digits ? current : 0);
      current = 0;
      has_digits = false;
    }
  }
  if (has_digits) {
    values.push_back(current);
  }
  return values;
}

int modifier_from(const std::vector<int>& parameters) {
  if (parameters.size() >= 2) {
    return parameters[1];
  }
  return 0;
}

ParseResult parse_csi(std::string_view sequence, KeyEvent& key) {
  // sequence excludes the leading ESC[ and the final byte.
  const char final_byte = sequence.empty() ? '\0' : sequence.back();
  const std::string_view body = sequence.substr(0, sequence.size() - 1);
  const std::vector<int> parameters = parse_parameters(body);
  apply_modifier(key, modifier_from(parameters));

  switch (final_byte) {
    case 'A':
      key.type = KeyType::Up;
      return ParseResult::Ok;
    case 'B':
      key.type = KeyType::Down;
      return ParseResult::Ok;
    case 'C':
      key.type = KeyType::Right;
      return ParseResult::Ok;
    case 'D':
      key.type = KeyType::Left;
      return ParseResult::Ok;
    case 'H':
      key.type = KeyType::Home;
      return ParseResult::Ok;
    case 'F':
      key.type = KeyType::End;
      return ParseResult::Ok;
    case 'Z':
      key.type = KeyType::BackTab;
      key.shift = true;
      return ParseResult::Ok;
    case '~': {
      const int number = parameters.empty() ? 0 : parameters[0];
      switch (number) {
        case 1:
        case 7:
          key.type = KeyType::Home;
          return ParseResult::Ok;
        case 2:
          key.type = KeyType::Insert;
          return ParseResult::Ok;
        case 3:
          key.type = KeyType::Delete;
          return ParseResult::Ok;
        case 4:
        case 8:
          key.type = KeyType::End;
          return ParseResult::Ok;
        case 5:
          key.type = KeyType::PageUp;
          return ParseResult::Ok;
        case 6:
          key.type = KeyType::PageDown;
          return ParseResult::Ok;
        default:
          key.type = KeyType::Unknown;
          return ParseResult::Ok;
      }
    }
    default:
      key.type = KeyType::Unknown;
      return ParseResult::Ok;
  }
}

ParseResult parse_one(std::string_view text, KeyEvent& key, std::size_t& used) {
  if (text.empty()) {
    return ParseResult::Incomplete;
  }
  const unsigned char first = static_cast<unsigned char>(text[0]);

  if (first == 0x1B) {
    if (text.size() == 1) {
      return ParseResult::Incomplete;
    }
    const unsigned char second = static_cast<unsigned char>(text[1]);
    if (second == '[') {
      std::size_t index = 2;
      while (index < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        if (byte >= 0x40 && byte <= 0x7E) {
          break;
        }
        ++index;
      }
      if (index >= text.size()) {
        return ParseResult::Incomplete;
      }
      const ParseResult result = parse_csi(text.substr(2, index - 1), key);
      used = index + 1;
      return result;
    }
    if (second == 'O') {
      if (text.size() < 3) {
        return ParseResult::Incomplete;
      }
      used = 3;
      switch (text[2]) {
        case 'A':
          key.type = KeyType::Up;
          return ParseResult::Ok;
        case 'B':
          key.type = KeyType::Down;
          return ParseResult::Ok;
        case 'C':
          key.type = KeyType::Right;
          return ParseResult::Ok;
        case 'D':
          key.type = KeyType::Left;
          return ParseResult::Ok;
        case 'H':
          key.type = KeyType::Home;
          return ParseResult::Ok;
        case 'F':
          key.type = KeyType::End;
          return ParseResult::Ok;
        default:
          key.type = KeyType::Unknown;
          return ParseResult::Ok;
      }
    }
    if (second == 0x1B) {
      key.type = KeyType::Escape;
      used = 1;
      return ParseResult::Ok;
    }
    // Alt + key.
    const Utf8Glyph glyph = decode_utf8_at(text, 1);
    if (glyph.bytes == 0) {
      return ParseResult::Incomplete;
    }
    used = 1 + static_cast<std::size_t>(glyph.bytes);
    if (glyph.codepoint < 0x20 || glyph.codepoint == 0x7F) {
      key = make_control(static_cast<char>('A' + (glyph.codepoint - 1)), true);
    } else {
      key = make_character(encode_utf8(glyph.codepoint), true);
    }
    return ParseResult::Ok;
  }

  if (first == '\r') {
    key.type = KeyType::Enter;
    used = 1;
    return ParseResult::Ok;
  }
  if (first == '\n') {
    key = make_control('J');
    used = 1;
    return ParseResult::Ok;
  }
  if (first == '\t') {
    key.type = KeyType::Tab;
    used = 1;
    return ParseResult::Ok;
  }
  if (first == 0x08 || first == 0x7F) {
    key.type = KeyType::Backspace;
    used = 1;
    return ParseResult::Ok;
  }
  if (first < 0x20) {
    key = make_control(static_cast<char>('A' + (first - 1)));
    used = 1;
    return ParseResult::Ok;
  }

  const Utf8Glyph glyph = decode_utf8_at(text, 0);
  if (glyph.bytes == 0) {
    return ParseResult::Incomplete;
  }
  key = make_character(encode_utf8(glyph.codepoint));
  used = static_cast<std::size_t>(glyph.bytes);
  return ParseResult::Ok;
}

}  // namespace

bool is_control(const KeyEvent& key, char letter) {
  return key.type == KeyType::Control && key.control ==
                                            std::toupper(
                                                static_cast<unsigned char>(letter));
}

std::string key_name(const KeyEvent& key) {
  switch (key.type) {
    case KeyType::Character:
      return key.text;
    case KeyType::Enter:
      return "Enter";
    case KeyType::Escape:
      return "Escape";
    case KeyType::Backspace:
      return "Backspace";
    case KeyType::Tab:
      return "Tab";
    case KeyType::BackTab:
      return "BackTab";
    case KeyType::Up:
      return "Up";
    case KeyType::Down:
      return "Down";
    case KeyType::Left:
      return "Left";
    case KeyType::Right:
      return "Right";
    case KeyType::Home:
      return "Home";
    case KeyType::End:
      return "End";
    case KeyType::PageUp:
      return "PageUp";
    case KeyType::PageDown:
      return "PageDown";
    case KeyType::Delete:
      return "Delete";
    case KeyType::Insert:
      return "Insert";
    case KeyType::Control:
      return std::string("Ctrl+") + key.control;
    case KeyType::Resize:
      return "Resize";
    case KeyType::Unknown:
      return "Unknown";
  }
  return "Unknown";
}

std::vector<KeyEvent> KeyParser::feed(std::string_view bytes) {
  pending_ += bytes;
  std::vector<KeyEvent> keys;
  std::size_t position = 0;
  while (position < pending_.size()) {
    KeyEvent key;
    std::size_t used = 0;
    const ParseResult result =
        parse_one(std::string_view(pending_).substr(position), key, used);
    if (result == ParseResult::Incomplete) {
      break;
    }
    if (result == ParseResult::Ok && used > 0) {
      keys.push_back(std::move(key));
    }
    position += used > 0 ? used : 1;
  }
  pending_.erase(0, position);
  return keys;
}

std::vector<KeyEvent> KeyParser::flush_lone_escape() {
  if (pending_ == "\x1b") {
    pending_.clear();
    KeyEvent key;
    key.type = KeyType::Escape;
    return {key};
  }
  return {};
}

std::vector<KeyEvent> parse_keys(std::string_view bytes) {
  KeyParser parser;
  std::vector<KeyEvent> keys = parser.feed(bytes);
  std::vector<KeyEvent> flushed = parser.flush_lone_escape();
  keys.insert(keys.end(), flushed.begin(), flushed.end());
  return keys;
}

}  // namespace kantoku::tui
