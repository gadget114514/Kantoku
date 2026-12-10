#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/hancho/hancho.h"
#include "core/hancho/hancho_client.h"
#include "core/supervisor/brief.h"
#include "core/supervisor/runtime.h"
#include "core/task/task.h"

namespace kantoku::hancho {

// One parsed line from a Hancho *.events.jsonl log.
struct HanchoEvent {
  std::string source;  // taskqueue / bt / process
  std::string type;
  std::string id;
  std::string task_id;
  std::string queue;
  std::string node;
  std::string state;
  std::string detail;
  bool terminal = false;
  bool succeeded = false;
  bool escalation = false;
  nlohmann::json raw = nlohmann::json::object();
};

// Tails append-only Hancho event logs.  New files are primed at their current
// size so history is not replayed; appended complete lines are returned once.
class HanchoEventWatcher {
 public:
  explicit HanchoEventWatcher(std::filesystem::path root);

  void prime();
  std::vector<HanchoEvent> poll();

 private:
  std::filesystem::path root_;
  std::map<std::string, std::uintmax_t> offsets_;
  std::set<std::string> seen_;
};

struct HanchoWaitOutcome {
  bool ok = true;
  bool timed_out = false;
  std::string state;
  std::vector<std::string> lines;
  nlohmann::json data = nlohmann::json::object();
  HanchoError error;

  std::string render() const;
};

// The Supervisor-facing Hancho adapter: a cached snapshot of the data dir, a
// compact brief section, event wake-ups and long-poll style waits.
class HanchoBridge {
 public:
  explicit HanchoBridge(HanchoSettings settings,
                        HanchoCommandRunner runner = {});

  bool enabled() const { return settings_.enabled; }
  const HanchoSettings& settings() const { return settings_; }
  std::filesystem::path data_dir() const { return settings_.data_dir; }
  int poll_interval_ms() const { return settings_.poll_interval_ms; }

  // Cached; pass refresh=true to re-read the data directory now.
  HanchoSnapshot snapshot(bool refresh = false) const;
  void invalidate() const;

  supervisor::BriefHancho brief() const;

  // Event wake-ups.
  std::vector<supervisor::SupervisorEvent> poll_events();
  std::optional<supervisor::SupervisorEvent> wait_for_event(int timeout_ms);
  bool has_pending_events();
  bool has_active_work() const;

  // taskqueue_wait / bt_wait.
  HanchoWaitOutcome wait_for_jobs(const std::vector<std::string>& ids,
                                  int timeout_ms);
  HanchoWaitOutcome wait_for_queue(const std::string& queue, int timeout_ms);
  HanchoWaitOutcome wait_for_bt(const std::vector<std::string>& ids,
                                int timeout_ms);

  // Read-only Resources query: status/task/taskqueue/bt/triage/usage/memory.
  nlohmann::json query(const std::string& action, const std::string& id,
                       const std::string& text, int limit) const;

  // Mirrors Hancho tasks/jobs as Kantoku Tasks (backend.type == "hancho").
  std::vector<task::Task> project_tasks() const;

 private:
  std::vector<supervisor::SupervisorEvent> poll_locked();

  HanchoSettings settings_;
  HanchoCommandRunner runner_;

  mutable std::mutex cache_mutex_;
  mutable HanchoSnapshot cached_;
  mutable bool cache_valid_ = false;
  mutable std::chrono::steady_clock::time_point cached_at_;

  mutable std::mutex event_mutex_;
  mutable HanchoEventWatcher watcher_;
  std::deque<supervisor::SupervisorEvent> pending_;
  std::set<std::string> seen_triage_;
  bool triage_seeded_ = false;
};

// Upserts mirrored Hancho tasks into a Kantoku TaskStore.  Returns the number
// of created/updated entries.
int merge_hancho_tasks(task::TaskStore& store,
                       const std::vector<task::Task>& tasks,
                       std::string* error = nullptr);

}  // namespace kantoku::hancho
