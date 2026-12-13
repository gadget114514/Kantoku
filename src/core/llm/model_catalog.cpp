#include "core/llm/model_catalog.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>

#include "core/llm/provider_internal.h"

namespace kantoku::llm {
namespace {

std::string ascii_lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::size_t common_prefix_length(const std::string& a, const std::string& b) {
  const std::size_t limit = std::min(a.size(), b.size());
  std::size_t index = 0;
  while (index < limit && a[index] == b[index]) {
    ++index;
  }
  return index;
}

std::vector<std::string> parse_models(const nlohmann::json& document) {
  std::vector<std::string> models;
  if (!document.is_object() || !document.contains("data") ||
      !document.at("data").is_array()) {
    return models;
  }
  for (const auto& item : document.at("data")) {
    if (!item.is_object() || !item.contains("id") ||
        !item.at("id").is_string()) {
      continue;
    }
    const std::string id = item.at("id").get<std::string>();
    if (!id.empty()) {
      models.push_back(id);
    }
  }
  return models;
}

}  // namespace

std::vector<std::string> parse_openai_models(const nlohmann::json& document) {
  return parse_models(document);
}

std::vector<std::string> parse_anthropic_models(
    const nlohmann::json& document) {
  return parse_models(document);
}

ModelListResult fetch_models(ProviderKind kind, const ProviderConfig& config,
                             platform::IHttpClient& http) {
  ModelListResult result;

  const ApiKeyResolution key = resolve_api_key(config.api_key_spec);
  if (!key.ok) {
    result.error = key.error;
    return result;
  }

  platform::HttpRequest request;
  request.method = "GET";
  request.url = detail::join_url(config.base_url, "/models");
  request.timeout_ms = config.timeout_ms;
  request.headers.emplace_back("Accept", "application/json");
  if (kind == ProviderKind::Anthropic) {
    if (!key.key.empty()) {
      request.headers.emplace_back("x-api-key", key.key);
    }
    request.headers.emplace_back("anthropic-version", config.anthropic_version);
  } else if (!key.key.empty()) {
    request.headers.emplace_back("Authorization", "Bearer " + key.key);
  }
  for (const auto& header : config.extra_headers) {
    request.headers.emplace_back(
        header.first,
        resolve_header_template(header.second, {}, "kantoku-models"));
  }

  const int attempts = std::max(1, config.retry.max_attempts);
  std::string error;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    platform::HttpResponse response = http.send(request);
    if (response.error.empty() && response.status_code >= 200 &&
        response.status_code < 300) {
      const nlohmann::json document =
          detail::parse_json_or_null(response.body);
      result.models = parse_models(document);
      result.ok = true;
      return result;
    }

    error = detail::format_http_error(request, response);
    const bool retryable =
        response.error.empty()
            ? detail::is_retryable_status(response.status_code)
            : true;
    if (!retryable || attempt + 1 >= attempts) {
      break;
    }
    detail::sleep_for_retry(config.retry,
                            detail::retry_delay_ms(config.retry, attempt));
  }

  result.error = sanitize_error(error, key.key);
  return result;
}

ModelChoice resolve_model_priority(const ModelPriority& priority) {
  if (!priority.cli_model.empty()) {
    return {priority.cli_model, "cli"};
  }
  if (!priority.session_model.empty()) {
    return {priority.session_model, "session"};
  }
  if (!priority.config_model.empty()) {
    return {priority.config_model, "config"};
  }
  if (!priority.default_model.empty()) {
    return {priority.default_model, "default"};
  }
  return {};
}

std::vector<std::string> suggest_models(const std::vector<std::string>& available,
                                        std::string_view requested,
                                        std::size_t limit) {
  if (limit == 0) {
    return {};
  }
  const std::string wanted = ascii_lower(std::string(requested));

  std::vector<std::pair<int, std::string>> ranked;
  ranked.reserve(available.size());
  for (const auto& model : available) {
    const std::string lower = ascii_lower(model);
    int score = 0;
    if (wanted.empty()) {
      score = 0;
    } else if (lower == wanted) {
      score = 0;
    } else if (lower.find(wanted) != std::string::npos ||
               wanted.find(lower) != std::string::npos) {
      score = 1;
    } else {
      const std::size_t prefix = common_prefix_length(lower, wanted);
      score = 100 - static_cast<int>(std::min<std::size_t>(prefix, 99));
    }
    ranked.emplace_back(score, model);
  }

  std::stable_sort(ranked.begin(), ranked.end(),
                   [](const auto& left, const auto& right) {
                     if (left.first != right.first) {
                       return left.first < right.first;
                     }
                     return left.second < right.second;
                   });

  std::vector<std::string> suggestions;
  suggestions.reserve(std::min(limit, ranked.size()));
  for (const auto& entry : ranked) {
    if (suggestions.size() >= limit) {
      break;
    }
    suggestions.push_back(entry.second);
  }
  return suggestions;
}

StartupModelValidation validate_startup_model(
    const ModelPriority& priority, const std::vector<std::string>& available) {
  StartupModelValidation validation;
  const ModelChoice choice = resolve_model_priority(priority);
  validation.model = choice.model;
  validation.source = choice.source;

  if (choice.model.empty()) {
    validation.error = "no model configured";
    validation.candidates = suggest_models(available, {}, 5);
    return validation;
  }

  if (available.empty()) {
    validation.error = "provider returned no available models";
    return validation;
  }

  const auto found = std::find(available.begin(), available.end(), choice.model);
  if (found != available.end()) {
    validation.ok = true;
    return validation;
  }

  validation.candidates = suggest_models(available, choice.model, 5);
  validation.error = "model '" + choice.model + "' is not available";
  if (!validation.candidates.empty()) {
    validation.error += "; candidates:";
    for (const auto& candidate : validation.candidates) {
      validation.error += " " + candidate;
    }
  }
  return validation;
}

}  // namespace kantoku::llm
