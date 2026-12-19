#include "core/rpc/rpc_catalog.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <utility>

#include "core/catalog/builtin_providers.h"
#include "core/catalog/default_catalog_loaders.h"
#include "core/exec/process.h"
#include "core/exec/text.h"
#include "core/llm/model_catalog.h"
#include "core/llm/provider.h"
#include "core/secrets/key_store.h"
#include "platform/platform.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace kantoku::rpc {
namespace {

namespace catalog = kantoku::catalog;

// Probe requests must not hang the settings dialog; each one gets this
// timeout (spec §2: "each with short timeout").
constexpr int kProbeTimeoutMs = 15000;
constexpr std::size_t kMaxErrorLength = 400;

std::string iso_time(std::chrono::system_clock::time_point point) {
  const std::time_t seconds = std::chrono::system_clock::to_time_t(point);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char buffer[32]{};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return buffer;
}

std::string iso_now() {
  return iso_time(std::chrono::system_clock::now());
}

std::chrono::system_clock::time_point to_system_time(
    std::filesystem::file_time_type file_time) {
  using namespace std::chrono;
  return time_point_cast<system_clock::duration>(
      file_time - decltype(file_time)::clock::now() + system_clock::now());
}

std::string read_text_file(const std::filesystem::path& path,
                           bool* found = nullptr) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    if (found != nullptr) {
      *found = false;
    }
    return {};
  }
  if (found != nullptr) {
    *found = true;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

bool write_json_atomic(const std::filesystem::path& path,
                       const nlohmann::json& document, std::string* error) {
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  const std::filesystem::path temp = path.string() + ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error != nullptr) {
        *error = "cannot write " + platform::path_to_utf8(path);
      }
      return false;
    }
    out << document.dump(2, ' ', false,
                         nlohmann::json::error_handler_t::replace)
        << "\n";
  }
#ifdef _WIN32
  if (MoveFileExW(temp.c_str(), path.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  if (error != nullptr) {
    *error = "failed to replace " + platform::path_to_utf8(path) +
             " (error " + std::to_string(GetLastError()) + ")";
  }
  return false;
#else
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    if (error != nullptr) {
      *error = "failed to replace " + platform::path_to_utf8(path) + ": " +
               ec.message();
    }
    return false;
  }
  return true;
#endif
}

int provider_count_of_document(const nlohmann::json& document) {
  if (!document.is_object() || !document.contains("providers") ||
      !document.at("providers").is_array()) {
    return 0;
  }
  return static_cast<int>(document.at("providers").size());
}

// Per-provider settings (base URL / API compatibility / key spec / default
// model) live in <config>/provider-settings.json so they survive catalog
// reloads and do not have to make the provider active.
nlohmann::json load_provider_settings_doc(const std::filesystem::path& path) {
  nlohmann::json document = {{"schema_version", 1},
                             {"providers", nlohmann::json::object()}};
  std::lock_guard<std::mutex> guard(platform::config_file_mutex());
  bool found = false;
  const std::string text = read_text_file(path, &found);
  if (!found || text.empty()) {
    return document;
  }
  const nlohmann::json parsed =
      nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
  if (!parsed.is_object()) {
    return document;
  }
  document = parsed;
  if (!document.contains("providers") || !document.at("providers").is_object()) {
    document["providers"] = nlohmann::json::object();
  }
  return document;
}

bool store_provider_settings_doc(const std::filesystem::path& path,
                                 const nlohmann::json& document,
                                 std::string* error) {
  std::lock_guard<std::mutex> guard(platform::config_file_mutex());
  return write_json_atomic(path, document, error);
}

void apply_settings_to_catalog_provider(catalog::CatalogProvider& provider,
                                        const nlohmann::json& node,
                                        std::string* default_model) {
  if (!node.is_object()) {
    return;
  }
  if (node.contains("kind") && node.at("kind").is_string() &&
      node.contains("baseUrl") && node.at("baseUrl").is_string()) {
    const std::string kind = node.at("kind").get<std::string>();
    const std::string url = node.at("baseUrl").get<std::string>();
    if (!url.empty()) {
      if (kind == "anthropic") {
        provider.endpoints.anthropic = url;
        provider.endpoints.openai.clear();
      } else if (kind == "openai") {
        provider.endpoints.openai = url;
        provider.endpoints.anthropic.clear();
      }
    }
  }
  if (node.contains("apiKeySpec") && node.at("apiKeySpec").is_string()) {
    provider.api_key_spec = node.at("apiKeySpec").get<std::string>();
  }
  if (default_model != nullptr && node.contains("model") &&
      node.at("model").is_string()) {
    *default_model = node.at("model").get<std::string>();
  }
}

int provider_count_of_file(const std::filesystem::path& path) {
  bool found = false;
  const std::string text = read_text_file(path, &found);
  if (!found || text.empty()) {
    return 0;
  }
  const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
  if (document.is_discarded()) {
    return 0;
  }
  return provider_count_of_document(document);
}

nlohmann::json diff_to_json(const catalog::CatalogDiff& diff) {
  return {{"added", diff.added_providers},
          {"removed", diff.removed_providers},
          {"changedLimits", diff.changed_limits}};
}

nlohmann::json load_result_to_json(const catalog::LoadResult& result,
                                   int provider_count) {
  return {{"name", result.name},
          {"ok", result.ok},
          {"staged", !result.staged_path.empty()},
          {"diff", diff_to_json(result.diff)},
          {"error", result.error},
          {"stderrTail", result.stderr_tail},
          {"providerCount", provider_count}};
}

nlohmann::json last_result_summary(const catalog::LoadResult& result,
                                   int provider_count) {
  return {{"ok", result.ok},
          {"error", result.error},
          {"stderrTail", result.stderr_tail},
          {"at", iso_now()},
          {"diff", diff_to_json(result.diff)},
          {"providerCount", provider_count}};
}

std::vector<std::string> string_list(const nlohmann::json& params,
                                    const char* key) {
  std::vector<std::string> values;
  if (!params.is_object() || !params.contains(key) ||
      !params.at(key).is_array()) {
    return values;
  }
  for (const auto& item : params.at(key)) {
    if (item.is_string()) {
      const std::string value = item.get<std::string>();
      if (!value.empty() &&
          std::find(values.begin(), values.end(), value) == values.end()) {
        values.push_back(value);
      }
    }
  }
  return values;
}

std::string param_string(const nlohmann::json& params, const char* key) {
  if (!params.is_object() || !params.contains(key) ||
      !params.at(key).is_string()) {
    return {};
  }
  return params.at(key).get<std::string>();
}

std::string string_field_or(const nlohmann::json& object, const char* key,
                            std::string fallback = {}) {
  if (!object.is_object() || !object.contains(key) ||
      !object.at(key).is_string()) {
    return fallback;
  }
  return object.at(key).get<std::string>();
}

bool bool_field_or(const nlohmann::json& object, const char* key,
                   bool fallback) {
  if (!object.is_object() || !object.contains(key) ||
      !object.at(key).is_boolean()) {
    return fallback;
  }
  return object.at(key).get<bool>();
}

std::string to_lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}

bool is_https_url(std::string_view value) {
  static constexpr std::string_view kPrefix = "https://";
  if (value.size() < kPrefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kPrefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(value[i])) != kPrefix[i]) {
      return false;
    }
  }
  return true;
}

