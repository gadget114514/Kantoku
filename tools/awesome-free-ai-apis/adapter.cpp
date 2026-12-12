#include "adapter.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace awesome_free_ai_apis {
namespace {

std::string read_string(const nlohmann::json& node, const char* key) {
  if (!node.is_object() || !node.contains(key)) {
    return {};
  }
  const nlohmann::json& value = node.at(key);
  return value.is_string() ? value.get<std::string>() : std::string();
}

bool read_bool(const nlohmann::json& node, const char* key) {
  if (!node.is_object() || !node.contains(key)) {
    return false;
  }
  const nlohmann::json& value = node.at(key);
  return value.is_boolean() && value.get<bool>();
}

bool is_https_url(std::string_view url) {
  static constexpr std::string_view kPrefix = "https://";
  if (url.size() < kPrefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kPrefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(url[i])) != kPrefix[i]) {
      return false;
    }
  }
  return true;
}

std::string https_or_empty(const std::string& url) {
  return is_https_url(url) ? url : std::string();
}

std::optional<double> match_metric(const std::string& text,
                                   const std::regex& pattern) {
  std::smatch match;
  if (!std::regex_search(text, match, pattern)) {
    return std::nullopt;
  }
  std::string digits = match[1].str();
  digits.erase(std::remove(digits.begin(), digits.end(), ','), digits.end());
  double value = 0.0;
  try {
    value = std::stod(digits);
  } catch (const std::exception&) {
    return std::nullopt;
  }
  if (match.size() > 2 && match[2].matched) {
    const std::string suffix = match[2].str();
    if (!suffix.empty()) {
      const char unit = static_cast<char>(
          std::tolower(static_cast<unsigned char>(suffix[0])));
      if (unit == 'k') {
        value *= 1.0e3;
      } else if (unit == 'm') {
        value *= 1.0e6;
      }
    }
  }
  return value;
}

// Best-effort extraction of RPM/RPD/TPD from free-form limit text.
struct ParsedLimits {
  std::optional<double> rpm;
  std::optional<double> rpd;
  std::optional<double> tpd;
};

ParsedLimits parse_limits(const std::string& text) {
  static const std::regex kRpm(
      R"(([0-9][0-9,]*(?:\.[0-9]+)?)(?:\s*-\s*[0-9][0-9,]*(?:\.[0-9]+)?)?\s*([km])?\s*(?:rpm|requests?\s*(?:/|per)\s*min(?:ute)?s?|req(?:uests)?\s*/\s*min))",
      std::regex::icase);
  static const std::regex kRequestsPerSecond(
      R"(([0-9][0-9,]*(?:\.[0-9]+)?)\s*(?:requests?|req)\s*(?:/|per)\s*sec(?:ond)?s?)",
      std::regex::icase);
  static const std::regex kRpd(
      R"(([0-9][0-9,]*(?:\.[0-9]+)?)(?:\s*-\s*[0-9][0-9,]*(?:\.[0-9]+)?)?\s*([km])?\s*(?:rpd|requests?\s*(?:/|per)\s*(?:utc\s*)?day|req(?:uests)?\s*/\s*day))",
      std::regex::icase);
  static const std::regex kTpd(
      R"(([0-9][0-9,]*(?:\.[0-9]+)?)(?:\s*-\s*[0-9][0-9,]*(?:\.[0-9]+)?)?\s*([km])?\s*(?:tpd|tokens?\s*(?:/|per)\s*day))",
      std::regex::icase);

  ParsedLimits limits;
  limits.rpm = match_metric(text, kRpm);
  if (!limits.rpm.has_value()) {
    const std::optional<double> per_second =
        match_metric(text, kRequestsPerSecond);
    if (per_second.has_value()) {
      limits.rpm = *per_second * 60.0;
    }
  }
  limits.rpd = match_metric(text, kRpd);
  limits.tpd = match_metric(text, kTpd);
  return limits;
}

nlohmann::json number_to_json(double value) {
  if (std::floor(value) == value) {
    return static_cast<std::int64_t>(value);
  }
  return value;
}

}  // namespace

