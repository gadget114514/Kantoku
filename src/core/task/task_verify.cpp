#include "core/task/task.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <regex>
#include <sstream>

namespace kantoku::task {
namespace {

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

std::optional<std::time_t> parse_iso8601(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::tm utc{};
  std::istringstream stream{std::string(text)};
  stream >> std::get_time(&utc, "%Y-%m-%dT%H:%M:%S");
  if (stream.fail()) {
    return std::nullopt;
  }
#ifdef _WIN32
  const std::time_t value = _mkgmtime(&utc);
#else
  const std::time_t value = timegm(&utc);
#endif
  if (value == static_cast<std::time_t>(-1)) {
    return std::nullopt;
  }
  return value;
}

bool file_modified_at_or_after(const platform::Path& path,
                               std::time_t reference, std::string* error) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (error) {
      *error = "missing file: " + platform::path_to_utf8(path);
    }
    return false;
  }
  const auto file_time = std::filesystem::last_write_time(path, ec);
  if (ec) {
    if (error) {
      *error = "unable to read mtime: " + platform::path_to_utf8(path);
    }
    return false;
  }
  const auto now_file = decltype(file_time)::clock::now();
  const auto now_sys = std::chrono::system_clock::now();
  const auto converted =
      now_sys + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                   file_time - now_file);
  const std::time_t file_seconds =
      std::chrono::system_clock::to_time_t(converted);
  if (file_seconds < reference) {
    if (error) {
      *error = "file is older than execution start: " +
               platform::path_to_utf8(path);
    }
    return false;
  }
  return true;
}

bool type_matches(const nlohmann::json& value, const std::string& type) {
  if (type == "object") return value.is_object();
  if (type == "array") return value.is_array();
  if (type == "string") return value.is_string();
  if (type == "boolean") return value.is_boolean();
  if (type == "null") return value.is_null();
  if (type == "number") return value.is_number();
  if (type == "integer") {
    if (value.is_number_integer() || value.is_number_unsigned()) {
      return true;
    }
    if (value.is_number_float()) {
      const double number = value.get<double>();
      return std::floor(number) == number;
    }
    return false;
  }
  // Unknown type names are treated as permissive.
  return true;
}

std::optional<nlohmann::json> extract_json(std::string_view text) {
  auto try_parse = [](std::string_view candidate)
      -> std::optional<nlohmann::json> {
    nlohmann::json parsed = nlohmann::json::parse(candidate, nullptr, false);
    if (parsed.is_discarded()) {
      return std::nullopt;
    }
    return parsed;
  };
  if (auto parsed = try_parse(text)) {
    return parsed;
  }
  for (const char open : {'{', '['}) {
    const std::size_t start = text.find(open);
    if (start == std::string_view::npos) {
      continue;
    }
    const char close = open == '{' ? '}' : ']';
    const std::size_t end = text.rfind(close);
    if (end == std::string_view::npos || end <= start) {
      continue;
    }
    if (auto parsed = try_parse(text.substr(start, end - start + 1))) {
      return parsed;
    }
  }
  return std::nullopt;
}

bool validate_impl(const nlohmann::json& value, const nlohmann::json& schema,
                   const std::string& path, std::string* error) {
  if (!schema.is_object()) {
    return true;
  }
  if (schema.contains("type") && schema["type"].is_string()) {
    const std::string type = schema["type"].get<std::string>();
    if (!type_matches(value, type)) {
      if (error) {
        *error = path + ": expected type " + type;
      }
      return false;
    }
  }
  if (value.is_object()) {
    if (schema.contains("required") && schema["required"].is_array()) {
      for (const auto& required : schema["required"]) {
        if (!required.is_string()) {
          continue;
        }
        const std::string key = required.get<std::string>();
        if (!value.contains(key)) {
          if (error) {
            *error = path + ": missing required field '" + key + "'";
          }
          return false;
        }
      }
    }
    if (schema.contains("properties") && schema["properties"].is_object()) {
      for (auto it = schema["properties"].begin();
           it != schema["properties"].end(); ++it) {
        if (!value.contains(it.key())) {
          continue;
        }
        if (!validate_impl(value[it.key()], it.value(), path + "." + it.key(),
                           error)) {
          return false;
        }
      }
    }
  }
  if (value.is_array() && schema.contains("items")) {
    std::size_t index = 0;
    for (const auto& item : value) {
      const std::string child =
          path + "[" + std::to_string(index) + "]";
      if (!validate_impl(item, schema["items"], child, error)) {
        return false;
      }
      ++index;
    }
  }
  return true;
}

}  // namespace

bool validate_output_schema(const nlohmann::json& value,
                            const nlohmann::json& schema, std::string* error) {
  if (schema.is_null()) {
    return true;
  }
  return validate_impl(value, schema, "$", error);
}

