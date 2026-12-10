#include "core/compaction/pipeline.h"

#include <fstream>
#include <sstream>

namespace kantoku::compaction {
namespace {

std::int64_t json_int(const nlohmann::json& node,
                      std::initializer_list<const char*> keys,
                      std::int64_t fallback) {
  if (!node.is_object()) {
    return fallback;
  }
  for (const char* key : keys) {
    const auto it = node.find(key);
    if (it == node.end() || it->is_null()) {
      continue;
    }
    if (it->is_number()) {
      return it->get<std::int64_t>();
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

const nlohmann::json* object_at(const nlohmann::json& node,
                                std::initializer_list<const char*> keys) {
  if (!node.is_object()) {
    return nullptr;
  }
  for (const char* key : keys) {
    const auto it = node.find(key);
    if (it != node.end() && it->is_object()) {
      return &*it;
    }
  }
  return nullptr;
}

void parse_mechanical(const nlohmann::json& node,
                      MechanicalStrategyConfig& config) {
  if (!node.is_object()) {
    return;
  }
  const auto keep = json_int(node, {"keepRecentMessages", "keep_recent_messages"},
                             static_cast<std::int64_t>(
                                 config.keep_recent_messages));
  if (keep > 0) {
    config.keep_recent_messages = static_cast<std::size_t>(keep);
  }
  const auto summary = json_int(node, {"maxSummaryLines", "max_summary_lines"},
                                static_cast<std::int64_t>(
                                    config.max_summary_lines));
  if (summary > 0) {
    config.max_summary_lines = static_cast<std::size_t>(summary);
  }
  const auto lines = json_int(node, {"maxMessageLines", "max_message_lines"},
                              static_cast<std::int64_t>(
                                  config.max_message_lines));
  if (lines > 0) {
    config.max_message_lines = static_cast<std::size_t>(lines);
  }
  const auto bytes = json_int(node, {"maxMessageBytes", "max_message_bytes"},
                              static_cast<std::int64_t>(
                                  config.max_message_bytes));
  if (bytes > 0) {
    config.max_message_bytes = static_cast<std::size_t>(bytes);
  }
  const auto transcript = json_int(
      node, {"maxTranscriptBytes", "max_transcript_bytes"},
      static_cast<std::int64_t>(config.max_transcript_bytes));
  if (transcript > 0) {
    config.max_transcript_bytes = static_cast<std::size_t>(transcript);
  }
}

void parse_structured(const nlohmann::json& node,
                      StructuredSummaryConfig& config) {
  if (!node.is_object()) {
    return;
  }
  const auto keep = json_int(node, {"keepRecentMessages", "keep_recent_messages"},
                             static_cast<std::int64_t>(
                                 config.keep_recent_messages));
  if (keep > 0) {
    config.keep_recent_messages = static_cast<std::size_t>(keep);
  }
  const auto summary = json_int(node, {"maxSummaryLines", "max_summary_lines"},
                                static_cast<std::int64_t>(
                                    config.max_summary_lines));
  if (summary > 0) {
    config.max_summary_lines = static_cast<std::size_t>(summary);
  }
  const auto section = json_int(node, {"maxSectionLines", "max_section_lines"},
                                static_cast<std::int64_t>(
                                    config.max_section_lines));
  if (section > 0) {
    config.max_section_lines = static_cast<std::size_t>(section);
  }
  config.use_llm =
      json_bool(node, {"useLlm", "use_llm", "enableLlm", "enable_llm"},
                config.use_llm);
}

void parse_task_unit(const nlohmann::json& node, TaskUnitRagConfig& config) {
  if (!node.is_object()) {
    return;
  }
  const auto keep = json_int(node, {"keepRecentMessages", "keep_recent_messages"},
                             static_cast<std::int64_t>(
                                 config.keep_recent_messages));
  if (keep > 0) {
    config.keep_recent_messages = static_cast<std::size_t>(keep);
  }
  const auto units = json_int(node, {"maxUnits", "max_units"},
                              static_cast<std::int64_t>(config.max_units));
  if (units > 0) {
    config.max_units = static_cast<std::size_t>(units);
  }
  const auto retrieval = json_int(
      node, {"retrievalLimit", "retrieval_limit"},
      static_cast<std::int64_t>(config.retrieval_limit));
  if (retrieval >= 0) {
    config.retrieval_limit = static_cast<std::size_t>(retrieval);
  }
  const auto fragment = json_int(
      node, {"maxFragmentBytes", "max_fragment_bytes"},
      static_cast<std::int64_t>(config.max_fragment_bytes));
  if (fragment > 0) {
    config.max_fragment_bytes = static_cast<std::size_t>(fragment);
  }
  const auto summary = json_int(node, {"maxSummaryLines", "max_summary_lines"},
                                static_cast<std::int64_t>(
                                    config.max_summary_lines));
  if (summary > 0) {
    config.max_summary_lines = static_cast<std::size_t>(summary);
  }
  const auto min_tokens = json_int(
      node, {"summarizeMinTokens", "summarize_min_tokens"},
      static_cast<std::int64_t>(config.summarize_min_tokens));
  if (min_tokens >= 0) {
    config.summarize_min_tokens = static_cast<std::size_t>(min_tokens);
  }
  config.use_llm =
      json_bool(node, {"useLlm", "use_llm", "enableLlm", "enable_llm"},
                config.use_llm);
}

}  // namespace

CompactionPipeline::CompactionPipeline(PipelineConfig config,
                                       PipelineRuntime runtime)
    : config_(std::move(config)),
      runtime_(std::move(runtime)),
      router_(router::make_router(config_.router)),
      evaluator_(
          eval::make_evaluator(config_.evaluator, runtime_.llm_judge)) {}

std::shared_ptr<ICompactor> CompactionPipeline::strategy_for(
    const std::string& name) {
  const auto it = strategies_.find(name);
  if (it != strategies_.end()) {
    return it->second;
  }
  StrategyOptions options;
  options.summarizer = runtime_.summarizer;
  options.retrieval = runtime_.retrieval;
  options.mechanical = config_.strategies.mechanical;
  options.structured = config_.strategies.structured;
  options.task_unit = config_.strategies.task_unit;
  auto strategy = make_strategy(name, std::move(options));
  strategies_[name] = strategy;
  return strategy;
}

PipelineOutcome CompactionPipeline::run(
    const CompactionRequest& request, const router::RouteRequest& route_request) {
  PipelineOutcome result;
  const router::RouteDecision decision = router_->route(route_request);
  result.strategy = decision.strategy;
  result.evaluator = decision.evaluator;
  result.route_reason = decision.reason;
  result.llm_evaluation_allowed = decision.allow_llm_evaluation;

  auto strategy = strategy_for(decision.strategy);
  result.compaction = strategy->compact(request);

  if (result.compaction.compacted) {
    eval::EvaluationInput input;
    input.text = result.compaction.summary;
    input.important_task = route_request.important_task;
    input.original_tokens = result.compaction.tokens_before;
    input.compacted_tokens = result.compaction.tokens_after;
    input.compaction_used_llm = result.compaction.used_llm;
    input.metadata = {
        {"strategy", result.strategy},
        {"route", result.route_reason},
    };
    result.evaluation = evaluator_->evaluate(input);
  } else {
    result.evaluation.verdict = "skip";
    result.evaluation.detail = "nothing compacted";
  }
  return result;
}

PipelineCompactor::PipelineCompactor(
    std::shared_ptr<CompactionPipeline> pipeline, router::TaskKind task_kind,
    bool important_task)
    : pipeline_(std::move(pipeline)),
      task_kind_(task_kind),
      important_task_(important_task) {}

CompactionOutcome PipelineCompactor::compact(
    const CompactionRequest& request) {
  if (pipeline_ == nullptr) {
    CompactionOutcome outcome;
    outcome.tokens_before = request.estimated_tokens;
    outcome.tokens_after = request.estimated_tokens;
    outcome.error = "no pipeline";
    return outcome;
  }
  router::RouteRequest route;
  route.task_kind = task_kind_;
  route.important_task = important_task_;
  route.estimated_tokens = request.estimated_tokens;
  route.context_window = request.context_window;
  route.trigger_ratio = request.trigger_ratio;
  route.history_size = request.history.size();
  route.llm_available = true;
  return pipeline_->run(request, route).compaction;
}

PipelineConfig parse_pipeline_config(const nlohmann::json& document) {
  PipelineConfig config;
  if (!document.is_object()) {
    return config;
  }

  if (document.contains("router")) {
    config.router = router::parse_router_config(document.at("router"));
  }
  if (document.contains("evaluator")) {
    config.evaluator = eval::parse_evaluator_config(document.at("evaluator"));
  }

  const nlohmann::json* compaction = &document;
  if (const auto* node = object_at(document, {"compaction"}); node != nullptr) {
    compaction = node;
    if (compaction->contains("evaluator")) {
      config.evaluator =
          eval::parse_evaluator_config(compaction->at("evaluator"));
    }
    if (compaction->contains("router")) {
      config.router = router::parse_router_config(compaction->at("router"));
    }
  }

  if (const auto* node = object_at(*compaction, {"mechanical", "strategyA",
                                                 "strategy_a"}); node != nullptr) {
    parse_mechanical(*node, config.strategies.mechanical);
  }
  if (const auto* node = object_at(*compaction, {"structuredSummary",
                                                 "structured_summary",
                                                 "structure", "strategyB",
                                                 "strategy_b"});
      node != nullptr) {
    parse_structured(*node, config.strategies.structured);
  }
  if (const auto* node = object_at(*compaction, {"taskUnitRag", "task_unit_rag",
                                                 "taskUnit", "strategyC",
                                                 "strategy_c"});
      node != nullptr) {
    parse_task_unit(*node, config.strategies.task_unit);
  }

  return config;
}

nlohmann::json pipeline_config_to_json(const PipelineConfig& config) {
  nlohmann::json compaction = {
      {"mechanical",
       {{"keepRecentMessages", config.strategies.mechanical.keep_recent_messages},
        {"maxSummaryLines", config.strategies.mechanical.max_summary_lines},
        {"maxMessageLines", config.strategies.mechanical.max_message_lines},
        {"maxMessageBytes", config.strategies.mechanical.max_message_bytes},
        {"maxTranscriptBytes",
         config.strategies.mechanical.max_transcript_bytes}}},
      {"structuredSummary",
       {{"keepRecentMessages", config.strategies.structured.keep_recent_messages},
        {"maxSummaryLines", config.strategies.structured.max_summary_lines},
        {"maxSectionLines", config.strategies.structured.max_section_lines},
        {"useLlm", config.strategies.structured.use_llm}}},
      {"taskUnitRag",
       {{"keepRecentMessages", config.strategies.task_unit.keep_recent_messages},
        {"maxUnits", config.strategies.task_unit.max_units},
        {"retrievalLimit", config.strategies.task_unit.retrieval_limit},
        {"maxFragmentBytes", config.strategies.task_unit.max_fragment_bytes},
        {"maxSummaryLines", config.strategies.task_unit.max_summary_lines},
        {"summarizeMinTokens", config.strategies.task_unit.summarize_min_tokens},
        {"useLlm", config.strategies.task_unit.use_llm}}},
  };
  return {
      {"router", router::router_config_to_json(config.router)},
      {"compaction", std::move(compaction)},
      {"evaluator", eval::evaluator_config_to_json(config.evaluator)},
  };
}

PipelineConfig load_pipeline_config(const std::filesystem::path& path,
                                    std::string* error) {
  PipelineConfig config;
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to open pipeline config: " + path.string();
    }
    return config;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  nlohmann::json document;
  try {
    document = nlohmann::json::parse(buffer.str());
  } catch (const std::exception& exception) {
    if (error != nullptr) {
      *error = std::string("invalid pipeline config: ") + exception.what();
    }
    return config;
  }
  return parse_pipeline_config(document);
}

}  // namespace kantoku::compaction
