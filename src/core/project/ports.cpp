#include "core/project/ports.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <sstream>

#include "core/exec/text.h"

namespace kantoku::project {
namespace {

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::string trim(std::string value) {
  const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
              value.end());
  return value;
}

std::int64_t estimate_tokens(const std::string& text) {
  return static_cast<std::int64_t>((text.size() + 3) / 4);
}

std::string normalize_slashes(std::string value) {
  std::replace(value.begin(), value.end(), '\\', '/');
  return value;
}

bool glob_match_impl(const char* pattern, const char* text) {
  while (*pattern != '\0') {
    if (*pattern == '*') {
      const bool double_star = *(pattern + 1) == '*';
      const char* rest = pattern + (double_star ? 2 : 1);
      // Collapse a following slash for `**/`.
      if (double_star && *rest == '/') {
        ++rest;
      }
      for (const char* cursor = text;; ++cursor) {
        if (glob_match_impl(rest, cursor)) {
          return true;
        }
        if (*cursor == '\0') {
          return false;
        }
        if (!double_star && *cursor == '/') {
          // A single `*` does not cross a path separator.
          return false;
        }
      }
    }
    if (*text == '\0') {
      return false;
    }
    if (*pattern == '?' || *pattern == *text) {
      ++pattern;
      ++text;
      continue;
    }
    return false;
  }
  return *text == '\0';
}

bool check_schema(const nlohmann::json& value, const nlohmann::json& schema,
                  std::string* error, const std::string& at = "$") {
  if (!schema.is_object()) {
    return true;
  }
  if (schema.contains("type") && schema.at("type").is_string()) {
    const std::string type = schema.at("type").get<std::string>();
    bool matches = true;
    if (type == "object") {
      matches = value.is_object();
    } else if (type == "array") {
      matches = value.is_array();
    } else if (type == "string") {
      matches = value.is_string();
    } else if (type == "number") {
      matches = value.is_number();
    } else if (type == "integer") {
      matches = value.is_number_integer();
    } else if (type == "boolean") {
      matches = value.is_boolean();
    } else if (type == "null") {
      matches = value.is_null();
    }
    if (!matches) {
      if (error != nullptr) {
        *error = at + " must be of type " + type;
      }
      return false;
    }
  }
  if (value.is_object()) {
    if (schema.contains("required") && schema.at("required").is_array()) {
      for (const auto& key : schema.at("required")) {
        if (!key.is_string()) {
          continue;
        }
        const std::string name = key.get<std::string>();
        if (!value.contains(name)) {
          if (error != nullptr) {
            *error = at + " is missing required field '" + name + "'";
          }
          return false;
        }
      }
    }
    if (schema.contains("properties") && schema.at("properties").is_object()) {
      for (const auto& [name, sub] : schema.at("properties").items()) {
        if (value.contains(name) &&
            !check_schema(value.at(name), sub, error, at + "." + name)) {
          return false;
        }
      }
    }
  }
  if (value.is_array() && schema.contains("items")) {
    for (std::size_t i = 0; i < value.size(); ++i) {
      if (!check_schema(value[i], schema.at("items"), error,
                        at + "[" + std::to_string(i) + "]")) {
        return false;
      }
    }
  }
  return true;
}

nlohmann::json decision_key(const nlohmann::json& item) {
  if (!item.is_object()) {
    return nullptr;
  }
  for (const char* key : {"key", "decision", "id", "name"}) {
    if (item.contains(key) && item.at(key).is_string()) {
      return item.at(key);
    }
  }
  return nullptr;
}

}  // namespace

std::string_view port_kind_name(PortKind kind) {
  switch (kind) {
    case PortKind::Text:
      return "text";
    case PortKind::Summary:
      return "summary";
    case PortKind::Decisions:
      return "decisions";
    case PortKind::Artifact:
      return "artifact";
    case PortKind::Json:
      return "json";
  }
  return "text";
}

std::optional<PortKind> parse_port_kind(std::string_view name) {
  const std::string lowered = lower(std::string(name));
  if (lowered == "text") return PortKind::Text;
  if (lowered == "summary") return PortKind::Summary;
  if (lowered == "decisions") return PortKind::Decisions;
  if (lowered == "artifact") return PortKind::Artifact;
  if (lowered == "json") return PortKind::Json;
  return std::nullopt;
}

nlohmann::json PortDefinition::to_json() const {
  nlohmann::json value = {{"name", name}, {"kind", kind}};
  if (required) value["required"] = true;
  if (!accept.empty() && accept != "one") value["accept"] = accept;
  if (!glob.empty()) value["glob"] = glob;
  if (!schema.is_null()) value["schema"] = schema;
  if (!description.empty()) value["description"] = description;
  return value;
}

