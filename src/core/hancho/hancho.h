#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::hancho {

namespace fs = std::filesystem;

// How the Hancho bridge is selected (design §2.2 / §9.3).
//   Auto  - use Hancho when a data directory exists (the default)
//   On    - always use Hancho; a missing data directory is reported
//   Off   - never use Hancho (standalone mode)
enum class HanchoMode { Auto, On, Off };

std::string_view to_string(HanchoMode mode);
HanchoMode parse_hancho_mode(std::string_view text, HanchoMode fallback);

// The resolved bridge configuration.  data_dir is always a fixed, absolute
// path: the same value is used for every call and shown in the UI/brief.
struct HanchoSettings {
  HanchoMode mode = HanchoMode::Auto;
  bool enabled = false;
  bool detected = false;
  fs::path workspace;
  fs::path data_dir;
  fs::path cli_path;
  std::string data_dir_source;  // "option" / "config" / "env" / "workspace"
  std::string error;            // set when enabled but the directory is unusable
  int poll_interval_ms = 250;
  int default_wait_sec = 300;
  int max_wait_sec = 86400;
  bool mirror_tasks = true;
};

// Resolves <workspace>/.hancho (or an override) and decides whether the
// bridge is enabled.  Reads .kantoku/config.json "hancho" settings when it
// exists; explicit arguments win over config, config wins over the default.
HanchoSettings resolve_hancho_settings(
    const fs::path& workspace, const fs::path& kantoku_data_dir,
    HanchoMode mode_override = HanchoMode::Auto,
    const fs::path& data_dir_override = {});

bool is_hancho_data_dir(const fs::path& directory);

// Shared state classification for Hancho jobs and behavior trees.
bool is_terminal_state(std::string_view state);
bool is_active_state(std::string_view state);

struct HanchoTaskInfo {
  std::string id;
  std::string title;
  std::string state;
  std::string intent;
  std::string updated_at;
  int rev = 0;
};

struct HanchoJobInfo {
  std::string id;
  std::string queue;
  std::string task_id;
  std::string summary;
  std::string state;
  std::string command;
  std::string cwd;
  std::vector<std::string> depends_on;
  std::string bt_id;
  std::string bt_node;
  int bt_run = 0;
  int attempts = 0;
  int exit_code = 0;
  std::string blocked_by;
  std::string updated_at;
};

struct HanchoQueueInfo {
  std::string name;
  int concurrency = 1;
  bool paused = false;
  std::vector<std::string> job_ids;
};

struct HanchoBtInfo {
  std::string id;
  std::string summary;
  std::string state;
  std::string taskqueue;
  std::string task_id;
  int node_runs = 0;
  std::vector<std::string> running_nodes;
};

struct HanchoTriageInfo {
  std::string id;
  std::string task_id;
  std::string bt_id;
  std::string failure_class;
  std::string state;
  std::string detail;
  std::vector<std::string> recommendations;
};

struct HanchoUsageInfo {
  long long input_tokens = 0;
  long long output_tokens = 0;
  long long cache_read_tokens = 0;
  long long cache_write_tokens = 0;
  long long total_tokens = 0;
  double cost_usd = 0.0;
  int runs = 0;
  std::vector<std::string> models;
};

struct HanchoMemoryInfo {
  int records = 0;
  std::vector<std::string> recent;
};

struct HanchoProcessInfo {
  int id = 0;
  std::string name;
  std::string state;
  std::string job_key;
  std::string last_line;
};

struct HanchoSnapshot {
  fs::path root;
  bool loaded = false;
  std::string error;
  std::vector<std::string> warnings;
  std::string rev;
  std::vector<HanchoTaskInfo> tasks;
  std::vector<HanchoQueueInfo> queues;
  std::vector<HanchoJobInfo> jobs;
  std::vector<HanchoBtInfo> bts;
  std::vector<HanchoTriageInfo> triage;
  HanchoUsageInfo usage;
  HanchoMemoryInfo memory;
  std::vector<HanchoProcessInfo> processes;

  const HanchoJobInfo* find_job(std::string_view id) const;
  const HanchoBtInfo* find_bt(std::string_view id) const;
  const HanchoTriageInfo* find_triage(std::string_view id) const;
  bool has_active_work() const;
  int count_jobs(std::string_view state) const;
};

// Which parts of the data directory to read.  Waits only need queues and
// behavior trees; the brief and the Resources query read everything.
struct HanchoSnapshotOptions {
  bool tasks = true;
  bool queues = true;
  bool behavior_trees = true;
  bool triage = true;
  bool usage = true;
  bool memory = true;
  bool processes = true;
};

// Reads the Hancho data directory.  Hancho owns these files; the reader only
// ever opens them read-only and tolerates a file being rewritten mid-read.
HanchoSnapshot read_hancho_snapshot(const fs::path& root,
                                    const HanchoSnapshotOptions& options = {});

// A memory search over memory/records/*.jsonl (substring, newest first).
std::vector<std::string> search_hancho_memory(const fs::path& root,
                                             std::string_view query,
                                             int limit);

// Normalized form of a Hancho {ok:false,error,hint} response (design §3.4).
struct HanchoError {
  std::string error_class = "hancho_error";
  std::string summary;
  std::vector<std::string> next_actions;
  std::string hint;

  bool empty() const { return summary.empty() && hint.empty(); }
  nlohmann::json to_json() const;
};

HanchoError normalize_hancho_error(const nlohmann::json& response,
                                   std::string_view fallback_class = {});

std::string compact_number(long long value);
std::string format_money(double value);

// Shared small helpers (also used by the bridge).  All paths are UTF-8 aware.
std::optional<std::string> read_text_file(const fs::path& path);
std::optional<nlohmann::json> read_json_file(const fs::path& path);
std::vector<fs::path> list_files(const fs::path& directory,
                                std::string_view extension);

}  // namespace kantoku::hancho
