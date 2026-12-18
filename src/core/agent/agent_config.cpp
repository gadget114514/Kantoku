#include "core/agent/agent_config.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <fstream>
#include <sstream>

#include "core/catalog/builtin_providers.h"
#include "core/secrets/key_store.h"
#include "platform/platform.h"

namespace kantoku::agent {
namespace {

namespace catalog = kantoku::catalog;

const std::vector<catalog::CatalogProvider>& builtin_provider_defs() {
  static const std::vector<catalog::CatalogProvider> defs =
      catalog::load_builtin_providers(catalog::default_config_dir());
  return defs;
}

const catalog::CatalogProvider* find_builtin_provider(std::string_view id) {
  for (const auto& provider : builtin_provider_defs()) {
    if (provider.id == id) {
      return &provider;
    }
  }
  return nullptr;
}

std::string read_string(const nlohmann::json& object,
                        std::initializer_list<const char*> keys,
                        std::string fallback = {}) {
  if (!object.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
      continue;
    }
    if (it->is_string()) {
      return it->get<std::string>();
    }
  }
  return fallback;
}

bool read_bool(const nlohmann::json& object,
               std::initializer_list<const char*> keys, bool fallback) {
  if (!object.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
      continue;
    }
    if (it->is_boolean()) {
      return it->get<bool>();
    }
  }
  return fallback;
}

std::int64_t read_int(const nlohmann::json& object,
                      std::initializer_list<const char*> keys,
                      std::int64_t fallback) {
  if (!object.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
      continue;
    }
    if (it->is_number()) {
      return it->get<std::int64_t>();
    }
  }
  return fallback;
}

double read_double(const nlohmann::json& object,
                   std::initializer_list<const char*> keys, double fallback) {
  if (!object.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
      continue;
    }
    if (it->is_number()) {
      return it->get<double>();
    }
  }
  return fallback;
}

std::string env_or(std::string_view name, std::string fallback = {}) {
  const auto value = platform::get_env(name);
  if (value.has_value() && !value->empty()) {
    return *value;
  }
  return fallback;
}

std::string lowercase_ascii(std::string_view value) {
  std::string lower(value);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return lower;
}

bool is_opencode_go_kind(std::string_view value) {
  const std::string lower = lowercase_ascii(value);
  return lower == "opencode-go" || lower == "opencode_go" ||
         lower == "opencode go" || lower == "go";
}

bool is_opencode_kind(std::string_view value) {
  const std::string lower = lowercase_ascii(value);
  return lower == "opencode" || lower == "opencode-zen" || lower == "zen";
}

llm::ProviderKind parse_kind(const std::string& value) {
  const std::string lower = lowercase_ascii(value);
  if (lower == "anthropic" || lower == "claude") {
    return llm::ProviderKind::Anthropic;
  }
  return llm::ProviderKind::OpenAi;
}

constexpr const char* kDefaultOpenAiBaseUrl = "https://api.openai.com/v1";
constexpr const char* kDefaultOpenAiModel = "gpt-4o-mini";
constexpr const char* kDefaultOpenCodeBaseUrl = "https://opencode.ai/zen/v1";
constexpr const char* kDefaultOpenCodeModel = "subq-savant-1.4-free";
constexpr const char* kDefaultOpenCodeGoBaseUrl = "https://opencode.ai/zen/go/v1";
constexpr const char* kDefaultOpenCodeGoModel = "deepseek-v4.1-flash";