bool is_loopback_http_url(std::string_view value) {
  static constexpr std::string_view kPrefix = "http://";
  if (value.size() < kPrefix.size()) {
    return false;
  }
  for (const unsigned char c : value) {
    if (c <= 0x1F || c == 0x7F) {
      return false;
    }
  }
  for (std::size_t i = 0; i < kPrefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(value[i])) != kPrefix[i]) {
      return false;
    }
  }
  std::string_view rest = value.substr(kPrefix.size());
  const std::size_t authority_end = rest.find_first_of("/?#\\");
  std::string_view authority = rest.substr(0, authority_end);
  if (authority.empty() || authority.find('@') != std::string_view::npos) {
    return false;
  }
  std::string host;
  std::string_view port;
  if (authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos) {
      return false;
    }
    host = std::string(authority.substr(0, close + 1));
    const std::string_view after = authority.substr(close + 1);
    if (!after.empty()) {
      if (after.front() != ':') {
        return false;
      }
      port = after.substr(1);
    }
  } else {
    const std::size_t colon = authority.find(':');
    if (colon != std::string_view::npos) {
      host = std::string(authority.substr(0, colon));
      port = authority.substr(colon + 1);
      if (port.find(':') != std::string_view::npos) {
        return false;
      }
    } else {
      host = std::string(authority);
    }
  }
  if (!port.empty()) {
    unsigned int port_num = 0;
    for (const char c : port) {
      if (c < '0' || c > '9') {
        return false;
      }
      port_num = port_num * 10u + static_cast<unsigned int>(c - '0');
      if (port_num > 65535u) {
        return false;
      }
    }
    if (port_num == 0u) {
      return false;
    }
  }
  std::transform(host.begin(), host.end(), host.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

std::string trim_trailing_slash(std::string value) {
  while (!value.empty() && value.back() == '/') {
    value.pop_back();
  }
  return value;
}

// Collapses whitespace and truncates so error text stays readable in the UI.
std::string short_error(std::string text) {
  std::string collapsed;
  collapsed.reserve(text.size());
  bool space = false;
  for (const char c : text) {
    const bool is_space = c == '\n' || c == '\r' || c == '\t' || c == ' ';
    if (is_space) {
      if (!space && !collapsed.empty()) {
        collapsed.push_back(' ');
      }
      space = true;
    } else {
      collapsed.push_back(c);
      space = false;
    }
  }
  while (!collapsed.empty() && collapsed.back() == ' ') {
    collapsed.pop_back();
  }
  if (collapsed.size() > kMaxErrorLength) {
    collapsed = exec::truncate_utf8_head(collapsed, kMaxErrorLength) + "…";
  }
  return collapsed;
}

nlohmann::json check_json(bool ok, std::string error = {}) {
  return {{"ok", ok}, {"error", ok ? std::string() : std::move(error)}};
}

std::string join_url(const std::string& base, const std::string& suffix) {
  std::string url = base;
  while (!url.empty() && url.back() == '/') {
    url.pop_back();
  }
  if (suffix.empty()) {
    return url;
  }
  if (suffix.front() != '/') {
    url.push_back('/');
  }
  url += suffix;
  return url;
}

std::string provider_kind(const catalog::CatalogProvider& provider) {
  return provider.endpoints.openai.empty() ? "anthropic" : "openai";
}

std::string provider_endpoint(const catalog::CatalogProvider& provider) {
  return provider.endpoints.openai.empty() ? provider.endpoints.anthropic
                                           : provider.endpoints.openai;
}

nlohmann::json limits_to_json(const catalog::CatalogLimits& limits) {
  nlohmann::json node = nlohmann::json::object();
  if (limits.rpm.has_value()) {
    node["rpm"] = *limits.rpm;
  }
  if (limits.rpd.has_value()) {
    node["rpd"] = *limits.rpd;
  }
  if (limits.tpd.has_value()) {
    node["tpd"] = *limits.tpd;
  }
  if (!limits.raw.empty()) {
    node["raw"] = limits.raw;
  }
  return node;
}

nlohmann::json pricing_json(const catalog::CatalogPricing& pricing);

nlohmann::json models_to_json(
    const catalog::CatalogProvider& provider) {
  nlohmann::json list = nlohmann::json::array();
  for (const auto& model : provider.models) {
    list.push_back({{"id", model.id},
                    {"context", model.ctx},
                    {"tools", model.tools},
                    {"vision", model.vision},
                    {"tier", model.tier},
                    {"free", catalog::classify_free(provider, &model)},
                    {"pricing", pricing_json(model.pricing)}});
  }
  return list;
}

nlohmann::json provider_to_onboarding_json(
    const catalog::CatalogProvider& provider, bool has_key, bool env_detected) {
  const nlohmann::json null = nullptr;
  const bool usable = provider.auth.anonymous || has_key;
  const bool anthropic_only = provider.endpoints.openai.empty();
  const std::string kind = anthropic_only ? "anthropic" : "openai";
  const std::string base_url = anthropic_only ? provider.endpoints.anthropic
                                              : provider.endpoints.openai;
  std::string api_key_spec;
  if (has_key) {
    api_key_spec = "key:" + provider.id;
  } else if (!provider.auth.anonymous && !provider.auth.env.empty()) {
    api_key_spec = "env:" + provider.auth.env;
  }
  return {
      {"id", provider.id},
      {"name", provider.name},
      {"tier", provider.tier},
      {"enabled", provider.enabled},
      {"kind", kind},
      {"baseUrl", base_url},
      {"apiKeySpec", api_key_spec},
      {"source", provider.source_catalog.empty() ? provider.trust.source
                                                 : provider.source_catalog},
      {"endpoints",
       {{"openai", provider.endpoints.openai.empty()
                       ? null
                       : nlohmann::json(provider.endpoints.openai)},
        {"anthropic", provider.endpoints.anthropic.empty()
                          ? null
                          : nlohmann::json(provider.endpoints.anthropic)}}},
      {"auth",
       {{"type", provider.auth.type},
        {"anonymous", provider.auth.anonymous},
        {"keyUrl", provider.auth.key_url},
        {"keyPrefix", provider.auth.key_prefix},
        {"env", provider.auth.env},
        {"signup", provider.auth.signup},
        {"card", provider.auth.card},
        {"phone", provider.auth.phone}}},
      {"limits", limits_to_json(provider.limits)},
      {"pricing", pricing_json(provider.pricing)},
      {"free", catalog::classify_free(provider)},
      {"usable", usable},
      {"unusableReason", usable ? null : "API key needed"},
      {"models", models_to_json(provider)},
      // UI-only description text; clients must render it as text, never HTML.
      {"notes", provider.display_notes},
      {"hasKey", has_key},
      {"envDetected", env_detected},
      {"capability", null},
  };
}

bool matches_text(const nlohmann::json& provider, const std::string& needle) {
  if (needle.empty()) {
    return true;
  }
  const std::string wanted = to_lower(needle);
  const auto contains = [&wanted](const std::string& value) {
    return to_lower(value).find(wanted) != std::string::npos;
  };
  if (contains(provider.value("id", std::string())) ||
      contains(provider.value("name", std::string())) ||
      contains(provider.value("source", std::string()))) {
    return true;
  }
  if (provider.contains("models") && provider.at("models").is_array()) {
    for (const auto& model : provider.at("models")) {
      if (model.is_object() &&
          contains(model.value("id", std::string()))) {
        return true;
      }
    }
  }
  return false;
}

// filter is either a search string or an object with optional booleans:
// text, openaiOnly, anthropicOnly, noKeyNeeded, hasKey, tools, anonymous.
bool matches_filter(const nlohmann::json& provider,
                    const nlohmann::json& filter) {
  if (filter.is_null()) {
    return true;
  }
  if (filter.is_string()) {
    return matches_text(provider, filter.get<std::string>());
  }
  if (!filter.is_object()) {
    return true;
  }
  if (filter.contains("text") && filter.at("text").is_string() &&
      !matches_text(provider, filter.at("text").get<std::string>())) {
    return false;
  }
  const auto flag = [&filter](const char* key, bool fallback = false) {
    return filter.contains(key) && filter.at(key).is_boolean()
               ? filter.at(key).get<bool>()
               : fallback;
  };
  const nlohmann::json& endpoints = provider.at("endpoints");
  if (flag("openaiOnly") && endpoints.at("openai").is_null()) {
    return false;
  }
  if (flag("anthropicOnly") && endpoints.at("anthropic").is_null()) {
    return false;
  }
  const nlohmann::json& auth = provider.at("auth");
  const bool anonymous = auth.value("anonymous", false);
  if (flag("anonymous") && !anonymous) {
    return false;
  }
  if (flag("noKeyNeeded") && !anonymous) {
    return false;
  }
  if (flag("hasKey") &&
      !(provider.value("hasKey", false) ||
        provider.value("envDetected", false))) {
    return false;
  }
  if (flag("tools")) {
    bool tools = false;
    for (const auto& model : provider.at("models")) {
      if (model.value("tools", false)) {
        tools = true;
        break;
      }
    }
    if (!tools) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Merged provider list (built-in providers + imported catalog providers)
// ---------------------------------------------------------------------------

const catalog::CatalogProvider* find_builtin_provider(
    const std::vector<catalog::CatalogProvider>& providers,
    std::string_view id) {
  for (const auto& provider : providers) {
    if (provider.id == id) {
      return &provider;
    }
  }
  return nullptr;
}

// The JSON may omit api_key_spec; derive the equivalent reference from auth.
std::string builtin_api_key_spec(const catalog::CatalogProvider& provider) {
  if (!provider.api_key_spec.empty()) {
    return provider.api_key_spec;
  }
  if (provider.auth.anonymous) {
    return {};
  }
  if (!provider.auth.env.empty()) {
    return "env:" + provider.auth.env;
  }
  return "key:" + provider.id;
}

std::optional<catalog::CatalogProvider> builtin_as_catalog_provider(
    const std::vector<catalog::CatalogProvider>& providers,
    std::string_view id) {
  if (const catalog::CatalogProvider* def =
          find_builtin_provider(providers, id)) {
    return *def;
  }
  return std::nullopt;
}

std::string auth_kind_for_spec(const std::string& spec) {
  if (spec.empty()) {
    return "anonymous";
  }
  if (spec.rfind("opencode", 0) == 0) {
    return "opencode";
  }
  if (spec.rfind("key:", 0) == 0) {
    return "key";
  }
  if (spec.rfind("cred:", 0) == 0) {
    return "cred";
  }
  if (spec.rfind("env:", 0) == 0 || spec.rfind("${", 0) == 0) {
    return "env";
  }
  return "key";
}

std::string env_name_of_spec(const std::string& spec) {
  if (spec.rfind("env:", 0) == 0) {
    return spec.substr(4);
  }
  if (spec.size() >= 4 && spec.rfind("${", 0) == 0 && spec.back() == '}') {
    return spec.substr(2, spec.size() - 3);
  }
  return {};
}

std::string auth_setup_hint(const std::string& kind,
                            const std::string& api_key_spec) {
  if (kind == "opencode") {
    return "Sign in with OpenCode (opencode auth login) or set "
           "OPENCODE_API_KEY.";
  }
  if (kind == "anonymous") {
    return "";
  }
  const std::string env = env_name_of_spec(api_key_spec);
  if (!env.empty()) {
    return "Set " + env + " or paste a key in Settings.";
  }
  return "Paste a key in Settings.";
}

nlohmann::json pricing_json(const catalog::CatalogPricing& pricing) {
  nlohmann::json node = nlohmann::json::object();
  if (pricing.has_pricing) {
    node["input"] = pricing.input_per_mtok;
    node["output"] = pricing.output_per_mtok;
  }
  node["freeTier"] = pricing.free_tier;
  node["creditTrial"] = pricing.credit_trial;
  node["expires"] = pricing.expires;
  if (!pricing.raw.empty()) {
    node["raw"] = pricing.raw;
  }
  return node;
}

nlohmann::json free_models_to_json(
    const catalog::CatalogProvider& provider) {
  nlohmann::json list = nlohmann::json::array();
  for (const auto& model : provider.models) {
    list.push_back(
        {{"id", model.id},
         {"context", model.ctx},
         {"tools", model.tools},
         {"vision", model.vision},
         {"free", catalog::classify_free(provider, &model)},
         {"pricing", pricing_json(model.pricing)}});
  }
  return list;
}

nlohmann::json builtin_entry_json(const catalog::CatalogProvider& def,
                                  const std::string& api_key_spec,
                                  bool resolved,
                                  const std::string& configured_model) {
  const std::string auth_kind = auth_kind_for_spec(api_key_spec);
  const std::string status = resolved ? "ready" : "missing";
  nlohmann::json models = nlohmann::json::array();
  const auto push_model = [&models](const std::string& id) {
    if (id.empty()) {
      return;
    }
    for (const auto& existing : models) {
      if (existing.value("id", std::string()) == id) {
        return;
      }
    }
    models.push_back({{"id", id},
                      {"context", 0},
                      {"tools", nullptr},
                      {"vision", nullptr},
                      {"free", "unknown"},
                      {"pricing", nullptr}});
  };
  const auto push_model_entry = [&models](const catalog::CatalogModel& model) {
    for (const auto& existing : models) {
      if (existing.value("id", std::string()) == model.id) {
        return;
      }
    }
    models.push_back(
        {{"id", model.id},
         {"context", model.ctx},
         {"tools", model.tools},
         {"vision", model.vision},
         {"free", model.free.empty()
                      ? std::string("unknown")
                      : model.free},
         {"pricing", pricing_json(model.pricing)}});
  };
  push_model(configured_model);
  for (const auto& model : def.models) {
    push_model_entry(model);
  }
  return {
      {"id", def.id},
      {"label", def.name.empty() ? def.id : def.name},
      {"kind", provider_kind(def)},
      {"baseUrl", provider_endpoint(def)},
      {"models", std::move(models)},
      {"apiKeySpec", api_key_spec},
      {"origin", "builtin"},
      {"catalogId", nullptr},
      {"auth",
       {{"kind", auth_kind},
        {"status", status},
        {"keyUrl", def.auth.key_url},
        {"setupHint", auth_setup_hint(auth_kind, api_key_spec)}}},
      {"free", "unknown"},
      {"usable", resolved},
      {"unusableReason", resolved ? nlohmann::json(nullptr)
                                  : nlohmann::json("API key needed")},
      {"hasKey", auth_kind == "key" && resolved},
      {"envDetected", auth_kind == "env" && resolved},
      {"capability", nullptr},
  };
}

nlohmann::json catalog_entry_json(
    const catalog::CatalogProvider& provider, bool has_key,
    bool env_detected, const nlohmann::json& capability,
    const std::string& entry_id) {
  const std::string kind = provider.endpoints.openai.empty()
                               ? "anthropic"
                               : "openai";
  const std::string base_url = provider.endpoints.openai.empty()
                                  ? provider.endpoints.anthropic
                                  : provider.endpoints.openai;
  const bool anonymous = provider.auth.anonymous;
  const std::string source = provider.source_catalog.empty()
                                 ? provider.trust.source
                                 : provider.source_catalog;
  std::string api_key_spec;
  if (has_key) {
    api_key_spec = "key:" + provider.id;
  } else if (!anonymous && !provider.auth.env.empty()) {
    api_key_spec = "env:" + provider.auth.env;
  }
  const std::string auth_kind =
      anonymous ? "anonymous"
                : has_key ? "key"
                : env_detected ? "env"
                               : "key";
  const std::string status = anonymous ? "anonymous"
                              : has_key ? "ready"
                              : env_detected ? "env"
                                             : "missing";
  const bool usable = anonymous || has_key;
  return {
      {"id", entry_id},
      {"label", provider.name.empty() ? provider.id : provider.name},
      {"kind", kind},
      {"baseUrl", base_url},
      {"models", free_models_to_json(provider)},
      {"apiKeySpec", api_key_spec},
      {"origin", "catalog:" + source},
      {"catalogId", provider.id},
      {"auth",
       {{"kind", auth_kind},
        {"status", status},
        {"setupHint", anonymous || has_key
                          ? std::string()
                          : "Open the Catalog tab, save a key, then test."}}},
      {"free", catalog::classify_free(provider)},
      {"pricing", pricing_json(provider.pricing)},
      {"usable", usable},
      {"unusableReason", usable ? nlohmann::json(nullptr)
                                : nlohmann::json("API key needed")},
      {"hasKey", has_key},
      {"envDetected", env_detected},
      {"capability", capability},
  };
}

// filter is either a search string or {text, usableOnly, freeOnly}.
bool matches_provider_filter(const nlohmann::json& entry,
                             const nlohmann::json& filter) {
  if (filter.is_null()) {
    return true;
  }
  if (filter.is_string()) {
    return matches_text(entry, filter.get<std::string>());
  }
  if (!filter.is_object()) {
    return true;
  }
  if (filter.contains("text") && filter.at("text").is_string() &&
      !matches_text(entry, filter.at("text").get<std::string>())) {
    return false;
  }
  if (filter.contains("usableOnly") && filter.at("usableOnly").is_boolean() &&
      filter.at("usableOnly").get<bool>() &&
      !entry.value("usable", false)) {
    return false;
  }
  if (filter.contains("freeOnly") && filter.at("freeOnly").is_boolean() &&
      filter.at("freeOnly").get<bool>() &&
      entry.value("free", std::string()) != "full") {
    return false;
  }
  return true;
}

// Extracts a human-readable provider error message from a JSON body without
// ever echoing a secret.
std::string parse_error_text(const std::string& body,
                             const std::string& secret) {
  const nlohmann::json document = nlohmann::json::parse(body, nullptr, false);
  if (document.is_discarded()) {
    return short_error(llm::sanitize_error(body, secret));
  }
  if (document.is_object()) {
    if (document.contains("error")) {
      const nlohmann::json& error = document.at("error");
      if (error.is_string()) {
        return short_error(llm::sanitize_error(error.get<std::string>(), secret));
      }
      if (error.is_object() && error.contains("message") &&
          error.at("message").is_string()) {
        return short_error(
            llm::sanitize_error(error.at("message").get<std::string>(), secret));
      }
    }
    if (document.contains("message") && document.at("message").is_string()) {
      return short_error(
          llm::sanitize_error(document.at("message").get<std::string>(), secret));
    }
  }
  return "";
}

std::string http_failure(const platform::HttpResponse& response,
                         const std::string& secret) {
  std::string text;
  if (!response.error.empty()) {
    text = response.error;
  } else if (response.status_code != 0) {
    text = "HTTP " + std::to_string(response.status_code);
  } else {
    text = "request failed";
  }
  if (!response.body.empty() && !response.ok()) {
    const std::string detail = parse_error_text(response.body, secret);
    text += ": " +
            (detail.empty() ? exec::truncate_utf8_head(response.body, 300)
                            : detail);
  }
  return short_error(llm::sanitize_error(text, secret));
}

bool body_has_text(const nlohmann::json& document, const std::string& kind) {
  if (kind == "anthropic") {
    if (!document.contains("content") || !document.at("content").is_array()) {
      return false;
    }
    for (const auto& block : document.at("content")) {
      if (block.is_object() && block.value("type", std::string()) == "text" &&
          block.contains("text") && block.at("text").is_string() &&
          !block.at("text").get<std::string>().empty()) {
        return true;
      }
    }
    return false;
  }
  if (!document.contains("choices") || !document.at("choices").is_array() ||
      document.at("choices").empty()) {
    return false;
  }
  const nlohmann::json& choice = document.at("choices").front();
  if (!choice.is_object() || !choice.contains("message") ||
      !choice.at("message").is_object()) {
    return false;
  }
  const nlohmann::json& message = choice.at("message");
  return message.contains("content") && message.at("content").is_string() &&
         !message.at("content").get<std::string>().empty();
}

bool body_has_tool_call(const nlohmann::json& document,
                        const std::string& kind) {
  if (kind == "anthropic") {
    if (!document.contains("content") || !document.at("content").is_array()) {
      return false;
    }
    for (const auto& block : document.at("content")) {
      if (block.is_object() && block.value("type", std::string()) == "tool_use") {
        return true;
      }
    }
    return false;
  }
  if (!document.contains("choices") || !document.at("choices").is_array() ||
      document.at("choices").empty()) {
    return false;
  }
  const nlohmann::json& choice = document.at("choices").front();
  if (!choice.is_object() || !choice.contains("message") ||
      !choice.at("message").is_object()) {
    return false;
  }
  const nlohmann::json& message = choice.at("message");
  return message.contains("tool_calls") &&
         message.at("tool_calls").is_array() &&
         !message.at("tool_calls").empty();
}

nlohmann::json tool_definition(const std::string& kind) {
  nlohmann::json parameters = {
      {"type", "object"},
      {"properties", {{"value", {{"type", "string"},
                                  {"description", "Value to echo back."}}}}},
      {"required", {"value"}}};
  if (kind == "anthropic") {
    return {{"name", "probe_echo"},
            {"description", "Echo a value back to the caller."},
            {"input_schema", parameters}};
  }
  return {{"type", "function"},
          {"function",
           {{"name", "probe_echo"},
            {"description", "Echo a value back to the caller."},
            {"parameters", parameters}}}};
}

std::vector<std::pair<std::string, std::string>> request_headers(
    const std::string& kind, const std::string& key,
    const catalog::CatalogProvider* provider = nullptr,
    std::string_view session_id = {}) {
  std::vector<std::pair<std::string, std::string>> headers;
  headers.emplace_back("Content-Type", "application/json");
  if (kind == "anthropic") {
    if (!key.empty()) {
      headers.emplace_back("x-api-key", key);
    }
    headers.emplace_back("anthropic-version", "2023-06-01");
  } else if (!key.empty()) {
    headers.emplace_back("Authorization", "Bearer " + key);
  }
  if (provider != nullptr) {
    for (const auto& [name, value] : provider->headers) {
      headers.emplace_back(
          name, llm::resolve_header_template(value, session_id,
                                             "kantoku-default"));
    }
  }
  return headers;
}

}  // namespace

CatalogRpcService::CatalogRpcService(CatalogRpcOptions options)
    : options_(std::move(options)) {
  std::vector<std::string> warnings;
  builtin_providers_ =
      catalog::load_builtin_providers(options_.config_dir, &warnings);
  if (options_.http != nullptr) {
    http_ = options_.http;
  } else {
    owned_http_ = platform::make_http_client();
    http_ = owned_http_.get();
  }
}

bool CatalogRpcService::is_builtin_provider_id(std::string_view id) const {
  return find_builtin_provider(builtin_providers_, id) != nullptr;
}

CatalogRpcService::~CatalogRpcService() {
  // Staged loads are uncommitted by definition; drop their temp files.
  std::lock_guard<std::mutex> guard(state_mutex_);
  for (auto& [name, result] : staged_) {
    (void)name;
    catalog::discard_load(result);
  }
  staged_.clear();
}

void CatalogRpcService::set_event_sink(EventSink sink) {
  sink_ = std::move(sink);
}

std::filesystem::path CatalogRpcService::loaders_path() const {
  return catalog::loaders_file_for(options_.config_dir);
}

void CatalogRpcService::ensure_default_loader_defs() {
  const std::filesystem::path path = loaders_path();
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) {
    std::filesystem::create_directories(path.parent_path(), ec);
    std::string error;
    platform::write_file_atomic(
        path, std::string(catalog::default_catalog_loaders_json()), &error,
        false);
    return;
  }

  // Existing installations keep their catalog_loaders.json.  Add loaders that
  // were introduced by a newer build without overwriting user edits.
  bool found = false;
  const std::string text = read_text_file(path, &found);
  if (!found) {
    return;
  }
  nlohmann::json existing = nlohmann::json::parse(
      exec::strip_utf8_bom(text), nullptr, false);
  const nlohmann::json defaults = nlohmann::json::parse(
      std::string(catalog::default_catalog_loaders_json()), nullptr, false);
  if (!existing.is_object() || !existing.contains("loaders") ||
      !existing.at("loaders").is_array() || !defaults.is_object() ||
      !defaults.contains("loaders") || !defaults.at("loaders").is_array()) {
    return;
  }
  std::set<std::string> names;
  for (const auto& entry : existing.at("loaders")) {
    if (entry.is_object() && entry.contains("name") &&
        entry.at("name").is_string()) {
      names.insert(entry.at("name").get<std::string>());
    }
  }
  // Only migrate files that look like the seeded default set.  A fully custom
  // catalog_loaders.json (for example a test or a user-managed list) is left
  // untouched.
  const std::set<std::string> default_names = {
      "builtin-providers", "free-llm", "awesome-free-ai-apis"};
  bool default_derived = false;
  for (const auto& name : names) {
    if (default_names.count(name) > 0) {
      default_derived = true;
      break;
    }
  }
  if (!default_derived) {
    return;
  }
  bool changed = false;
  for (const auto& entry : defaults.at("loaders")) {
    if (!entry.is_object() || !entry.contains("name") ||
        !entry.at("name").is_string()) {
      continue;
    }
    if (names.insert(entry.at("name").get<std::string>()).second) {
      existing["loaders"].push_back(entry);
      changed = true;
    }
  }
  if (changed) {
    std::string error;
    platform::write_file_atomic(path, existing.dump(2) + "\n", &error, false);
  }
}

std::filesystem::path CatalogRpcService::catalog_dir() const {
  return catalog::catalog_dir_for(options_.config_dir);
}

std::filesystem::path CatalogRpcService::capability_cache_path() const {
  return options_.config_dir / "capability_cache.json";
}

std::filesystem::path CatalogRpcService::config_path() const {
  return options_.data_dir / "config.json";
}

std::filesystem::path CatalogRpcService::provider_settings_path() const {
  return options_.config_dir / "provider-settings.json";
}

std::string CatalogRpcService::saved_settings_key(
    const nlohmann::json& entry) const {
  if (entry.contains("catalogId") && entry.at("catalogId").is_string()) {
    return entry.at("catalogId").get<std::string>();
  }
  return entry.value("id", std::string());
}

void CatalogRpcService::apply_saved_provider_settings(
    nlohmann::json& entry, const nlohmann::json& saved) const {
  if (!saved.is_object() || !saved.contains("providers") ||
      !saved.at("providers").is_object()) {
    return;
  }
  const std::string key = saved_settings_key(entry);
  if (key.empty() || !saved.at("providers").contains(key)) {
    return;
  }
  const nlohmann::json& node = saved.at("providers").at(key);
  if (!node.is_object()) {
    return;
  }
  for (const char* field : {"kind", "baseUrl", "apiKeySpec"}) {
    if (node.contains(field) && node.at(field).is_string()) {
      entry[field] = node.at(field);
    }
  }
  if (node.contains("model") && node.at("model").is_string()) {
    entry["defaultModel"] = node.at("model");
  }
  if (node.contains("headers") && node.at("headers").is_object()) {
    entry["headers"] = node.at("headers");
  }

  const std::string kind = entry.value("kind", std::string("openai"));
  const std::string base_url = entry.value("baseUrl", std::string());
  if (entry.contains("endpoints") && entry.at("endpoints").is_object()) {
    entry["endpoints"] = {
        {"openai", kind == "openai" && !base_url.empty()
                       ? nlohmann::json(base_url)
                       : nlohmann::json(nullptr)},
        {"anthropic", kind == "anthropic" && !base_url.empty()
                          ? nlohmann::json(base_url)
                          : nlohmann::json(nullptr)}};
  }

  const std::string spec = entry.value("apiKeySpec", std::string());
  const bool anonymous =
      entry.contains("auth") && entry.at("auth").is_object() &&
      entry.at("auth").value("anonymous", false);
  bool resolved = false;
  if (!spec.empty()) {
    const auto secret = resolve_secret(spec);
    resolved = secret.has_value() && !secret->empty();
  }
  const bool usable = anonymous || resolved;
  entry["usable"] = usable;
  entry["unusableReason"] =
      usable ? nlohmann::json(nullptr) : nlohmann::json("API key needed");
  entry["hasKey"] = resolved && spec.rfind("key:", 0) == 0;
  entry["envDetected"] = resolved && spec.rfind("env:", 0) == 0;
  if (entry.contains("auth") && entry.at("auth").is_object()) {
    entry["auth"]["status"] =
        anonymous ? "anonymous"
                  : resolved ? (spec.rfind("env:", 0) == 0 ? "env" : "ready")
                             : "missing";
  }
}

void CatalogRpcService::emit(const std::string& type, nlohmann::json params) {
  if (sink_) {
    sink_(type, std::move(params));
  }
}

bool CatalogRpcService::reload_store(std::string* error,
                                     std::vector<std::string>* warnings,
                                     int* provider_count) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  if (!store_) {
    store_ = std::make_unique<catalog::CatalogStore>(options_.config_dir);
  }
  std::string reload_error;
  const bool ok = store_->reload(&reload_error);
  if (warnings != nullptr) {
    *warnings = store_->warnings();
  }
  if (provider_count != nullptr) {
    *provider_count = static_cast<int>(store_->providers().size());
  }
  if (error != nullptr) {
    *error = ok ? std::string() : reload_error;
  }
  return ok;
}

