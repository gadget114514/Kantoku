#include "core/plugins/plugin_host.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/plugins/plugin_abi.h"
#include "core/plugins/plugin_base64.h"
#include "platform/platform.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace kantoku::plugins {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr int kDefaultPluginTimeoutMs = 60000;
constexpr int kMinPluginTimeoutMs = 1000;
constexpr int kMaxPluginTimeoutMs = 3600000;
constexpr std::size_t kMaxHttpResponseBytes = 32u * 1024u * 1024u;

struct ToolSpec {
  std::string name;
  std::string description;
  json parameters = json::object({{"type", "object"}, {"properties", json::object()}});
  bool writes_files = false;
  bool side_effects = true;
  bool allow_in_plan = false;
  bool allow_in_readonly = false;
};

struct Manifest {
  PluginInfo info;
  Path manifest_dir;
  Path entry_path;
  bool is_dll = false;
  std::string kind;  // dll | executable | script
  // argv prefix for process plugins: the executable itself, or the
  // interpreter command plus the script path.
  std::vector<std::string> launch_prefix;
  std::vector<std::string> args;
  std::vector<std::pair<std::string, std::string>> env;
  Path working_directory;
  int timeout_ms = kDefaultPluginTimeoutMs;
  std::vector<ToolSpec> tools;
};

struct HostServices {
  PluginHostOptions options;
  std::shared_ptr<platform::IHttpClient> http;
};

struct HostPluginContext {
  std::shared_ptr<HostServices> services;
  std::string plugin_id;
};

bool is_http_or_https_url(const std::string& url) {
  if (url.size() < 7) {
    return false;
  }
  std::string prefix;
  for (std::size_t i = 0; i < std::min<std::size_t>(url.size(), 8); ++i) {
    prefix.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(url[i]))));
  }
  return prefix.rfind("http://", 0) == 0 || prefix.rfind("https://", 0) == 0;
}

bool is_path_within(const Path& root, const Path& candidate) {
  const Path canonical_root = platform::canonicalize_for_security(root);
  if (canonical_root.empty()) {
    return false;
  }
  const Path canonical_candidate =
      platform::canonicalize_for_security(candidate);
  if (canonical_candidate.empty()) {
    return false;
  }
  std::string root_text = platform::path_to_utf8(canonical_root);
  std::string candidate_text = platform::path_to_utf8(canonical_candidate);
  std::replace(root_text.begin(), root_text.end(), '\\', '/');
  std::replace(candidate_text.begin(), candidate_text.end(), '\\', '/');
  if (platform::os_name() == "windows") {
    std::transform(root_text.begin(), root_text.end(), root_text.begin(),
                   [](unsigned char c) {
                     return static_cast<char>(std::tolower(c));
                   });
    std::transform(candidate_text.begin(), candidate_text.end(),
                   candidate_text.begin(), [](unsigned char c) {
                     return static_cast<char>(std::tolower(c));
                   });
  }
  if (candidate_text == root_text) {
    return true;
  }
  if (!root_text.empty() && root_text.back() != '/') {
    root_text.push_back('/');
  }
  return candidate_text.rfind(root_text, 0) == 0;
}

int32_t write_host_result(const json& result, char** response_json) {
  if (response_json == nullptr) {
    return -1;
  }
  const std::string text =
      result.dump(-1, ' ', false, json::error_handler_t::replace);
  char* out = new char[text.size() + 1];
  std::memcpy(out, text.c_str(), text.size() + 1);
  *response_json = out;
  return 0;
}