llm::ProviderConfig parse_provider_config(const nlohmann::json& node,
                                          const llm::ProviderConfig& fallback) {
  llm::ProviderConfig config = fallback;
  if (!node.is_object()) {
    return config;
  }
  const std::string kind = read_string(node, {"kind", "type"}, {});
  if (!kind.empty()) {
    config.kind = parse_kind(kind);
  }
  config.base_url = read_string(node, {"baseUrl", "base_url", "url"},
                                config.base_url);
  config.api_key_spec =
      read_string(node, {"apiKey", "api_key", "apiKeySpec", "api_key_spec"},
                  config.api_key_spec);
  config.anthropic_version =
      read_string(node, {"anthropicVersion", "anthropic_version"},
                  config.anthropic_version);
  const auto timeout = read_int(node, {"timeoutMs", "timeout_ms"}, 0);
  if (timeout > 0) {
    config.timeout_ms = static_cast<int>(timeout);
  }
  if (node.contains("headers") && node.at("headers").is_object()) {
    std::vector<std::pair<std::string, std::string>> headers;
    for (const auto& [name, value] : node.at("headers").items()) {
      if (value.is_string()) {
        headers.emplace_back(name, value.get<std::string>());
      }
    }
    config.extra_headers = std::move(headers);
  }
  return config;
}

ProviderSettings parse_provider_settings(const nlohmann::json& node,
                                         const ProviderSettings& fallback) {
  ProviderSettings settings = fallback;
  settings.provider = parse_provider_config(node, fallback.provider);
  settings.model = read_string(node, {"model", "defaultModel", "default_model"},
                               fallback.model);
  return settings;
}

std::filesystem::path default_skills_dir(const std::filesystem::path& data_dir) {
  if (data_dir.empty()) {
    return {};
  }
  return data_dir / "skills";
}

}  // namespace

std::string_view role_name(Role role) {
  switch (role) {
    case Role::Design:
      return "design";
    case Role::Supervisor:
      return "supervisor";
    case Role::Compaction:
      return "compaction";
    case Role::Router:
      return "router";
  }
  return "supervisor";
}

Role role_from_string(std::string_view name) {
  if (name == "design") {
    return Role::Design;
  }
  if (name == "compaction") {
    return Role::Compaction;
  }
  if (name == "router") {
    return Role::Router;
  }
  return Role::Supervisor;
}

std::string RoleModels::model_for(Role role) const {
  switch (role) {
    case Role::Design:
      if (!design.empty()) {
        return design;
      }
      break;
    case Role::Supervisor:
      if (!supervisor.empty()) {
        return supervisor;
      }
      break;
    case Role::Compaction:
      if (!compaction.empty()) {
        return compaction;
      }
      break;
    case Role::Router:
      if (!router.empty()) {
        return router;
      }
      // The router is a cheap classifier: reuse the compaction model when no
      // dedicated router model is configured.
      if (!compaction.empty()) {
        return compaction;
      }
      break;
  }
  return default_model;
}

AgentConfig default_agent_config(const std::filesystem::path& data_dir) {
  AgentConfig config;

  const std::string provider_env = env_or("KANTOKU_PROVIDER");
  const std::string kantoku_base = env_or("KANTOKU_BASE_URL");
  const std::string openai_base = env_or("OPENAI_BASE_URL");
  std::string base_url = !kantoku_base.empty() ? kantoku_base : openai_base;
  const bool has_explicit_base_url = !base_url.empty();

  std::string api_key_spec = env_or("KANTOKU_API_KEY_SPEC");
  const bool has_explicit_api_key = !api_key_spec.empty();
  const bool has_openai_key =
      platform::get_env("OPENAI_API_KEY").value_or("").size() > 0;
  const bool has_opencode_key =
      platform::get_env("OPENCODE_API_KEY").value_or("").size() > 0;
  if (api_key_spec.empty() && has_openai_key) {
    api_key_spec = "env:OPENAI_API_KEY";
  }

  const std::string model_env = env_or("KANTOKU_MODEL");
  const bool has_explicit_model = !model_env.empty();

  config.provider.provider.kind = llm::ProviderKind::OpenAi;
  config.provider.provider.base_url =
      has_explicit_base_url ? base_url : kDefaultOpenAiBaseUrl;
  config.provider.provider.api_key_spec = api_key_spec;
  config.provider.model =
      has_explicit_model ? model_env : kDefaultOpenAiModel;

  config.roles.default_model = config.provider.model;
  config.roles.supervisor = config.provider.model;
  config.roles.design = config.provider.model;
  config.roles.compaction = config.provider.model;
  config.roles.router = config.provider.model;

  config.compaction.endpoint = config.provider;
  config.tools.skills_dir = default_skills_dir(data_dir);

  if (!provider_env.empty()) {
    apply_provider_override(config, provider_env, has_explicit_base_url,
                            has_explicit_api_key, has_explicit_model);
  } else if (!has_explicit_base_url && !has_explicit_api_key &&
             !has_openai_key && has_opencode_key) {
    apply_provider_override(config, "opencode", false, false,
                            has_explicit_model);
  }
  return config;
}

