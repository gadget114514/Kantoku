#include "free_llm_adapter.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace free_llm_list {
namespace {

std::string read_string(const nlohmann::json& object, const char* key) {
  if (!object.is_object() || !object.contains(key) ||
      !object.at(key).is_string()) {
    return {};
  }
  return object.at(key).get<std::string>();
}

bool read_bool(const nlohmann::json& object, const char* key,
               bool fallback = false) {
  if (!object.is_object() || !object.contains(key) ||
      !object.at(key).is_boolean()) {
    return fallback;
  }
  return object.at(key).get<bool>();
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

std::string join_text(const nlohmann::json& object,
                      std::initializer_list<const char*> keys) {
  std::string joined;
  if (!object.is_object()) {
    return joined;
  }
  for (const char* key : keys) {
    if (!object.contains(key) || !object.at(key).is_string()) {
      continue;
    }
    const std::string value = object.at(key).get<std::string>();
    if (value.empty()) {
      continue;
    }
    if (!joined.empty()) {
      joined += "; ";
    }
    joined += value;
  }
  return joined;
}

std::int64_t parse_context_tokens(const nlohmann::json& model) {
  if (model.is_object() && model.contains("context_tokens") &&
      model.at("context_tokens").is_number_integer()) {
    return model.at("context_tokens").get<std::int64_t>();
  }
  const std::string text = read_string(model, "context");
  if (text.empty()) {
    return 0;
  }
  std::int64_t value = 0;
  bool has_digits = false;
  for (const char ch : text) {
    if (std::isdigit(static_cast<unsigned char>(ch))) {
      value = value * 10 + (ch - '0');
      has_digits = true;
    } else if (has_digits) {
      break;
    }
  }
  if (!has_digits) {
    return 0;
  }
  const char suffix = text.back();
  if (suffix == 'k' || suffix == 'K') {
    value *= 1000;
  } else if (suffix == 'm' || suffix == 'M') {
    value *= 1000 * 1000;
  }
  return value;
}

bool needs_value(const nlohmann::json& provider, std::string_view wanted) {
  if (!provider.is_object() || !provider.contains("needs") ||
      !provider.at("needs").is_array()) {
    return false;
  }
  for (const auto& item : provider.at("needs")) {
    if (item.is_string() && item.get<std::string>() == wanted) {
      return true;
    }
  }
  return false;
}

std::string first_https(std::initializer_list<std::string> candidates) {
  for (const auto& value : candidates) {
    if (is_https_url(value)) {
      return value;
    }
  }
  return {};
}

}  // namespace

std::string env_name_for_id(std::string_view id) {
  std::string name;
  name.reserve(id.size() + 8);
  for (const char ch : id) {
    if (std::isalnum(static_cast<unsigned char>(ch))) {
      name.push_back(static_cast<char>(
          std::toupper(static_cast<unsigned char>(ch))));
    } else {
      name.push_back('_');
    }
  }
  if (name.empty()) {
    name = "FREE_LLM";
  }
  name += "_API_KEY";
  return name;
}

std::vector<std::string> extract_url_params(std::string_view url) {
  std::vector<std::string> params;
  std::size_t start = 0;
  while (true) {
    const std::size_t open = url.find('{', start);
    if (open == std::string_view::npos) {
      break;
    }
    const std::size_t close = url.find('}', open + 1);
    if (close == std::string_view::npos) {
      break;
    }
    const std::string name(url.substr(open + 1, close - open - 1));
    if (!name.empty() &&
        std::find(params.begin(), params.end(), name) == params.end()) {
      params.push_back(name);
    }
    start = close + 1;
  }
  return params;
}

nlohmann::json convert_provider(const nlohmann::json& source,
                                std::vector<std::string>* warnings) {
  if (!source.is_object()) {
    return nullptr;
  }
  const std::string id = read_string(source, "slug");
  if (id.empty()) {
    return nullptr;
  }
  const std::string type = read_string(source, "type");
  if (type == "Local") {
    if (warnings != nullptr) {
      warnings->push_back(id + ": skipped local provider");
    }
    return nullptr;
  }
  if (!read_bool(source, "openai_compatible", false)) {
    if (warnings != nullptr) {
      warnings->push_back(id + ": skipped non-OpenAI-compatible provider");
    }
    return nullptr;
  }
  const std::string base_url = read_string(source, "openai_base_url");
  if (!is_https_url(base_url)) {
    if (warnings != nullptr) {
      warnings->push_back(id + ": skipped provider without an https endpoint");
    }
    return nullptr;
  }

  const std::string signup = read_string(source, "signup_requirement");
  const std::string free_tier = read_string(source, "free_tier");
  const std::string category = read_string(source, "category");

  nlohmann::json provider = {
      {"id", id},
      {"name", read_string(source, "name").empty()
                   ? id
                   : read_string(source, "name")},
      {"tier", category.empty() ? type : category},
      {"endpoints", {{"openai", base_url}, {"anthropic", nullptr}}},
      {"auth",
       {{"type", "bearer"},
        {"env", env_name_for_id(id)},
        {"key_url",
         first_https({read_string(source, "key_help_url"),
                      read_string(source, "url"),
                      read_string(source, "website")})},
        {"signup", signup},
        {"card", signup == "credit_card"},
        {"phone", signup == "phone_verification"},
        {"anonymous", false}}},
  };

  std::vector<std::string> url_params = extract_url_params(base_url);
  if (needs_value(source, "account_id") &&
      std::find(url_params.begin(), url_params.end(), "account_id") ==
          url_params.end()) {
    url_params.push_back("account_id");
  }
  provider["url_params"] = url_params;

  const std::string limits =
      join_text(source, {"rate_limit", "daily_limit", "credits"});
  if (!limits.empty()) {
    provider["limits"] = {{"raw", limits}};
  }

  nlohmann::json pricing = {{"free_tier", free_tier == "truly_free"},
                            {"credit_trial", free_tier == "trial_credits"}};
  const std::string credits_text =
      join_text(source, {"credits", "credits_duration"});
  if (!credits_text.empty()) {
    pricing["raw"] = credits_text;
  }
  provider["pricing"] = std::move(pricing);

  std::string free = "unknown";
  if (free_tier == "trial_credits") {
    free = "trial";
  } else if (signup == "credit_card" || signup == "phone_verification") {
    free = "limited";
  } else if (free_tier == "truly_free") {
    free = "full";
  }
  provider["free"] = free;

  nlohmann::json models = nlohmann::json::array();
  if (source.contains("models") && source.at("models").is_array()) {
    for (const auto& model : source.at("models")) {
      if (!model.is_object()) {
        continue;
      }
      if (read_string(model, "kind") != "chat") {
        continue;
      }
      std::string model_id = read_string(model, "key");
      if (model_id.empty()) {
        model_id = read_string(model, "id");
      }
      if (model_id.empty()) {
        continue;
      }
      models.push_back(
          {{"id", model_id},
           {"ctx", parse_context_tokens(model)},
           {"tools", true},
           {"vision", read_bool(model, "vision", false)}});
    }
  }
  provider["models"] = std::move(models);

  provider["trust"] = {
      {"source", "free-llm"},
      {"verified", read_bool(source, "verified", false) ? "daily" : ""},
      {"flags", nlohmann::json::array({type, category, signup})}};

  const std::string notes = join_text(
      source, {"signup_requirement", "rate_limit", "daily_limit", "credits"});
  if (!notes.empty()) {
    provider["display_notes"] = "Free-LLM: " + notes;
  }
  return provider;
}

ConvertResult convert_document(const nlohmann::json& source) {
  ConvertResult result;
  if (!source.is_object()) {
    result.errors.push_back("Free-LLM document must be a JSON object");
    return result;
  }
  if (!source.contains("providers") || !source.at("providers").is_array()) {
    result.errors.push_back("Free-LLM document needs a providers array");
    return result;
  }

  nlohmann::json providers = nlohmann::json::array();
  for (const auto& item : source.at("providers")) {
    nlohmann::json converted = convert_provider(item, &result.warnings);
    if (!converted.is_null()) {
      providers.push_back(std::move(converted));
    }
  }
  if (providers.empty()) {
    result.errors.push_back("no usable providers in the Free-LLM feed");
    return result;
  }
  result.document = {{"schema_version", 1}, {"providers", std::move(providers)}};
  return result;
}

}  // namespace free_llm_list