json host_service(HostServices& services, const std::string& plugin_id,
                  const std::string& method, const json& params) {
  if (!params.is_object()) {
    return {{"ok", false}, {"error", "params must be a JSON object"}};
  }
  if (method == "http.send") {
    if (services.http == nullptr) {
      return {{"ok", false},
              {"status", 0},
              {"bodyBase64", ""},
              {"error", "HTTP client is unavailable"}};
    }
    platform::HttpRequest request;
    request.method = params.value("method", std::string("GET"));
    request.url = params.value("url", std::string());
    if (request.url.empty()) {
      return {{"ok", false},
              {"status", 0},
              {"bodyBase64", ""},
              {"error", "url is required"}};
    }
    if (!is_http_or_https_url(request.url)) {
      return {{"ok", false},
              {"status", 0},
              {"bodyBase64", ""},
              {"error", "only http and https URLs are allowed"}};
    }
    if (params.contains("headers") && params.at("headers").is_array()) {
      for (const auto& header : params.at("headers")) {
        if (header.is_array() && header.size() >= 2 &&
            header.at(0).is_string() && header.at(1).is_string()) {
          request.headers.emplace_back(header.at(0).get<std::string>(),
                                       header.at(1).get<std::string>());
        }
      }
    }
    if (params.contains("bodyBase64") &&
        params.at("bodyBase64").is_string()) {
      request.body =
          base64_decode(params.at("bodyBase64").get<std::string>());
    }
    const int timeout_ms = params.value("timeoutMs", 30000);
    if (timeout_ms > 0) {
      request.timeout_ms = timeout_ms;
    }
    const platform::HttpResponse response = services.http->send(request);
    if (response.body.size() > kMaxHttpResponseBytes) {
      return {{"ok", false},
              {"status", response.status_code},
              {"bodyBase64", ""},
              {"error", "HTTP response exceeds size limit"}};
    }
    return {{"ok", response.ok()},
            {"status", response.status_code},
            {"bodyBase64", base64_encode(response.body)},
            {"error", response.error}};
  }
  if (method == "config.get" || method == "config.update") {
    const Path& data_dir = services.options.data_dir;
    if (data_dir.empty()) {
      return {{"ok", false}, {"error", "dataDir is not configured"}};
    }
    const Path path = data_dir / "config.json";
    std::lock_guard<std::mutex> guard(platform::config_file_mutex());
    json document = json::object();
    std::error_code ec;
    if (fs::exists(path, ec)) {
      std::ifstream in(path, std::ios::binary);
      if (in) {
        const json parsed = json::parse(in, nullptr, false);
        if (parsed.is_object()) {
          document = parsed;
        } else if (!parsed.is_discarded()) {
          return {{"ok", false},
                  {"error", "config.json is not a JSON object"}};
        }
      }
    }
    if (method == "config.get") {
      return {{"ok", true}, {"document", std::move(document)}};
    }
    if (!params.contains("patch") || !params.at("patch").is_object()) {
      return {{"ok", false}, {"error", "patch must be a JSON object"}};
    }
    const json& patch = params.at("patch");
    for (const auto& [key, val] : patch.items()) {
      if (key == "comfyuiBaseUrl") {
        if (!val.is_string()) {
          return {{"ok", false}, {"error", "comfyuiBaseUrl must be a string"}};
        }
      } else if (key == "plugins") {
        if (!val.is_object()) {
          return {{"ok", false}, {"error", "plugins patch must be an object"}};
        }
        for (const auto& [pid, pval] : val.items()) {
          if (pid != plugin_id) {
            return {{"ok", false},
                    {"error", "plugin cannot modify another plugin's config"}};
          }
          if (!pval.is_object()) {
            return {{"ok", false},
                    {"error", "plugin config patch must be an object"}};
          }
        }
      } else {
        return {{"ok", false},
                {"error", "config key '" + key + "' is not writable by plugins"}};
      }
    }
    if (patch.contains("comfyuiBaseUrl")) {
      document["comfyuiBaseUrl"] = patch.at("comfyuiBaseUrl");
    }
    if (patch.contains("plugins")) {
      if (!document.contains("plugins") || !document.at("plugins").is_object()) {
        document["plugins"] = json::object();
      }
      for (const auto& [pid, pval] : patch.at("plugins").items()) {
        if (!document["plugins"].contains(pid) ||
            !document["plugins"].at(pid).is_object()) {
          document["plugins"][pid] = json::object();
        }
        document["plugins"][pid].update(pval);
      }
    }
    platform::ensure_directory(data_dir);
    std::string write_error;
    if (!platform::write_file_atomic(path, document.dump(2) + "\n",
                                     &write_error)) {
      return {{"ok", false},
              {"error", write_error.empty() ? "failed to write config.json"
                                            : write_error}};
    }
    return {{"ok", true}};
  }
  if (method == "path.canonicalize") {
    const std::string raw = params.value("path", std::string());
    if (raw.empty()) {
      return {{"ok", false}, {"error", "path is required"}};
    }
    const Path canonical =
        platform::canonicalize_for_security(platform::path_from_utf8(raw));
    if (canonical.empty()) {
      return {{"ok", false}, {"error", "unable to canonicalize path"}};
    }
    return {{"ok", true}, {"path", platform::path_to_utf8(canonical)}};
  }
  return {{"ok", false}, {"error", "unknown host method: " + method}};
}

int32_t host_call(void* host_ctx, const char* method, const char* params_json,
                  char** response_json) {
  if (response_json != nullptr) {
    *response_json = nullptr;
  }
  if (host_ctx == nullptr || method == nullptr || response_json == nullptr) {
    return -1;
  }
  try {
    json params = json::object();
    if (params_json != nullptr && params_json[0] != '\0') {
      params = json::parse(params_json, nullptr, false);
      if (params.is_discarded()) {
        return write_host_result(
            {{"ok", false}, {"error", "invalid params JSON"}}, response_json);
      }
    }
    HostPluginContext& ctx = *static_cast<HostPluginContext*>(host_ctx);
    if (!ctx.services) {
      return -1;
    }
    return write_host_result(
        host_service(*ctx.services, ctx.plugin_id, method, params),
        response_json);
  } catch (const std::exception& exception) {
    return write_host_result({{"ok", false}, {"error", exception.what()}},
                             response_json);
  } catch (...) {
    return write_host_result({{"ok", false}, {"error", "host call failed"}},
                             response_json);
  }
}

void host_free_string(void* /*host_ctx*/, char* text) { delete[] text; }

std::string trim_output(std::string value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return {};
  }
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

tools::ToolResult parse_plugin_response(const std::string& raw_output,
                                        const std::string& plugin_id,
                                        const std::string& tool_name,
                                        const std::string& stderr_text = {}) {
  const std::string output = trim_output(raw_output);
  json response = json::parse(output, nullptr, false);
  if (response.is_discarded() || !response.is_object()) {
    std::string message =
        "plugin '" + plugin_id + "' returned invalid JSON for tool '" +
        tool_name + "'";
    const std::string detail = trim_output(stderr_text);
    if (!detail.empty()) {
      message += ": " + detail;
    }
    return tools::ToolResult::failure(std::move(message),
                                      "plugin_invalid_response");
  }
  if (!response.contains("ok") || !response.at("ok").is_boolean()) {
    return tools::ToolResult::failure(
        "plugin '" + plugin_id +
            "' response must contain a boolean 'ok' field",
        "plugin_invalid_response");
  }
  if (response.at("ok").get<bool>()) {
    tools::ToolResult success = tools::ToolResult::success("");
    if (response.contains("content")) {
      if (response.at("content").is_string()) {
        success.content = response.at("content").get<std::string>();
      } else {
        success.content = response.at("content").dump(2);
      }
    }
    if (response.contains("nextActions") &&
        response.at("nextActions").is_array()) {
      for (const auto& item : response.at("nextActions")) {
        if (item.is_string()) {
          success.next_actions.push_back(item.get<std::string>());
        }
      }
    }
    return success;
  }
  std::string error = "plugin tool '" + tool_name + "' failed";
  std::string error_class = "plugin_error";
  if (response.contains("error") && response.at("error").is_string()) {
    error = response.at("error").get<std::string>();
  }
  if (response.contains("errorClass") &&
      response.at("errorClass").is_string()) {
    error_class = response.at("errorClass").get<std::string>();
  }
  std::vector<std::string> next_actions;
  if (response.contains("nextActions") &&
      response.at("nextActions").is_array()) {
    for (const auto& item : response.at("nextActions")) {
      if (item.is_string()) {
        next_actions.push_back(item.get<std::string>());
      }
    }
  }
  if (next_actions.empty()) {
    return tools::ToolResult::failure(std::move(error),
                                      std::move(error_class));
  }
  return tools::ToolResult::failure(std::move(error), std::move(error_class),
                                    std::move(next_actions));
}