void apply_provider_override(AgentConfig& config, std::string_view provider_name,
                             bool has_explicit_base_url,
                             bool has_explicit_api_key,
                             bool has_explicit_model) {
  if (provider_name.empty()) {
    return;
  }
  const std::string lower = lowercase_ascii(provider_name);
  const std::string previous_model = config.provider.model;
  secrets::KeyStore key_store;
  if (is_opencode_go_kind(lower)) {
    config.provider.provider.kind = llm::ProviderKind::OpenAi;
    if (!has_explicit_base_url) {
      config.provider.provider.base_url = kDefaultOpenCodeGoBaseUrl;
    }
    if (!has_explicit_api_key) {
      config.provider.provider.api_key_spec =
          key_store.has("opencode-go") ? "key:opencode-go"
                                       : "opencode:opencode-go";
    }
    if (!has_explicit_model &&
        (config.provider.model.empty() ||
         config.provider.model == kDefaultOpenAiModel ||
         config.provider.model == kDefaultOpenCodeModel)) {
      config.provider.model = kDefaultOpenCodeGoModel;
    }
  } else if (is_opencode_kind(lower)) {
    config.provider.provider.kind = llm::ProviderKind::OpenAi;
    if (!has_explicit_base_url) {
      config.provider.provider.base_url = kDefaultOpenCodeBaseUrl;
    }
    if (!has_explicit_api_key) {
      config.provider.provider.api_key_spec =
          key_store.has("opencode") ? "key:opencode" : "opencode:opencode";
    }
    if (!has_explicit_model &&
        (config.provider.model.empty() ||
         config.provider.model == kDefaultOpenAiModel ||
         config.provider.model == kDefaultOpenCodeGoModel)) {
      config.provider.model = kDefaultOpenCodeModel;
    }
  } else if (lower == "anthropic" || lower == "claude") {
    config.provider.provider.kind = llm::ProviderKind::Anthropic;
    if (!has_explicit_base_url) {
      config.provider.provider.base_url = "https://api.anthropic.com";
    }
    if (!has_explicit_api_key) {
      config.provider.provider.api_key_spec =
          key_store.has("anthropic") ? "key:anthropic"
                                     : "env:ANTHROPIC_API_KEY";
    }
  } else {
    config.provider.provider.kind = llm::ProviderKind::OpenAi;
    if (!has_explicit_base_url) {
      config.provider.provider.base_url = kDefaultOpenAiBaseUrl;
    }
    if (!has_explicit_api_key) {
      config.provider.provider.api_key_spec =
          key_store.has("openai") ? "key:openai" : "env:OPENAI_API_KEY";
    }
  }

  std::string builtin_id;
  if (is_opencode_go_kind(lower)) {
    builtin_id = "opencode-go";
  } else if (is_opencode_kind(lower)) {
    builtin_id = "opencode";
  } else {
    builtin_id = lower;
  }
  if (const catalog::CatalogProvider* builtin =
          find_builtin_provider(builtin_id)) {
    // Provider-specific request headers (for example OpenCode's session
    // routing) are declared in builtin-providers.json.
    config.provider.provider.extra_headers = builtin->headers;
  }

  auto sync_role = [&](std::string& role_model) {
    if (role_model.empty() || role_model == previous_model) {
      role_model = config.provider.model;
    }
  };
  sync_role(config.roles.default_model);
  sync_role(config.roles.supervisor);
  sync_role(config.roles.design);
  sync_role(config.roles.compaction);
  sync_role(config.roles.router);
  if (!config.compaction.has_endpoint) {
    config.compaction.endpoint = config.provider;
  }
}

