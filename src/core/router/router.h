#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "core/router/task_kind.h"

namespace kantoku::router {

// Everything the router needs in order to pick a compression strategy and an
// evaluation policy for one compaction decision.
struct RouteRequest {
  TaskKind task_kind = TaskKind::General;
  std::int64_t estimated_tokens = 0;
  std::int64_t context_window = 128000;
  double trigger_ratio = 0.75;
  std::size_t history_size = 0;
  bool important_task = false;
  bool llm_available = false;
  bool llm_evaluation_enabled = false;

  double context_ratio() const;
};

struct RouteDecision {
  std::string strategy = "structured_summary";
  std::string evaluator = "mechanical";
  bool allow_llm_summary = true;
  bool allow_llm_evaluation = false;
  std::string reason;
};

class IRouter {
 public:
  virtual ~IRouter() = default;
  virtual std::string_view name() const = 0;
  virtual RouteDecision route(const RouteRequest& request) const = 0;
};

// Routes purely on the task class (with an optional escalation when the
// context is almost full).  This is the default router.
struct TaskKindRouterConfig {
  // Keys are canonical task kind names ("investigation", ...).
  std::map<std::string, std::string> strategy_by_task;
  std::string default_strategy = "structured_summary";
  std::string mechanical_strategy = "mechanical";
  std::string deep_strategy = "task_unit_rag";
  std::string default_evaluator = "mechanical";
  std::string important_evaluator = "layered";
  bool allow_llm_evaluation_for_important = true;
  double escalate_ratio = 0.9;
};

class TaskKindRouter final : public IRouter {
 public:
  explicit TaskKindRouter(TaskKindRouterConfig config = {});
  std::string_view name() const override { return "task_kind"; }
  RouteDecision route(const RouteRequest& request) const override;
  const TaskKindRouterConfig& config() const { return config_; }

 private:
  TaskKindRouterConfig config_;
};

// Routes on how full the context already is.  Useful when the task class is
// unknown but the cost/loss trade-off should ramp with pressure.
struct ThresholdRouterConfig {
  double mechanical_below = 0.5;
  double structured_below = 0.85;
  std::string mechanical_strategy = "mechanical";
  std::string structured_strategy = "structured_summary";
  std::string deep_strategy = "task_unit_rag";
  std::string evaluator = "mechanical";
  std::string important_evaluator = "layered";
};

class ThresholdRouter final : public IRouter {
 public:
  explicit ThresholdRouter(ThresholdRouterConfig config = {});
  std::string_view name() const override { return "threshold"; }
  RouteDecision route(const RouteRequest& request) const override;
  const ThresholdRouterConfig& config() const { return config_; }

 private:
  ThresholdRouterConfig config_;
};

struct RouterConfig {
  std::string kind = "task_kind";
  TaskKindRouterConfig task_kind;
  ThresholdRouterConfig threshold;
};

RouterConfig parse_router_config(const nlohmann::json& node);
nlohmann::json router_config_to_json(const RouterConfig& config);
std::shared_ptr<IRouter> make_router(const RouterConfig& config);

}  // namespace kantoku::router
