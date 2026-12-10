#include "core/eval/evaluator.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace kantoku::eval {
namespace {

constexpr std::size_t kMaxEvaluationLayers = 3;

std::string lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  const std::string hay = lower_ascii(std::string(haystack));
  const std::string pin = lower_ascii(std::string(needle));
  return hay.find(pin) != std::string::npos;
}

double token_reduction(const EvaluationInput& input) {
  if (input.original_tokens <= 0) {
    return 0.0;
  }
  const double reduced =
      static_cast<double>(input.original_tokens - input.compacted_tokens);
  return reduced / static_cast<double>(input.original_tokens);
}

std::string json_string(const nlohmann::json& node,
                        std::initializer_list<const char*> keys,
                        std::string fallback = {}) {
  if (!node.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = node.find(key);
    if (it == node.end() || it->is_null()) {
      continue;
    }
    if (it->is_string()) {
      return it->get<std::string>();
    }
  }
  return fallback;
}

double json_double(const nlohmann::json& node,
                   std::initializer_list<const char*> keys, double fallback) {
  if (!node.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = node.find(key);
    if (it == node.end() || it->is_null()) {
      continue;
    }
    if (it->is_number()) {
      return it->get<double>();
    }
  }
  return fallback;
}

bool json_bool(const nlohmann::json& node,
               std::initializer_list<const char*> keys, bool fallback) {
  if (!node.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = node.find(key);
    if (it == node.end() || it->is_null()) {
      continue;
    }
    if (it->is_boolean()) {
      return it->get<bool>();
    }
  }
  return fallback;
}

}  // namespace

MechanicalSuccessEvaluator::MechanicalSuccessEvaluator(Config config)
    : config_(config) {}

EvaluationResult MechanicalSuccessEvaluator::evaluate(
    const EvaluationInput& input) {
  EvaluationResult result;
  result.verdict = "pass";
  double checks = 0.0;

  const auto check = [&](bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
      result.failed_checks.push_back(label);
    }
  };

  if (config_.require_nonempty) {
    check(!input.text.empty(), "text is empty");
  }
  if (config_.require_exit_code_zero) {
    check(input.exit_code == 0,
          "exit code " + std::to_string(input.exit_code));
  }
  if (config_.check_required_facts) {
    for (const auto& fact : input.required_facts) {
      check(contains_ci(input.text, fact), "missing fact: " + fact);
    }
  }
  if (config_.require_token_reduction) {
    const double reduction = token_reduction(input);
    check(reduction + 1e-9 >= config_.min_token_reduction,
          "token reduction below target");
  }

  result.success = result.failed_checks.empty();
  result.verdict = result.success ? "pass" : "fail";
  result.score =
      checks > 0.0
          ? (checks - static_cast<double>(result.failed_checks.size())) / checks
          : (result.success ? 1.0 : 0.0);
  result.layers = 1;
  if (result.success) {
    result.detail = "mechanical checks passed";
  } else {
    result.detail = "mechanical checks failed: " +
                    std::to_string(result.failed_checks.size()) + " of " +
                    std::to_string(static_cast<int>(checks));
  }
  return result;
}

LlmEvaluator::LlmEvaluator(std::shared_ptr<ILlmJudge> judge,
                           bool important_only)
    : judge_(std::move(judge)), important_only_(important_only) {}

EvaluationResult LlmEvaluator::evaluate(const EvaluationInput& input) {
  EvaluationResult result;
  result.layers = 1;
  if (judge_ == nullptr) {
    result.verdict = "skip";
    result.detail = "no LLM judge configured";
    return result;
  }
  if (important_only_ && !input.important_task) {
    result.verdict = "skip";
    result.detail = "LLM evaluation is enabled for important tasks only";
    return result;
  }

  double score = 0.0;
  std::string detail;
  const bool ok = judge_->judge(input, score, detail);
  result.success = ok;
  result.score = std::clamp(score, 0.0, 1.0);
  result.used_llm = true;
  result.verdict = ok ? "pass" : "fail";
  result.detail = detail.empty() ? (ok ? "LLM judge passed" : "LLM judge failed")
                                 : detail;
  if (!ok) {
    result.failed_checks.push_back("llm judge");
  }
  return result;
}

LayeredEvaluator::LayeredEvaluator(
    std::vector<std::shared_ptr<IEvaluator>> layers)
    : layers_(std::move(layers)) {
  if (layers_.size() > kMaxEvaluationLayers) {
    layers_.resize(kMaxEvaluationLayers);
  }
}