AgentConfig parse_agent_config(const nlohmann::json& document,
                               const std::filesystem::path& data_dir,
                               std::string* error) {
  AgentConfig config = default_agent_config(data_dir);
  if (!document.is_object()) {
    if (error != nullptr) {
      *error = "config root must be a JSON object";
    }
    return config;
  }

  if (document.contains("provider")) {
    const auto& provider_node = document.at("provider");
    const std::string raw_kind = read_string(provider_node, {"kind", "type"}, {});
    const bool has_explicit_base =
        !read_string(provider_node, {"baseUrl", "base_url", "url"}, {}).empty();
    const bool has_explicit_key =
        !read_string(provider_node,
                     {"apiKey", "api_key", "apiKeySpec", "api_key_spec"}, {})
             .empty();
    const bool has_explicit_model =
        !read_string(provider_node, {"model", "defaultModel", "default_model"}, {})
             .empty() ||
        (document.contains("model") && document.at("model").is_string());

    config.provider = parse_provider_settings(provider_node, config.provider);
    if (is_opencode_kind(raw_kind) || is_opencode_go_kind(raw_kind)) {
      apply_provider_override(config, raw_kind, has_explicit_base,
                              has_explicit_key, has_explicit_model);
    }
    if (config.provider.model.empty()) {
      config.provider.model = config.roles.default_model;
    }
  }

  if (document.contains("model") && document.at("model").is_string()) {
    config.provider.model = document.at("model").get<std::string>();
  }

  std::string base_model = config.provider.model;
  if (base_model.empty()) {
    base_model = config.roles.default_model;
  }
  if (document.contains("roles") && document.at("roles").is_object()) {
    const auto& roles = document.at("roles");
    const std::string configured_default =
        read_string(roles, {"default", "defaultModel", "default_model"},
                    base_model);
    if (!configured_default.empty()) {
      base_model = configured_default;
    }
    config.roles.default_model = base_model;
    config.roles.design = read_string(roles, {"design"}, base_model);
    config.roles.supervisor = read_string(roles, {"supervisor"}, base_model);
    config.roles.compaction = read_string(roles, {"compaction"}, base_model);
    config.roles.router = read_string(roles, {"router"}, {});
  } else {
    config.roles.default_model = base_model;
    config.roles.design = base_model;
    config.roles.supervisor = base_model;
    config.roles.compaction = base_model;
    config.roles.router = base_model;
  }
  if (config.roles.default_model.empty()) {
    config.roles.default_model = config.provider.model;
  }
  if (config.roles.design.empty()) {
    config.roles.design = config.roles.default_model;
  }
  if (config.roles.supervisor.empty()) {
    config.roles.supervisor = config.roles.default_model;
  }
  if (config.roles.compaction.empty()) {
    config.roles.compaction = config.roles.default_model;
  }
  if (config.roles.router.empty()) {
    config.roles.router = config.roles.compaction;
  }

  if (document.contains("compaction") && document.at("compaction").is_object()) {
    const auto& node = document.at("compaction");
    config.compaction.context_window =
        read_int(node, {"contextWindow", "context_window", "window"},
                 config.compaction.context_window);
    config.compaction.trigger_ratio =
        read_double(node, {"triggerRatio", "trigger_ratio", "threshold"},
                    config.compaction.trigger_ratio);
    config.compaction.enable_llm =
        read_bool(node, {"enableLlm", "enable_llm", "useLlm", "use_llm"},
                  config.compaction.enable_llm);
    const auto keep =
        read_int(node, {"keepRecentMessages", "keep_recent_messages"}, 0);
    if (keep > 0) {
      config.compaction.keep_recent_messages =
          static_cast<std::size_t>(keep);
    }
    const auto max_summary =
        read_int(node, {"maxSummaryLines", "max_summary_lines"}, 0);
    if (max_summary > 0) {
      config.compaction.max_summary_lines =
          static_cast<std::size_t>(max_summary);
    }
    if (node.contains("endpoint") && node.at("endpoint").is_object()) {
      config.compaction.endpoint = parse_provider_settings(
          node.at("endpoint"), config.compaction.endpoint);
      config.compaction.has_endpoint = true;
    } else if (node.contains("baseUrl") || node.contains("base_url") ||
               node.contains("model")) {
      config.compaction.endpoint =
          parse_provider_settings(node, config.compaction.endpoint);
      config.compaction.has_endpoint = true;
    }
  }
  if (!config.compaction.has_endpoint) {
    config.compaction.endpoint = config.provider;
  }

  if (document.contains("tools") && document.at("tools").is_object()) {
    const auto& node = document.at("tools");
    const auto max_lines =
        read_int(node, {"readMaxLines", "read_max_lines"}, 0);
    if (max_lines > 0) {
      config.tools.read_max_lines = static_cast<std::size_t>(max_lines);
    }
    const std::string skills =
        read_string(node, {"skillsDir", "skills_dir"}, {});
    if (!skills.empty()) {
      config.tools.skills_dir = platform::path_from_utf8(skills);
    }
  }
  if (config.tools.skills_dir.empty()) {
    config.tools.skills_dir = default_skills_dir(data_dir);
  }

  if (document.contains("harness_switch") &&
      document.at("harness_switch").is_object()) {
    config.harness_switch.follow_model_role = read_bool(
        document.at("harness_switch"),
        {"followModelRole", "follow_model_role"}, true);
  }

  if (document.contains("topic_shift") &&
      document.at("topic_shift").is_object()) {
    const auto& node = document.at("topic_shift");
    config.topic_shift.enabled =
        read_bool(node, {"enabled"}, config.topic_shift.enabled);
    config.topic_shift.threshold =
        read_double(node, {"threshold"}, config.topic_shift.threshold);
    const auto cooldown = read_int(
        node, {"cooldownTurns", "cooldown_turns"},
        config.topic_shift.cooldown_turns);
    if (cooldown >= 0) {
      config.topic_shift.cooldown_turns = static_cast<int>(cooldown);
    }
    const auto min_chars = read_int(
        node, {"minInputChars", "min_input_chars"},
        config.topic_shift.min_input_chars);
    if (min_chars >= 0) {
      config.topic_shift.min_input_chars = static_cast<int>(min_chars);
    }
    if (!(config.topic_shift.threshold >= 0.0) ||
        config.topic_shift.threshold > 1.0) {
      config.topic_shift.threshold = 0.7;
    }
  }

  config.auto_title =
      read_bool(document, {"autoTitle", "auto_title"}, config.auto_title);
  const bool has_comfyui_top_level =
      document.is_object() &&
      (document.contains("comfyuiEnabled") ||
       document.contains("comfyui_enabled"));
  config.comfyui_enabled = read_bool(
      document, {"comfyuiEnabled", "comfyui_enabled"}, config.comfyui_enabled);
  if (document.is_object() && document.contains("plugins") &&
      document.at("plugins").is_object()) {
    for (const auto& [id, node] : document.at("plugins").items()) {
      if (id.empty()) {
        continue;
      }
      if (node.is_boolean()) {
        config.plugin_enabled[id] = node.get<bool>();
      } else if (node.is_object() && node.contains("enabled") &&
                 node.at("enabled").is_boolean()) {
        config.plugin_enabled[id] = node.at("enabled").get<bool>();
      }
    }
  }
  if (config.plugin_enabled.contains("comfyui")) {
    if (has_comfyui_top_level) {
      // Legacy checkbox wins when both forms are present.
      config.plugin_enabled["comfyui"] = config.comfyui_enabled;
    } else {
      config.comfyui_enabled = config.plugin_enabled["comfyui"];
    }
  } else {
    config.plugin_enabled["comfyui"] = config.comfyui_enabled;
  }

  if (document.contains("agent") && document.at("agent").is_object()) {
    const auto turns = read_int(document.at("agent"),
                                {"maxTurns", "max_turns"}, 0);
    if (turns > 0) {
      config.max_turns = static_cast<int>(turns);
    }
  } else {
    const auto turns = read_int(document, {"maxTurns", "max_turns"}, 0);
    if (turns > 0) {
      config.max_turns = static_cast<int>(turns);
    }
  }

  if (config.compaction.context_window <= 0) {
    config.compaction.context_window = kDefaultContextWindowTokens;
  }
  if (!(config.compaction.trigger_ratio > 0.0) ||
      config.compaction.trigger_ratio >= 1.0) {
    config.compaction.trigger_ratio = 0.75;
  }
  return config;
}

