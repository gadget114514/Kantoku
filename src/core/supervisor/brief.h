#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kantoku::supervisor {

// Compact state digest injected at the start of every supervisor turn and on
// --resume (design §3.2).  Everything here is already projected: no raw worker
// output enters the brief.
struct BriefTask {
  std::string id;
  std::string title;
  std::string status;
  int total = 0;
  int done = 0;
  int running = 0;
  int blocked = 0;
};

struct BriefWorker {
  std::string job_id;
  std::string worker;
  std::string elapsed;
  std::string last_activity;
};

struct BriefAttention {
  std::string kind;  // ESCALATE / TRIAGE / APPROVAL
  std::string id;
  std::string task_id;
  std::string job_id;
  std::string detail;
  std::string expect;     // e.g. "[pin-dep|revert|stop]"
  std::string suggested;  // e.g. "retry_raise_timeout x2"
};

struct BriefUsage {
  long long supervisor_tokens = 0;
  double supervisor_cost = 0.0;
  double cache_hit_ratio = 0.0;
  long long worker_tokens = 0;
  double worker_cost = 0.0;
};

struct BriefSessionStats {
  int active = 0;
  int waiting = 0;
  int total = 0;
};

struct BriefSessionLine {
  std::string id;
  std::string purpose;
  std::string symbol;  // ● ! * ○ or empty
  std::string status;
  int output_version = 0;
  int children = 0;
  bool attention = false;
  bool unread = false;
};

// Hancho backend digest (design §9.3).  data_dir is the fixed, resolved path
// and is always rendered so the operator can see which instance is in use.
struct BriefHancho {
  std::string mode = "hancho";
  std::string data_dir;
  std::string rev;
  int tasks = 0;
  int jobs_total = 0;
  int running = 0;
  int waiting = 0;
  int blocked = 0;
  int failed = 0;
  int succeeded = 0;
  int bts_active = 0;
  int triage_open = 0;
  std::vector<std::string> queues;
  std::vector<std::string> bts;
  std::vector<std::string> attention;
  long long worker_tokens = 0;
  double worker_cost = 0.0;
  int memory_records = 0;
  bool active = false;
};

struct BriefInput {
  std::string timestamp;
  std::string data_dir;
  std::string isolation_level = "host-guarded";
  std::vector<BriefTask> tasks;
  std::vector<BriefWorker> running;
  std::vector<BriefAttention> attention;
  BriefUsage usage;
  BriefSessionStats sessions;
  std::vector<BriefSessionLine> session_lines;
  std::optional<BriefHancho> hancho;
  std::vector<std::string> suggestions;
};

inline constexpr int kBriefMinTokens = 300;
inline constexpr int kBriefMaxTokens = 600;

// Signals used to propose splitting work into another session (design §5.4).
struct SessionSuggestionSignals {
  int recent_compactions = 0;
  int unrelated_task_groups = 0;
  long long investigation_tokens = 0;
  int open_tasks = 0;
  int active_sessions = 0;
  int attention_items = 0;
};

struct SessionSuggestionThresholds {
  int compactions = 2;
  int task_groups = 2;
  long long investigation_tokens = 30000;
  int open_tasks = 6;
};

// Returns human-readable suggestions, e.g. "compaction is repeating ...".
std::vector<std::string> detect_session_suggestions(
    const SessionSuggestionSignals& signals,
    const SessionSuggestionThresholds& thresholds = {});

int estimate_brief_tokens(std::string_view text);

// Renders a brief capped at max_tokens.  Low-priority sections are dropped
// before the cap is exceeded.
std::string render_supervisor_brief(const BriefInput& input,
                                    int max_tokens = kBriefMaxTokens);

}  // namespace kantoku::supervisor
