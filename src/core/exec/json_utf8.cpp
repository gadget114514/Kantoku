#include "core/exec/json_utf8.h"

#include <cstdio>
#include <string>

#include "core/exec/text.h"

namespace kantoku::exec {
namespace {

struct InvalidByte {
  std::size_t index = 0;
  unsigned char byte = 0;
};

std::optional<InvalidByte> find_invalid_byte(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    std::size_t len = 0;
    if (c >= 0xC2 && c <= 0xDF) {
      len = 2;
    } else if (c == 0xE0) {
      len = 3;
      if (i + 1 >= text.size() ||
          static_cast<unsigned char>(text[i + 1]) < 0xA0) {
        return InvalidByte{i, c};
      }
    } else if (c >= 0xE1 && c <= 0xEC) {
      len = 3;
    } else if (c == 0xED) {
      len = 3;
      if (i + 1 >= text.size() ||
          static_cast<unsigned char>(text[i + 1]) > 0x9F) {
        return InvalidByte{i, c};
      }
    } else if (c >= 0xEE && c <= 0xEF) {
      len = 3;
    } else if (c == 0xF0) {
      len = 4;
      if (i + 1 >= text.size() ||
          static_cast<unsigned char>(text[i + 1]) < 0x90) {
        return InvalidByte{i, c};
      }
    } else if (c >= 0xF1 && c <= 0xF3) {
      len = 4;
    } else if (c == 0xF4) {
      len = 4;
      if (i + 1 >= text.size() ||
          static_cast<unsigned char>(text[i + 1]) > 0x8F) {
        return InvalidByte{i, c};
      }
    } else {
      return InvalidByte{i, c};
    }
    if (i + len > text.size()) {
      return InvalidByte{i, c};
    }
    for (std::size_t k = 1; k < len; ++k) {
      const unsigned char next = static_cast<unsigned char>(text[i + k]);
      if ((next & 0xC0) != 0x80) {
        return InvalidByte{i + k, next};
      }
    }
    i += len;
  }
  return std::nullopt;
}

bool identifier_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-';
}

std::string child_path(std::string_view base, std::string_view key) {
  std::string path(base);
  bool simple = !key.empty();
  for (const char c : key) {
    if (!identifier_char(c)) {
      simple = false;
      break;
    }
  }
  if (simple) {
    path.push_back('.');
    path.append(key);
  } else {
    path += "[\"";
    for (const char c : key) {
      if (c == '"' || c == '\\') {
        path.push_back('\\');
      }
      path.push_back(c);
    }
    path += "\"]";
  }
  return path;
}

std::string array_path(std::string_view base, std::size_t index) {
  return std::string(base) + "[" + std::to_string(index) + "]";
}

std::string snippet_around(std::string_view text, std::size_t index) {
  constexpr std::size_t kRadius = 32;
  const std::size_t start = index > kRadius ? index - kRadius : 0;
  const std::size_t end = std::min(text.size(), index + kRadius);
  std::string snippet = ensure_valid_utf8(text.substr(start, end - start));
  for (char& c : snippet) {
    if (c == '\n' || c == '\r' || c == '\t') {
      c = ' ';
    }
  }
  return snippet;
}

std::optional<JsonUtf8Issue> walk(const nlohmann::json& value,
                                  const std::string& path) {
  if (value.is_string()) {
    const std::string& text = value.get_ref<const std::string&>();
    if (auto invalid = find_invalid_byte(text)) {
      JsonUtf8Issue issue;
      issue.path = path;
      issue.index = invalid->index;
      issue.byte = invalid->byte;
      issue.snippet = snippet_around(text, invalid->index);
      return issue;
    }
    return std::nullopt;
  }
  if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (auto issue = walk(it.value(), child_path(path, it.key()))) {
        return issue;
      }
    }
    return std::nullopt;
  }
  if (value.is_array()) {
    for (std::size_t i = 0; i < value.size(); ++i) {
      if (auto issue = walk(value.at(i), array_path(path, i))) {
        return issue;
      }
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<JsonUtf8Issue> find_invalid_utf8(
    const nlohmann::json& value, std::string_view path) {
  return walk(value, path.empty() ? std::string("$") : std::string(path));
}

std::string describe_utf8_issue(const JsonUtf8Issue& issue) {
  char byte_text[8]{};
  std::snprintf(byte_text, sizeof(byte_text), "0x%02X",
                static_cast<unsigned int>(issue.byte));
  std::string description = "invalid UTF-8 at " + issue.path + " (byte " +
                            std::to_string(issue.index) + ": " + byte_text + ")";
  if (!issue.snippet.empty()) {
    description += " near \"" + issue.snippet + "\"";
  }
  return description;
}

std::string dump_json_with_diagnostics(const nlohmann::json& value,
                                       std::string_view context,
                                       std::string* warning) {
  if (warning != nullptr) {
    warning->clear();
    if (auto issue = find_invalid_utf8(value)) {
      *warning = std::string(context) + ": " + describe_utf8_issue(*issue);
    }
  }
  return value.dump(-1, ' ', false,
                    nlohmann::json::error_handler_t::replace);
}

}  // namespace kantoku::exec
