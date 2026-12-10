#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "core/compaction/strategy.h"
#include "core/eval/evaluator.h"
#include "core/router/router.h"

namespace kantoku::compaction {

struct StrategyConfigs {
  MechanicalStrategyConfig mechanical;
  StructuredSummaryConfig structured;
  TaskUnitRagConfig task_unit;
};

// Plain-value pipeline definition.  This is the whole "JSON pipeline" - no
// node editor: changing this document is enough to swap the compactor, the
// router or the evaluator.
struct PipelineConfig {
  router::RouterConfig router;
  StrategyConfigs strategies;
  eval::EvaluatorConfig evaluator;
};

// Non-serialisable collaborators (LLM summarizer, retrieval backend and LLM
// judge).  Leaving them empty keeps every component deterministic.
struct PipelineRuntime {
  std::shared_ptr<ILlmSummarizer> summarizer;
  std::shared_ptr<IRetrieval> retrieval;
  std::shared_ptr<eval::ILlmJudge> llm_judge;
};

struct PipelineOutcome {
  CompactionOutcome compaction;
  std::string strategy;
  std::string evaluator;
  std::string route_reason;
  bool llm_evaluation_allowed = false;
  eval::EvaluationResult evaluation;
};

class CompactionPipeline {
 public:
  explicit CompactionPipeline(PipelineConfig config,
                              PipelineRuntime runtime = {});

  PipelineOutcome run(const CompactionRequest& request,
                      const router::RouteRequest& route_request);

  std::shared_ptr<ICompactor> strategy_for(const std::string& name);

  const PipelineConfig& config() const { return config_; }
  const router::IRouter& router() const { return *router_; }

 private:
  PipelineConfig config_;
  PipelineRuntime runtime_;
  std::shared_ptr<router::IRouter> router_;
  std::shared_ptr<eval::IEvaluator> evaluator_;
  std::map<std::string, std::shared_ptr<ICompactor>> strategies_;
};

// Adapter that keeps the existing agent::ICompactor contract, so a routed
// pipeline can be dropped into AgentLoop without touching callers.
class PipelineCompactor final : public ICompactor {
 public:
  PipelineCompactor(std::shared_ptr<CompactionPipeline> pipeline,
                    router::TaskKind task_kind,
                    bool important_task = false);

  CompactionOutcome compact(const CompactionRequest& request) override;

 private:
  std::shared_ptr<CompactionPipeline> pipeline_;
  router::TaskKind task_kind_ = router::TaskKind::General;
  bool important_task_ = false;
};

PipelineConfig parse_pipeline_config(const nlohmann::json& document);
nlohmann::json pipeline_config_to_json(const PipelineConfig& config);
PipelineConfig load_pipeline_config(const std::filesystem::path& path,
                                    std::string* error = nullptr);

}  // namespace kantoku::compaction