ConfigLoadResult load_agent_config(const std::filesystem::path& data_dir) {
  ConfigLoadResult result;
  result.config = default_agent_config(data_dir);

  std::error_code code;
  const std::filesystem::path path = data_dir / "config.json";
  if (!std::filesystem::exists(path, code)) {
    return result;
  }

  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    result.ok = false;
    result.error = "failed to open config.json";
    return result;
  }

  std::ostringstream buffer;
  buffer << stream.rdbuf();
  const std::string text = buffer.str();
  if (text.empty()) {
    return result;
  }

  nlohmann::json document;
  try {
    document = nlohmann::json::parse(text);
  } catch (const std::exception& exception) {
    result.ok = false;
    result.error = std::string("invalid config.json: ") + exception.what();
    return result;
  }

  std::string error;
  result.config = parse_agent_config(document, data_dir, &error);
  if (!error.empty()) {
    result.ok = false;
    result.error = error;
  }
  if (const std::string provider_env = env_or("KANTOKU_PROVIDER");
      !provider_env.empty()) {
    apply_provider_override(result.config, provider_env,
                            !env_or("KANTOKU_BASE_URL").empty() ||
                                !env_or("OPENAI_BASE_URL").empty(),
                            !env_or("KANTOKU_API_KEY_SPEC").empty(),
                            !env_or("KANTOKU_MODEL").empty());
  }
  return result;
}