void CatalogRpcService::ensure_capability_cache() {
  if (capability_cache_loaded_) {
    return;
  }
  bool found = false;
  const std::string text = read_text_file(capability_cache_path(), &found);
  if (found && !text.empty()) {
    capability_cache_ = nlohmann::json::parse(text, nullptr, false);
  }
  if (!capability_cache_.is_object()) {
    capability_cache_ = {{"schema_version", 1},
                         {"providers", nlohmann::json::object()}};
  }
  if (!capability_cache_.contains("providers") ||
      !capability_cache_.at("providers").is_object()) {
    capability_cache_["providers"] = nlohmann::json::object();
  }
  capability_cache_loaded_ = true;
}

bool CatalogRpcService::ensure_store(std::string* error) {
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    if (store_) {
      return true;
    }
  }
  return reload_store(error, nullptr, nullptr);
}

bool CatalogRpcService::key_write(std::string_view provider_id,
                                  std::string_view secret) {
  if (options_.keys.write) {
    return options_.keys.write(provider_id, secret);
  }
  secrets::KeyStore store;
  return store.set(provider_id, secret);
}

std::optional<std::string> CatalogRpcService::key_read(
    std::string_view provider_id) {
  if (options_.keys.read) {
    return options_.keys.read(provider_id);
  }
  secrets::KeyStore store;
  return store.get(provider_id);
}

