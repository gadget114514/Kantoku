#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/compaction/pipeline.h"
#include "core/compaction/strategy.h"
#include "core/eval/evaluator.h"
#include "core/router/router.h"
#include "core/router/task_kind.h"
#include "core/session/session.h"
#include "replay.h"
#include "test_support.h"

namespace {

using kantoku::compaction::CompactionPipeline;
using kantoku::compaction::CompactionRequest;
using kantoku::compaction::CompactionOutcome;
using kantoku::compaction::CompactionMessage;
using kantoku::compaction::KeywordRetrieval;
using kantoku::compaction::MechanicalCompactor;
using kantoku::compaction::MechanicalStrategyConfig;
using kantoku::compaction::PipelineConfig;
using kantoku::compaction::PipelineRuntime;
using kantoku::compaction::StructuredSummaryCompactor;
using kantoku::compaction::StructuredSummaryConfig;
using kantoku::compaction::StrategyOptions;
using kantoku::compaction::TaskUnitRagCompactor;
using kantoku::compaction::TaskUnitRagConfig;
using kantoku::compaction::make_strategy;
using kantoku::compaction::parse_pipeline_config;
using kantoku::compaction::pipeline_config_to_json;
using kantoku::eval::EvaluationInput;
using kantoku::eval::EvaluatorConfig;
using kantoku::eval::LayeredEvaluator;
using kantoku::eval::LlmEvaluator;
using kantoku::eval::MechanicalSuccessEvaluator;
using kantoku::eval::make_evaluator;
using kantoku::llm::Usage;
using kantoku::router::RouteRequest;
using kantoku::router::TaskKind;

std::filesystem::path unique_dir(const std::string& name) {
  const auto dir =
      std::filesystem::path(KANTOKU_TEST_TEMP_DIR) / ("router_" + name);
  std::error_code code;
  std::filesystem::remove_all(dir, code);
  std::filesystem::create_directories(dir, code);
  return dir;
}

class CountingSummarizer final : public kantoku::compaction::ILlmSummarizer {
 public:
  int calls = 0;
  std::string reply = "LLM SUMMARY";
  Usage usage{10, 4, 0, 0};

  bool summarize(const std::string&, std::string& summary, Usage& used_usage,
                 std::string&) override {
    ++calls;
    summary = reply;
    used_usage = usage;
    return true;
  }
};

class CountingJudge final : public kantoku::eval::ILlmJudge {
 public:
  int calls = 0;
  bool result = true;

  bool judge(const EvaluationInput&, double& score, std::string& detail) override {
    ++calls;
    score = result ? 0.9 : 0.2;
    detail = "mock judge";
    return result;
  }
};

CompactionRequest large_request(std::size_t messages = 12,
                                std::size_t lines = 30) {
  CompactionRequest request;
  request.context_window = 240;
  request.trigger_ratio = 0.75;
  for (std::size_t i = 0; i < messages; ++i) {
    CompactionMessage message;
    message.entry_id = "e" + std::to_string(i + 1);
    message.role = i % 3 == 0 ? "user" : "assistant";
    std::ostringstream content;
    for (std::size_t line = 0; line < lines; ++line) {
      content << "distinct history " << i << " line " << line
              << " router pipeline detail\n";
    }
    message.content = content.str();
    request.history.push_back(std::move(message));
  }
  return request;
}

void test_task_kind_names() {
  using kantoku::router::task_kind_from_string;
  using kantoku::router::task_kind_name;

  CHECK_EQ(std::string(task_kind_name(TaskKind::Investigation)),
           std::string("investigation"));
  CHECK_EQ(std::string(task_kind_name(TaskKind::ImplementationSupervision)),
           std::string("implementation_supervision"));
  CHECK_EQ(std::string(task_kind_name(TaskKind::IncidentResponse)),
           std::string("incident_response"));

  CHECK(task_kind_from_string("investigation") == TaskKind::Investigation);
  CHECK(task_kind_from_string("実装監督") ==
        TaskKind::ImplementationSupervision);
  CHECK(task_kind_from_string("障害対応") == TaskKind::IncidentResponse);
  CHECK(task_kind_from_string("general") == TaskKind::General);
  CHECK(!task_kind_from_string("nonsense").has_value());
}

void test_router_selects_by_task_kind() {
  kantoku::router::TaskKindRouter router;

  RouteRequest request;
  request.history_size = 10;
  request.llm_available = true;

  request.task_kind = TaskKind::Investigation;
  auto decision = router.route(request);
  CHECK_EQ(decision.strategy, std::string("task_unit_rag"));
  CHECK_EQ(decision.evaluator, std::string("mechanical"));
  CHECK(!decision.allow_llm_evaluation);

  request.task_kind = TaskKind::ImplementationSupervision;
  CHECK_EQ(router.route(request).strategy, std::string("structured_summary"));

  request.task_kind = TaskKind::IncidentResponse;
  CHECK_EQ(router.route(request).strategy, std::string("mechanical"));

  request.task_kind = TaskKind::Investigation;
  request.important_task = true;
  request.llm_evaluation_enabled = true;
  decision = router.route(request);
  CHECK_EQ(decision.evaluator, std::string("layered"));
  CHECK(decision.allow_llm_evaluation);

  // Escalation when the context is nearly full.
  request.important_task = false;
  request.llm_evaluation_enabled = false;
  request.context_window = 100;
  request.estimated_tokens = 95;
  CHECK_EQ(router.route(request).strategy, std::string("task_unit_rag"));

  // Configuration changes win without touching code.
  const auto document = nlohmann::json::parse(R"({
    "kind": "task_kind",
    "strategyByTask": {"investigation": "mechanical"},
    "defaultStrategy": "structured_summary"
  })");
  const auto config = kantoku::router::parse_router_config(document);
  auto custom = kantoku::router::make_router(config);
  RouteRequest again;
  again.history_size = 4;
  again.task_kind = TaskKind::Investigation;
  CHECK_EQ(custom->route(again).strategy, std::string("mechanical"));
}