std::int64_t estimate_tokens(std::string_view text) {
  if (text.empty()) {
    return 0;
  }
  const auto bytes = static_cast<std::int64_t>(text.size());
  return (bytes + 3) / 4;
}

std::string build_static_system_prefix(
    std::string_view workspace,
    const std::vector<std::string>& skill_index_lines) {
  std::ostringstream out;
  out << "You are Kantoku, a coding and supervisor agent harness.\n"
         "Work one step at a time and prefer tools over speculation.\n"
         "Core tools (6 domains):\n"
         "- read: inspect a file with an explicit line range (start_line/end_line).\n"
         "- write: create or overwrite a file in the workspace.\n"
         "- edit: replace an exact unique oldText with newText in a file.\n"
         "- bash: run a shell command in the workspace.\n"
         "- mcp: manage MCP servers with action 'list' | 'enable' | 'disable' | 'register'.\n"
         "- memory: search workspace logs and session history with action 'query'.\n";
  if (!workspace.empty()) {
    out << "Workspace: " << workspace << "\n";
  }
  out << "Skills (use 'read' on the listed path when a skill applies):\n";
  if (skill_index_lines.empty()) {
    out << "- (none)\n";
  } else {
    for (const auto& line : skill_index_lines) {
      out << "- " << line << "\n";
    }
  }
  return out.str();
}

}  // namespace kantoku::agent