bool CatalogRpcService::key_erase(std::string_view provider_id) {
  if (options_.keys.erase) {
    return options_.keys.erase(provider_id);
  }
  secrets::KeyStore store;
  return store.erase(provider_id);
}

std::optional<std::string> CatalogRpcService::resolve_secret(
    std::string_view spec) const {
  if (options_.resolve_secret) {
    return options_.resolve_secret(spec);
  }
  return secrets::resolve_secret_spec(spec);
}

bool CatalogRpcService::env_detected(
    const catalog::CatalogProvider& provider) const {
  if (provider.auth.env.empty()) {
    return false;
  }
  const auto value = platform::get_env(provider.auth.env);
  return value.has_value() && !value->empty();
}

platform::IHttpClient* CatalogRpcService::http_client() { return http_; }

nlohmann::json CatalogRpcService::list_loaders() {
  ensure_default_loader_defs();
  const catalog::LoaderDefsResult defs =
      catalog::load_loader_defs(loaders_path());

  std::map<std::string, nlohmann::json> last_results;
  std::vector<std::string> staged_names;
  {
    std::lock_guard<std::mutex> guard(state_mutex_);
    last_results = last_results_;
    for (const auto& [name, result] : staged_) {
      (void)result;
      staged_names.push_back(name);
    }
  }

  nlohmann::json loaders = nlohmann::json::array();
  for (const auto& def : defs.loaders) {
    const std::filesystem::path file = catalog_dir() / (def.name + ".json");
    std::error_code ec;
    nlohmann::json last_updated = nullptr;
    nlohmann::json last_updated_ms = 0;
    int provider_count = 0;
    if (std::filesystem::is_regular_file(file, ec)) {
      const auto stamp = std::filesystem::last_write_time(file, ec);
      if (!ec) {
        const auto point = to_system_time(stamp);
        last_updated = iso_time(point);
        last_updated_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              point.time_since_epoch())
                              .count();
      }
      provider_count = provider_count_of_file(file);
    }
    nlohmann::json entry = {
        {"name", def.name},
        {"enabled", def.enabled},
        {"program", def.program},
        {"args", def.args},
        {"timeoutSec", def.timeout_sec},
        {"providerCount", provider_count},
        {"lastUpdated", std::move(last_updated)},
        {"lastUpdatedMs", std::move(last_updated_ms)},
        {"lastResult", nullptr},
    };
    const auto found = last_results.find(def.name);
    if (found != last_results.end()) {
      entry["lastResult"] = found->second;
    }
    loaders.push_back(std::move(entry));
  }

  std::string reload_error;
  std::vector<std::string> warnings;
  int merged_count = 0;
  const bool store_ok = reload_store(&reload_error, &warnings, &merged_count);

  nlohmann::json result = {
      {"ok", defs.ok() && store_ok},
      {"path", platform::path_to_utf8(loaders_path())},
      {"catalogDir", platform::path_to_utf8(catalog_dir())},
      {"loaders", std::move(loaders)},
      {"errors", defs.errors},
      {"warnings", std::move(warnings)},
      {"providerCount", merged_count},
      {"staged", std::move(staged_names)},
  };
  if (!store_ok) {
    result["storeError"] = reload_error;
  }
  return result;
}

