#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/llm/provider.h"

namespace kantoku::agent {

struct CompactionMessage {
  std::string entry_id;
  std::string role;
  std::string content;
};

struct CompactionRequest {
  std::vector<CompactionMessage> history;
  std::int64_t fixed_tokens = 0;
  std::int64_t estimated_tokens = 0;
  std::int64_t context_window = 128000;
  double trigger_ratio = 0.75;
  // Per-run override from the effective harness; 0 keeps the compactor's own
  // configured value.
  std::size_t keep_recent_messages = 0;
};

struct CompactionOutcome {
  bool compacted = false;
  bool used_llm = false;
  std::string summary;
  std::string first_kept_entry_id;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
  llm::Usage usage;
  std::string error;
};

class ILlmSummarizer {
 public:
  virtual ~ILlmSummarizer() = default;
  virtual bool summarize(const std::string& transcript, std::string& summary,
                         llm::Usage& usage, std::string& error) = 0;
};

class ICompactor {
 public:
  virtual ~ICompactor() = default;
  virtual CompactionOutcome compact(const CompactionRequest& request) = 0;
};

struct HybridCompactionConfig {
  std::size_t keep_recent_messages = 4;
  std::size_t max_summary_lines = 60;
  std::size_t max_message_lines = 12;
  std::size_t max_message_bytes = 1200;
  std::size_t max_transcript_bytes = 24000;
};

class HybridCompactor final : public ICompactor {
 public:
  explicit HybridCompactor(HybridCompactionConfig config = {},
                           std::shared_ptr<ILlmSummarizer> summarizer = nullptr);

  CompactionOutcome compact(const CompactionRequest& request) override;

  const HybridCompactionConfig& config() const { return config_; }
  int summarizer_calls() const { return summarizer_calls_; }

  static std::string strip_boilerplate(std::string_view text);
  static std::string fold_duplicate_lines(std::string_view text);
  static std::string tail_truncate(std::string_view text,
                                   std::size_t max_lines,
                                   std::size_t max_bytes);
  static std::string mechanical_digest(const CompactionMessage& message,
                                       const HybridCompactionConfig& config);

 private:
  HybridCompactionConfig config_;
  std::shared_ptr<ILlmSummarizer> summarizer_;
  int summarizer_calls_ = 0;
};

class ProviderSummarizer final : public ILlmSummarizer {
 public:
  ProviderSummarizer(std::shared_ptr<llm::ILlmProvider> provider,
                     std::string model, std::string system_prompt = {});

  bool summarize(const std::string& transcript, std::string& summary,
                 llm::Usage& usage, std::string& error) override;

  int calls() const { return calls_.load(); }

 private:
  std::shared_ptr<llm::ILlmProvider> provider_;
  std::string model_;
  std::string system_prompt_;
  std::atomic<int> calls_{0};
};

}  // namespace kantoku::agent
