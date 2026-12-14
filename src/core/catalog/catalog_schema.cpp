#include "core/catalog/catalog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>

namespace kantoku::catalog {
namespace {

bool is_https_url(std::string_view value) {
  static constexpr std::string_view kPrefix = "https://";
  if (value.size() >= kPrefix.size()) {
    bool matches = true;
    for (std::size_t i = 0; i < kPrefix.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(value[i])) != kPrefix[i]) {
        matches = false;
        break;
      }
    }
    if (matches) {
      return true;
    }
  }
  // Local LLM servers (Ollama, LM Studio, vLLM, ...) usually listen on plain
  // HTTP on loopback.  Allow only explicit loopback hosts; remote endpoints
  // still require HTTPS.
  static constexpr std::string_view kHttpPrefix = "http://";
  if (value.size() <= kHttpPrefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kHttpPrefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(value[i])) != kHttpPrefix[i]) {
      return false;
    }
  }
  std::string_view rest = value.substr(kHttpPrefix.size());
  const auto at = rest.rfind('@');
  if (at != std::string_view::npos) {
    rest = rest.substr(at + 1);
  }
  std::string_view host;
  if (!rest.empty() && rest.front() == '[') {
    const auto end = rest.find(']');
    if (end == std::string_view::npos) {
      return false;
    }
    host = rest.substr(1, end - 1);
  } else {
    const auto slash = rest.find('/');
    if (slash != std::string_view::npos) {
      rest = rest.substr(0, slash);
    }
    const auto colon = rest.find(':');
    host = rest.substr(0, colon);
  }
  std::string lowered;
  lowered.reserve(host.size());
  for (const char c : host) {
    lowered.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return lowered == "127.0.0.1" || lowered == "localhost" ||
         lowered == "::1";
}

std::string read_string(const nlohmann::json& node, const char* key,
                        const std::string& fallback = {}) {
  if (!node.is_object() || !node.contains(key)) {
    return fallback;
  }
  const nlohmann::json& value = node.at(key);
  return value.is_string() ? value.get<std::string>() : fallback;
}

bool read_bool(const nlohmann::json& node, const char* key, bool fallback) {
  if (!node.is_object() || !node.contains(key)) {
    return fallback;
  }
  const nlohmann::json& value = node.at(key);
  return value.is_boolean() ? value.get<bool>() : fallback;
}

std::int64_t read_int64(const nlohmann::json& node, const char* key,
                        std::int64_t fallback = 0) {
  if (!node.is_object() || !node.contains(key)) {
    return fallback;
  }
  const nlohmann::json& value = node.at(key);
  if (value.is_number_integer()) {
    return value.get<std::int64_t>();
  }
  if (value.is_number_unsigned()) {
    return static_cast<std::int64_t>(value.get<std::uint64_t>());
  }
  if (value.is_number_float()) {
    return static_cast<std::int64_t>(value.get<double>());
  }
  return fallback;
}

std::optional<double> read_optional_number(const nlohmann::json& node,
                                           const char* key) {
  if (!node.is_object() || !node.contains(key)) {
    return std::nullopt;
  }
  const nlohmann::json& value = node.at(key);
  if (value.is_number()) {
    return value.get<double>();
  }
  return std::nullopt;
}

std::vector<std::string> read_string_array(const nlohmann::json& node,
                                           const char* key) {
  std::vector<std::string> values;
  if (!node.is_object() || !node.contains(key) ||
      !node.at(key).is_array()) {
    return values;
  }
  for (const auto& item : node.at(key)) {
    if (item.is_string()) {
      const std::string text = item.get<std::string>();
      if (!text.empty()) {
        values.push_back(text);
      }
    }
  }
  return values;
}

nlohmann::json number_to_json(double value) {
  if (std::floor(value) == value &&
      std::abs(value) <= 9.0e15) {
    return static_cast<std::int64_t>(value);
  }
  return value;
}

nlohmann::json limits_to_json(const CatalogLimits& limits) {
  nlohmann::json node = nlohmann::json::object();
  if (limits.rpm.has_value()) {
    node["rpm"] = number_to_json(*limits.rpm);
  }
  if (limits.rpd.has_value()) {
    node["rpd"] = number_to_json(*limits.rpd);
  }
  if (limits.tpd.has_value()) {
    node["tpd"] = number_to_json(*limits.tpd);
  }
  if (!limits.raw.empty()) {
    node["raw"] = limits.raw;
  }
  return node;
}