nlohmann::json CatalogRpcService::load(const nlohmann::json& params) {
  const bool all = params.is_object() && params.contains("all") &&
                   params.at("all").is_boolean() && params.at("all").get<bool>();
  const std::vector<std::string> requested = string_list(params, "names");
  if (!all && requested.empty()) {
    return {{"ok", false},
            {"error", "catalog.load needs a names[] array or all:true"},
            {"results", nlohmann::json::array()}};
  }

  ensure_default_loader_defs();
  std::lock_guard<std::mutex> load_guard(load_mutex_);
  const catalog::LoaderDefsResult defs =
      catalog::load_loader_defs(loaders_path());

  std::vector<catalog::CatalogLoaderDef> targets;
  nlohmann::json unknown = nlohmann::json::array();
  if (all) {
    for (const auto& def : defs.loaders) {
      if (def.enabled) {
        targets.push_back(def);
      }
    }
  } else {
    for (const auto& name : requested) {
      const auto found = std::find_if(
          defs.loaders.begin(), defs.loaders.end(),
          [&name](const catalog::CatalogLoaderDef& def) {
            return def.name == name;
          });
      if (found == defs.loaders.end()) {
        unknown.push_back(name);
      } else {
        targets.push_back(*found);
      }
    }
  }

  auto runner = exec::make_process_runner();
  const std::filesystem::path directory = catalog_dir();
  nlohmann::json results = nlohmann::json::array();
  int index = 0;
  int succeeded = 0;
  for (const auto& def : targets) {
    ++index;
    emit("catalog.progress", {{"name", def.name},
                              {"index", index},
                              {"total", static_cast<int>(targets.size())},
                              {"state", "running"}});
    catalog::LoadResult result = catalog::run_loader(def, directory, *runner);
    int provider_count = 0;
    if (result.ok) {
      provider_count = provider_count_of_file(result.staged_path);
    }
    {
      std::lock_guard<std::mutex> guard(state_mutex_);
      const auto existing = staged_.find(def.name);
      if (existing != staged_.end()) {
        catalog::discard_load(existing->second);
        staged_.erase(existing);
      }
      if (result.ok) {
        staged_[def.name] = result;
      }
      last_results_[def.name] = last_result_summary(result, provider_count);
    }
    if (result.ok) {
      ++succeeded;
    }
    results.push_back(load_result_to_json(result, provider_count));
    emit("catalog.progress", {{"name", def.name},
                              {"index", index},
                              {"total", static_cast<int>(targets.size())},
                              {"state", result.ok ? "done" : "failed"},
                              {"ok", result.ok},
                              {"error", result.error},
                              {"providerCount", provider_count}});
  }

  return {{"ok", unknown.empty() &&
                   succeeded == static_cast<int>(targets.size())},
          {"results", std::move(results)},
          {"loaded", succeeded},
          {"failed", static_cast<int>(targets.size()) - succeeded},
          {"unknown", std::move(unknown)},
          {"errors", defs.errors}};
}

nlohmann::json CatalogRpcService::commit(const nlohmann::json& params) {
  const std::vector<std::string> names = string_list(params, "names");
  if (names.empty()) {
    return {{"ok", false}, {"error", "catalog.commit needs a names[] array"}};
  }

  nlohmann::json committed = nlohmann::json::array();
  nlohmann::json failed = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> guard(state_mutex_);
    for (const auto& name : names) {
      const auto found = staged_.find(name);
      if (found == staged_.end()) {
        failed.push_back(
            {{"name", name}, {"error", "no staged load for '" + name + "'"}});
        continue;
      }
      std::string error;
      if (!catalog::commit_load(found->second, &error)) {
        failed.push_back(
            {{"name", name},
             {"error", error.empty() ? "failed to commit" : error}});
        continue;
      }
      staged_.erase(found);
      committed.push_back(name);
    }
  }

  std::string reload_error;
  std::vector<std::string> warnings;
  int provider_count = 0;
  const bool reloaded = reload_store(&reload_error, &warnings, &provider_count);

  return {{"ok", failed.empty() && reloaded},
          {"committed", std::move(committed)},
          {"failed", std::move(failed)},
          {"reloaded", reloaded},
          {"reloadError", reload_error},
          {"providerCount", provider_count},
          {"warnings", std::move(warnings)}};
}

nlohmann::json CatalogRpcService::discard(const nlohmann::json& params) {
  const std::vector<std::string> names = string_list(params, "names");
  if (names.empty()) {
    return {{"ok", false}, {"error", "catalog.discard needs a names[] array"}};
  }

  nlohmann::json discarded = nlohmann::json::array();
  nlohmann::json not_staged = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> guard(state_mutex_);
    for (const auto& name : names) {
      const auto found = staged_.find(name);
      if (found == staged_.end()) {
        not_staged.push_back(name);
        continue;
      }
      catalog::discard_load(found->second);
      staged_.erase(found);
      discarded.push_back(name);
    }
  }
  return {{"ok", true},
          {"discarded", std::move(discarded)},
          {"notStaged", std::move(not_staged)}};
}

nlohmann::json CatalogRpcService::open_definition() {
  ensure_default_loader_defs();
  const std::filesystem::path path = loaders_path();
  std::string error;
  const bool opened = platform::open_in_default_app(path, &error);
  return {{"ok", opened},
          {"path", platform::path_to_utf8(path)},
          {"error", error}};
}

nlohmann::json CatalogRpcService::reload() {
  ensure_default_loader_defs();
  const catalog::LoaderDefsResult defs =
      catalog::load_loader_defs(loaders_path());
  std::string reload_error;
  std::vector<std::string> warnings;
  int provider_count = 0;
  const bool reloaded = reload_store(&reload_error, &warnings, &provider_count);
  return {{"ok", defs.ok() && reloaded},
          {"loaderCount", static_cast<int>(defs.loaders.size())},
          {"providerCount", provider_count},
          {"warnings", std::move(warnings)},
          {"errors", defs.errors},
          {"error", reload_error}};
}

// ---------------------------------------------------------------------------
// Onboarding
// ---------------------------------------------------------------------------

nlohmann::json CatalogRpcService::providers(const nlohmann::json& params) {
  std::string reload_error;
  std::vector<std::string> warnings;
  int merged_count = 0;
  const bool store_ok = reload_store(&reload_error, &warnings, &merged_count);

  const nlohmann::json filter =
      params.is_object() && params.contains("filter") ? params.at("filter")
                                                      : nlohmann::json();

  nlohmann::json list = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    ensure_capability_cache();
    const nlohmann::json saved = load_provider_settings_doc(provider_settings_path());
    if (store_) {
      for (const auto& provider : store_->providers()) {
        const auto stored = key_read(provider.id);
        const bool has_key = stored.has_value() && !stored->empty();
        const bool env = env_detected(provider);
        nlohmann::json entry =
            provider_to_onboarding_json(provider, has_key, env);
        if (capability_cache_.at("providers").contains(provider.id)) {
          entry["capability"] =
              capability_cache_.at("providers").at(provider.id);
        }
        apply_saved_provider_settings(entry, saved);
        if (matches_filter(entry, filter)) {
          list.push_back(std::move(entry));
        }
      }
    }
  }

  nlohmann::json result = {
      {"ok", store_ok},
      {"providers", std::move(list)},
      {"count", merged_count},
      {"warnings", std::move(warnings)},
      {"cachePath", platform::path_to_utf8(capability_cache_path())},
  };
  result["filtered"] = static_cast<int>(result.at("providers").size());
  if (!store_ok) {
    result["error"] = reload_error;
  }
  return result;
}

nlohmann::json CatalogRpcService::provider_list(
    const nlohmann::json& params) {
  std::string reload_error;
  std::vector<std::string> warnings;
  int merged_count = 0;
  const bool store_ok = reload_store(&reload_error, &warnings, &merged_count);

  const nlohmann::json filter =
      params.is_object() && params.contains("filter") ? params.at("filter")
                                                      : nlohmann::json();

  // The currently configured provider settings (Provider Setting tab) and
  // hidden provider IDs. Read once under config_file_mutex() to stay consistent
  // with concurrent config.json updates.
  nlohmann::json config_provider = nlohmann::json::object();
  std::set<std::string> hidden_ids;
  {
    std::lock_guard<std::mutex> cfg_guard(platform::config_file_mutex());
    bool found = false;
    const std::string text = read_text_file(config_path(), &found);
    if (found && !text.empty()) {
      const nlohmann::json document =
          nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
      if (document.is_object()) {
        if (document.contains("provider") &&
            document.at("provider").is_object()) {
          config_provider = document.at("provider");
        }
        if (document.contains("hiddenProviders") &&
            document.at("hiddenProviders").is_array()) {
          for (const auto& id : document.at("hiddenProviders")) {
            if (id.is_string()) hidden_ids.insert(id.get<std::string>());
          }
        }
      }
    }
  }
  const bool include_hidden = !params.is_object() ||
                              params.value("includeHidden", true);

  nlohmann::json list = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    ensure_capability_cache();
    const nlohmann::json saved =
        load_provider_settings_doc(provider_settings_path());
    std::set<std::string> used_ids;

    const auto trim_slash = [](std::string value) {
      while (!value.empty() && value.back() == '/') {
        value.pop_back();
      }
      return value;
    };
    const std::string configured_base =
        trim_slash(config_provider.value("baseUrl", std::string()));
    for (const auto& def : builtin_providers_) {
      std::string spec = builtin_api_key_spec(def);
      std::string configured_model;
      if (!configured_base.empty() &&
          configured_base == trim_slash(provider_endpoint(def))) {
        const std::string configured_spec =
            config_provider.value("apiKeySpec", std::string());
        if (!configured_spec.empty()) {
          spec = configured_spec;
        }
        configured_model = config_provider.value("model", std::string());
      }
      const auto stored = key_read(def.id);
      const bool has_stored_key = stored.has_value() && !stored->empty();
      if (has_stored_key) {
        spec = std::string("key:") + def.id;
      }
      const auto secret = resolve_secret(spec);
      const bool resolved = secret.has_value() && !secret->empty();
      nlohmann::json entry =
          builtin_entry_json(def, spec, resolved, configured_model);
      if (has_stored_key) {
        entry["hasKey"] = true;
      }
      // If a loader normalized and committed an overlay for this built-in id,
      // merge its models (and endpoint if specified) onto the built-in entry.
      if (const catalog::CatalogProvider* overlay =
              store_ ? store_->find(def.id) : nullptr) {
        if (!overlay->models.empty()) {
          entry["models"] = models_to_json(*overlay);
        }
        const std::string overlay_url = provider_endpoint(*overlay);
        if (!overlay_url.empty()) {
          entry["baseUrl"] = overlay_url;
        }
      }
      used_ids.insert(entry.value("id", std::string()));
      apply_saved_provider_settings(entry, saved);
      entry["hidden"] = hidden_ids.count(entry.value("id", std::string())) > 0;
      if ((include_hidden || !entry["hidden"].get<bool>()) &&
          matches_provider_filter(entry, filter)) {
        list.push_back(std::move(entry));
      }
    }

    if (store_) {
      for (const auto& provider : store_->providers()) {
        const auto stored = key_read(provider.id);
        const bool has_key = stored.has_value() && !stored->empty();
        const bool env = env_detected(provider);
        const std::string source = provider.source_catalog.empty()
                                       ? provider.trust.source
                                       : provider.source_catalog;
        if (is_builtin_provider_id(provider.id) &&
            source == "builtin-providers") {
          continue;
        }
        // Collision rule: the built-in wins, the catalog provider becomes a
        // separate imported entry with a suffixed id.
        std::string entry_id = provider.id;
        if (used_ids.count(entry_id) > 0) {
          const std::string base =
              provider.id + "~" + (source.empty() ? "catalog" : source);
          entry_id = base;
          int suffix = 2;
          while (used_ids.count(entry_id) > 0) {
            entry_id = base + "-" + std::to_string(suffix++);
          }
        }
        used_ids.insert(entry_id);

        nlohmann::json capability = nullptr;
        if (capability_cache_.at("providers").contains(provider.id)) {
          capability = capability_cache_.at("providers").at(provider.id);
        }
        nlohmann::json entry = catalog_entry_json(
            provider, has_key, env, capability, entry_id);
        apply_saved_provider_settings(entry, saved);
        entry["hidden"] = hidden_ids.count(entry_id) > 0 ||
                          hidden_ids.count(provider.id) > 0;
        if ((include_hidden || !entry["hidden"].get<bool>()) &&
            matches_provider_filter(entry, filter)) {
          list.push_back(std::move(entry));
        }
      }
    }
  }

  int usable_count = 0;
  for (const auto& entry : list) {
    if (entry.value("usable", false)) {
      ++usable_count;
    }
  }
  const int entry_count = static_cast<int>(list.size());

  nlohmann::json result = {{"ok", store_ok},
                           {"providers", std::move(list)},
                           {"count", entry_count},
                           {"catalogCount", merged_count},
                           {"usableCount", usable_count},
                           {"warnings", std::move(warnings)}};
  if (!store_ok) {
    result["error"] = reload_error;
  }
  return result;
}

