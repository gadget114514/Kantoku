#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace kantoku::exec {

struct JsonUtf8Issue {
  std::string path;       // e.g. "messages[3].content"
  std::size_t index = 0;  // byte index inside that string
  unsigned char byte = 0;
  std::string snippet;    // sanitized context around the bad byte
};

// Walks the JSON tree and returns the first string with invalid UTF-8.
// `path` is prefixed to the reported path (defaults to "$").
std::optional<JsonUtf8Issue> find_invalid_utf8(
    const nlohmann::json& value, std::string_view path = "$");

// Human-readable one-line description: path, byte index and byte value.
std::string describe_utf8_issue(const JsonUtf8Issue& issue);

// Dumps JSON with invalid UTF-8 replaced (never throws) and reports the first
// invalid string through `warning` when one exists.
std::string dump_json_with_diagnostics(const nlohmann::json& value,
                                       std::string_view context,
                                       std::string* warning = nullptr);

}  // namespace kantoku::exec