CatalogLimits parse_limits(const nlohmann::json& node) {
  CatalogLimits limits;
  if (!node.is_object()) {
    return limits;
  }
  limits.rpm = read_optional_number(node, "rpm");
  limits.rpd = read_optional_number(node, "rpd");
  limits.tpd = read_optional_number(node, "tpd");
  limits.raw = read_string(node, "raw");
  return limits;
}

CatalogPricing parse_pricing(const nlohmann::json& node) {
  CatalogPricing pricing;
  if (!node.is_object()) {
    return pricing;
  }
  pricing.has_pricing =
      node.contains("input") || node.contains("output");
  pricing.input_per_mtok = read_optional_number(node, "input").value_or(0.0);
  pricing.output_per_mtok = read_optional_number(node, "output").value_or(0.0);
  pricing.free_tier = read_bool(node, "free_tier", false);
  pricing.credit_trial = read_bool(node, "credit_trial", false);
  pricing.expires = read_bool(node, "expires", false);
  pricing.free = read_string(node, "free");
  pricing.raw = read_string(node, "raw");
  return pricing;
}

nlohmann::json pricing_to_json(const CatalogPricing& pricing) {
  nlohmann::json node = nlohmann::json::object();
  if (pricing.has_pricing) {
    node["input"] = number_to_json(pricing.input_per_mtok);
    node["output"] = number_to_json(pricing.output_per_mtok);
  }
  if (pricing.free_tier) {
    node["free_tier"] = true;
  }
  if (pricing.credit_trial) {
    node["credit_trial"] = true;
  }
  if (pricing.expires) {
    node["expires"] = true;
  }
  if (!pricing.free.empty()) {
    node["free"] = pricing.free;
  }
  if (!pricing.raw.empty()) {
    node["raw"] = pricing.raw;
  }
  return node;
}

CatalogProvider parse_provider_node(const nlohmann::json& node) {
  CatalogProvider provider;
  provider.id = read_string(node, "id");
  provider.name = read_string(node, "name", provider.id);
  provider.tier = read_string(node, "tier");

  if (node.contains("endpoints") && node.at("endpoints").is_object()) {
    const nlohmann::json& endpoints = node.at("endpoints");
    provider.endpoints.openai = read_string(endpoints, "openai");
    provider.endpoints.anthropic = read_string(endpoints, "anthropic");
  }

  if (node.contains("auth") && node.at("auth").is_object()) {
    const nlohmann::json& auth = node.at("auth");
    provider.auth.type = read_string(auth, "type", "bearer");
    provider.auth.env = read_string(auth, "env");
    provider.auth.key_url = read_string(auth, "key_url");
    provider.auth.key_prefix = read_string(auth, "key_prefix");
    provider.auth.signup = read_string(auth, "signup");
    provider.auth.card = read_bool(auth, "card", false);
    provider.auth.phone = read_bool(auth, "phone", false);
    provider.auth.anonymous = read_bool(auth, "anonymous", false);
  }

  if (node.contains("headers") && node.at("headers").is_object()) {
    for (const auto& [name, value] : node.at("headers").items()) {
      if (value.is_string()) {
        provider.headers.emplace_back(name, value.get<std::string>());
      }
    }
  }

  provider.url_params = read_string_array(node, "url_params");
  provider.limits = parse_limits(
      node.contains("limits") ? node.at("limits") : nlohmann::json());
  provider.pricing = parse_pricing(
      node.contains("pricing") ? node.at("pricing") : nlohmann::json());
  provider.free = read_string(node, "free");

  if (node.contains("models") && node.at("models").is_array()) {
    for (const auto& item : node.at("models")) {
      if (!item.is_object()) {
        continue;
      }
      CatalogModel model;
      model.id = read_string(item, "id");
      if (model.id.empty()) {
        continue;
      }
      model.ctx = read_int64(item, "ctx");
      model.tools = read_bool(item, "tools", false);
      model.vision = read_bool(item, "vision", false);
      model.tier = read_string(item, "tier");
      model.pricing = parse_pricing(
          item.contains("pricing") ? item.at("pricing") : nlohmann::json());
      model.free = read_string(item, "free");
      provider.models.push_back(std::move(model));
    }
  }

  if (node.contains("trust") && node.at("trust").is_object()) {
    const nlohmann::json& trust = node.at("trust");
    provider.trust.source = read_string(trust, "source");
    provider.trust.verified = read_string(trust, "verified");
    provider.trust.flags = read_string_array(trust, "flags");
  }

  provider.display_notes = read_string(node, "display_notes");

  // Effective fields may be present when a provider is serialized after
  // overrides were applied.
  provider.enabled = read_bool(node, "enabled", true);
  provider.priority = static_cast<int>(read_int64(node, "priority"));
  provider.api_key_spec = read_string(node, "api_key_spec");
  return provider;
}

}  // namespace

