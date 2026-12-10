#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::llm {

struct ModelListResult {
  bool ok = false;
  std::vector<std::string> models;
  std::string error;
};

std::vector<std::string> parse_openai_models(const nlohmann::json& document);
std::vector<std::string> parse_anthropic_models(const nlohmann::json& document);

ModelListResult fetch_models(ProviderKind kind, const ProviderConfig& config,
                             platform::IHttpClient& http);

struct ModelPriority {
  std::string cli_model;
  std::string session_model;
  std::string config_model;
  std::string default_model;
};

struct ModelChoice {
  std::string model;
  std::string source;
};

ModelChoice resolve_model_priority(const ModelPriority& priority);

std::vector<std::string> suggest_models(const std::vector<std::string>& available,
                                        std::string_view requested,
                                        std::size_t limit = 5);

struct StartupModelValidation {
  bool ok = false;
  std::string model;
  std::string source;
  std::string error;
  std::vector<std::string> candidates;
};

StartupModelValidation validate_startup_model(
    const ModelPriority& priority, const std::vector<std::string>& available);

}  // namespace kantoku::llm