nlohmann::json CatalogRpcService::set_hidden(const nlohmann::json& params) {
  const std::string entry_id = param_string(params, "providerId");
  if (entry_id.empty()) {
    return {{"ok", false}, {"error", "provider.hide needs providerId"}};
  }
  const bool hidden =
      !(params.is_object() && params.contains("hidden") &&
        params.at("hidden").is_boolean()) ||
      params.at("hidden").get<bool>();

  std::lock_guard<std::mutex> guard(store_mutex_);
  std::vector<std::string> ids;
  {
    std::lock_guard<std::mutex> cfg_guard(platform::config_file_mutex());
    nlohmann::json document = nlohmann::json::object();
    {
      bool found = false;
      const std::string text = read_text_file(config_path(), &found);
      if (found && !text.empty()) {
        const nlohmann::json parsed =
            nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
        if (parsed.is_object()) document = parsed;
      }
    }
    if (document.contains("hiddenProviders") &&
        document.at("hiddenProviders").is_array()) {
      for (const auto& id : document.at("hiddenProviders")) {
        if (id.is_string() && id.get<std::string>() != entry_id) {
          ids.push_back(id.get<std::string>());
        }
      }
    }
    if (hidden) ids.push_back(entry_id);
    document["hiddenProviders"] = ids;

    std::string write_error;
    if (!write_json_atomic(config_path(), document, &write_error)) {
      return {{"ok", false},
              {"providerId", entry_id},
              {"error", short_error(write_error)}};
    }
  }
  return {{"ok", true},
          {"providerId", entry_id},
          {"hidden", hidden},
          {"hiddenProviders", ids}};
}

nlohmann::json CatalogRpcService::provider_settings_get(
    const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "provider.settings.get needs providerId"}};
  }
  const nlohmann::json list = provider_list({{"includeHidden", true}});
  const nlohmann::json* found = nullptr;
  for (const auto& entry : list.at("providers")) {
    if (!entry.is_object()) {
      continue;
    }
    if (string_field_or(entry, "id") == provider_id ||
        string_field_or(entry, "catalogId") == provider_id) {
      found = &entry;
      break;
    }
  }
  if (found == nullptr) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "unknown provider: " + provider_id}};
  }
  std::string model = string_field_or(*found, "defaultModel");
  if (model.empty() && found->contains("models") &&
      found->at("models").is_array() && !found->at("models").empty()) {
    model = found->at("models").front().value("id", std::string());
  }
  return {{"ok", true},
          {"providerId", string_field_or(*found, "id", provider_id)},
          {"catalogId", string_field_or(*found, "catalogId")},
          {"label", string_field_or(*found, "label", provider_id)},
          {"kind", string_field_or(*found, "kind", "openai")},
          {"baseUrl", string_field_or(*found, "baseUrl")},
          {"apiKeySpec", string_field_or(*found, "apiKeySpec")},
          {"model", model},
          {"hasKey", bool_field_or(*found, "hasKey", false)},
          {"envDetected", bool_field_or(*found, "envDetected", false)},
          {"usable", bool_field_or(*found, "usable", false)},
          {"origin", string_field_or(*found, "origin")}};
}

nlohmann::json CatalogRpcService::provider_settings_set(
    const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "provider.settings.set needs providerId"}};
  }
  const nlohmann::json current = provider_settings_get(params);
  if (!current.value("ok", false)) {
    return current;
  }
  const std::string catalog_id = string_field_or(current, "catalogId");
  const std::string key = catalog_id.empty()
                              ? string_field_or(current, "providerId", provider_id)
                              : catalog_id;

  std::lock_guard<std::mutex> settings_guard(settings_mutex_);
  nlohmann::json document =
      load_provider_settings_doc(provider_settings_path());
  nlohmann::json& providers = document["providers"];
  nlohmann::json node = providers.contains(key) && providers.at(key).is_object()
                            ? providers.at(key)
                            : nlohmann::json::object();

  if (params.contains("kind") && params.at("kind").is_string()) {
    const std::string kind = params.at("kind").get<std::string>();
    if (kind != "openai" && kind != "anthropic") {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", "kind must be 'openai' or 'anthropic'"}};
    }
    node["kind"] = kind;
  }
  if (params.contains("baseUrl") && params.at("baseUrl").is_string()) {
    const std::string base_url = trim_trailing_slash(
        params.at("baseUrl").get<std::string>());
    if (base_url.empty()) {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", "baseUrl must not be empty"}};
    }
    if (!is_https_url(base_url) && !is_loopback_http_url(base_url)) {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", "baseUrl must be an https URL (or loopback http)"}};
    }
    node["baseUrl"] = base_url;
  }
  if (params.contains("model") && params.at("model").is_string()) {
    node["model"] = params.at("model").get<std::string>();
  }

  std::string api_key_spec = current.value("apiKeySpec", std::string());
  if (params.contains("clearKey") && params.at("clearKey").is_boolean() &&
      params.at("clearKey").get<bool>()) {
    key_erase(key);
    api_key_spec.clear();
    node.erase("apiKeySpec");
  }
  const std::string raw_key = param_string(params, "apiKey");
  if (!raw_key.empty()) {
    if (raw_key.rfind("env:", 0) == 0 || raw_key.rfind("cred:", 0) == 0 ||
        raw_key.rfind("key:", 0) == 0 || raw_key.rfind("opencode:", 0) == 0 ||
        raw_key.rfind("${", 0) == 0) {
      api_key_spec = raw_key;
    } else {
      if (!key_write(key, raw_key)) {
        return {{"ok", false},
                {"providerId", provider_id},
                {"error", "failed to store the key in the key store"}};
      }
      api_key_spec = "key:" + key;
    }
  } else if (params.contains("apiKeySpec") &&
             params.at("apiKeySpec").is_string()) {
    api_key_spec = params.at("apiKeySpec").get<std::string>();
  }
  if (!api_key_spec.empty()) {
    node["apiKeySpec"] = api_key_spec;
  }

  providers[key] = std::move(node);
  std::string write_error;
  if (!store_provider_settings_doc(provider_settings_path(), document,
                                   &write_error)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", short_error(write_error)}};
  }

  bool applied = false;
  std::string apply_error;
  if (bool_field_or(params, "applyActive", false)) {
    const std::string kind =
        string_field_or(providers.at(key), "kind", string_field_or(current, "kind", "openai"));
    const std::string base_url =
        string_field_or(providers.at(key), "baseUrl", string_field_or(current, "baseUrl"));
    std::string model =
        string_field_or(providers.at(key), "model", string_field_or(current, "model"));
    if (model.empty()) {
      model = string_field_or(current, "model");
    }
    const std::string spec =
        string_field_or(providers.at(key), "apiKeySpec", api_key_spec);
    {
      std::lock_guard<std::mutex> cfg_guard(platform::config_file_mutex());
      nlohmann::json config = nlohmann::json::object();
      bool found = false;
      const std::string text = read_text_file(config_path(), &found);
      if (found && !text.empty()) {
        const nlohmann::json parsed =
            nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
        if (parsed.is_object()) {
          config = parsed;
        }
      }
      nlohmann::json provider_node =
          config.contains("provider") && config.at("provider").is_object()
              ? config.at("provider")
              : nlohmann::json::object();
      provider_node["kind"] = kind;
      provider_node["baseUrl"] = base_url;
      provider_node["model"] = model;
      if (spec.empty()) {
        provider_node.erase("apiKeySpec");
      } else {
        provider_node["apiKeySpec"] = spec;
      }
      config["provider"] = std::move(provider_node);
      if (!model.empty()) {
        config["model"] = model;
      }
      std::string config_error;
      if (!write_json_atomic(config_path(), config, &config_error)) {
        return {{"ok", false},
                {"providerId", provider_id},
                {"error", short_error(config_error)}};
      }
    }
    if (options_.apply_provider_config) {
      applied = options_.apply_provider_config(&apply_error);
    } else {
      applied = false;
      apply_error = "agent runtime is not available; restart to apply";
    }
  }

  nlohmann::json settings = providers.at(key);
  return {{"ok", true},
          {"providerId", string_field_or(current, "providerId", provider_id)},
          {"catalogId", catalog_id},
          {"settings", std::move(settings)},
          {"needsRestart", bool_field_or(params, "applyActive", false) && !applied},
          {"applied", applied},
          {"error", applied ? std::string() : apply_error}};
}

