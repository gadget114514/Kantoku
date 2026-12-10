#include "core/router/router.h"

#include <algorithm>
#include <cctype>

namespace kantoku::router {
namespace {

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

double RouteRequest::context_ratio() const {
  if (context_window <= 0) {
    return 0.0;
  }
  return static_cast<double>(estimated_tokens) /
         static_cast<double>(context_window);
}

TaskKindRouter::TaskKindRouter(TaskKindRouterConfig config)
    : config_(std::move(config)) {
  if (config_.strategy_by_task.empty()) {
    config_.strategy_by_task = {
        {"investigation", "task_unit_rag"},
        {"implementation_supervision", "structured_summary"},
        {"incident_response", "mechanical"},
    };
  }
}

RouteDecision TaskKindRouter::route(const RouteRequest& request) const {
  RouteDecision decision;
  const std::string kind(task_kind_name(request.task_kind));
  const auto it = config_.strategy_by_task.find(kind);
  decision.strategy =
      it != config_.strategy_by_task.end() ? it->second : config_.default_strategy;
  if (decision.strategy.empty()) {
    decision.strategy = config_.default_strategy;
  }
  decision.reason = "task=" + kind;

  if (request.history_size == 0) {
    decision.strategy = config_.mechanical_strategy;
    decision.reason += ",empty-history";
  } else if (request.context_ratio() >= config_.escalate_ratio &&
             !config_.deep_strategy.empty() &&
             decision.strategy != config_.deep_strategy) {
    decision.strategy = config_.deep_strategy;
    decision.reason += ",escalated";
  }

  decision.evaluator = request.important_task ? config_.important_evaluator
                                             : config_.default_evaluator;
  decision.allow_llm_summary = request.llm_available;
  decision.allow_llm_evaluation =
      request.llm_evaluation_enabled && request.important_task &&
      config_.allow_llm_evaluation_for_important;
  if (decision.allow_llm_evaluation) {
    decision.reason += ",llm-eval";
  }
  return decision;
}

ThresholdRouter::ThresholdRouter(ThresholdRouterConfig config)
    : config_(std::move(config)) {}

RouteDecision ThresholdRouter::route(const RouteRequest& request) const {
  RouteDecision decision;
  const double ratio = request.context_ratio();
  if (ratio < config_.mechanical_below) {
    decision.strategy = config_.mechanical_strategy;
  } else if (ratio < config_.structured_below) {
    decision.strategy = config_.structured_strategy;
  } else {
    decision.strategy = config_.deep_strategy;
  }
  decision.reason = "context-ratio=" + std::to_string(ratio);
  decision.evaluator =
      request.important_task ? config_.important_evaluator : config_.evaluator;
  decision.allow_llm_summary = request.llm_available;
  decision.allow_llm_evaluation =
      request.llm_evaluation_enabled && request.important_task;
  return decision;
}

RouterConfig parse_router_config(const nlohmann::json& node) {
  RouterConfig config;
  if (!node.is_object()) {
    return config;
  }
  config.kind = json_string(node, {"kind", "type", "router"}, config.kind);
  std::transform(config.kind.begin(), config.kind.end(), config.kind.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });

  const nlohmann::json* task_node = &node;
  if (node.contains("taskKind") && node.at("taskKind").is_object()) {
    task_node = &node.at("taskKind");
  } else if (node.contains("task_kind") && node.at("task_kind").is_object()) {
    task_node = &node.at("task_kind");
  }

  auto& task = config.task_kind;
  task.default_strategy = json_string(
      *task_node, {"defaultStrategy", "default_strategy"},
      task.default_strategy);
  task.mechanical_strategy = json_string(
      *task_node, {"mechanicalStrategy", "mechanical_strategy"},
      task.mechanical_strategy);
  task.deep_strategy = json_string(
      *task_node, {"deepStrategy", "deep_strategy"}, task.deep_strategy);
  task.escalate_ratio = json_double(
      *task_node, {"escalateRatio", "escalate_ratio"}, task.escalate_ratio);
  task.allow_llm_evaluation_for_important = json_bool(
      *task_node,
      {"allowLlmEvaluationForImportant", "allow_llm_evaluation_for_important"},
      task.allow_llm_evaluation_for_important);

  const nlohmann::json* by_task = nullptr;
  for (const char* key : {"strategyByTask", "strategy_by_task", "taskKinds",
                          "task_kinds"}) {
    const auto it = task_node->find(key);
    if (it != task_node->end() && it->is_object()) {
      by_task = &*it;
      break;
    }
  }
  if (by_task != nullptr) {
    task.strategy_by_task.clear();
    for (auto it = by_task->begin(); it != by_task->end(); ++it) {
      if (!it.value().is_string()) {
        continue;
      }
      const auto kind = task_kind_from_string(it.key());
      const std::string key =
          kind.has_value() ? std::string(task_kind_name(*kind)) : it.key();
      task.strategy_by_task[key] = it.value().get<std::string>();
    }
  }

  if (task_node->contains("evaluator")) {
    const auto& evaluator = task_node->at("evaluator");
    if (evaluator.is_object()) {
      task.default_evaluator = json_string(
          evaluator, {"default", "mechanical"}, task.default_evaluator);
      task.important_evaluator = json_string(
          evaluator, {"important", "llm", "layered"},
          task.important_evaluator);
    } else if (evaluator.is_string()) {
      task.default_evaluator = evaluator.get<std::string>();
    }
  }

  if (node.contains("threshold") && node.at("threshold").is_object()) {
    const auto& threshold = node.at("threshold");
    auto& value = config.threshold;
    value.mechanical_below = json_double(
        threshold, {"mechanicalBelow", "mechanical_below"},
        value.mechanical_below);
    value.structured_below = json_double(
        threshold, {"structuredBelow", "structured_below"},
        value.structured_below);
    value.mechanical_strategy = json_string(
        threshold, {"mechanicalStrategy", "mechanical_strategy"},
        value.mechanical_strategy);
    value.structured_strategy = json_string(
        threshold, {"structuredStrategy", "structured_strategy"},
        value.structured_strategy);
    value.deep_strategy = json_string(
        threshold, {"deepStrategy", "deep_strategy"}, value.deep_strategy);
  }
  return config;
}

nlohmann::json router_config_to_json(const RouterConfig& config) {
  nlohmann::json task = {
      {"strategyByTask", config.task_kind.strategy_by_task},
      {"defaultStrategy", config.task_kind.default_strategy},
      {"mechanicalStrategy", config.task_kind.mechanical_strategy},
      {"deepStrategy", config.task_kind.deep_strategy},
      {"escalateRatio", config.task_kind.escalate_ratio},
      {"evaluator",
       {{"default", config.task_kind.default_evaluator},
        {"important", config.task_kind.important_evaluator}}},
      {"allowLlmEvaluationForImportant",
       config.task_kind.allow_llm_evaluation_for_important},
  };
  nlohmann::json threshold = {
      {"mechanicalBelow", config.threshold.mechanical_below},
      {"structuredBelow", config.threshold.structured_below},
      {"mechanicalStrategy", config.threshold.mechanical_strategy},
      {"structuredStrategy", config.threshold.structured_strategy},
      {"deepStrategy", config.threshold.deep_strategy},
  };
  return {
      {"kind", config.kind},
      {"taskKind", std::move(task)},
      {"threshold", std::move(threshold)},
  };
}

std::shared_ptr<IRouter> make_router(const RouterConfig& config) {
  if (config.kind == "threshold") {
    return std::make_shared<ThresholdRouter>(config.threshold);
  }
  return std::make_shared<TaskKindRouter>(config.task_kind);
}

}  // namespace kantoku::router
