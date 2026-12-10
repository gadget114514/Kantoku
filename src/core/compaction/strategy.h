#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/agent/compactor.h"

namespace kantoku::compaction {

using agent::CompactionMessage;
using agent::CompactionOutcome;
using agent::CompactionRequest;
using agent::ICompactor;
using agent::ILlmSummarizer;

// The three strategies from the design document (§4.4.2):
//   A Mechanical           - deterministic digest only, no LLM call
//   B StructuredSummary    - sectioned summary (LLM when available)
//   C TaskUnitRag          - per task-unit summary + RAG fallback
enum class StrategyKind { Mechanical, StructuredSummary, TaskUnitRag };

std::string_view strategy_kind_name(StrategyKind kind);
std::optional<StrategyKind> strategy_kind_from_string(std::string_view name);

// --- RAG fallback ---------------------------------------------------------

struct RetrievalFragment {
  std::string entry_id;
  std::string role;
  std::string text;
  double score = 0.0;
};

class IRetrieval {
 public:
  virtual ~IRetrieval() = default;
  virtual std::string_view name() const = 0;
  virtual std::vector<RetrievalFragment> retrieve(
      std::string_view query, const std::vector<CompactionMessage>& corpus,
      std::size_t limit) = 0;
};

// Deterministic keyword/BM25-lite retrieval used as the default RAG fallback.
class KeywordRetrieval final : public IRetrieval {
 public:
  std::string_view name() const override { return "keyword"; }
  std::vector<RetrievalFragment> retrieve(
      std::string_view query, const std::vector<CompactionMessage>& corpus,
      std::size_t limit) override;
};

// --- Strategy configuration ----------------------------------------------

struct MechanicalStrategyConfig {
  std::size_t keep_recent_messages = 4;
  std::size_t max_summary_lines = 60;
  std::size_t max_message_lines = 12;
  std::size_t max_message_bytes = 1200;
  std::size_t max_transcript_bytes = 24000;
};

struct StructuredSummaryConfig {
  std::size_t keep_recent_messages = 4;
  std::size_t max_summary_lines = 80;
  std::size_t max_section_lines = 8;
  std::size_t max_message_lines = 12;
  std::size_t max_message_bytes = 1200;
  std::size_t max_transcript_bytes = 24000;
  bool use_llm = true;
};

struct TaskUnitRagConfig {
  std::size_t keep_recent_messages = 4;
  std::size_t max_units = 8;
  std::size_t retrieval_limit = 3;
  std::size_t max_fragment_bytes = 600;
  std::size_t max_summary_lines = 80;
  std::size_t max_message_lines = 8;
  std::size_t max_message_bytes = 800;
  std::size_t max_transcript_bytes = 24000;
  std::size_t summarize_min_tokens = 120;
  bool use_llm = true;
};

struct StrategyOptions {
  std::shared_ptr<ILlmSummarizer> summarizer;
  std::shared_ptr<IRetrieval> retrieval;
  MechanicalStrategyConfig mechanical;
  StructuredSummaryConfig structured;
  TaskUnitRagConfig task_unit;
};

// --- Strategy implementations --------------------------------------------

class MechanicalCompactor final : public ICompactor {
 public:
  explicit MechanicalCompactor(MechanicalStrategyConfig config = {});
  CompactionOutcome compact(const CompactionRequest& request) override;

 private:
  MechanicalStrategyConfig config_;
  agent::HybridCompactor hybrid_;
};

class StructuredSummaryCompactor final : public ICompactor {
 public:
  StructuredSummaryCompactor(StructuredSummaryConfig config,
                             std::shared_ptr<ILlmSummarizer> summarizer);
  CompactionOutcome compact(const CompactionRequest& request) override;

  const StructuredSummaryConfig& config() const { return config_; }

 private:
  StructuredSummaryConfig config_;
  agent::HybridCompactor hybrid_;
};

class TaskUnitRagCompactor final : public ICompactor {
 public:
  TaskUnitRagCompactor(TaskUnitRagConfig config,
                       std::shared_ptr<ILlmSummarizer> summarizer,
                       std::shared_ptr<IRetrieval> retrieval);
  CompactionOutcome compact(const CompactionRequest& request) override;

  int summarizer_calls() const { return summarizer_calls_; }

 private:
  TaskUnitRagConfig config_;
  std::shared_ptr<ILlmSummarizer> summarizer_;
  std::shared_ptr<IRetrieval> retrieval_;
  int summarizer_calls_ = 0;
};

std::shared_ptr<ICompactor> make_strategy(StrategyKind kind,
                                         StrategyOptions options);
std::shared_ptr<ICompactor> make_strategy(std::string_view name,
                                         StrategyOptions options);

}  // namespace kantoku::compaction