EvaluationResult LayeredEvaluator::evaluate(const EvaluationInput& input) {
  EvaluationResult combined;
  combined.success = true;
  combined.verdict = "pass";
  if (layers_.empty()) {
    combined.verdict = "skip";
    combined.detail = "no evaluator layers";
    return combined;
  }

  double score_sum = 0.0;
  int scored = 0;
  for (const auto& layer : layers_) {
    if (layer == nullptr) {
      continue;
    }
    EvaluationResult layer_result = layer->evaluate(input);
    ++combined.layers;
    combined.used_llm = combined.used_llm || layer_result.used_llm;
    if (layer_result.verdict == "skip") {
      combined.detail += (combined.detail.empty() ? "" : "; ") +
                         std::string(layer->name()) + ": " + layer_result.detail;
      continue;
    }
    score_sum += layer_result.score;
    ++scored;
    if (!layer_result.success) {
      combined.success = false;
      combined.verdict = "fail";
      combined.failed_checks.insert(combined.failed_checks.end(),
                                    layer_result.failed_checks.begin(),
                                    layer_result.failed_checks.end());
      combined.detail += (combined.detail.empty() ? "" : "; ") +
                         std::string(layer->name()) + ": " + layer_result.detail;
      break;
    }
  }
  combined.score = scored > 0 ? score_sum / scored : 0.0;
  if (scored == 0) {
    combined.success = false;
    combined.verdict = "skip";
  } else if (combined.success) {
    combined.verdict = "pass";
  }
  return combined;
}

EvaluatorConfig parse_evaluator_config(const nlohmann::json& node) {
  EvaluatorConfig config;
  if (!node.is_object()) {
    return config;
  }
  config.kind = json_string(node, {"kind", "type", "evaluator"}, config.kind);
  config.max_layers =
      static_cast<int>(json_double(node, {"maxLayers", "max_layers"},
                                   config.max_layers));
  config.llm_enabled =
      json_bool(node, {"llmEnabled", "llm_enabled", "enableLlm", "enable_llm"},
                config.llm_enabled);
  config.llm_important_only = json_bool(
      node, {"llmImportantOnly", "llm_important_only"}, config.llm_important_only);
  config.require_nonempty = json_bool(
      node, {"requireNonempty", "require_nonempty"}, config.require_nonempty);
  config.require_exit_code_zero = json_bool(
      node, {"requireExitCodeZero", "require_exit_code_zero"},
      config.require_exit_code_zero);
  config.require_token_reduction = json_bool(
      node, {"requireTokenReduction", "require_token_reduction"},
      config.require_token_reduction);
  config.min_token_reduction = json_double(
      node, {"minTokenReduction", "min_token_reduction"},
      config.min_token_reduction);

  const auto layers = node.find("layers");
  if (layers != node.end() && layers->is_array()) {
    config.layers.clear();
    for (const auto& item : *layers) {
      if (item.is_string()) {
        config.layers.push_back(item.get<std::string>());
      }
    }
    if (config.layers.empty()) {
      config.layers.push_back("mechanical");
    }
  }
  if (config.max_layers <= 0) {
    config.max_layers = static_cast<int>(kMaxEvaluationLayers);
  }
  config.max_layers = std::min<int>(config.max_layers,
                                   static_cast<int>(kMaxEvaluationLayers));
  return config;
}

nlohmann::json evaluator_config_to_json(const EvaluatorConfig& config) {
  return {
      {"kind", config.kind},
      {"maxLayers", config.max_layers},
      {"llmEnabled", config.llm_enabled},
      {"llmImportantOnly", config.llm_important_only},
      {"layers", config.layers},
      {"requireNonempty", config.require_nonempty},
      {"requireExitCodeZero", config.require_exit_code_zero},
      {"requireTokenReduction", config.require_token_reduction},
      {"minTokenReduction", config.min_token_reduction},
  };
}

std::shared_ptr<IEvaluator> make_evaluator(const EvaluatorConfig& config,
                                          std::shared_ptr<ILlmJudge> judge) {
  MechanicalSuccessEvaluator::Config mechanical;
  mechanical.require_nonempty = config.require_nonempty;
  mechanical.require_exit_code_zero = config.require_exit_code_zero;
  mechanical.require_token_reduction = config.require_token_reduction;
  mechanical.min_token_reduction = config.min_token_reduction;

  const auto make_mechanical = [&]() {
    return std::make_shared<MechanicalSuccessEvaluator>(mechanical);
  };

  if (config.kind == "mechanical") {
    return make_mechanical();
  }

  std::vector<std::shared_ptr<IEvaluator>> layers;
  std::size_t limit = static_cast<std::size_t>(std::max(1, config.max_layers));
  limit = std::min<std::size_t>(limit, kMaxEvaluationLayers);
  for (const auto& name : config.layers) {
    if (layers.size() >= limit) {
      break;
    }
    if (name == "mechanical") {
      layers.push_back(make_mechanical());
    } else if (name == "llm") {
      if (!config.llm_enabled) {
        continue;
      }
      layers.push_back(
          std::make_shared<LlmEvaluator>(judge, config.llm_important_only));
    }
  }
  if (layers.empty()) {
    layers.push_back(make_mechanical());
  }
  if (config.kind == "llm") {
    // An explicit single LLM evaluator still respects the importance gate.
    return std::make_shared<LlmEvaluator>(judge, config.llm_important_only);
  }
  return std::make_shared<LayeredEvaluator>(std::move(layers));
}

}  // namespace kantoku::eval