void test_pipeline_config_switches_strategy() {
  nlohmann::json document = {
      {"router",
       {{"kind", "task_kind"},
        {"strategyByTask",
         {{"implementation_supervision", "mechanical"}}}}},
      {"compaction",
       {{"structuredSummary",
         {{"keepRecentMessages", 2},
          {"maxMessageLines", 100},
          {"maxMessageBytes", 100000},
          {"useLlm", true}}}}},
      {"evaluator", {{"kind", "mechanical"}}},
  };

  PipelineConfig config = parse_pipeline_config(document);
  const auto roundtrip = pipeline_config_to_json(config);
  const PipelineConfig reparsed = parse_pipeline_config(roundtrip);
  CHECK_EQ(reparsed.router.task_kind.strategy_by_task.at(
               "implementation_supervision"),
           std::string("mechanical"));

  auto summarizer = std::make_shared<CountingSummarizer>();
  PipelineRuntime runtime;
  runtime.summarizer = summarizer;

  RouteRequest route;
  route.task_kind = TaskKind::ImplementationSupervision;
  route.history_size = 12;
  route.llm_available = true;

  CompactionPipeline pipeline(config, runtime);
  const auto mechanical = pipeline.run(large_request(), route);
  CHECK_EQ(mechanical.strategy, std::string("mechanical"));
  CHECK_EQ(summarizer->calls, 0);
  CHECK(mechanical.compaction.compacted);

  // Only the JSON changes - the router now picks the structured strategy.
  document["router"]["strategyByTask"]["implementation_supervision"] =
      "structured_summary";
  CompactionPipeline switched(parse_pipeline_config(document), runtime);
  const auto structured = switched.run(large_request(), route);
  CHECK_EQ(structured.strategy, std::string("structured_summary"));
  CHECK(summarizer->calls > 0);
  CHECK(structured.compaction.used_llm);
  CHECK(structured.evaluation.verdict != std::string("fail"));
}

void test_mechanical_strategy_skips_llm() {
  MechanicalStrategyConfig config;
  config.keep_recent_messages = 2;
  config.max_message_lines = 2;
  config.max_message_bytes = 80;
  MechanicalCompactor compactor(config);

  const CompactionOutcome outcome = compactor.compact(large_request());
  CHECK(outcome.compacted);
  CHECK(!outcome.used_llm);
  CHECK(outcome.tokens_before > outcome.tokens_after);
  CHECK(!outcome.summary.empty());
  CHECK_EQ(outcome.first_kept_entry_id,
           std::string("e11"));
}

void test_structured_summary_sections() {
  StructuredSummaryConfig config;
  config.keep_recent_messages = 2;
  config.max_message_lines = 100;
  config.max_message_bytes = 100000;
  config.max_transcript_bytes = 100000;
  config.use_llm = true;

  auto summarizer = std::make_shared<CountingSummarizer>();
  summarizer->reply =
      "assistant: decided to keep the router config\n"
      "ERROR failed to parse config.json\n"
      "src/core/router/router.cpp changed\n"
      "task_kantoku-103-3 needs review";
  StructuredSummaryCompactor compactor(config, summarizer);

  const CompactionOutcome outcome = compactor.compact(large_request());
  CHECK(outcome.compacted);
  CHECK(outcome.used_llm);
  CHECK_EQ(summarizer->calls, 1);
  CHECK(outcome.summary.find("OBJECTIVE") != std::string::npos);
  CHECK(outcome.summary.find("DECISIONS") != std::string::npos);
  CHECK(outcome.summary.find("OPEN ISSUES") != std::string::npos);
  CHECK(outcome.summary.find("FILES") != std::string::npos);
  CHECK(outcome.summary.find("TASK IDS") != std::string::npos);
}

