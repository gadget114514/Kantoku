#include "core/exec/text.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace kantoku::exec {
namespace {

bool is_valid_utf8(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    std::size_t len = 0;
    if ((c & 0xE0) == 0xC0 && c >= 0xC2) {
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
    } else if ((c & 0xF8) == 0xF0 && c <= 0xF4) {
      len = 4;
    } else {
      return false;
    }
    if (i + len > text.size()) {
      return false;
    }
    for (std::size_t k = 1; k < len; ++k) {
      if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) {
        return false;
      }
    }
    i += len;
  }
  return true;
}

std::string sanitize_utf8_fallback(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      out.push_back(static_cast<char>(c));
      ++i;
      continue;
    }
    std::size_t len = 0;
    if ((c & 0xE0) == 0xC0 && c >= 0xC2) {
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
    } else if ((c & 0xF8) == 0xF0 && c <= 0xF4) {
      len = 4;
    }
    if (len > 0 && i + len <= text.size()) {
      bool ok = true;
      for (std::size_t k = 1; k < len; ++k) {
        if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) {
          ok = false;
          break;
        }
      }
      if (ok) {
        out.append(text.data() + i, len);
        i += len;
        continue;
      }
    }
    out.push_back('?');
    ++i;
  }
  return out;
}

}  // namespace

std::string strip_utf8_bom(std::string_view input) {
  if (input.size() >= 3 && static_cast<unsigned char>(input[0]) == 0xEF &&
      static_cast<unsigned char>(input[1]) == 0xBB &&
      static_cast<unsigned char>(input[2]) == 0xBF) {
    return std::string(input.substr(3));
  }
  return std::string(input);
}

std::string normalize_newlines(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    const char c = input[i];
    if (c == '\r') {
      out.push_back('\n');
      if (i + 1 < input.size() && input[i + 1] == '\n') {
        ++i;
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string ensure_valid_utf8(std::string_view input) {
  if (input.empty() || is_valid_utf8(input)) {
    return std::string(input);
  }
#ifdef _WIN32
  const int wide_len = MultiByteToWideChar(
      CP_ACP, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);
  if (wide_len > 0) {
    std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_ACP, 0, input.data(), static_cast<int>(input.size()),
                        wide.data(), wide_len);
    const int utf8_len = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), wide_len, nullptr, 0, nullptr, nullptr);
    if (utf8_len > 0) {
      std::string converted(static_cast<std::size_t>(utf8_len), '\0');
      WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_len, converted.data(),
                          utf8_len, nullptr, nullptr);
      if (is_valid_utf8(converted)) {
        return converted;
      }
    }
  }
#endif
  return sanitize_utf8_fallback(input);
}

std::string normalize_utf8_output(std::string_view input) {
  return normalize_newlines(ensure_valid_utf8(strip_utf8_bom(input)));
}

std::string truncate_utf8_head(std::string_view input, std::size_t max_bytes) {
  if (input.size() <= max_bytes) {
    return std::string(input);
  }
  std::size_t end = max_bytes;
  while (end > 0 &&
         (static_cast<unsigned char>(input[end]) & 0xC0) == 0x80) {
    --end;
  }
  return std::string(input.substr(0, end));
}

std::string truncate_utf8_tail(std::string_view input, std::size_t max_bytes) {
  if (input.size() <= max_bytes) {
    return std::string(input);
  }
  std::size_t start = input.size() - max_bytes;
  while (start < input.size() &&
         (static_cast<unsigned char>(input[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return std::string(input.substr(start));
}

std::vector<std::string> split_lines(std::string_view input) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= input.size()) {
    const std::size_t end = input.find('\n', start);
    if (end == std::string_view::npos) {
      lines.emplace_back(input.substr(start));
      break;
    }
    lines.emplace_back(input.substr(start, end - start));
    start = end + 1;
  }
  if (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
  return lines;
}

}  // namespace kantoku::exec
