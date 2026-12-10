#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::eval {

// Input for one evaluation.  The mechanical layer checks success conditions
// that are visible in the data; the optional LLM layer judges the same input.
struct EvaluationInput {
  std::string task_id;
  std::string text;       // summary / final answer being evaluated
  std::string reference;  // expected decision or reference answer
  int exit_code = 0;
  bool important_task = false;
  std::vector<std::string> required_facts;
  std::int64_t original_tokens = 0;
  std::int64_t compacted_tokens = 0;
  bool compaction_used_llm = false;
  nlohmann::json metadata = nlohmann::json::object();
};

struct EvaluationResult {
  bool success = false;
  double score = 0.0;
  std::string verdict = "fail";  // "pass" | "fail" | "skip"
  std::string detail;
  std::vector<std::string> failed_checks;
  bool used_llm = false;
  int layers = 0;
};

class IEvaluator {
 public:
  virtual ~IEvaluator() = default;
  virtual std::string_view name() const = 0;
  virtual EvaluationResult evaluate(const EvaluationInput& input) = 0;
};

// Default evaluator: deterministic success validation (exit code, non-empty
// output, required facts and optional token-reduction target).
class MechanicalSuccessEvaluator final : public IEvaluator {
 public:
  struct Config {
    bool require_nonempty = true;
    bool require_exit_code_zero = true;
    bool require_token_reduction = false;
    double min_token_reduction = 0.0;
    bool check_required_facts = true;
  };

  MechanicalSuccessEvaluator() = default;
  explicit MechanicalSuccessEvaluator(Config config);
  std::string_view name() const override { return "mechanical"; }
  EvaluationResult evaluate(const EvaluationInput& input) override;

  const Config& config() const { return config_; }

 private:
  Config config_;
};

// Injectable LLM judge so the evaluator layer can be tested (and replaced)
// without a network provider.
class ILlmJudge {
 public:
  virtual ~ILlmJudge() = default;
  virtual bool judge(const EvaluationInput& input, double& score,
                     std::string& detail) = 0;
};

class LlmEvaluator final : public IEvaluator {
 public:
  LlmEvaluator(std::shared_ptr<ILlmJudge> judge, bool important_only = true);
  std::string_view name() const override { return "llm"; }
  EvaluationResult evaluate(const EvaluationInput& input) override;

 private:
  std::shared_ptr<ILlmJudge> judge_;
  bool important_only_ = true;
};

// Chains evaluators (mechanical first).  The number of layers is capped at 3
// by construction: "監督・ワーカー・評価" stays at 2-3 layers.
class LayeredEvaluator final : public IEvaluator {
 public:
  explicit LayeredEvaluator(std::vector<std::shared_ptr<IEvaluator>> layers);
  std::string_view name() const override { return "layered"; }
  EvaluationResult evaluate(const EvaluationInput& input) override;
  std::size_t layer_count() const { return layers_.size(); }

 private:
  std::vector<std::shared_ptr<IEvaluator>> layers_;
};

struct EvaluatorConfig {
  std::string kind = "mechanical";
  int max_layers = 3;
  bool llm_enabled = false;
  bool llm_important_only = true;
  std::vector<std::string> layers = {"mechanical", "llm"};
  // Mechanical layer options.
  bool require_nonempty = true;
  bool require_exit_code_zero = true;
  bool require_token_reduction = false;
  double min_token_reduction = 0.0;
};

EvaluatorConfig parse_evaluator_config(const nlohmann::json& node);
nlohmann::json evaluator_config_to_json(const EvaluatorConfig& config);

// Builds the configured evaluator.  The LLM layer is only constructed when
// llm_enabled is true and a judge is available.
std::shared_ptr<IEvaluator> make_evaluator(const EvaluatorConfig& config,
                                          std::shared_ptr<ILlmJudge> judge = nullptr);

}  // namespace kantoku::eval