std::vector<std::string> validate_catalog(const nlohmann::json& document) {
  std::vector<std::string> errors;
  if (!document.is_object()) {
    errors.emplace_back("catalog root must be a JSON object");
    return errors;
  }

  if (!document.contains("schema_version")) {
    errors.emplace_back("missing schema_version");
  } else if (!document.at("schema_version").is_number_integer()) {
    errors.emplace_back("schema_version must be an integer");
  } else if (document.at("schema_version").get<int>() !=
             kCatalogSchemaVersion) {
    errors.emplace_back("unsupported schema_version " +
                        document.at("schema_version").dump() + " (expected " +
                        std::to_string(kCatalogSchemaVersion) + ")");
  }

  if (!document.contains("providers")) {
    errors.emplace_back("missing providers array");
    return errors;
  }
  if (!document.at("providers").is_array()) {
    errors.emplace_back("providers must be an array");
    return errors;
  }

  std::vector<std::string> seen_ids;
  const nlohmann::json& providers = document.at("providers");
  for (std::size_t index = 0; index < providers.size(); ++index) {
    const std::string prefix =
        "providers[" + std::to_string(index) + "]";
    const nlohmann::json& provider = providers.at(index);
    if (!provider.is_object()) {
      errors.emplace_back(prefix + " must be an object");
      continue;
    }

    const std::string id = read_string(provider, "id");
    if (id.empty()) {
      errors.emplace_back(prefix + ": missing id");
    } else if (std::find(seen_ids.begin(), seen_ids.end(), id) !=
               seen_ids.end()) {
      errors.emplace_back(prefix + ": duplicate provider id '" + id + "'");
    } else {
      seen_ids.push_back(id);
    }

    if (provider.contains("name") && !provider.at("name").is_string()) {
      errors.emplace_back(prefix + ": name must be a string");
    }

    bool has_https_endpoint = false;
    if (!provider.contains("endpoints") ||
        !provider.at("endpoints").is_object()) {
      errors.emplace_back(prefix + ": missing endpoints object");
    } else {
      const nlohmann::json& endpoints = provider.at("endpoints");
      for (const char* key : {"openai", "anthropic"}) {
        if (!endpoints.contains(key)) {
          continue;
        }
        const nlohmann::json& value = endpoints.at(key);
        if (value.is_null()) {
          continue;
        }
        if (!value.is_string()) {
          errors.emplace_back(prefix + ": endpoints." + key +
                              " must be a string or null");
          continue;
        }
        const std::string url = value.get<std::string>();
        if (url.empty()) {
          continue;
        }
        if (!is_https_url(url)) {
          errors.emplace_back(prefix + ": endpoints." + key +
                              " must be an https URL (or a loopback http URL)");
        } else {
          has_https_endpoint = true;
        }
      }
    }
    if (!has_https_endpoint) {
      errors.emplace_back(prefix +
                          ": endpoints must contain at least one https URL "
                          "(or a loopback http URL)");
    }

    if (provider.contains("models")) {
      if (!provider.at("models").is_array()) {
        errors.emplace_back(prefix + ": models must be an array");
      } else {
        const nlohmann::json& models = provider.at("models");
        for (std::size_t model_index = 0; model_index < models.size();
             ++model_index) {
          const std::string model_prefix =
              prefix + ".models[" + std::to_string(model_index) + "]";
          if (!models.at(model_index).is_object()) {
            errors.emplace_back(model_prefix + " must be an object");
          } else if (read_string(models.at(model_index), "id").empty()) {
            errors.emplace_back(model_prefix + ": missing id");
          } else {
            const nlohmann::json& model = models.at(model_index);
            if (model.contains("pricing") && !model.at("pricing").is_object()) {
              errors.emplace_back(model_prefix + ": pricing must be an object");
            }
            if (model.contains("free") && !model.at("free").is_string()) {
              errors.emplace_back(model_prefix + ": free must be a string");
            }
          }
        }
      }
    }

    if (provider.contains("url_params") &&
        !provider.at("url_params").is_array()) {
      errors.emplace_back(prefix + ": url_params must be an array");
    }

    if (provider.contains("limits")) {
      const nlohmann::json& limits = provider.at("limits");
      if (!limits.is_object()) {
        errors.emplace_back(prefix + ": limits must be an object");
      } else {
        for (const char* key : {"rpm", "rpd", "tpd"}) {
          if (limits.contains(key) && !limits.at(key).is_null() &&
              !limits.at(key).is_number()) {
            errors.emplace_back(prefix + ": limits." + key +
                                " must be a number");
          }
        }
      }
    }

    if (provider.contains("auth") && !provider.at("auth").is_object()) {
      errors.emplace_back(prefix + ": auth must be an object");
    }
    if (provider.contains("headers")) {
      if (!provider.at("headers").is_object()) {
        errors.emplace_back(prefix + ": headers must be an object");
      } else {
        for (const auto& [name, value] : provider.at("headers").items()) {
          if (!value.is_string()) {
            errors.emplace_back(prefix + ": headers." + name +
                                " must be a string");
          }
        }
      }
    }
    if (provider.contains("trust") && !provider.at("trust").is_object()) {
      errors.emplace_back(prefix + ": trust must be an object");
    }
    if (provider.contains("pricing") && !provider.at("pricing").is_object()) {
      errors.emplace_back(prefix + ": pricing must be an object");
    }
    if (provider.contains("free") && !provider.at("free").is_string()) {
      errors.emplace_back(prefix + ": free must be a string");
    }
  }

  return errors;
}