void test_task_unit_rag_fallback() {
  TaskUnitRagConfig config;
  config.keep_recent_messages = 2;
  config.max_units = 4;
  config.retrieval_limit = 2;
  config.max_message_lines = 20;
  config.max_message_bytes = 500;
  config.max_summary_lines = 200;
  config.summarize_min_tokens = 10;
  config.use_llm = true;

  auto summarizer = std::make_shared<CountingSummarizer>();
  summarizer->reply = "unit summary";
  TaskUnitRagCompactor compactor(config, summarizer,
                                std::make_shared<KeywordRetrieval>());

  CompactionRequest request;
  request.context_window = 120;
  request.trigger_ratio = 0.75;
  for (int i = 0; i < 10; ++i) {
    CompactionMessage message;
    message.entry_id = "e" + std::to_string(i + 1);
    message.role = i % 2 == 0 ? "user" : "assistant";
    message.content = "router pipeline detail number " + std::to_string(i) +
                      "\nmore router context for retrieval\n";
    request.history.push_back(std::move(message));
  }
  request.history.back().content = "router pipeline";

  const CompactionOutcome outcome = compactor.compact(request);
  CHECK(outcome.compacted);
  CHECK(outcome.summary.find("TASK UNIT") != std::string::npos);
  CHECK(outcome.summary.find("RECALLED CONTEXT (RAG)") != std::string::npos);
  CHECK(compactor.summarizer_calls() > 0);
}

void test_evaluator_mechanical_default() {
  MechanicalSuccessEvaluator evaluator;
  EvaluationInput input;
  input.text = "DECISION keep the summary";
  input.required_facts = {"DECISION"};

  auto result = evaluator.evaluate(input);
  CHECK(result.success);
  CHECK_EQ(result.verdict, std::string("pass"));

  input.exit_code = 3;
  result = evaluator.evaluate(input);
  CHECK(!result.success);
  CHECK_EQ(result.verdict, std::string("fail"));

  input.exit_code = 0;
  input.required_facts = {"missing fact"};
  result = evaluator.evaluate(input);
  CHECK(!result.success);
  CHECK(!result.failed_checks.empty());

  input.text.clear();
  result = evaluator.evaluate(input);
  CHECK(!result.success);
}

void test_llm_evaluator_important_only() {
  auto judge = std::make_shared<CountingJudge>();
  LlmEvaluator evaluator(judge, true);
  EvaluationInput input;
  input.text = "summary";

  auto result = evaluator.evaluate(input);
  CHECK_EQ(result.verdict, std::string("skip"));
  CHECK_EQ(judge->calls, 0);

  input.important_task = true;
  result = evaluator.evaluate(input);
  CHECK(result.success);
  CHECK(result.used_llm);
  CHECK_EQ(judge->calls, 1);
}

void test_evaluator_layers_capped_at_three() {
  EvaluatorConfig config;
  config.kind = "layered";
  config.max_layers = 5;
  config.llm_enabled = true;
  config.layers = {"mechanical", "llm", "mechanical", "llm", "mechanical"};

  auto judge = std::make_shared<CountingJudge>();
  auto evaluator = make_evaluator(config, judge);
  auto* layered = dynamic_cast<LayeredEvaluator*>(evaluator.get());
  CHECK(layered != nullptr);
  if (layered != nullptr) {
    CHECK(layered->layer_count() <= 3);
  }

  EvaluationInput input;
  input.text = "summary";
  input.important_task = true;
  const auto result = evaluator->evaluate(input);
  CHECK(result.layers <= 3);

  config.llm_enabled = false;
  auto mechanical_only = make_evaluator(config, judge);
  auto* layered_mechanical =
      dynamic_cast<LayeredEvaluator*>(mechanical_only.get());
  CHECK(layered_mechanical != nullptr);
  if (layered_mechanical != nullptr) {
    CHECK(layered_mechanical->layer_count() <= 3);
  }

  // The evaluator itself is switchable through JSON only.
  const auto parsed = kantoku::eval::parse_evaluator_config(nlohmann::json{
      {"kind", "layered"},
      {"maxLayers", 2},
      {"llmEnabled", true},
      {"layers", {"mechanical", "llm"}},
  });
  CHECK_EQ(parsed.max_layers, 2);
  auto from_json = make_evaluator(parsed, judge);
  auto* layered_json = dynamic_cast<LayeredEvaluator*>(from_json.get());
  CHECK(layered_json != nullptr);
  if (layered_json != nullptr) {
    CHECK_EQ(layered_json->layer_count(), std::size_t{2});
  }

  const auto mechanical_config =
      kantoku::eval::parse_evaluator_config(nlohmann::json{{"kind", "mechanical"}});
  auto mechanical_evaluator = make_evaluator(mechanical_config, judge);
  CHECK(dynamic_cast<MechanicalSuccessEvaluator*>(
            mechanical_evaluator.get()) != nullptr);
}

