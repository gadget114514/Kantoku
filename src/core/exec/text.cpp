#include "core/exec/text.h"

namespace kantoku::exec {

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

std::string normalize_utf8_output(std::string_view input) {
  return normalize_newlines(strip_utf8_bom(input));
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