nlohmann::json CatalogRpcService::resolve_provider(
    const nlohmann::json& params) {
  const std::string entry_id = param_string(params, "providerId");
  if (entry_id.empty()) {
    return {{"ok", false}, {"error", "provider.resolve needs providerId"}};
  }
  if (is_builtin_provider_id(entry_id)) {
    // The built-in wins on a collision; its settings are handled by
    // apply_provider_override, not by the catalog.
    return {{"ok", false},
            {"providerId", entry_id},
            {"error", "built-in provider id: " + entry_id}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false}, {"providerId", entry_id}, {"error", store_error}};
  }

  std::lock_guard<std::mutex> guard(store_mutex_);
  const catalog::CatalogProvider* provider =
      store_ ? store_->find(entry_id) : nullptr;
  if (provider == nullptr) {
    // Suffixed collision id: <catalogId>~<source>.
    const auto tilde = entry_id.rfind('~');
    if (tilde != std::string::npos && tilde > 0) {
      provider = store_->find(entry_id.substr(0, tilde));
    }
  }
  if (provider == nullptr) {
    return {{"ok", false},
            {"providerId", entry_id},
            {"error", "unknown provider: " + entry_id}};
  }
  catalog::CatalogProvider effective = *provider;
  const nlohmann::json saved =
      load_provider_settings_doc(provider_settings_path());
  std::string saved_model;
  if (saved.at("providers").contains(effective.id)) {
    apply_settings_to_catalog_provider(
        effective, saved.at("providers").at(effective.id), &saved_model);
  }

  const auto stored = key_read(effective.id);
  const bool has_key = stored.has_value() && !stored->empty();
  const bool anonymous = effective.auth.anonymous;
  std::string api_key_spec;
  if (has_key) {
    api_key_spec = "key:" + effective.id;
  } else if (!effective.api_key_spec.empty()) {
    api_key_spec = effective.api_key_spec;
  } else if (!anonymous) {
    if (!effective.auth.env.empty() && env_detected(effective)) {
      api_key_spec = "env:" + effective.auth.env;
    } else {
      return {{"ok", false},
              {"providerId", entry_id},
              {"error", "no API key: save one in the Catalog tab"}};
    }
  }

  std::string model = param_string(params, "model");
  if (model.empty()) {
    model = saved_model;
  }
  if (model.empty() && !effective.models.empty()) {
    model = effective.models.front().id;
  }
  nlohmann::json models = nlohmann::json::array();
  for (const auto& item : effective.models) {
    models.push_back(item.id);
  }
  const std::string kind = effective.endpoints.openai.empty()
                               ? "anthropic"
                               : "openai";
  const std::string base_url = effective.endpoints.openai.empty()
                                  ? effective.endpoints.anthropic
                                  : effective.endpoints.openai;
  nlohmann::json headers = nlohmann::json::object();
  for (const auto& [name, value] : effective.headers) {
    headers[name] = value;
  }
  return {{"ok", true},
          {"providerId", effective.id},
          {"entryId", entry_id},
          {"kind", kind},
          {"baseUrl", base_url},
          {"apiKeySpec", api_key_spec},
          {"anonymous", anonymous},
          {"headers", std::move(headers)},
          {"models", std::move(models)},
          {"model", model}};
}

nlohmann::json CatalogRpcService::open_key_page(
    const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "catalog.open_key_page needs providerId"}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false}, {"error", store_error}};
  }

  std::string key_url;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    const catalog::CatalogProvider* provider =
        store_ ? store_->find(provider_id) : nullptr;
    bool known = provider != nullptr;
    if (provider != nullptr) {
      key_url = provider->auth.key_url;
    }
    if (key_url.empty()) {
      if (auto builtin = builtin_as_catalog_provider(builtin_providers_, provider_id)) {
        known = true;
        key_url = builtin->auth.key_url;
      }
    }
    if (!known) {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", "unknown provider: " + provider_id}};
    }
  }
  if (key_url.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "provider has no key page (auth.key_url is empty)"}};
  }
  if (!is_https_url(key_url)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "key page URL must use https"}};
  }

  std::string error;
  bool opened = false;
  if (options_.open_url) {
    opened = options_.open_url(key_url, &error);
  } else {
    opened = platform::open_in_default_app(platform::path_from_utf8(key_url),
                                           &error);
  }
  return {{"ok", opened},
          {"providerId", provider_id},
          {"url", key_url},
          {"error", opened ? std::string() : short_error(error)}};
}

nlohmann::json CatalogRpcService::open_url(const nlohmann::json& params) {
  std::string url = param_string(params, "url");
  if (url.empty()) {
    url = "https://github.com/RitOnchain/awesome-free-ai-apis";
  }
  if (!is_https_url(url)) {
    return {{"ok", false},
            {"url", url},
            {"error", "URL must use https"}};
  }

  std::string error;
  bool opened = false;
  if (options_.open_url) {
    opened = options_.open_url(url, &error);
  } else {
    opened = platform::open_in_default_app(platform::path_from_utf8(url),
                                           &error);
  }
  return {{"ok", opened},
          {"url", url},
          {"error", opened ? std::string() : short_error(error)}};
}

nlohmann::json CatalogRpcService::models(const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "catalog.models needs providerId"}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"models", nlohmann::json::array()},
            {"error", store_error}};
  }

  catalog::CatalogProvider provider;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    const catalog::CatalogProvider* found =
        store_ ? store_->find(provider_id) : nullptr;
    if (found != nullptr) {
      provider = *found;
    } else if (auto builtin = builtin_as_catalog_provider(builtin_providers_, provider_id)) {
      provider = std::move(*builtin);
    } else {
      return {{"ok", false},
              {"providerId", provider_id},
              {"models", nlohmann::json::array()},
              {"error", "unknown provider: " + provider_id}};
    }
  }

  const std::string kind = provider_kind(provider);
  const std::string base_url = provider_endpoint(provider);
  if (base_url.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"models", nlohmann::json::array()},
            {"error", "provider has no endpoint"}};
  }

  const auto stored = key_read(provider_id);
  std::string key = stored.has_value() ? *stored : std::string();
  if (key.empty() && !provider.auth.env.empty()) {
    const auto env = platform::get_env(provider.auth.env);
    if (env.has_value()) {
      key = *env;
    }
  }
  if (key.empty() &&
      (provider_id == "opencode" || provider_id == "opencode-go")) {
    if (const auto oc = secrets::resolve_secret_spec("opencode:" + provider_id)) {
      key = *oc;
    }
  }
  if (key.empty() && !provider.auth.anonymous) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"models", nlohmann::json::array()},
            {"error", "no API key: save one or set " +
                          (provider.auth.env.empty() ? "the provider's env var"
                                                    : provider.auth.env)}};
  }

  platform::IHttpClient* http = http_client();
  if (http == nullptr) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"models", nlohmann::json::array()},
            {"error", "HTTP client is not available"}};
  }

  platform::HttpRequest request;
  request.method = "GET";
  request.url = join_url(base_url, "models");
  request.headers = request_headers(kind, key, &provider, "kantoku-models");
  request.timeout_ms = kProbeTimeoutMs;
  const platform::HttpResponse response = http->send(request);
  if (!response.error.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"models", nlohmann::json::array()},
            {"error", short_error(response.error)}};
  }
  if (response.status_code < 200 || response.status_code >= 300) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"status", response.status_code},
            {"models", nlohmann::json::array()},
            {"error", "HTTP " + std::to_string(response.status_code)}};
  }

  nlohmann::json parsed = nlohmann::json::parse(response.body, nullptr, false);
  std::vector<std::string> ids = kind == "anthropic"
                                     ? llm::parse_anthropic_models(parsed)
                                     : llm::parse_openai_models(parsed);
  return {{"ok", true},
          {"providerId", provider_id},
          {"models", std::move(ids)},
          {"error", std::string()}};
}

nlohmann::json CatalogRpcService::set_key(const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  const std::string key = param_string(params, "key");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "catalog.set_key needs providerId"}};
  }
  if (key.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "catalog.set_key needs a non-empty key"}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", store_error}};
  }

  std::lock_guard<std::mutex> guard(store_mutex_);
  catalog::CatalogProvider provider;
  const catalog::CatalogProvider* found =
      store_ ? store_->find(provider_id) : nullptr;
  if (found != nullptr) {
    provider = *found;
  } else if (auto builtin = builtin_as_catalog_provider(builtin_providers_, provider_id)) {
    provider = std::move(*builtin);
  } else {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "unknown provider: " + provider_id}};
  }
  if (!key_write(provider_id, key)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "failed to store the key in the key store"}};
  }
  return {{"ok", true},
          {"providerId", provider_id},
          {"hasKey", true},
          {"envDetected", env_detected(provider)}};
}

nlohmann::json CatalogRpcService::delete_key(const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "catalog.delete_key needs providerId"}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", store_error}};
  }

  std::lock_guard<std::mutex> guard(store_mutex_);
  catalog::CatalogProvider provider;
  const catalog::CatalogProvider* found =
      store_ ? store_->find(provider_id) : nullptr;
  if (found != nullptr) {
    provider = *found;
  } else if (auto builtin = builtin_as_catalog_provider(builtin_providers_, provider_id)) {
    provider = std::move(*builtin);
  } else {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "unknown provider: " + provider_id}};
  }
  const bool existed = key_read(provider_id).has_value();
  const bool deleted = key_erase(provider_id);
  return {{"ok", true},
          {"providerId", provider_id},
          {"deleted", existed || deleted},
          {"hasKey", false},
          {"envDetected", env_detected(provider)}};
}