std::string env_name_for_id(std::string_view id) {
  std::string env;
  env.reserve(id.size() + 8);
  for (const char c : id) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc)) {
      env.push_back(static_cast<char>(std::toupper(uc)));
    } else {
      env.push_back('_');
    }
  }
  env += "_API_KEY";
  return env;
}

std::vector<std::string> extract_url_params(std::string_view url) {
  static const std::regex kPlaceholder(R"(\{([A-Za-z0-9_.-]+)\})");
  std::vector<std::string> params;
  const std::string text(url);
  for (std::sregex_iterator it(text.begin(), text.end(), kPlaceholder), end;
       it != end; ++it) {
    const std::string name = (*it)[1].str();
    if (std::find(params.begin(), params.end(), name) == params.end()) {
      params.push_back(name);
    }
  }
  return params;
}

nlohmann::json convert_provider(const nlohmann::json& source,
                                std::vector<std::string>* warnings) {
  const std::string id = read_string(source, "id");
  const std::string name =
      read_string(source, "name").empty() ? id : read_string(source, "name");

  const std::string base_url = https_or_empty(read_string(source, "base_url"));
  const std::string anthropic_url =
      https_or_empty(read_string(source, "anthropic_url"));
  const bool openai_compatible = read_bool(source, "openai_compatible");

  const std::string openai_url = openai_compatible ? base_url : std::string();
  if (openai_url.empty() && anthropic_url.empty()) {
    if (warnings != nullptr) {
      warnings->push_back("provider '" + id +
                          "' has no https endpoint; skipped");
    }
    return nlohmann::json();
  }

  nlohmann::json provider = nlohmann::json::object();
  provider["id"] = id;
  provider["name"] = name;
  const std::string tier = read_string(source, "tier");
  if (!tier.empty()) {
    provider["tier"] = tier;
  }

  nlohmann::json endpoints = nlohmann::json::object();
  endpoints["openai"] =
      openai_url.empty() ? nlohmann::json(nullptr)
                         : nlohmann::json(openai_url);
  endpoints["anthropic"] =
      anthropic_url.empty() ? nlohmann::json(nullptr)
                            : nlohmann::json(anthropic_url);
  provider["endpoints"] = std::move(endpoints);

  std::string key_url = read_string(source, "key_url");
  if (key_url.empty()) {
    key_url = read_string(source, "website");
  }
  nlohmann::json auth = nlohmann::json::object();
  auth["type"] = "bearer";
  auth["env"] = env_name_for_id(id);
  auth["key_url"] = key_url;
  auth["signup"] = read_string(source, "signup");
  auth["card"] = read_bool(source, "card");
  auth["phone"] = read_bool(source, "phone");
  auth["anonymous"] = false;
  provider["auth"] = std::move(auth);

  std::vector<std::string> url_params;
  const std::string* urls[] = {&openai_url, &anthropic_url, &key_url};
  for (const std::string* url : urls) {
    for (const auto& param : extract_url_params(*url)) {
      if (std::find(url_params.begin(), url_params.end(), param) ==
          url_params.end()) {
        url_params.push_back(param);
      }
    }
  }
  provider["url_params"] = url_params;

  const std::string rate_limit = read_string(source, "rate_limit");
  const std::string quota = read_string(source, "quota");
  std::string raw;
  if (!rate_limit.empty()) {
    raw += rate_limit;
  }
  if (!quota.empty()) {
    if (!raw.empty()) {
      raw += "; ";
    }
    raw += quota;
  }
  const ParsedLimits limits = parse_limits(raw);
  nlohmann::json limits_node = nlohmann::json::object();
  if (limits.rpm.has_value()) {
    limits_node["rpm"] = number_to_json(*limits.rpm);
  }
  if (limits.rpd.has_value()) {
    limits_node["rpd"] = number_to_json(*limits.rpd);
  }
  if (limits.tpd.has_value()) {
    limits_node["tpd"] = number_to_json(*limits.tpd);
  }
  if (!raw.empty()) {
    limits_node["raw"] = raw;
  }
  provider["limits"] = std::move(limits_node);

  // The source list ships no model ids; models are filled in later by the
  // capability probe / model list fetch.
  provider["models"] = nlohmann::json::array();

  nlohmann::json trust = nlohmann::json::object();
  trust["source"] = "awesome-free-ai-apis";
  trust["verified"] = read_string(source, "verified");
  nlohmann::json flags = nlohmann::json::array();
  if (source.is_object() && source.contains("flags") &&
      source.at("flags").is_array()) {
    for (const auto& flag : source.at("flags")) {
      if (flag.is_string()) {
        flags.push_back(flag.get<std::string>());
      }
    }
  }
  trust["flags"] = std::move(flags);
  provider["trust"] = std::move(trust);

  // Display-only text: kept under display_notes so it is never mistaken for
  // prompt material.
  const std::string notes = read_string(source, "notes");
  if (!notes.empty()) {
    provider["display_notes"] = notes;
  }
  return provider;
}