json path_list_json(const std::vector<Path>& paths) {
  json items = json::array();
  for (const auto& path : paths) {
    if (!path.empty()) {
      items.push_back(platform::path_to_utf8(path));
    }
  }
  return items;
}

json context_json(const tools::ToolContext& context, const Path& plugin_dir) {
  return {
      {"workspace", platform::path_to_utf8(context.workspace)},
      {"dataDir", platform::path_to_utf8(context.data_dir)},
      {"sessionId", context.session_id},
      {"pluginDir", platform::path_to_utf8(plugin_dir)},
      {"allowedDirs", path_list_json(context.allowed_dirs)},
      {"allowedReadDirs", path_list_json(context.allowed_read_dirs)},
      {"allowedWriteDirs", path_list_json(context.allowed_write_dirs)},
      {"deniedDirs", path_list_json(context.denied_dirs)},
  };
}

std::string read_file(const Path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

bool read_string(const json& object, const char* key, std::string* out) {
  if (!object.is_object()) {
    return false;
  }
  const auto found = object.find(key);
  if (found == object.end() || found->is_null()) {
    return true;
  }
  if (!found->is_string()) {
    return false;
  }
  *out = found->get<std::string>();
  return true;
}

bool read_bool(const json& object, const char* key, bool* out) {
  if (!object.is_object()) {
    return false;
  }
  const auto found = object.find(key);
  if (found == object.end() || found->is_null()) {
    return true;
  }
  if (!found->is_boolean()) {
    return false;
  }
  *out = found->get<bool>();
  return true;
}

bool read_int(const json& object, const char* key, int* out) {
  if (!object.is_object()) {
    return false;
  }
  const auto found = object.find(key);
  if (found == object.end() || found->is_null()) {
    return true;
  }
  if (!found->is_number_integer()) {
    return false;
  }
  *out = found->get<int>();
  return true;
}

std::string lower_ascii(std::string value) {
  for (char& c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

bool valid_plugin_id(std::string_view id) {
  if (id.empty()) {
    return false;
  }
  for (const char c : id) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (!(std::isalnum(u) || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

bool valid_tool_name(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  for (const char c : name) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (!(std::isalnum(u) || c == '_' || c == '-' || c == '.' || c == ':')) {
      return false;
    }
  }
  return true;
}

bool is_library_extension(const std::string& extension) {
  const std::string ext = lower_ascii(extension);
  return ext == ".dll" || ext == ".so" || ext == ".dylib";
}

bool is_script_extension(const std::string& extension) {
  const std::string ext = lower_ascii(extension);
  return ext == ".py" || ext == ".js" || ext == ".mjs" || ext == ".cjs" ||
         ext == ".ps1" || ext == ".sh" || ext == ".bash" || ext == ".rb" ||
         ext == ".pl" || ext == ".lua" || ext == ".bat" || ext == ".cmd";
}

std::vector<std::string> default_script_interpreter(
    const std::string& extension,
    std::vector<std::string>* warnings, const std::string& label) {
  const std::string ext = lower_ascii(extension);
  if (ext == ".py") {
#ifdef _WIN32
    return {"python"};
#else
    return {"python3"};
#endif
  }
  if (ext == ".js" || ext == ".mjs" || ext == ".cjs") {
    return {"node"};
  }
  if (ext == ".ps1") {
#ifdef _WIN32
    return {"powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
            "-File"};
#else
    return {"pwsh", "-NoProfile", "-File"};
#endif
  }
  if (ext == ".sh" || ext == ".bash") {
#ifdef _WIN32
    return {"bash"};
#else
    return {"/bin/sh"};
#endif
  }
  if (ext == ".rb") {
    return {"ruby"};
  }
  if (ext == ".pl") {
    return {"perl"};
  }
  if (ext == ".lua") {
    return {"lua"};
  }
  if (ext == ".bat" || ext == ".cmd") {
#ifdef _WIN32
    return {"cmd.exe", "/c"};
#else
    return {"sh", "-c"};
#endif
  }
  if (warnings != nullptr) {
    warnings->push_back(label + ": no default interpreter for extension " +
                        extension + "; set 'interpreter' in the manifest");
  }
  return {};
}

std::string replace_all(std::string text, std::string_view needle,
                        std::string_view replacement) {
  std::size_t position = 0;
  while ((position = text.find(needle, position)) != std::string::npos) {
    text.replace(position, needle.size(), replacement);
    position += replacement.size();
  }
  return text;
}

std::string expand_value(const std::string& value, const Path& manifest_dir,
                         const PluginHostOptions& options,
                         std::vector<std::string>* warnings,
                         const std::string& label) {
  std::map<std::string, std::string> variables = {
      {"pluginDir", platform::path_to_utf8(manifest_dir)},
      {"dataDir", platform::path_to_utf8(options.data_dir)},
      {"workspace", platform::path_to_utf8(options.workspace)},
      {"configDir", platform::path_to_utf8(options.config_dir)},
  };
  std::string expanded = value;
  for (const auto& [name, replacement] : variables) {
    expanded = replace_all(std::move(expanded), "${" + name + "}",
                           replacement);
  }
  bool missing = false;
  expanded = platform::expand_env_references(expanded, &missing);
  if (missing && warnings != nullptr) {
    warnings->push_back(label + ": unresolved environment variable reference");
  }
  return expanded;
}

Path resolve_relative(const Path& base, const std::string& value) {
  if (value.empty()) {
    return {};
  }
  Path path = platform::path_from_utf8(value);
  if (path.is_relative()) {
    path = base / path;
  }
  std::error_code code;
  path = fs::absolute(path, code);
  if (code) {
    return platform::path_from_utf8(value);
  }
  return path.lexically_normal();
}

bool parse_manifest(const Path& manifest_path, const std::string& source,
                    const PluginHostOptions& options,
                    std::vector<std::string>* warnings, Manifest* manifest) {
  const std::string path_text = platform::path_to_utf8(manifest_path);
  const std::string text = read_file(manifest_path);
  if (text.empty()) {
    warnings->push_back(path_text + ": failed to read plugin manifest");
    return false;
  }
  json document;
  try {
    document = json::parse(text);
  } catch (const std::exception& exception) {
    warnings->push_back(path_text + ": invalid JSON: " + exception.what());
    return false;
  }
  if (!document.is_object()) {
    warnings->push_back(path_text + ": plugin manifest must be a JSON object");
    return false;
  }
  const auto fail = [&](const std::string& message) {
    warnings->push_back(path_text + ": " + message);
    return false;
  };

  if (document.contains("schema_version")) {
    if (!document.at("schema_version").is_number_integer() ||
        document.at("schema_version").get<int>() != 1) {
      return fail("schema_version must be 1");
    }
  }

  manifest->manifest_dir = manifest_path.parent_path();
  manifest->info.source = source;
  manifest->info.manifest_path = manifest_path;

  if (!read_string(document, "id", &manifest->info.id) ||
      manifest->info.id.empty() || !valid_plugin_id(manifest->info.id)) {
    return fail("id is required and must match [A-Za-z0-9_-]+");
  }
  if (!read_string(document, "name", &manifest->info.name)) {
    return fail("name must be a string");
  }
  if (manifest->info.name.empty()) {
    manifest->info.name = manifest->info.id;
  }
  if (!read_string(document, "description", &manifest->info.description)) {
    return fail("description must be a string");
  }
  if (!read_string(document, "version", &manifest->info.version)) {
    return fail("version must be a string");
  }
  if (manifest->info.version.empty()) {
    manifest->info.version = "1.0.0";
  }
  if (!read_bool(document, "enabled", &manifest->info.enabled_by_default)) {
    return fail("enabled must be a boolean");
  }

  std::string entry_text;
  if (!read_string(document, "entry", &entry_text)) {
    return fail("entry must be a string");
  }
  if (entry_text.empty() && !read_string(document, "library", &entry_text)) {
    return fail("library must be a string");
  }
  if (entry_text.empty() && !read_string(document, "command", &entry_text)) {
    return fail("command must be a string");
  }
  if (!entry_text.empty()) {
    entry_text = expand_value(entry_text, manifest->manifest_dir, options,
                              warnings, path_text + ": entry");
    manifest->entry_path =
        resolve_relative(manifest->manifest_dir, entry_text);
    std::error_code ec;
    if (!fs::is_regular_file(manifest->entry_path, ec)) {
      return fail("entry file not found: " + entry_text);
    }
  } else {
    // No explicit entry: accept exactly one .dll/.so/.dylib/.exe/script in
    // the plugin folder.
    std::error_code ec;
    std::vector<Path> candidates;
    for (const auto& item : fs::directory_iterator(manifest->manifest_dir, ec)) {
      if (ec) {
        break;
      }
      if (!item.is_regular_file(ec)) {
        continue;
      }
      const std::string ext = lower_ascii(item.path().extension().string());
      if (item.path().filename() == "plugin.json") {
        continue;
      }
      if (is_library_extension(ext) || ext == ".exe" ||
          is_script_extension(ext)) {
        candidates.push_back(item.path());
      }
    }
    std::sort(candidates.begin(), candidates.end());
    if (candidates.size() != 1) {
      return fail("entry is required (found " +
                  std::to_string(candidates.size()) +
                  " candidate plugin files in plugin folder)");
    }
    manifest->entry_path = candidates.front();
  }

  const std::string entry_extension =
      lower_ascii(manifest->entry_path.extension().string());
  const Path canonical_manifest =
      platform::canonicalize_for_security(manifest_path);
  const Path canonical_entry =
      platform::canonicalize_for_security(manifest->entry_path);
  if (!is_path_within(manifest->manifest_dir, manifest->entry_path) ||
      (!canonical_manifest.empty() && !canonical_entry.empty() &&
       canonical_entry == canonical_manifest)) {
    return fail("entry path escapes plugin directory");
  }
  std::string type = "auto";
  if (!read_string(document, "type", &type)) {
    return fail("type must be a string");
  }
  type = lower_ascii(type);
  if (type.empty() || type == "auto") {
    if (is_library_extension(entry_extension)) {
      type = "dll";
    } else if (entry_extension == ".exe") {
      type = "executable";
    } else if (is_script_extension(entry_extension)) {
      type = "script";
    } else {
      return fail("type ('dll', 'executable' or 'script') is required for an "
                  "entry without a recognized extension");
    }
  }
  if (type == "dll" || type == "library" || type == "shared") {
    manifest->is_dll = true;
    manifest->kind = "dll";
  } else if (type == "executable" || type == "exe" || type == "process") {
    manifest->is_dll = false;
    manifest->kind = "executable";
  } else if (type == "script") {
    manifest->is_dll = false;
    manifest->kind = "script";
  } else {
    return fail("type must be 'dll', 'executable' or 'script'");
  }
  manifest->info.kind = manifest->kind;
  manifest->info.entry_path = manifest->entry_path;

  std::vector<std::string> interpreter;
  if (document.contains("interpreter") &&
      !document.at("interpreter").is_null()) {
    const auto& node = document.at("interpreter");
    if (node.is_string()) {
      const std::string value = node.get<std::string>();
      if (!value.empty()) {
        interpreter.push_back(expand_value(
            value, manifest->manifest_dir, options, warnings,
            path_text + ": interpreter"));
      }
    } else if (node.is_array()) {
      for (const auto& item : node) {
        if (!item.is_string()) {
          return fail("interpreter entries must be strings");
        }
        interpreter.push_back(expand_value(
            item.get<std::string>(), manifest->manifest_dir, options, warnings,
            path_text + ": interpreter"));
      }
    } else {
      return fail("interpreter must be a string or an array of strings");
    }
  }
  if (manifest->kind == "script" && interpreter.empty()) {
    interpreter = default_script_interpreter(
        entry_extension, warnings, path_text + ": interpreter");
    if (interpreter.empty()) {
      return fail("script entry requires an 'interpreter' or a recognized "
                  "script extension");
    }
  }
  if (manifest->kind != "dll") {
    if (manifest->kind == "executable") {
      manifest->launch_prefix.push_back(
          platform::path_to_utf8(manifest->entry_path));
    } else {
      manifest->launch_prefix = interpreter;
      manifest->launch_prefix.push_back(
          platform::path_to_utf8(manifest->entry_path));
    }
  }

  if (document.contains("args")) {
    if (!document.at("args").is_array()) {
      return fail("args must be an array of strings");
    }
    for (const auto& item : document.at("args")) {
      if (!item.is_string()) {
        return fail("args entries must be strings");
      }
      manifest->args.push_back(expand_value(
          item.get<std::string>(), manifest->manifest_dir, options, warnings,
          path_text + ": args"));
    }
  }
  if (document.contains("env")) {
    if (!document.at("env").is_object()) {
      return fail("env must be an object of string values");
    }
    for (const auto& [key, value] : document.at("env").items()) {
      if (!value.is_string()) {
        return fail("env." + key + " must be a string");
      }
      manifest->env.emplace_back(
          key, expand_value(value.get<std::string>(), manifest->manifest_dir,
                            options, warnings, path_text + ": env." + key));
    }
  }

  std::string cwd_text;
  const char* cwd_key =
      document.contains("workingDirectory") ? "workingDirectory" : "cwd";
  if (!read_string(document, cwd_key, &cwd_text)) {
    return fail("cwd must be a string");
  }
  if (cwd_text.empty()) {
    manifest->working_directory = manifest->manifest_dir;
  } else {
    const std::string expanded =
        expand_value(cwd_text, manifest->manifest_dir, options, warnings,
                     path_text + ": cwd");
    manifest->working_directory =
        resolve_relative(manifest->manifest_dir, expanded);
    const bool in_plugin_dir =
        is_path_within(manifest->manifest_dir, manifest->working_directory);
    const bool in_workspace =
        !options.workspace.empty() &&
        is_path_within(options.workspace, manifest->working_directory);
    if (!in_plugin_dir && !in_workspace) {
      return fail("workingDirectory escapes plugin directory and workspace");
    }
  }

  if (!read_int(document, "timeoutMs", &manifest->timeout_ms)) {
    return fail("timeoutMs must be an integer");
  }
  manifest->timeout_ms =
      std::clamp(manifest->timeout_ms, kMinPluginTimeoutMs,
                 kMaxPluginTimeoutMs);

  if (!document.contains("tools") || !document.at("tools").is_array() ||
      document.at("tools").empty()) {
    return fail("tools is required and must be a non-empty array");
  }
  for (const auto& node : document.at("tools")) {
    if (!node.is_object()) {
      return fail("tools entries must be objects");
    }
    ToolSpec tool;
    if (!read_string(node, "name", &tool.name) || tool.name.empty() ||
        !valid_tool_name(tool.name)) {
      return fail("tool name is required and must match [A-Za-z0-9_.:-]+");
    }
    const bool duplicate =
        std::any_of(manifest->tools.begin(), manifest->tools.end(),
                    [&](const ToolSpec& existing) {
                      return existing.name == tool.name;
                    });
    if (duplicate) {
      return fail("duplicate tool name: " + tool.name);
    }
    if (!read_string(node, "description", &tool.description)) {
      return fail("tool '" + tool.name + "' description must be a string");
    }
    if (node.contains("parameters")) {
      if (!node.at("parameters").is_object()) {
        return fail("tool '" + tool.name + "' parameters must be an object");
      }
      tool.parameters = node.at("parameters");
    }
    if (!read_bool(node, "writesFiles", &tool.writes_files) ||
        !read_bool(node, "writes_files", &tool.writes_files)) {
      return fail("tool '" + tool.name + "' writesFiles must be a boolean");
    }
    if (!read_bool(node, "sideEffects", &tool.side_effects) ||
        !read_bool(node, "side_effects", &tool.side_effects)) {
      return fail("tool '" + tool.name + "' sideEffects must be a boolean");
    }
    if (!read_bool(node, "allowInPlan", &tool.allow_in_plan) ||
        !read_bool(node, "allow_in_plan", &tool.allow_in_plan)) {
      return fail("tool '" + tool.name + "' allowInPlan must be a boolean");
    }
    if (!read_bool(node, "allowInReadonly", &tool.allow_in_readonly) ||
        !read_bool(node, "allow_in_readonly", &tool.allow_in_readonly)) {
      return fail("tool '" + tool.name +
                  "' allowInReadonly must be a boolean");
    }
    manifest->info.tools.push_back(tool.name);
    manifest->tools.push_back(std::move(tool));
  }
  return true;
}

std::vector<Path> discover_manifests(const Path& root) {
  std::vector<Path> paths;
  if (root.empty()) {
    return paths;
  }
  std::set<Path> seen;
  const auto add = [&](const Path& path) {
    const Path normalized = path.lexically_normal();
    if (seen.insert(normalized).second) {
      paths.push_back(normalized);
    }
  };
  std::error_code ec;
  if (fs::is_regular_file(root / "plugin.json", ec)) {
    add(root / "plugin.json");
  }
  if (!fs::is_directory(root, ec)) {
    return paths;
  }
  std::error_code iter_ec;
  for (fs::recursive_directory_iterator it(
           root, fs::directory_options::skip_permission_denied, iter_ec),
       end;
       !iter_ec && it != end; it.increment(iter_ec)) {
    std::error_code type_ec;
    if (it->is_regular_file(type_ec) &&
        it->path().filename() == "plugin.json") {
      add(it->path());
    }
  }
  std::sort(paths.begin(), paths.end());
  return paths;
}

tools::ToolResult invoke_external_tool(
    exec::IProcessRunner& runner, const Manifest& manifest,
    const std::string& tool_name, const json& arguments,
    const tools::ToolContext& context) {
  if (!arguments.is_object()) {
    return tools::ToolResult::failure(
        "plugin tool '" + tool_name + "' expects a JSON object of arguments",
        "invalid_arguments");
  }
  const json request = {
      {"protocol", "kantoku-tool-plugin"},
      {"protocolVersion", 1},
      {"plugin", manifest.info.id},
      {"tool", tool_name},
      {"arguments", arguments},
      {"context", context_json(context, manifest.manifest_dir)},
  };
  exec::ProcessRequest process;
  process.argv = manifest.launch_prefix;
  process.argv.insert(process.argv.end(), manifest.args.begin(),
                      manifest.args.end());
  process.filter_environment = true;
  process.env_allowlist = exec::default_env_allowlist();
  process.env_extra = manifest.env;
  process.working_directory = manifest.working_directory;
  process.timeout_ms = manifest.timeout_ms;
  process.stdin_data = request.dump();
  process.close_stdin = true;
  process.use_shell = false;
  process.create_no_window = true;

  const exec::ProcessResult result = runner.run(process);
  if (!result.spawned()) {
    return tools::ToolResult::failure(
        "plugin '" + manifest.info.id + "' could not be started: " +
            (result.error.empty() ? "spawn failed" : result.error),
        "plugin_unavailable");
  }
  if (result.timed_out()) {
    return tools::ToolResult::failure(
        "plugin '" + manifest.info.id + "' timed out after " +
            std::to_string(manifest.timeout_ms) + "ms",
        "plugin_timeout");
  }
  if (!result.ok()) {
    const std::string detail = trim_output(result.std_err);
    std::string message = "plugin '" + manifest.info.id +
                          "' exited with code " +
                          std::to_string(result.exit_code);
    if (!detail.empty()) {
      message += ": " + detail;
    }
    return tools::ToolResult::failure(std::move(message), "plugin_error");
  }
  return parse_plugin_response(result.std_out, manifest.info.id, tool_name,
                               result.std_err);
}

struct DllPlugin {
  Path path;
#ifdef _WIN32
  HMODULE handle = nullptr;
#else
  void* handle = nullptr;
#endif
  void* instance = nullptr;
  kantoku_plugin_create_fn create = nullptr;
  kantoku_plugin_destroy_fn destroy = nullptr;
  kantoku_plugin_invoke_fn invoke = nullptr;
  kantoku_plugin_free_string_fn free_string = nullptr;
  // Keeps the host service context alive as long as the loaded plugin.
  std::unique_ptr<HostPluginContext> host_ctx;
  std::mutex invoke_mutex;

  ~DllPlugin() {
    if (destroy != nullptr && instance != nullptr) {
      destroy(instance);
      instance = nullptr;
    }
    if (handle != nullptr) {
#ifdef _WIN32
      FreeLibrary(handle);
#else
      dlclose(handle);
#endif
      handle = nullptr;
    }
  }
};

std::string load_error_text() {
#ifdef _WIN32
  return "LoadLibrary failed (error " +
         std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
#else
  const char* error = dlerror();
  return error != nullptr ? std::string(error) : std::string("dlopen failed");
#endif
}

std::string symbol_error_text() {
#ifdef _WIN32
  return "GetProcAddress failed (error " +
         std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
#else
  const char* error = dlerror();
  return error != nullptr ? std::string(error)
                          : std::string("missing plugin export");
#endif
}

std::shared_ptr<DllPlugin> load_dll_plugin(
    const Manifest& manifest, std::vector<std::string>* warnings) {
  auto plugin = std::make_shared<DllPlugin>();
  plugin->path = manifest.entry_path;
  const std::string path_text = platform::path_to_utf8(manifest.entry_path);
#ifdef _WIN32
  plugin->handle = LoadLibraryW(manifest.entry_path.native().c_str());
#else
  plugin->handle = dlopen(manifest.entry_path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
  if (plugin->handle == nullptr) {
    warnings->push_back(path_text + ": " + load_error_text());
    return nullptr;
  }

  auto load_symbol = [&](const char* name) -> void* {
#ifdef _WIN32
    void* address = reinterpret_cast<void*>(
        GetProcAddress(plugin->handle, name));
#else
    void* address = dlsym(plugin->handle, name);
#endif
    if (address == nullptr) {
      warnings->push_back(path_text + ": missing symbol " + name + " (" +
                          symbol_error_text() + ")");
    }
    return address;
  };

  auto abi_version_fn = reinterpret_cast<kantoku_plugin_abi_version_fn>(
      load_symbol("kantoku_plugin_abi_version"));
  plugin->create = reinterpret_cast<kantoku_plugin_create_fn>(
      load_symbol("kantoku_plugin_create"));
  plugin->destroy = reinterpret_cast<kantoku_plugin_destroy_fn>(
      load_symbol("kantoku_plugin_destroy"));
  plugin->invoke = reinterpret_cast<kantoku_plugin_invoke_fn>(
      load_symbol("kantoku_plugin_invoke"));
  plugin->free_string = reinterpret_cast<kantoku_plugin_free_string_fn>(
      load_symbol("kantoku_plugin_free_string"));
  if (abi_version_fn == nullptr || plugin->create == nullptr ||
      plugin->destroy == nullptr || plugin->invoke == nullptr ||
      plugin->free_string == nullptr) {
    return nullptr;
  }
  if (abi_version_fn() != KANTOKU_PLUGIN_ABI_VERSION) {
    warnings->push_back(path_text + ": unsupported plugin ABI version " +
                        std::to_string(abi_version_fn()));
    return nullptr;
  }
  return plugin;
}

}  // namespace

struct PluginHost::State {
  PluginHostOptions options;
  std::shared_ptr<HostServices> services;
  std::shared_ptr<exec::IProcessRunner> runner;
  struct Entry {
    PluginInfo info;
    std::vector<tools::ToolDefinition> tools;
  };
  std::vector<Entry> entries;
  std::vector<std::string> warnings;
};

PluginHost::PluginHost(PluginHostOptions options)
    : state_(std::make_shared<State>()) {
  state_->options = std::move(options);
  state_->services = std::make_shared<HostServices>();
  state_->services->options = state_->options;
  if (state_->options.http != nullptr) {
    state_->services->http = std::shared_ptr<platform::IHttpClient>(
        state_->options.http, [](platform::IHttpClient*) {});
  } else {
    state_->services->http =
        std::shared_ptr<platform::IHttpClient>(platform::make_http_client());
  }
  if (state_->options.process_runner != nullptr) {
    state_->runner = std::shared_ptr<exec::IProcessRunner>(
        state_->options.process_runner, [](exec::IProcessRunner*) {});
  } else {
    state_->runner =
        std::shared_ptr<exec::IProcessRunner>(exec::make_process_runner());
  }

  auto add_entry = [&](State::Entry entry) {
    const auto existing =
        std::find_if(state_->entries.begin(), state_->entries.end(),
                     [&](const State::Entry& candidate) {
                       return candidate.info.id == entry.info.id;
                     });
    if (existing != state_->entries.end()) {
      if (existing->info.source == "bundled" && entry.info.source == "data") {
        state_->warnings.push_back(
            "workspace plugin '" + entry.info.id +
            "' cannot override bundled plugin");
        return;
      }
      *existing = std::move(entry);
    } else {
      state_->entries.push_back(std::move(entry));
    }
  };

  struct LazyDllState {
    Manifest manifest;
    std::shared_ptr<HostServices> services;
    std::mutex load_mutex;
    bool attempted = false;
    std::shared_ptr<DllPlugin> plugin;
    std::string error;
  };

  const auto load_directory = [&](const Path& root, const std::string& source) {
    const auto manifests = discover_manifests(root);
    for (const auto& manifest_path : manifests) {
      Manifest manifest;
      if (!parse_manifest(manifest_path, source, state_->options,
                          &state_->warnings, &manifest)) {
        continue;
      }
      State::Entry entry;
      entry.info = manifest.info;
      if (manifest.is_dll) {
        // Defer LoadLibraryW/dlopen and kantoku_plugin_create() until the
        // first invocation of an enabled tool so disabled or unused DLLs
        // are never loaded into the process.
        auto lazy = std::make_shared<LazyDllState>();
        lazy->manifest = manifest;
        lazy->services = state_->services;
        for (const auto& tool_spec : manifest.tools) {
          tools::ToolDefinition definition;
          definition.name = tool_spec.name;
          definition.description =
              tool_spec.description.empty()
                  ? ("Tool supplied by plugin " + manifest.info.id)
                  : tool_spec.description;
          definition.parameters = tool_spec.parameters;
          definition.plugin = manifest.info.id;
          definition.plugin_enabled_by_default =
              manifest.info.enabled_by_default;
          definition.writes_files = tool_spec.writes_files;
          definition.side_effects = tool_spec.side_effects;
          definition.allow_in_plan = tool_spec.allow_in_plan;
          definition.allow_in_readonly = tool_spec.allow_in_readonly;
          const std::string tool_name = tool_spec.name;
          const std::string plugin_id = manifest.info.id;
          const Path manifest_dir = manifest.manifest_dir;
          definition.handler = [lazy, tool_name, plugin_id, manifest_dir](
                                   const json& arguments,
                                   const tools::ToolContext& context)
              -> tools::ToolResult {
            if (!arguments.is_object()) {
              return tools::ToolResult::failure(
                  "plugin tool '" + tool_name +
                      "' expects a JSON object of arguments",
                  "invalid_arguments");
            }
            std::shared_ptr<DllPlugin> plugin;
            std::string load_error;
            {
              std::lock_guard<std::mutex> lock(lazy->load_mutex);
              if (!lazy->attempted) {
                lazy->attempted = true;
                std::vector<std::string> load_warnings;
                auto loaded = load_dll_plugin(lazy->manifest, &load_warnings);
                if (!loaded) {
                  lazy->error = load_warnings.empty()
                                    ? "failed to load plugin DLL"
                                    : load_warnings.front();
                } else {
                  loaded->host_ctx = std::make_unique<HostPluginContext>();
                  loaded->host_ctx->services = lazy->services;
                  loaded->host_ctx->plugin_id = plugin_id;
                  const kantoku_host_api host_api = {
                      KANTOKU_PLUGIN_ABI_VERSION, loaded->host_ctx.get(),
                      &host_call, &host_free_string};
                  loaded->instance = loaded->create(&host_api);
                  if (loaded->instance == nullptr) {
                    lazy->error = "kantoku_plugin_create returned null";
                  } else {
                    lazy->plugin = std::move(loaded);
                  }
                }
              }
              plugin = lazy->plugin;
              load_error = lazy->error;
            }
            if (!plugin) {
              return tools::ToolResult::failure(
                  "plugin '" + plugin_id + "' failed to load: " + load_error,
                  "plugin_unavailable");
            }
            const json ctx = context_json(context, manifest_dir);
            const std::string args_text = arguments.dump(
                -1, ' ', false, json::error_handler_t::replace);
            const std::string ctx_text = ctx.dump(
                -1, ' ', false, json::error_handler_t::replace);
            char* response = nullptr;
            std::string response_text;
            int32_t rc = -1;
            {
              std::lock_guard<std::mutex> invoke_lock(plugin->invoke_mutex);
              rc = plugin->invoke(
                  plugin->instance, tool_name.c_str(), args_text.c_str(),
                  ctx_text.c_str(), &response);
              if (response != nullptr) {
                response_text.assign(response);
                plugin->free_string(response);
              }
            }
            if (rc != 0 || response_text.empty()) {
              return tools::ToolResult::failure(
                  "plugin '" + plugin_id + "' tool '" + tool_name +
                      "' failed to invoke",
                  "plugin_error");
            }
            return parse_plugin_response(response_text, plugin_id, tool_name);
          };
          entry.tools.push_back(std::move(definition));
        }
      } else {
        for (const auto& tool_spec : manifest.tools) {
          tools::ToolDefinition definition;
          definition.name = tool_spec.name;
          definition.description =
              tool_spec.description.empty()
                  ? ("Tool supplied by plugin " + manifest.info.id)
                  : tool_spec.description;
          definition.parameters = tool_spec.parameters;
          definition.plugin = manifest.info.id;
          definition.plugin_enabled_by_default =
              manifest.info.enabled_by_default;
          definition.writes_files = tool_spec.writes_files;
          definition.side_effects = tool_spec.side_effects;
          definition.allow_in_plan = tool_spec.allow_in_plan;
          definition.allow_in_readonly = tool_spec.allow_in_readonly;
          const std::string tool_name = tool_spec.name;
          auto shared_manifest = std::make_shared<Manifest>(manifest);
          auto runner = state_->runner;
          definition.handler = [runner, shared_manifest, tool_name](
                                   const json& arguments,
                                   const tools::ToolContext& context) {
            return invoke_external_tool(*runner, *shared_manifest, tool_name,
                                        arguments, context);
          };
          entry.tools.push_back(std::move(definition));
        }
      }
      add_entry(std::move(entry));
    }
  };

  Path bundled_root = state_->options.bundled_plugins_dir;
  if (bundled_root.empty()) {
    const Path exe_dir = platform::executable_dir();
    if (!exe_dir.empty()) {
      bundled_root = exe_dir / "plugins";
    }
  }
  if (!bundled_root.empty()) {
    load_directory(bundled_root, "bundled");
  }
  std::vector<Path> loaded_roots;
  if (!state_->options.config_dir.empty()) {
    const Path root = state_->options.config_dir / "plugins";
    loaded_roots.push_back(root.lexically_normal());
    load_directory(root, "config");
  }
  if (state_->options.workspace_trusted &&
      !state_->options.data_dir.empty()) {
    const Path root = state_->options.data_dir / "plugins";
    const bool duplicate =
        std::any_of(loaded_roots.begin(), loaded_roots.end(),
                    [&](const Path& existing) {
                      return existing == root.lexically_normal();
                    });
    if (!duplicate) {
      load_directory(root, "data");
    }
  }
}

PluginHost::~PluginHost() = default;

void PluginHost::register_tools(tools::ToolRegistry& registry) {
  for (const auto& entry : state_->entries) {
    for (const auto& tool : entry.tools) {
      if (registry.find(tool.name) != nullptr) {
        state_->warnings.push_back("plugin '" + entry.info.id + "' tool '" +
                                   tool.name +
                                   "' was not registered: a tool with that "
                                   "name already exists");
        continue;
      }
      registry.add(tool);
    }
  }
}

std::vector<PluginInfo> PluginHost::list() const {
  std::vector<PluginInfo> infos;
  infos.reserve(state_->entries.size());
  for (const auto& entry : state_->entries) {
    infos.push_back(entry.info);
  }
  return infos;
}

const std::vector<std::string>& PluginHost::warnings() const {
  return state_->warnings;
}

tools::ToolRegistry without_disabled_plugins(const tools::ToolRegistry& source,
                                             const agent::AgentConfig& config) {
  tools::ToolRegistry filtered;
  for (const auto& tool : source.tools()) {
    if (!tool.plugin.empty()) {
      const auto found = config.plugin_enabled.find(tool.plugin);
      const bool enabled = found != config.plugin_enabled.end()
                               ? found->second
                               : tool.plugin_enabled_by_default;
      if (!enabled) {
        continue;
      }
    }
    filtered.add(tool);
  }
  return filtered;
}

}  // namespace kantoku::plugins