PortDefinition PortDefinition::from_json(const nlohmann::json& value) {
  PortDefinition port;
  if (!value.is_object()) {
    return port;
  }
  if (value.contains("name") && value.at("name").is_string()) {
    port.name = value.at("name").get<std::string>();
  }
  if (value.contains("kind") && value.at("kind").is_string()) {
    port.kind = value.at("kind").get<std::string>();
  }
  if (value.contains("required") && value.at("required").is_boolean()) {
    port.required = value.at("required").get<bool>();
  }
  if (value.contains("accept") && value.at("accept").is_string()) {
    port.accept = value.at("accept").get<std::string>();
  }
  if (value.contains("glob") && value.at("glob").is_string()) {
    port.glob = value.at("glob").get<std::string>();
  }
  if (value.contains("schema")) {
    port.schema = value.at("schema");
  }
  if (value.contains("description") && value.at("description").is_string()) {
    port.description = value.at("description").get<std::string>();
  }
  return port;
}

bool PortDefinition::is_builtin() const {
  return name.rfind("in.", 0) == 0 || name.rfind("out.", 0) == 0;
}

std::string describe_port(const PortDefinition& port) {
  std::ostringstream out;
  out << port.name << ":" << port.kind;
  if (port.required) out << " required";
  if (!port.accept.empty() && port.accept != "one") out << " accept=" << port.accept;
  if (!port.glob.empty()) out << " glob=" << port.glob;
  if (!port.description.empty()) out << " (" << port.description << ")";
  return out.str();
}

PortValidation validate_port_value(const PortDefinition& port,
                                   const nlohmann::json& value,
                                   const std::filesystem::path& workspace) {
  PortValidation result;
  result.normalized = value;
  const auto kind = parse_port_kind(port.kind);
  if (!kind.has_value()) {
    result.ok = false;
    result.error = "unknown port kind '" + port.kind + "'";
    return result;
  }

  switch (*kind) {
    case PortKind::Text: {
      if (!value.is_string()) {
        result.ok = false;
        result.error = "port '" + port.name + "' expects text";
        return result;
      }
      const std::string text = value.get<std::string>();
      if (trim(text).empty()) {
        result.ok = false;
        result.error = "port '" + port.name + "' must not be empty";
        return result;
      }
      if (text.size() > 64 * 1024) {
        result.ok = false;
        result.error = "port '" + port.name + "' exceeds the 64 KiB limit";
      }
      return result;
    }
    case PortKind::Summary: {
      if (!value.is_string()) {
        result.ok = false;
        result.error = "port '" + port.name + "' expects a summary string";
        return result;
      }
      const std::string text = value.get<std::string>();
      if (trim(text).empty()) {
        result.ok = false;
        result.error = "port '" + port.name + "' must not be empty";
        return result;
      }
      if (estimate_tokens(text) > 400) {
        result.ok = false;
        result.error = "port '" + port.name +
                       "' exceeds the 400 token summary limit; summarize again";
      }
      return result;
    }
    case PortKind::Decisions: {
      if (!value.is_array()) {
        result.ok = false;
        result.error = "port '" + port.name + "' expects a decisions array";
        return result;
      }
      const bool builtin =
          port.name.rfind("in.", 0) == 0 || port.name.rfind("out.", 0) == 0;
      nlohmann::json normalized = nlohmann::json::array();
      for (const auto& item : value) {
        const nlohmann::json key = decision_key(item);
        if (key.is_null() || !key.is_string() ||
            trim(key.get<std::string>()).empty()) {
          result.ok = false;
          result.error = "port '" + port.name +
                         "' decisions need a non-empty 'key' (and rationale)";
          return result;
        }
        nlohmann::json entry = item.is_object() ? item : nlohmann::json::object();
        entry["key"] = key;
        if (!entry.contains("rationale") || !entry.at("rationale").is_string() ||
            trim(entry.at("rationale").get<std::string>()).empty()) {
          if (!builtin) {
            result.ok = false;
            result.error = "port '" + port.name + "' decision '" +
                           key.get<std::string>() + "' needs a rationale";
            return result;
          }
          entry["rationale"] = key;
        }
        normalized.push_back(std::move(entry));
      }
      result.normalized = std::move(normalized);
      return result;
    }
    case PortKind::Artifact: {
      std::vector<std::string> paths;
      if (value.is_string()) {
        paths.push_back(value.get<std::string>());
      } else if (value.is_array()) {
        for (const auto& item : value) {
          if (!item.is_string()) {
            result.ok = false;
            result.error = "port '" + port.name + "' artifacts must be paths";
            return result;
          }
          paths.push_back(item.get<std::string>());
        }
      } else {
        result.ok = false;
        result.error = "port '" + port.name + "' expects an artifact path";
        return result;
      }
      if (paths.empty()) {
        result.ok = false;
        result.error = "port '" + port.name + "' has no artifact path";
        return result;
      }
      for (const auto& path : paths) {
        if (trim(path).empty()) {
          result.ok = false;
          result.error = "port '" + port.name + "' has an empty artifact path";
          return result;
        }
        if (!port.glob.empty() &&
            !glob_matches(port.glob, normalize_slashes(path))) {
          result.ok = false;
          result.error = "artifact '" + path + "' does not match glob '" +
                         port.glob + "'";
          return result;
        }
        if (!port.glob.empty() && !workspace.empty()) {
          std::error_code code;
          const std::filesystem::path candidate =
              std::filesystem::path(path).is_absolute()
                  ? std::filesystem::path(path)
                  : workspace / std::filesystem::path(path);
          if (!std::filesystem::exists(candidate, code)) {
            result.ok = false;
            result.error = "artifact '" + path + "' does not exist";
            return result;
          }
        }
      }
      result.normalized = paths;
      return result;
    }
    case PortKind::Json: {
      nlohmann::json parsed = value;
      if (value.is_string()) {
        try {
          parsed = nlohmann::json::parse(value.get<std::string>());
        } catch (const std::exception&) {
          result.ok = false;
          result.error = "port '" + port.name + "' is not valid JSON";
          return result;
        }
      }
      if (!port.schema.is_null()) {
        std::string schema_error;
        if (!check_schema(parsed, port.schema, &schema_error)) {
          result.ok = false;
          result.error = "port '" + port.name + "' schema mismatch: " +
                         schema_error;
          return result;
        }
      }
      result.normalized = std::move(parsed);
      return result;
    }
  }
  return result;
}

