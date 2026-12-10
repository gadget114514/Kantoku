#include "core/supervisor/types.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace kantoku::supervisor {

std::string_view action_kind_name(ActionKind kind) {
  switch (kind) {
    case ActionKind::Tool:
      return "tool";
    case ActionKind::Dispatch:
      return "dispatch";
    case ActionKind::Final:
      return "final";
    case ActionKind::Invalid:
      break;
  }
  return "invalid";
}

nlohmann::json ErrorInfo::to_json() const {
  nlohmann::json value = {
      {"error_class", error_class},
      {"summary", summary},
      {"next_actions", next_actions},
  };
  return value;
}

std::string ErrorInfo::render() const {
  std::ostringstream out;
  out << "ERROR (" << (error_class.empty() ? "unknown" : error_class) << "): "
      << summary;
  if (!next_actions.empty()) {
    out << "\nnext_actions: " << join(next_actions, ", ");
  }
  return out.str();
}

std::string trim(std::string_view text) {
  std::size_t start = 0;
  std::size_t end = text.size();
  while (start < end &&
         std::isspace(static_cast<unsigned char>(text[start])) != 0) {
    ++start;
  }
  while (end > start &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string(text.substr(start, end - start));
}

std::string lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

std::string truncate_bytes(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string(text);
  }
  std::size_t cut = max_bytes;
  // Do not split a UTF-8 continuation byte.
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  return std::string(text.substr(0, cut)) + "\n... [truncated]";
}

std::string join(const std::vector<std::string>& parts,
                 std::string_view separator) {
  std::string result;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      result += separator;
    }
    result += parts[i];
  }
  return result;
}

}  // namespace kantoku::supervisor