VerificationResult verify_success(const Task& task, const ExecResult& result) {
  VerificationResult verification;
  verification.success = true;
  verification.details = nlohmann::json::object();

  auto fail = [&](std::string message) {
    verification.success = false;
    verification.failures.push_back(std::move(message));
  };

  if (task.success.exit_code.has_value()) {
    const int expected = *task.success.exit_code;
    if (!result.exit_code.has_value()) {
      verification.details["exitCode"] =
          {{"expected", expected}, {"actual", nullptr}, {"ok", false}};
      fail("exit code unavailable (expected " + std::to_string(expected) + ")");
    } else {
      const bool ok = *result.exit_code == expected;
      verification.details["exitCode"] = {
          {"expected", expected}, {"actual", *result.exit_code}, {"ok", ok}};
      if (!ok) {
        fail("exit code " + std::to_string(*result.exit_code) +
             " != expected " + std::to_string(expected));
      }
    }
  }

  if (!task.success.files_newer.empty()) {
    std::string reference_text = result.started_at.value_or("");
    if (reference_text.empty()) {
      reference_text = task.updated_at.empty() ? task.created_at : task.updated_at;
    }
    const auto reference = parse_iso8601(reference_text);
    nlohmann::json files = nlohmann::json::array();
    for (const auto& file : task.success.files_newer) {
      nlohmann::json entry = {{"path", file}, {"ok", true}};
      if (!reference.has_value()) {
        // Without a usable timestamp we can only require existence.
        const auto path = platform::path_from_utf8(file);
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
          entry["ok"] = false;
          entry["reason"] = "missing file";
          fail("filesNewer: missing file " + file);
        }
      } else {
        std::string reason;
        const bool ok = file_modified_at_or_after(
            platform::path_from_utf8(file), *reference, &reason);
        entry["ok"] = ok;
        if (!ok) {
          entry["reason"] = reason;
          fail("filesNewer: " + reason);
        }
      }
      files.push_back(std::move(entry));
    }
    verification.details["filesNewer"] = std::move(files);
  }

  if (task.success.output_regex.has_value()) {
    try {
      const std::regex pattern(*task.success.output_regex);
      const bool ok = std::regex_search(result.output, pattern);
      verification.details["outputRegex"] = {
          {"pattern", *task.success.output_regex}, {"ok", ok}};
      if (!ok) {
        fail("output did not match regex: " + *task.success.output_regex);
      }
    } catch (const std::regex_error&) {
      verification.details["outputRegex"] = {
          {"pattern", *task.success.output_regex}, {"ok", false}};
      fail("invalid output regex: " + *task.success.output_regex);
    }
  }

  if (task.success.output_schema.has_value()) {
    const auto parsed = extract_json(result.output);
    if (!parsed.has_value()) {
      verification.details["outputSchema"] = {{"ok", false},
                                              {"reason", "output is not JSON"}};
      fail("outputSchema: output is not valid JSON");
    } else {
      std::string schema_error;
      const bool ok =
          validate_output_schema(*parsed, *task.success.output_schema,
                                 &schema_error);
      verification.details["outputSchema"] = {{"ok", ok},
                                              {"reason", schema_error}};
      if (!ok) {
        fail("outputSchema: " + schema_error);
      }
    }
  }

  verification.details["success"] = verification.success;
  return verification;
}

std::string classify_failure(const ExecResult& result) {
  const std::string text = lower(result.output);
  auto contains_text = [&](std::string_view needle) {
    return text.find(needle) != std::string::npos;
  };

  if (contains_text("timeout") || contains_text("timed out") ||
      contains_text("deadline exceeded")) {
    return "timeout";
  }
  if (contains_text("rate limit") || contains_text("rate_limit") ||
      contains_text("too many requests") || contains_text("429")) {
    return "rate_limit";
  }
  if (result.exit_code.has_value()) {
    const int code = *result.exit_code;
    if (code == 124 || code == 137) {
      return "timeout";
    }
    if (code == 429) {
      return "rate_limit";
    }
  }
  if (contains_text("lnk") || contains_text("compile") ||
      contains_text("build error") || contains_text("build failed")) {
    return "build_error";
  }
  if (contains_text("test") &&
      (contains_text("fail") || contains_text("failed"))) {
    return "test_failure";
  }
  if (result.exit_code.has_value() && *result.exit_code != 0 &&
      text.empty()) {
    return "fast_exit";
  }
  return "unknown";
}

std::vector<std::string> default_recommendations(
    std::string_view failure_class) {
  if (failure_class == "timeout") {
    return {"retry_raise_timeout", "retry", "cancel"};
  }
  if (failure_class == "rate_limit") {
    return {"retry", "switch_model", "cancel"};
  }
  if (failure_class == "build_error") {
    return {"retry", "switch_model", "takeover", "cancel"};
  }
  if (failure_class == "test_failure") {
    return {"retry", "takeover", "cancel"};
  }
  if (failure_class == "fast_exit") {
    return {"switch_model", "retry", "takeover", "cancel"};
  }
  return {"retry", "takeover", "cancel"};
}

}  // namespace kantoku::task