nlohmann::json CatalogRpcService::probe(const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  std::string model = param_string(params, "model");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "catalog.probe needs providerId"}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", store_error}};
  }

  catalog::CatalogProvider provider;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    const catalog::CatalogProvider* found =
        store_ ? store_->find(provider_id) : nullptr;
    if (found != nullptr) {
      provider = *found;
    } else if (auto builtin = builtin_as_catalog_provider(builtin_providers_, provider_id)) {
      provider = std::move(*builtin);
    } else {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", "unknown provider: " + provider_id}};
    }
  }

  if (model.empty() && !provider.models.empty()) {
    model = provider.models.front().id;
  }
  if (model.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "provider has no models to probe"}};
  }

  const std::string kind = provider_kind(provider);
  const std::string base_url = provider_endpoint(provider);
  if (base_url.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "provider has no endpoint"}};
  }

  const auto stored = key_read(provider_id);
  std::string key = stored.has_value() ? *stored : std::string();
  if (key.empty() && !provider.auth.env.empty()) {
    const auto env = platform::get_env(provider.auth.env);
    if (env.has_value()) {
      key = *env;
    }
  }
  if (key.empty() &&
      (provider_id == "opencode" || provider_id == "opencode-go")) {
    if (const auto oc = secrets::resolve_secret_spec("opencode:" + provider_id)) {
      key = *oc;
    }
  }
  if (key.empty() && !provider.auth.anonymous) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"model", model},
            {"error", "no API key: save one or set " +
                          (provider.auth.env.empty() ? "the provider's env var"
                                                    : provider.auth.env)}};
  }

  platform::IHttpClient* http = http_client();
  if (http == nullptr) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "HTTP client is not available"}};
  }

  const auto headers = request_headers(kind, key, &provider, "kantoku-probe");
  nlohmann::json checks = nlohmann::json::object();

  // 1. GET /models
  {
    platform::HttpRequest request;
    request.method = "GET";
    request.url = join_url(base_url, "models");
    request.headers = headers;
    request.timeout_ms = kProbeTimeoutMs;
    const platform::HttpResponse response = http->send(request);
    checks["models"] =
        response.ok()
            ? check_json(true)
            : check_json(false, http_failure(response, key));
  }

  const auto post = [&](const std::string& suffix, const nlohmann::json& body,
                        bool stream,
                        platform::StreamCallback on_chunk = {}) {
    platform::HttpRequest request;
    request.method = "POST";
    request.url = join_url(base_url, suffix);
    request.headers = headers;
    request.body = body.dump();
    request.timeout_ms = kProbeTimeoutMs;
    if (stream) {
      return http->send_stream(request, on_chunk, {});
    }
    return http->send(request);
  };

  const std::string chat_suffix =
      kind == "anthropic" ? "messages" : "chat/completions";

  // 2. one-shot reply
  {
    nlohmann::json body = {{"model", model},
                           {"max_tokens", 64},
                           {"messages",
                            nlohmann::json::array(
                                {{{"role", "user"},
                                  {"content",
                                   "Reply with the single word OK."}}})}};
    const platform::HttpResponse response = post(chat_suffix, body, false);
    if (!response.ok()) {
      checks["chat"] = check_json(false, http_failure(response, key));
    } else {
      const nlohmann::json document =
          nlohmann::json::parse(response.body, nullptr, false);
      if (document.is_discarded()) {
        checks["chat"] =
            check_json(false, "response is not valid JSON");
      } else if (!body_has_text(document, kind)) {
        checks["chat"] = check_json(
            false, "response contained no assistant text");
      } else {
        checks["chat"] = check_json(true);
      }
    }
  }

  // 3. one tool call
  {
    nlohmann::json body = {
        {"model", model},
        {"max_tokens", 64},
        {"messages",
         nlohmann::json::array(
             {{{"role", "user"},
               {"content",
                "Call the probe_echo tool with value \"ok\". Do not answer "
                "with plain text."}}})}};
    if (kind == "anthropic") {
      body["tools"] = nlohmann::json::array({tool_definition(kind)});
    } else {
      body["tools"] = nlohmann::json::array({tool_definition(kind)});
      body["tool_choice"] = "auto";
    }
    const platform::HttpResponse response = post(chat_suffix, body, false);
    if (!response.ok()) {
      checks["tools"] = check_json(false, http_failure(response, key));
    } else {
      const nlohmann::json document =
          nlohmann::json::parse(response.body, nullptr, false);
      if (document.is_discarded()) {
        checks["tools"] =
            check_json(false, "response is not valid JSON");
      } else if (!body_has_tool_call(document, kind)) {
        checks["tools"] =
            check_json(false, "model did not return a tool call");
      } else {
        checks["tools"] = check_json(true);
      }
    }
  }

  // 4. streaming
  {
    nlohmann::json body = {{"model", model},
                           {"max_tokens", 8},
                           {"stream", true},
                           {"messages",
                            nlohmann::json::array(
                                {{{"role", "user"},
                                  {"content", "Count from one to three."}}})}};
    std::string received;
    const platform::HttpResponse response =
        post(chat_suffix, body, true,
             [&received](std::string_view chunk) { received += chunk; });
    if (!response.ok()) {
      checks["streaming"] = check_json(false, http_failure(response, key));
    } else {
      const std::string& streamed =
          received.empty() ? response.body : received;
      const bool looks_streamed =
          streamed.find("data:") != std::string::npos ||
          streamed.find("event:") != std::string::npos;
      checks["streaming"] =
          looks_streamed
              ? check_json(true)
              : check_json(false, "response was not a streamed event body");
    }
  }

  bool all_ok = true;
  for (const auto& [name, check] : checks.items()) {
    (void)name;
    if (!check.value("ok", false)) {
      all_ok = false;
    }
  }

  const std::string checked_at = iso_now();
  std::string cache_error;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    ensure_capability_cache();
    nlohmann::json& node = capability_cache_["providers"][provider_id];
    node["updatedAt"] = checked_at;
    node["models"][model] = {{"checkedAt", checked_at},
                             {"ok", all_ok},
                             {"checks", checks}};
    capability_cache_loaded_ = true;
    if (!write_json_atomic(capability_cache_path(), capability_cache_,
                           &cache_error)) {
      cache_error = short_error(cache_error);
    }
  }

  nlohmann::json result = {
      {"ok", all_ok},
      {"providerId", provider_id},
      {"model", model},
      {"endpointKind", kind},
      {"checks", std::move(checks)},
      {"checkedAt", checked_at},
  };
  if (!cache_error.empty()) {
    result["cacheError"] = cache_error;
  }
  return result;
}

nlohmann::json CatalogRpcService::use(const nlohmann::json& params) {
  const std::string provider_id = param_string(params, "providerId");
  std::string model = param_string(params, "model");
  if (provider_id.empty()) {
    return {{"ok", false}, {"error", "catalog.use needs providerId"}};
  }
  std::string store_error;
  if (!ensure_store(&store_error)) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", store_error}};
  }

  catalog::CatalogProvider provider;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    const catalog::CatalogProvider* found =
        store_ ? store_->find(provider_id) : nullptr;
    if (found != nullptr) {
      provider = *found;
    } else if (auto builtin = builtin_as_catalog_provider(builtin_providers_, provider_id)) {
      provider = std::move(*builtin);
    } else {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", "unknown provider: " + provider_id}};
    }
  }

  std::string saved_model;
  {
    const nlohmann::json saved =
        load_provider_settings_doc(provider_settings_path());
    if (saved.at("providers").contains(provider.id)) {
      apply_settings_to_catalog_provider(
          provider, saved.at("providers").at(provider.id), &saved_model);
    }
  }
  if (model.empty()) {
    model = saved_model;
  }

  if (model.empty() && !provider.models.empty()) {
    model = provider.models.front().id;
  }
  if (model.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "provider has no model to use"}};
  }

  const std::string kind = provider_kind(provider);
  const std::string base_url = provider_endpoint(provider);
  if (base_url.empty()) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "provider has no endpoint"}};
  }

  const auto stored = key_read(provider_id);
  std::string api_key_spec;
  if (stored.has_value() && !stored->empty()) {
    api_key_spec = "key:" + provider_id;
  } else if (!provider.api_key_spec.empty()) {
    api_key_spec = provider.api_key_spec;
  } else if (provider_id == "opencode" || provider_id == "opencode-go") {
    api_key_spec = "opencode:" + provider_id;
  } else if (!provider.auth.env.empty() && env_detected(provider)) {
    api_key_spec = "env:" + provider.auth.env;
  } else if (!provider.auth.anonymous) {
    return {{"ok", false},
            {"providerId", provider_id},
            {"error", "no API key: save one or set " +
                          (provider.auth.env.empty() ? "the provider's env var"
                                                    : provider.auth.env)}};
  }

  {
    std::lock_guard<std::mutex> cfg_guard(platform::config_file_mutex());
    nlohmann::json document = nlohmann::json::object();
    {
      bool found = false;
      const std::string text = read_text_file(config_path(), &found);
      if (found && !text.empty()) {
        const nlohmann::json parsed =
            nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
        if (parsed.is_object()) {
          document = parsed;
        }
      }
    }
    nlohmann::json provider_node =
        document.contains("provider") && document.at("provider").is_object()
            ? document.at("provider")
            : nlohmann::json::object();
    provider_node["kind"] = kind;
    provider_node["baseUrl"] = base_url;
    provider_node["model"] = model;
    if (!provider.headers.empty()) {
      nlohmann::json headers = nlohmann::json::object();
      for (const auto& [name, value] : provider.headers) {
        headers[name] = value;
      }
      provider_node["headers"] = std::move(headers);
    } else {
      provider_node.erase("headers");
    }
    if (api_key_spec.empty()) {
      provider_node.erase("apiKeySpec");
    } else {
      provider_node["apiKeySpec"] = api_key_spec;
    }
    document["provider"] = std::move(provider_node);
    document["model"] = model;

    std::string write_error;
    if (!write_json_atomic(config_path(), document, &write_error)) {
      return {{"ok", false},
              {"providerId", provider_id},
              {"error", short_error(write_error)}};
    }
  }

  bool applied = false;
  std::string apply_error;
  if (options_.apply_provider_config) {
    applied = options_.apply_provider_config(&apply_error);
  } else {
    apply_error = "no agent service is attached; restart to apply";
  }

  nlohmann::json result = {
      {"ok", true},
      {"providerId", provider_id},
      {"model", model},
      {"providerKind", kind},
      {"baseUrl", base_url},
      {"apiKeySpec", api_key_spec},
      {"applied", applied},
      {"needsRestart", !applied},
      {"configPath", platform::path_to_utf8(config_path())},
  };
  if (!applied && !apply_error.empty()) {
    result["applyError"] = short_error(apply_error);
  }
  return result;
}

}  // namespace kantoku::rpc
