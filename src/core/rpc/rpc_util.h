#pragma once

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"
#include "core/session/session.h"
#include "platform/platform.h"

namespace kantoku::rpc {

inline nlohmann::json usage_to_json(const llm::Usage& usage) {
  return {{"inputTokens", usage.input_tokens},
          {"outputTokens", usage.output_tokens},
          {"cacheReadTokens", usage.cache_read_input_tokens},
          {"cacheWriteTokens", usage.cache_creation_input_tokens},
          {"totalTokens", usage.total_tokens()}};
}

inline nlohmann::json usage_totals_to_json(const session::UsageTotals& totals) {
  return {{"inputTokens", totals.inputTokens},
          {"outputTokens", totals.outputTokens},
          {"cacheReadTokens", totals.cacheReadTokens},
          {"cacheWriteTokens", totals.cacheWriteTokens},
          {"totalTokens", totals.total_tokens()},
          {"cost", totals.cost},
          {"costKnown", totals.costKnown}};
}

// Locates `<data-dir>/sessions/<ts>_<session-id>.jsonl`.  An empty id selects
// the most recent session.  Returns an empty path when nothing matches.
inline std::filesystem::path find_session_file(
    const std::filesystem::path& data_dir, const std::string& id) {
  const std::filesystem::path directory = session::sessions_directory(data_dir);
  std::error_code code;
  if (!std::filesystem::is_directory(directory, code)) {
    return {};
  }
  std::vector<std::filesystem::path> exact;
  std::vector<std::filesystem::path> partial;
  for (const auto& item : std::filesystem::directory_iterator(directory, code)) {
    if (code) {
      break;
    }
    if (!item.is_regular_file(code) || item.path().extension() != ".jsonl") {
      continue;
    }
    const std::string filename = platform::path_to_utf8(item.path().filename());
    if (id.empty()) {
      partial.push_back(item.path());
      continue;
    }
    const std::size_t position = filename.find(id);
    if (position == std::string::npos) {
      continue;
    }
    // Prefer `<ts>_<id>.jsonl` over a prefix match such as sess_1 in sess_10.
    const bool exact_match =
        position + id.size() + 6 == filename.size() &&
        (position == 0 || filename[position - 1] == '_');
    (exact_match ? exact : partial).push_back(item.path());
  }
  std::vector<std::filesystem::path>& matches =
      exact.empty() ? partial : exact;
  if (matches.empty()) {
    return {};
  }
  std::sort(matches.begin(), matches.end());
  return matches.back();
}

}  // namespace kantoku::rpc