CatalogDocument parse_catalog(const nlohmann::json& document) {
  CatalogDocument catalog;
  if (!document.is_object()) {
    return catalog;
  }
  if (document.contains("schema_version") &&
      document.at("schema_version").is_number_integer()) {
    catalog.schema_version = document.at("schema_version").get<int>();
  }
  if (document.contains("providers") &&
      document.at("providers").is_array()) {
    for (const auto& item : document.at("providers")) {
      if (!item.is_object()) {
        continue;
      }
      CatalogProvider provider = parse_provider_node(item);
      if (!provider.id.empty()) {
        catalog.providers.push_back(std::move(provider));
      }
    }
  }
  return catalog;
}

CatalogProvider parse_provider(const nlohmann::json& node) {
  return parse_provider_node(node);
}

nlohmann::json provider_to_json(const CatalogProvider& provider) {
  nlohmann::json node = nlohmann::json::object();
  node["id"] = provider.id;
  node["name"] = provider.name;
  if (!provider.tier.empty()) {
    node["tier"] = provider.tier;
  }

  nlohmann::json endpoints = nlohmann::json::object();
  endpoints["openai"] =
      provider.endpoints.openai.empty()
          ? nlohmann::json(nullptr)
          : nlohmann::json(provider.endpoints.openai);
  endpoints["anthropic"] =
      provider.endpoints.anthropic.empty()
          ? nlohmann::json(nullptr)
          : nlohmann::json(provider.endpoints.anthropic);
  node["endpoints"] = std::move(endpoints);

  nlohmann::json auth = nlohmann::json::object();
  auth["type"] = provider.auth.type;
  auth["env"] = provider.auth.env;
  auth["key_url"] = provider.auth.key_url;
  if (!provider.auth.key_prefix.empty()) {
    auth["key_prefix"] = provider.auth.key_prefix;
  }
  auth["signup"] = provider.auth.signup;
  auth["card"] = provider.auth.card;
  auth["phone"] = provider.auth.phone;
  auth["anonymous"] = provider.auth.anonymous;
  node["auth"] = std::move(auth);

  if (!provider.headers.empty()) {
    nlohmann::json headers = nlohmann::json::object();
    for (const auto& [name, value] : provider.headers) {
      headers[name] = value;
    }
    node["headers"] = std::move(headers);
  }

  node["url_params"] = provider.url_params;
  node["limits"] = limits_to_json(provider.limits);
  if (provider.pricing.has_pricing || !provider.pricing.free.empty() ||
      provider.pricing.free_tier || provider.pricing.credit_trial ||
      provider.pricing.expires || !provider.pricing.raw.empty()) {
    node["pricing"] = pricing_to_json(provider.pricing);
  }
  if (!provider.free.empty()) {
    node["free"] = provider.free;
  }

  nlohmann::json models = nlohmann::json::array();
  for (const auto& model : provider.models) {
    nlohmann::json item = nlohmann::json::object();
    item["id"] = model.id;
    item["ctx"] = model.ctx;
    item["tools"] = model.tools;
    item["vision"] = model.vision;
    if (!model.tier.empty()) {
      item["tier"] = model.tier;
    }
    if (model.pricing.has_pricing || !model.pricing.free.empty() ||
        model.pricing.free_tier || model.pricing.credit_trial ||
        model.pricing.expires || !model.pricing.raw.empty()) {
      item["pricing"] = pricing_to_json(model.pricing);
    }
    if (!model.free.empty()) {
      item["free"] = model.free;
    }
    models.push_back(std::move(item));
  }
  node["models"] = std::move(models);

  nlohmann::json trust = nlohmann::json::object();
  trust["source"] = provider.trust.source;
  trust["verified"] = provider.trust.verified;
  trust["flags"] = provider.trust.flags;
  node["trust"] = std::move(trust);

  if (!provider.display_notes.empty()) {
    node["display_notes"] = provider.display_notes;
  }
  if (!provider.enabled) {
    node["enabled"] = provider.enabled;
  }
  if (provider.priority != 0) {
    node["priority"] = provider.priority;
  }
  if (!provider.api_key_spec.empty()) {
    node["api_key_spec"] = provider.api_key_spec;
  }
  return node;
}