ConvertResult convert_document(const nlohmann::json& source) {
  ConvertResult result;
  const nlohmann::json* providers = nullptr;
  if (source.is_array()) {
    providers = &source;
  } else if (source.is_object() && source.contains("providers") &&
             source.at("providers").is_array()) {
    providers = &source.at("providers");
  } else {
    result.errors.emplace_back(
        "input must be an array or an object with a providers array");
    return result;
  }

  nlohmann::json converted = nlohmann::json::array();
  for (std::size_t index = 0; index < providers->size(); ++index) {
    const nlohmann::json& item = providers->at(index);
    const std::string prefix = "providers[" + std::to_string(index) + "]";
    if (!item.is_object()) {
      result.errors.emplace_back(prefix + " must be an object");
      continue;
    }
    if (read_string(item, "id").empty()) {
      result.errors.emplace_back(prefix + ": missing id");
      continue;
    }
    nlohmann::json provider = convert_provider(item, &result.warnings);
    if (!provider.is_null()) {
      converted.push_back(std::move(provider));
    }
  }

  result.document = nlohmann::json::object();
  result.document["schema_version"] = 1;
  result.document["providers"] = std::move(converted);
  return result;
}

void merge_models(nlohmann::json* catalog_document,
                  const nlohmann::json& models_source) {
  if (catalog_document == nullptr || !catalog_document->is_object() ||
      !catalog_document->contains("providers") ||
      !catalog_document->at("providers").is_array()) {
    return;
  }
  const nlohmann::json* models_array = nullptr;
  if (models_source.is_array()) {
    models_array = &models_source;
  } else if (models_source.is_object() && models_source.contains("models") &&
             models_source.at("models").is_array()) {
    models_array = &models_source.at("models");
  }
  if (models_array == nullptr) {
    return;
  }

  auto& providers = (*catalog_document)["providers"];
  for (const auto& item : *models_array) {
    if (!item.is_object()) {
      continue;
    }
    const std::string provider_id = read_string(item, "provider");
    const std::string model_id = read_string(item, "id");
    const std::string type = read_string(item, "type");
    if (provider_id.empty() || model_id.empty()) {
      continue;
    }
    if (!type.empty() && type != "chat") {
      continue;
    }
    for (auto& provider : providers) {
      if (!provider.is_object() || read_string(provider, "id") != provider_id) {
        continue;
      }
      if (!provider.contains("models") || !provider.at("models").is_array()) {
        provider["models"] = nlohmann::json::array();
      }
      auto& list = provider["models"];
      const bool duplicate = std::any_of(
          list.begin(), list.end(), [&](const nlohmann::json& existing) {
            return existing.is_object() &&
                   read_string(existing, "id") == model_id;
          });
      if (duplicate) {
        break;
      }
      nlohmann::json entry = {{"id", model_id}};
      if (item.contains("context") && item.at("context").is_number()) {
        entry["ctx"] = item.at("context");
      }
      if (item.contains("vision") && item.at("vision").is_boolean()) {
        entry["vision"] = item.at("vision");
      }
      list.push_back(std::move(entry));
      break;
    }
  }
}

}  // namespace awesome_free_ai_apis
