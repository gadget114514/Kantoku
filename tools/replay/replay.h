#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/compaction/pipeline.h"

namespace kantoku::replay {

struct ReplayOptions {
  // Explicit session files.  When empty, <data_dir>/sessions is scanned.
  std::vector<std::filesystem::path> session_paths;
  std::filesystem::path data_dir;
  std::filesystem::path config_path;
  router::TaskKind task_kind = router::TaskKind::General;
  bool use_task_router = false;
  bool important_task = false;
  // Empty means all three strategies.
  std::vector<std::string> strategies;
  std::int64_t context_window = 128000;
  double trigger_ratio = 0.75;
  std::size_t checkpoint_every = 8;
  std::size_t lookahead_decisions = 3;
  std::size_t max_events_per_session = 20;
  std::size_t min_history = 6;
  bool json = false;
};

struct StrategyReport {
  std::string strategy;
  std::size_t events = 0;
  std::size_t decision_signatures = 0;
  std::size_t decision_matches = 0;
  double decision_agreement = 0.0;
  std::size_t reinvestigations = 0;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
  double token_reduction = 0.0;
  std::int64_t compression_cost_tokens = 0;
  std::size_t llm_calls = 0;
  std::size_t evaluation_pass = 0;
  std::size_t evaluation_fail = 0;

  void finalize();
  nlohmann::json to_json() const;
};

struct ReplayReport {
  std::size_t sessions_loaded = 0;
  std::size_t sessions_skipped = 0;
  std::size_t messages_replayed = 0;
  std::string task_kind;
  std::string task_route;
  std::vector<StrategyReport> strategies;

  nlohmann::json to_json() const;
  std::string to_text() const;
};

ReplayReport run_replay(const ReplayOptions& options, std::string* error = nullptr);

}  // namespace kantoku::replay