void test_replay_reports_per_strategy_metrics() {
  const auto dir = unique_dir("replay");
  kantoku::session::Session session =
      kantoku::session::Session::create_in(dir, "Replay Test",
                                          dir.string());
  std::string filler;
  for (int line = 0; line < 20; ++line) {
    filler += "router pipeline context line " + std::to_string(line) + "\n";
  }
  for (int i = 0; i < 24; ++i) {
    switch (i % 4) {
      case 0:
        session.append_message(
            "user",
            "investigate router strategy " + std::to_string(i) + "\n" + filler);
        break;
      case 1:
        session.append_message("assistant", "[tool calls: read]");
        break;
      case 2:
        session.append_message(
            "user", "[TOOL RESULT read]\nsrc/core/router/router.cpp\n" + filler);
        break;
      default:
        session.append_message("assistant",
                               "decision: keep the router config " +
                                   std::to_string(i) + "\n" + filler);
        break;
    }
  }
  CHECK(session.save());

  kantoku::replay::ReplayOptions options;
  options.session_paths = {session.path()};
  options.context_window = 120;
  options.trigger_ratio = 0.75;
  options.checkpoint_every = 4;
  options.min_history = 5;
  options.max_events_per_session = 6;
  options.lookahead_decisions = 2;

  std::string error;
  const auto report = kantoku::replay::run_replay(options, &error);
  CHECK(error.empty());
  CHECK_EQ(report.sessions_loaded, std::size_t{1});
  CHECK_EQ(report.strategies.size(), std::size_t{3});
  for (const auto& strategy : report.strategies) {
    CHECK(strategy.events > 0);
    CHECK(strategy.tokens_before > 0);
    CHECK(strategy.decision_agreement >= 0.0);
    CHECK(strategy.decision_agreement <= 1.0);
    CHECK(strategy.token_reduction >= -1.0);
    CHECK(strategy.token_reduction <= 1.0);
  }
  CHECK(report.strategies[0].strategy == "mechanical");
  CHECK(report.strategies[0].compression_cost_tokens == 0);
  CHECK(report.strategies[1].strategy == "structured_summary");
  CHECK(report.strategies[1].compression_cost_tokens > 0);

  const auto json = report.to_json();
  CHECK(json.contains("strategies"));
  CHECK_EQ(json.at("strategies").size(), std::size_t{3});
  const std::string text = report.to_text();
  CHECK(text.find("strategy") != std::string::npos);
  CHECK(text.find("structured_summary") != std::string::npos);
}

void test_pipeline_config_file_roundtrip() {
  const auto dir = unique_dir("config_file");
  const auto path = dir / "pipeline.json";
  nlohmann::json document = {
      {"router",
       {{"kind", "threshold"},
        {"threshold", {{"mechanicalBelow", 0.4}, {"structuredBelow", 0.8}}}}},
      {"compaction", {{"taskUnitRag", {{"retrievalLimit", 5}}}}},
      {"evaluator",
       {{"kind", "layered"},
        {"llmEnabled", true},
        {"layers", {"mechanical", "llm"}}}},
  };
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << document.dump(2);
  }
  std::string error;
  const auto config = kantoku::compaction::load_pipeline_config(path, &error);
  CHECK(error.empty());
  CHECK_EQ(config.router.kind, std::string("threshold"));
  CHECK_EQ(config.strategies.task_unit.retrieval_limit, std::size_t{5});
  CHECK(config.evaluator.llm_enabled);
}

}  // namespace

int run_router_tests() {
  test_task_kind_names();
  test_router_selects_by_task_kind();
  test_pipeline_config_switches_strategy();
  test_mechanical_strategy_skips_llm();
  test_structured_summary_sections();
  test_task_unit_rag_fallback();
  test_evaluator_mechanical_default();
  test_llm_evaluator_important_only();
  test_evaluator_layers_capped_at_three();
  test_replay_reports_per_strategy_metrics();
  test_pipeline_config_file_roundtrip();
  return kantoku_test::failures();
}