ConnectCheck check_port_connection(const PortDefinition& from,
                                   const PortDefinition& to) {
  ConnectCheck check;
  const auto from_kind = parse_port_kind(from.kind);
  const auto to_kind = parse_port_kind(to.kind);
  if (!from_kind.has_value() || !to_kind.has_value()) {
    check.ok = false;
    check.error = "unknown port kind";
    return check;
  }
  if (from_kind == to_kind) {
    if (*to_kind == PortKind::Json && !to.schema.is_null() &&
        from.schema.is_object() && to.schema.is_object() &&
        to.schema.contains("required") &&
        to.schema.at("required").is_array()) {
      std::vector<std::string> missing;
      const nlohmann::json properties =
          from.schema.value("properties", nlohmann::json::object());
      for (const auto& key : to.schema.at("required")) {
        if (key.is_string() && !properties.contains(key.get<std::string>())) {
          missing.push_back(key.get<std::string>());
        }
      }
      if (!missing.empty()) {
        std::ostringstream out;
        out << "the receiving schema requires ";
        for (std::size_t i = 0; i < missing.size(); ++i) {
          if (i > 0) out << ", ";
          out << missing[i];
        }
        out << " which the sending port does not declare";
        check.warning = out.str();
      }
    }
    return check;
  }
  const auto convertible = [&]() {
    if (*from_kind == PortKind::Summary && *to_kind == PortKind::Text) {
      return true;
    }
    if (*from_kind == PortKind::Text && *to_kind == PortKind::Summary) {
      return true;
    }
    if (*from_kind == PortKind::Decisions &&
        (*to_kind == PortKind::Text || *to_kind == PortKind::Summary)) {
      return true;
    }
    if (*from_kind == PortKind::Json && *to_kind == PortKind::Text) {
      return true;
    }
    return false;
  }();
  if (!convertible) {
    check.ok = false;
    check.error = "cannot connect " + from.kind + " to " + to.kind +
                  (from.kind == "artifact" || to.kind == "artifact"
                       ? " (artifact ports only connect to artifact ports)"
                       : "");
  }
  return check;
}

