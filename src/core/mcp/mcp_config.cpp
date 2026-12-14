#include "core/mcp/mcp_config.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <utility>

#include "platform/platform.h"

namespace kantoku::mcp {
namespace {

std::string read_text_file(const Path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

bool file_exists(const Path& path) {
  std::error_code code;
  return std::filesystem::is_regular_file(path, code);
}

std::string lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

bool looks_like_secret_key(std::string_view key) {
  const std::string lower = lowercase(std::string(key));
  if (lower == "authorization" || lower == "proxy-authorization" ||
      lower == "cookie" || lower == "set-cookie") {
    return true;
  }
  static const char* const kSuffixes[] = {
      "_key",       "_token",     "_secret",  "_password", "_passwd",
      "_credential", "_api_key",  "apikey",   "access_token",
      "client_secret", "private_key",
  };
  for (const char* suffix : kSuffixes) {
    const std::string suffix_text(suffix);
    if (lower.size() >= suffix_text.size() &&
        lower.compare(lower.size() - suffix_text.size(), suffix_text.size(),
                      suffix_text) == 0) {
      return true;
    }
  }
  return lower.find("api_key") != std::string::npos ||
         lower.find("api-key") != std::string::npos ||
         lower.find("access-token") != std::string::npos ||
         lower.find("client-secret") != std::string::npos;
}

std::string read_string(const nlohmann::json& object, const char* key,
                        std::string fallback = {}) {
  if (!object.is_object()) {
    return fallback;
  }
  const auto found = object.find(key);
  if (found == object.end() || found->is_null() || !found->is_string()) {
    return fallback;
  }
  return found->get<std::string>();
}

std::int64_t read_int(const nlohmann::json& object, const char* key,
                      std::int64_t fallback) {
  if (!object.is_object()) {
    return fallback;
  }
  const auto found = object.find(key);
  if (found == object.end() || !found->is_number()) {
    return fallback;
  }
  return found->get<std::int64_t>();
}

std::string expand_value(std::string_view value, std::string_view label,
                         std::vector<std::string>* warnings) {
  bool missing = false;
  const std::string expanded = platform::expand_env_references(value, &missing);
  if (missing && warnings != nullptr) {
    warnings->push_back("unresolved environment variable in " +
                        std::string(label));
  }
  return expanded;
}

void parse_string_map(const nlohmann::json& node, std::string_view label,
                      std::vector<std::pair<std::string, std::string>>* out,
                      std::vector<std::string>* warnings,
                      std::vector<std::string>* errors) {
  if (node.is_null()) {
    return;
  }
  if (!node.is_object()) {
    if (errors != nullptr) {
      errors->push_back(std::string(label) + " must be an object");
    }
    return;
  }
  for (const auto& [key, value] : node.items()) {
    if (!value.is_string()) {
      if (warnings != nullptr) {
        warnings->push_back(std::string(label) + "." + key +
                            " is not a string; ignored");
      }
      continue;
    }
    const std::string raw = value.get<std::string>();
    const bool references_env = raw.find("${") != std::string::npos;
    if (!references_env &&
        (looks_like_secret_key(key) ||
         platform::contains_secret_like_value(raw))) {
      if (errors != nullptr) {
        errors->push_back("refusing plaintext secret in " + std::string(label) +
                          "." + key + " (use ${VAR} instead)");
      }
      continue;
    }
    const std::string label_text =
        std::string(label) + "." + key;
    out->emplace_back(key,
                      expand_value(raw, label_text, warnings));
  }
}

void merge_servers(std::vector<McpServerConfig>* target,
                   std::vector<McpServerConfig> source) {
  for (auto& server : source) {
    const auto existing =
        std::find_if(target->begin(), target->end(),
                     [&](const McpServerConfig& candidate) {
                       return candidate.name == server.name;
                     });
    if (existing != target->end()) {
      *existing = std::move(server);
    } else {
      target->push_back(std::move(server));
    }
  }
}

std::string normalize_path_key(const Path& path) {
  if (path.empty()) {
    return {};
  }
  std::error_code code;
  Path absolute = std::filesystem::weakly_canonical(path, code);
  if (code) {
    code.clear();
    absolute = std::filesystem::absolute(path, code);
  }
  if (code) {
    absolute = path;
  }
  std::string text = platform::path_to_utf8(absolute.lexically_normal());
  while (text.size() > 1 &&
         (text.back() == '/' || text.back() == '\\')) {
    text.pop_back();
  }
  if (platform::os_name() == "windows") {
    text = lowercase(std::move(text));
  }
  return text;
}

Path resolve_relative(const Path& base, const std::string& value) {
  if (value.empty()) {
    return {};
  }
  Path path = platform::path_from_utf8(value);
  if (path.is_relative() && !base.empty()) {
    path = base / path;
  }
  std::error_code code;
  path = std::filesystem::absolute(path, code);
  if (code) {
    return platform::path_from_utf8(value);
  }
  return path.lexically_normal();
}

}  // namespace

const McpServerConfig* McpConfigLoadResult::find(std::string_view name) const {
  for (const auto& server : servers) {
    if (server.name == name) {
      return &server;
    }
  }
  return nullptr;
}

McpServerConfig parse_mcp_server(std::string_view name,
                                 const nlohmann::json& node,
                                 const Path& base_dir,
                                 std::vector<std::string>* warnings,
                                 std::vector<std::string>* errors) {
  McpServerConfig config;
  config.name = std::string(name);
  config.raw = node;

  if (!node.is_object()) {
    if (errors != nullptr) {
      errors->push_back("mcpServers." + config.name + " must be an object");
    }
    return config;
  }

  config.description = read_string(node, "description", {});

  const std::string url = expand_value(read_string(node, "url"), "url", warnings);
  std::string pipe_name = read_string(node, "pipeName", {});
  if (pipe_name.empty()) {
    pipe_name = read_string(node, "pipe", {});
  }
  if (pipe_name.empty()) {
    pipe_name = read_string(node, "namedPipe", {});
  }
  pipe_name = expand_value(pipe_name, "pipeName", warnings);

  const std::string command =
      expand_value(read_string(node, "command"), "command", warnings);

  if (!url.empty()) {
    config.transport = "http";
    config.url = url;
  } else if (!pipe_name.empty()) {
    config.transport = "pipe";
    config.pipe_name = pipe_name;
  } else if (!command.empty()) {
    config.transport = "stdio";
    config.command = command;
  } else {
    if (errors != nullptr) {
      errors->push_back("mcpServers." + config.name +
                        " has no command, url or pipeName");
    }
    return config;
  }

  if (node.contains("args") && node.at("args").is_array()) {
    for (const auto& argument : node.at("args")) {
      if (argument.is_string()) {
        config.args.push_back(
            expand_value(argument.get<std::string>(), "args", warnings));
      } else if (!argument.is_null()) {
        config.args.push_back(argument.dump());
      }
    }
  }

  if (node.contains("env")) {
    parse_string_map(node.at("env"), "env", &config.env, warnings, errors);
  }
  if (node.contains("headers")) {
    parse_string_map(node.at("headers"), "headers", &config.headers, warnings,
                     errors);
  }

  const std::string working_directory =
      read_string(node, "workingDirectory", read_string(node, "cwd", {}));
  config.working_directory = resolve_relative(base_dir, working_directory);

  std::int64_t default_timeout = read_int(node, "timeoutMs", -1);
  if (default_timeout < 0) {
    default_timeout = read_int(node, "timeoutSeconds", -1) * 1000;
  }
  if (default_timeout < 0) {
    default_timeout = read_int(node, "timeout", -1) * 1000;
  }
  if (default_timeout > 0) {
    config.default_timeout_ms = clamp_timeout_ms(default_timeout);
  }

  for (const char* key : {"toolTimeouts", "toolTimeoutSeconds"}) {
    const auto found = node.find(key);
    if (found == node.end() || !found->is_object()) {
      continue;
    }
    for (const auto& [tool, seconds] : found->items()) {
      if (!seconds.is_number()) {
        continue;
      }
      config.tool_timeout_ms[tool] =
          clamp_timeout_ms(seconds.get<std::int64_t>() * 1000);
    }
  }
  const auto tool_timeouts_ms = node.find("toolTimeoutsMs");
  if (tool_timeouts_ms != node.end() && tool_timeouts_ms->is_object()) {
    for (const auto& [tool, milliseconds] : tool_timeouts_ms->items()) {
      if (!milliseconds.is_number()) {
        continue;
      }
      config.tool_timeout_ms[tool] =
          clamp_timeout_ms(milliseconds.get<std::int64_t>());
    }
  }

  if (node.contains("approval") && node.at("approval").is_object()) {
    for (const auto& [tool, decision] : node.at("approval").items()) {
      if (decision.is_string()) {
        config.approval_overrides[tool] =
            approval_decision_from_string(decision.get<std::string>(),
                                          ApprovalDecision::Confirm);
      }
    }
  }

  return config;
}

McpConfigLoadResult load_mcp_config(const Path& user_config_dir,
                                   const Path& workspace,
                                   bool workspace_trusted) {
  McpConfigLoadResult result;

  const auto load_file = [&](const Path& path, bool from_workspace) {
    if (!file_exists(path)) {
      return;
    }
    const std::string text = read_text_file(path);
    nlohmann::json document;
    try {
      document = nlohmann::json::parse(text);
    } catch (const nlohmann::json::exception& exception) {
      result.errors.push_back("failed to parse " +
                              platform::path_to_utf8(path) + ": " +
                              exception.what());
      return;
    }
    const nlohmann::json* servers = nullptr;
    if (document.is_object() && document.contains("mcpServers") &&
        document.at("mcpServers").is_object()) {
      servers = &document.at("mcpServers");
    } else if (document.is_object() && document.contains("servers") &&
               document.at("servers").is_object()) {
      servers = &document.at("servers");
    } else {
      result.errors.push_back(
          platform::path_to_utf8(path) +
          " does not contain an mcpServers object");
      return;
    }

    std::vector<McpServerConfig> parsed;
    for (const auto& [name, node] : servers->items()) {
      std::vector<std::string> warnings;
      std::vector<std::string> errors;
      McpServerConfig server =
          parse_mcp_server(name, node, path.parent_path(), &warnings, &errors);
      const bool valid = errors.empty();
      for (auto& warning : warnings) {
        result.warnings.push_back(server.name + ": " + std::move(warning));
      }
      for (auto& error : errors) {
        result.errors.push_back(server.name + ": " + std::move(error));
      }
      if (valid && !server.name.empty() && server.raw.is_object() &&
          (server.is_stdio() || server.is_http() || server.is_pipe())) {
        if (from_workspace) {
          server.from_workspace = true;
        }
        parsed.push_back(std::move(server));
      }
    }
    merge_servers(&result.servers, std::move(parsed));
  };

  load_file(user_config_dir / "mcp.json", false);
  if (workspace.empty()) {
    return result;
  }
  const Path workspace_file = workspace / ".kantoku" / "mcp.json";
  if (!file_exists(workspace_file)) {
    return result;
  }
  if (!workspace_trusted) {
    result.warnings.push_back(
        "workspace mcp.json ignored because the workspace is not trusted: " +
        platform::path_to_utf8(workspace_file));
    return result;
  }
  load_file(workspace_file, true);
  return result;
}

WorkspaceTrustStore::WorkspaceTrustStore(Path config_dir)
    : config_dir_(std::move(config_dir)) {}

std::vector<Path> WorkspaceTrustStore::trusted_workspaces() const {
  std::vector<Path> result;
  if (config_dir_.empty()) {
    return result;
  }
  const Path path = config_dir_ / "workspace-trust.json";
  if (!file_exists(path)) {
    return result;
  }
  const std::string text = read_text_file(path);
  if (text.empty()) {
    return result;
  }
  nlohmann::json document;
  try {
    document = nlohmann::json::parse(text);
  } catch (const nlohmann::json::exception&) {
    return result;
  }
  if (!document.is_object()) {
    return result;
  }
  if (document.contains("trustedWorkspaces") &&
      document.at("trustedWorkspaces").is_array()) {
    for (const auto& entry : document.at("trustedWorkspaces")) {
      if (entry.is_string()) {
        result.push_back(platform::path_from_utf8(entry.get<std::string>()));
      }
    }
  }
  if (document.contains("workspaces") && document.at("workspaces").is_array()) {
    for (const auto& entry : document.at("workspaces")) {
      if (!entry.is_object()) {
        continue;
      }
      if (entry.value("trusted", false) && entry.contains("path") &&
          entry.at("path").is_string()) {
        result.push_back(
            platform::path_from_utf8(entry.at("path").get<std::string>()));
      }
    }
  }
  return result;
}

bool WorkspaceTrustStore::is_trusted(const Path& workspace) const {
  const std::string key = normalize_path_key(workspace);
  if (key.empty()) {
    return false;
  }
  for (const auto& trusted : trusted_workspaces()) {
    if (normalize_path_key(trusted) == key) {
      return true;
    }
  }
  return false;
}

bool WorkspaceTrustStore::set_trusted(const Path& workspace, bool trusted) {
  if (config_dir_.empty() || workspace.empty()) {
    return false;
  }
  const std::string key = normalize_path_key(workspace);
  std::vector<std::string> entries;
  for (const auto& existing : trusted_workspaces()) {
    const std::string existing_key = normalize_path_key(existing);
    if (existing_key != key) {
      entries.push_back(existing_key);
    }
  }
  if (trusted) {
    entries.push_back(key);
  }
  platform::ensure_directory(config_dir_);
  nlohmann::json document;
  document["trustedWorkspaces"] = entries;
  const Path path = config_dir_ / "workspace-trust.json";
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    return false;
  }
  stream << document.dump(2);
  return static_cast<bool>(stream);
}

}  // namespace kantoku::mcp