nlohmann::json catalog_to_json(const CatalogDocument& catalog) {
  nlohmann::json node = nlohmann::json::object();
  node["schema_version"] = catalog.schema_version;
  nlohmann::json providers = nlohmann::json::array();
  for (const auto& provider : catalog.providers) {
    providers.push_back(provider_to_json(provider));
  }
  node["providers"] = std::move(providers);
  return node;
}

// ---------------------------------------------------------------------------
// "Fully free" classification
// ---------------------------------------------------------------------------

bool is_free_classification(std::string_view value) {
  return value == "full" || value == "trial" || value == "limited" ||
         value == "unknown";
}

namespace {

std::string lowercase(std::string_view text) {
  std::string lower(text);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return lower;
}

bool mentions_any(const std::string& haystack,
                  std::initializer_list<const char*> needles) {
  for (const char* needle : needles) {
    if (haystack.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::string classify_free(const CatalogProvider& provider,
                          const CatalogModel* model) {
  const CatalogPricing& pricing =
      model != nullptr ? model->pricing : provider.pricing;
  std::string explicit_value =
      model != nullptr ? model->free : provider.free;
  if (!is_free_classification(explicit_value)) {
    explicit_value = pricing.free;
  }
  if (is_free_classification(explicit_value)) {
    return explicit_value;
  }

  if (pricing.credit_trial || pricing.expires) {
    return "trial";
  }
  // A card or phone requirement means the free tier is gated, even when a
  // paid tier also exists.
  if (provider.auth.card || provider.auth.phone) {
    return "limited";
  }

  const bool has_model = model != nullptr || !provider.models.empty();
  const bool paid = pricing.has_pricing &&
                    (pricing.input_per_mtok > 0.0 ||
                     pricing.output_per_mtok > 0.0);
  const bool no_paid_needed = !paid || pricing.free_tier;
  if (no_paid_needed && has_model) {
    return "full";
  }

  // Last resort: a keyword hint from the raw text when the adapter only
  // supplied prose.
  if (!pricing.has_pricing && !pricing.free_tier) {
    const std::string text =
        lowercase(pricing.raw + " " + provider.limits.raw);
    if (mentions_any(text, {"trial", "credit", "expire", "one-time"})) {
      return "trial";
    }
    if (mentions_any(text, {"card", "phone"})) {
      return "limited";
    }
  }
  return "unknown";
}

}  // namespace kantoku::catalog