std::optional<nlohmann::json> convert_port_value(
    const PortDefinition& from, const PortDefinition& to,
    const nlohmann::json& value) {
  const auto check = check_port_connection(from, to);
  if (!check.ok) {
    return std::nullopt;
  }
  const auto from_kind = parse_port_kind(from.kind);
  const auto to_kind = parse_port_kind(to.kind);
  if (from_kind == to_kind) {
    return value;
  }
  if (*from_kind == PortKind::Summary && *to_kind == PortKind::Text) {
    return value;
  }
  if (*from_kind == PortKind::Text && *to_kind == PortKind::Summary) {
    if (!value.is_string()) {
      return value;
    }
    std::string text = value.get<std::string>();
    if (text.size() > 1600) {
      text = exec::truncate_utf8_head(text, 1600);
      text += "\n... [truncated to a summary]";
    }
    return text;
  }
  if (*from_kind == PortKind::Json && *to_kind == PortKind::Text) {
    return value.is_string() ? value : nlohmann::json(value.dump(2));
  }
  if (*from_kind == PortKind::Decisions) {
    std::ostringstream out;
    const nlohmann::json items =
        value.is_array() ? value : nlohmann::json::array({value});
    for (const auto& item : items) {
      if (item.is_object()) {
        const nlohmann::json key = decision_key(item);
        out << "- " << (key.is_string() ? key.get<std::string>() : "decision");
        if (item.contains("rationale") && item.at("rationale").is_string()) {
          out << ": " << item.at("rationale").get<std::string>();
        }
        out << "\n";
      } else if (item.is_string()) {
        out << "- " << item.get<std::string>() << "\n";
      }
    }
    return out.str();
  }
  return std::nullopt;
}

std::string render_port_injection(const PortDefinition& port,
                                  const nlohmann::json& value,
                                  const std::string& from_session, int version) {
  std::ostringstream out;
  out << "[session_input from=" << (from_session.empty() ? "user" : from_session)
      << " port=" << port.name << " kind=" << port.kind
      << " version=" << version << "]\n";
  const auto kind = parse_port_kind(port.kind);
  if (kind == PortKind::Artifact) {
    const nlohmann::json items =
        value.is_array() ? value : nlohmann::json::array({value});
    for (const auto& item : items) {
      if (!item.is_string()) {
        out << item.dump() << "\n";
        continue;
      }
      const std::string path = item.get<std::string>();
      out << path;
      std::error_code code;
      if (std::filesystem::exists(path, code)) {
        const auto size = std::filesystem::file_size(path, code);
        if (!code) {
          out << " (" << size << " bytes)";
        }
      }
      out << "\n";
    }
    out << "(artifact contents are not inlined; read the file if needed)";
    return out.str();
  }
  if (kind == PortKind::Json && !value.is_string()) {
    const std::string dumped = value.dump(2);
    if (dumped.size() > 4096) {
      out << exec::truncate_utf8_head(dumped, 4000)
          << "\n... [truncated; " << dumped.size() << " bytes total]";
    } else {
      out << dumped;
    }
    return out.str();
  }
  if (kind == PortKind::Decisions && value.is_array()) {
    for (const auto& item : value) {
      if (!item.is_object()) {
        out << "- " << item.dump() << "\n";
        continue;
      }
      out << "- " << item.value("key", "decision");
      if (item.contains("rationale") && item.at("rationale").is_string()) {
        out << ": " << item.at("rationale").get<std::string>();
      }
      out << "\n";
    }
    return out.str();
  }
  if (value.is_string()) {
    out << value.get<std::string>();
  } else if (value.is_array()) {
    for (const auto& item : value) {
      out << "- " << (item.is_string() ? item.get<std::string>() : item.dump())
          << "\n";
    }
  } else {
    out << value.dump();
  }
  return out.str();
}

std::vector<PortDefinition> builtin_input_ports() {
  return {
      {"in.instructions", "text", false, "one", {}, nullptr,
       "Instructions from the user or the parent session."},
      {"in.children", "summary", false, "many", {}, nullptr,
       "Output published by child sessions."},
  };
}

std::vector<PortDefinition> builtin_output_ports() {
  return {
      {"out.summary", "summary", false, "one", {}, nullptr,
       "Conclusion of this session."},
      {"out.decisions", "decisions", false, "one", {}, nullptr,
       "Decisions with reasons."},
      {"out.artifacts", "artifact", false, "many", {}, nullptr,
       "Generated files and logs."},
      {"out.openIssues", "text", false, "many", {}, nullptr,
       "Unresolved issues."},
  };
}

std::optional<PortDefinition> find_builtin_port(const std::string& name) {
  for (const auto& port : builtin_input_ports()) {
    if (port.name == name) {
      return port;
    }
  }
  for (const auto& port : builtin_output_ports()) {
    if (port.name == name) {
      return port;
    }
  }
  return std::nullopt;
}

bool glob_matches(std::string_view pattern, std::string_view path) {
  const std::string normalized_pattern = normalize_slashes(std::string(pattern));
  const std::string normalized_path = normalize_slashes(std::string(path));
  return glob_match_impl(normalized_pattern.c_str(), normalized_path.c_str());
}

}  // namespace kantoku::project
