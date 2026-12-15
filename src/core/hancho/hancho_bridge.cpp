#include "core/hancho/hancho_bridge.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include <utility>

#include "core/exec/text.h"
#include "platform/platform.h"

namespace kantoku::hancho {
namespace {

using Clock = std::chrono::steady_clock;

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::string json_string(const nlohmann::json& value,
                        std::initializer_list<const char*> keys) {
  if (!value.is_object()) {
    return {};
  }
  for (const char* key : keys) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_string()) {
      return it->get<std::string>();
    }
  }
  return {};
}

std::string join(const std::vector<std::string>& parts, const char* separator) {
  std::ostringstream out;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      out << separator;
    }
    out << parts[i];
  }
  return out.str();
}

std::string one_line(std::string text, std::size_t max_length = 96) {
  std::replace(text.begin(), text.end(), '\n', ' ');
  std::replace(text.begin(), text.end(), '\r', ' ');
  if (text.size() > max_length) {
    text = exec::truncate_utf8_head(text, max_length) + "...";
  }
  return text;
}

bool is_success_state(const std::string& raw) {
  const std::string state = lower(raw);
  return state == "succeeded" || state == "success" || state == "completed" ||
         state == "done" || state == "closed";
}

bool is_open_triage_state(const std::string& raw) {
  const std::string state = lower(raw);
  return state.empty() || (state != "acked" && state != "ack" &&
                           state != "resolved" && state != "done" &&
                           state != "closed" && state != "decided");
}

std::string event_key(const nlohmann::json& raw, const std::string& line,
                      const std::string& file) {
  if (raw.is_object() && raw.contains("seq") && raw.at("seq").is_number()) {
    return file + "#" + std::to_string(raw.at("seq").get<long long>()) + ":" +
           json_string(raw, {"type"}) + ":" +
           json_string(raw, {"job_id", "jobId", "btId", "bt_id", "id"});
  }
  return file + "#" +
         std::to_string(static_cast<unsigned long long>(
             std::hash<std::string>{}(line)));
}

HanchoEvent parse_event(const nlohmann::json& raw, const std::string& source) {
  HanchoEvent event;
  event.source = source;
  event.raw = raw;
  event.type = json_string(raw, {"type", "event"});
  event.id = json_string(raw, {"job_id", "jobId", "btId", "bt_id", "id"});
  event.task_id = json_string(raw, {"task_id", "taskId"});
  event.queue = json_string(raw, {"taskqueue", "queue"});
  event.node = json_string(raw, {"node", "nodeId"});
  event.state = json_string(raw, {"state", "status"});
  event.detail = json_string(
      raw, {"detail", "reason", "summary", "error", "message"});
  if (event.detail.empty()) {
    event.detail = event.type + (event.id.empty() ? "" : " " + event.id);
  }

  const std::string type = lower(event.type);
  const std::string state = lower(event.state);
  event.escalation = type.find("escalat") != std::string::npos ||
                     state == "waiting_user" || state == "waitinguser" ||
                     state == "escalated" || state == "escalate";
  const bool failure_hint =
      type.find("failed") != std::string::npos ||
      type.find("failure") != std::string::npos ||
      type.find("cancel") != std::string::npos ||
      type.find("timeout") != std::string::npos ||
      type.find("blocked") != std::string::npos ||
      type.find("killed") != std::string::npos;
  const bool success_hint =
      type.find("succeeded") != std::string::npos ||
      type.find("completed") != std::string::npos ||
      type.find("finished") != std::string::npos ||
      type.find("done") != std::string::npos;

  if (!event.escalation) {
    if (failure_hint) {
      event.terminal = true;
      event.succeeded = false;
    } else if (success_hint || is_terminal_state(state)) {
      event.terminal = true;
      event.succeeded = is_success_state(state) ||
                        (state.empty() && success_hint);
    }
  }
  if (state == "blocked") {
    event.terminal = true;
    event.succeeded = false;
  }
  return event;
}

std::optional<supervisor::SupervisorEvent> to_supervisor_event(
    const HanchoEvent& event) {
  supervisor::SupervisorEvent out;
  out.id = event.id;
  out.task_id = event.task_id;
  out.data = event.raw;

  if (event.escalation) {
    out.kind = supervisor::SupervisorEventKind::EscalationArrived;
    out.detail = "Hancho " + event.source + " escalation" +
                 (event.id.empty() ? "" : " " + event.id) + ": " +
                 one_line(event.detail);
    return out;
  }
  if (!event.terminal) {
    return std::nullopt;
  }
  out.kind = event.succeeded ? supervisor::SupervisorEventKind::JobSucceeded
                             : supervisor::SupervisorEventKind::JobFailed;
  if (event.source == "bt") {
    out.data["btId"] = event.id;
  } else {
    out.job_id = event.id;
  }
  out.detail = "Hancho " + event.source + " " + event.type;
  if (!event.state.empty()) {
    out.detail += " (" + event.state + ")";
  }
  if (!event.detail.empty() && event.detail != event.type) {
    out.detail += ": " + one_line(event.detail);
  }
  return out;
}

nlohmann::json job_to_json(const HanchoJobInfo& job) {
  return {{"id", job.id},
          {"queue", job.queue},
          {"taskId", job.task_id},
          {"summary", job.summary},
          {"state", job.state},
          {"dependsOn", job.depends_on},
          {"btId", job.bt_id},
          {"btNode", job.bt_node},
          {"btRun", job.bt_run},
          {"attempts", job.attempts},
          {"exitCode", job.exit_code},
          {"blockedBy", job.blocked_by},
          {"updatedAt", job.updated_at}};
}

nlohmann::json bt_to_json(const HanchoBtInfo& bt) {
  return {{"id", bt.id},
          {"summary", bt.summary},
          {"state", bt.state},
          {"taskqueue", bt.taskqueue},
          {"taskId", bt.task_id},
          {"nodeRuns", bt.node_runs},
          {"runningNodes", bt.running_nodes}};
}

nlohmann::json task_to_json(const HanchoTaskInfo& item) {
  return {{"id", item.id},
          {"title", item.title},
          {"state", item.state},
          {"intent", item.intent},
          {"rev", item.rev},
          {"updatedAt", item.updated_at}};
}

nlohmann::json triage_to_json(const HanchoTriageInfo& card) {
  return {{"id", card.id},
          {"taskId", card.task_id},
          {"btId", card.bt_id},
          {"class", card.failure_class},
          {"state", card.state},
          {"detail", card.detail},
          {"recommendations", card.recommendations}};
}

nlohmann::json usage_to_json(const HanchoUsageInfo& usage) {
  return {{"inputTokens", usage.input_tokens},
          {"outputTokens", usage.output_tokens},
          {"cacheReadTokens", usage.cache_read_tokens},
          {"cacheWriteTokens", usage.cache_write_tokens},
          {"totalTokens", usage.total_tokens},
          {"costUsd", usage.cost_usd},
          {"runs", usage.runs},
          {"models", usage.models}};
}

nlohmann::json memory_to_json(const HanchoMemoryInfo& memory) {
  return {{"records", memory.records}, {"recent", memory.recent}};
}

HanchoSnapshot read_wait_snapshot(const fs::path& root) {
  HanchoSnapshotOptions options;
  options.tasks = false;
  options.triage = false;
  options.usage = false;
  options.memory = false;
  options.processes = false;
  return read_hancho_snapshot(root, options);
}

task::TaskStatus map_task_status(const std::string& raw) {
  const std::string state = lower(raw);
  if (state == "running" || state == "in_progress") {
    return task::TaskStatus::Running;
  }
  if (state == "waiting" || state == "queued" || state == "pending" ||
      state == "standby" || state == "planned") {
    return task::TaskStatus::Queued;
  }
  if (state == "blocked") {
    return task::TaskStatus::Blocked;
  }
  if (state == "waiting_user" || state == "waitinguser" ||
      state == "waiting_permit" || state == "escalated" ||
      state == "escalate") {
    return task::TaskStatus::WaitingDecision;
  }
  if (state == "paused" || state == "suspended") {
    return task::TaskStatus::Paused;
  }
  if (state == "failed" || state == "timeout" || state == "timed_out" ||
      state == "killed") {
    return task::TaskStatus::Failed;
  }
  if (state == "cancelled" || state == "canceled") {
    return task::TaskStatus::Cancelled;
  }
  if (state == "succeeded" || state == "success" || state == "completed" ||
      state == "done" || state == "closed") {
    return task::TaskStatus::Done;
  }
  return task::TaskStatus::Ready;
}

}  // namespace

HanchoEventWatcher::HanchoEventWatcher(std::filesystem::path root)
    : root_(std::move(root)) {}

void HanchoEventWatcher::prime() {
  offsets_.clear();
  seen_.clear();
  std::error_code ec;
  for (const auto& path : list_files(root_, ".jsonl")) {
    if (path.filename().string().find(".events.jsonl") == std::string::npos) {
      continue;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (!ec) {
      offsets_[platform::path_to_utf8(path)] = size;
    }
  }
}

std::vector<HanchoEvent> HanchoEventWatcher::poll() {
  std::vector<HanchoEvent> events;
  std::error_code ec;
  for (const auto& path : list_files(root_, ".jsonl")) {
    const std::string name = path.filename().string();
    if (name.find(".events.jsonl") == std::string::npos) {
      continue;
    }
    const std::string key = platform::path_to_utf8(path);
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
      continue;
    }
    auto offset_it = offsets_.find(key);
    if (offset_it == offsets_.end()) {
      offsets_[key] = size;
      continue;
    }
    std::uintmax_t offset = offset_it->second;
    if (size < offset) {
      offset = 0;  // file was truncated / rewritten
    }
    if (size == offset) {
      continue;
    }

    std::ifstream file(path, std::ios::binary);
    if (!file) {
      continue;
    }
    file.seekg(static_cast<std::streamoff>(offset));
    std::ostringstream buffer;
    buffer << file.rdbuf();
    const std::string content = buffer.str();
    const std::size_t last_newline = content.rfind('\n');
    if (last_newline == std::string::npos) {
      continue;  // keep the offset; the line is not complete yet
    }
    const std::string complete = content.substr(0, last_newline + 1);
    offsets_[key] = offset + complete.size();

    std::string source = "process";
    if (lower(name).rfind("bt-", 0) == 0) {
      source = "bt";
    } else if (lower(name).rfind("taskqueue-", 0) == 0) {
      source = "taskqueue";
    }

    std::istringstream lines(complete);
    std::string line;
    while (std::getline(lines, line)) {
      if (line.empty()) {
        continue;
      }
      nlohmann::json raw;
      try {
        raw = nlohmann::json::parse(line);
      } catch (const std::exception&) {
        continue;
      }
      if (!raw.is_object()) {
        continue;
      }
      const std::string dedupe = event_key(raw, line, name);
      if (!seen_.insert(dedupe).second) {
        continue;
      }
      events.push_back(parse_event(raw, source));
    }
  }
  if (seen_.size() > 50000) {
    seen_.clear();
  }
  return events;
}

std::string HanchoWaitOutcome::render() const {
  if (!ok) {
    std::ostringstream out;
    out << "ERROR (" << error.error_class << "): " << error.summary;
    if (!error.next_actions.empty()) {
      out << "\nnext_actions: " << join(error.next_actions, ", ");
    }
    return out.str();
  }
  std::ostringstream out;
  out << (timed_out ? "timed out" : "finished");
  if (!state.empty()) {
    out << " (" << state << ")";
  }
  for (const auto& line : lines) {
    out << "\n  " << line;
  }
  if (!data.empty()) {
    out << "\n" << data.dump();
  }
  return out.str();
}

HanchoBridge::HanchoBridge(HanchoSettings settings, HanchoCommandRunner runner)
    : settings_(std::move(settings)),
      runner_(std::move(runner)),
      watcher_(settings_.data_dir) {
  watcher_.prime();
}

HanchoSnapshot HanchoBridge::snapshot(bool refresh) const {
  std::lock_guard<std::mutex> lock(cache_mutex_);
  const auto now = Clock::now();
  const auto ttl = std::chrono::milliseconds(
      std::max(50, settings_.poll_interval_ms / 2));
  if (!refresh && cache_valid_ && now - cached_at_ < ttl) {
    return cached_;
  }
  cached_ = read_hancho_snapshot(settings_.data_dir);
  cached_at_ = now;
  cache_valid_ = true;
  return cached_;
}

void HanchoBridge::invalidate() const {
  std::lock_guard<std::mutex> lock(cache_mutex_);
  cache_valid_ = false;
}

supervisor::BriefHancho HanchoBridge::brief() const {
  supervisor::BriefHancho out;
  out.mode = settings_.enabled ? "hancho" : "standalone";
  out.data_dir = platform::path_to_utf8(settings_.data_dir);

  const HanchoSnapshot snap = snapshot();
  out.rev = snap.rev;
  out.worker_tokens = snap.usage.total_tokens;
  out.worker_cost = snap.usage.cost_usd;
  out.memory_records = snap.memory.records;
  out.active = snap.has_active_work();

  if (!snap.loaded) {
    out.attention.push_back(snap.error.empty() ? "Hancho data dir unavailable"
                                               : snap.error);
    return out;
  }

  out.tasks = static_cast<int>(snap.tasks.size());
  out.jobs_total = static_cast<int>(snap.jobs.size());
  for (const auto& job : snap.jobs) {
    const std::string state = lower(job.state);
    if (state == "running") {
      ++out.running;
    } else if (state == "waiting" || state == "queued" ||
               state == "pending" || state == "standby") {
      ++out.waiting;
    } else if (state == "blocked") {
      ++out.blocked;
    } else if (state == "failed" || state == "timeout" ||
               state == "timed_out") {
      ++out.failed;
    } else if (state == "succeeded" || state == "completed" ||
               state == "done") {
      ++out.succeeded;
    }
  }

  // Queues with work first, then the remaining ones up to a small cap.
  std::vector<std::string> active_queues;
  std::vector<std::string> idle_queues;
  for (const auto& queue : snap.queues) {
    int running = 0;
    int waiting = 0;
    int blocked = 0;
    for (const auto& id : queue.job_ids) {
      const HanchoJobInfo* job = snap.find_job(id);
      if (job == nullptr) {
        continue;
      }
      const std::string state = lower(job->state);
      if (state == "running") {
        ++running;
      } else if (state == "waiting" || state == "queued" ||
                 state == "pending" || state == "standby") {
        ++waiting;
      } else if (state == "blocked") {
        ++blocked;
      }
    }
    std::ostringstream line;
    line << queue.name << ": " << running << " run / " << waiting << " wait";
    if (blocked > 0) {
      line << " / " << blocked << " blocked";
    }
    if (queue.paused) {
      line << " (paused)";
    }
    (running + waiting + blocked > 0 ? active_queues : idle_queues)
        .push_back(line.str());
  }
  for (const auto& line : active_queues) {
    if (out.queues.size() >= 4) {
      break;
    }
    out.queues.push_back(line);
  }
  for (const auto& line : idle_queues) {
    if (out.queues.size() >= 4) {
      break;
    }
    out.queues.push_back(line);
  }

  for (const auto& bt : snap.bts) {
    if (!is_active_state(bt.state)) {
      continue;
    }
    ++out.bts_active;
    if (out.bts.size() >= 4) {
      continue;
    }
    std::ostringstream line;
    line << bt.id << ": " << (bt.state.empty() ? "unknown" : bt.state);
    if (!bt.running_nodes.empty()) {
      line << " @" << join(bt.running_nodes, ",");
    }
    out.bts.push_back(line.str());
  }

  for (const auto& card : snap.triage) {
    if (!is_open_triage_state(card.state)) {
      continue;
    }
    ++out.triage_open;
    if (out.attention.size() < 6) {
      out.attention.push_back("TRIAGE " + card.id + ": " +
                              (card.failure_class.empty() ? "triage"
                                                          : card.failure_class) +
                              " - " + one_line(card.detail, 80));
    }
  }
  for (const auto& job : snap.jobs) {
    const std::string state = lower(job.state);
    if ((state == "blocked" || state == "failed") &&
        out.attention.size() < 6) {
      out.attention.push_back("JOB " + job.id + ": " + state +
                              (job.blocked_by.empty()
                                   ? ""
                                   : " (blocked by " + job.blocked_by + ")"));
    }
  }
  for (const auto& bt : snap.bts) {
    const std::string state = lower(bt.state);
    if ((state == "waiting_user" || state == "waitinguser" ||
         state == "escalated") &&
        out.attention.size() < 6) {
      out.attention.push_back("BT " + bt.id + ": " + state +
                              " (needs a decision)");
    }
  }
  for (const auto& warning : snap.warnings) {
    if (out.attention.size() >= 6) {
      break;
    }
    out.attention.push_back("WARN " + warning);
  }
  return out;
}

std::vector<supervisor::SupervisorEvent> HanchoBridge::poll_locked() {
  std::vector<supervisor::SupervisorEvent> events;
  for (const auto& event : watcher_.poll()) {
    if (auto mapped = to_supervisor_event(event); mapped.has_value()) {
      events.push_back(std::move(*mapped));
    }
  }

  const HanchoSnapshot snap = snapshot();
  if (snap.loaded) {
    if (!triage_seeded_) {
      for (const auto& card : snap.triage) {
        seen_triage_.insert(card.id);
      }
      triage_seeded_ = true;
    } else {
      for (const auto& card : snap.triage) {
        if (!seen_triage_.insert(card.id).second) {
          continue;
        }
        supervisor::SupervisorEvent event;
        event.kind = supervisor::SupervisorEventKind::TriageArrived;
        event.id = card.id;
        event.task_id = card.task_id;
        event.detail = card.failure_class + ": " + card.detail;
        event.data = triage_to_json(card);
        events.push_back(std::move(event));
      }
    }
  }
  return events;
}

std::vector<supervisor::SupervisorEvent> HanchoBridge::poll_events() {
  std::lock_guard<std::mutex> lock(event_mutex_);
  for (auto& event : poll_locked()) {
    pending_.push_back(std::move(event));
  }
  std::vector<supervisor::SupervisorEvent> result;
  result.reserve(pending_.size());
  while (!pending_.empty()) {
    result.push_back(std::move(pending_.front()));
    pending_.pop_front();
  }
  return result;
}

std::optional<supervisor::SupervisorEvent> HanchoBridge::wait_for_event(
    int timeout_ms) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
  while (true) {
    {
      std::lock_guard<std::mutex> lock(event_mutex_);
      if (pending_.empty()) {
        for (auto& event : poll_locked()) {
          pending_.push_back(std::move(event));
        }
      }
      if (!pending_.empty()) {
        supervisor::SupervisorEvent event = std::move(pending_.front());
        pending_.pop_front();
        return event;
      }
    }
    const auto now = Clock::now();
    if (timeout_ms <= 0 || now >= deadline) {
      return std::nullopt;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    std::this_thread::sleep_for(
        std::min<std::chrono::milliseconds>(remaining,
                                           std::chrono::milliseconds(
                                               std::max(10, settings_.poll_interval_ms))));
  }
}

bool HanchoBridge::has_pending_events() {
  std::lock_guard<std::mutex> lock(event_mutex_);
  if (pending_.empty()) {
    for (auto& event : poll_locked()) {
      pending_.push_back(std::move(event));
    }
  }
  return !pending_.empty();
}

bool HanchoBridge::has_active_work() const {
  return snapshot().has_active_work();
}

HanchoWaitOutcome HanchoBridge::wait_for_jobs(
    const std::vector<std::string>& ids, int timeout_ms) {
  HanchoWaitOutcome outcome;
  if (ids.empty()) {
    outcome.ok = false;
    outcome.error = normalize_hancho_error(
        {{"ok", false},
         {"error", "taskqueue_wait requires at least one job id"},
         {"errorClass", "invalid_arguments"},
         {"hint", "pass jobIds or use hancho_query taskqueue"}});
    return outcome;
  }
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
  nlohmann::json job_entries = nlohmann::json::array();
  while (true) {
    const HanchoSnapshot snap = read_wait_snapshot(settings_.data_dir);
    outcome.lines.clear();
    job_entries = nlohmann::json::array();
    bool all_terminal = true;
    bool needs_decision = false;
    std::string missing;
    for (const auto& id : ids) {
      const HanchoJobInfo* job = snap.find_job(id);
      if (job == nullptr) {
        missing = id;
        all_terminal = false;
        continue;
      }
      const std::string job_state = lower(job->state);
      if (job_state == "waiting_user" || job_state == "waitinguser" ||
          job_state == "waiting_permit" || job_state == "escalated" ||
          job_state == "escalate") {
        needs_decision = true;
      }
      std::ostringstream line;
      line << job->id << " [" << (job->state.empty() ? "unknown" : job->state)
           << "]";
      if (!job->summary.empty()) {
        line << " " << one_line(job->summary, 72);
      }
      if (!job->bt_id.empty()) {
        line << " (bt " << job->bt_id;
        if (!job->bt_node.empty()) {
          line << "/" << job->bt_node;
        }
        line << ")";
      }
      outcome.lines.push_back(line.str());
      job_entries.push_back(job_to_json(*job));
      if (!is_terminal_state(job->state)) {
        all_terminal = false;
      }
    }
    if (!missing.empty()) {
      outcome.ok = false;
      outcome.state = "error";
      outcome.error = normalize_hancho_error(
          {{"ok", false},
           {"error", "job not found: " + missing},
           {"errorClass", "job_not_found"},
           {"hint", "list the queue with hancho_query taskqueue"}});
      return outcome;
    }
    if (needs_decision) {
      outcome.state = "waiting_user";
      break;
    }
    if (all_terminal) {
      outcome.state = "finished";
      break;
    }
    const auto now = Clock::now();
    if (now >= deadline) {
      outcome.timed_out = true;
      outcome.state = "timeout";
      break;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(
        remaining,
        std::chrono::milliseconds(std::max(10, settings_.poll_interval_ms))));
  }
  outcome.data = {{"ok", true},
                  {"timedOut", outcome.timed_out},
                  {"jobs", job_entries}};
  return outcome;
}

HanchoWaitOutcome HanchoBridge::wait_for_queue(const std::string& queue_name,
                                                int timeout_ms) {
  HanchoWaitOutcome outcome;
  const HanchoSnapshot snap = read_wait_snapshot(settings_.data_dir);
  const HanchoQueueInfo* queue = nullptr;
  for (const auto& candidate : snap.queues) {
    if (candidate.name == queue_name) {
      queue = &candidate;
    }
  }
  if (queue == nullptr) {
    outcome.ok = false;
    outcome.error = normalize_hancho_error(
        {{"ok", false},
         {"error", "taskqueue not found: " + queue_name},
         {"errorClass", "taskqueue_not_found"},
         {"hint", "list queues with hancho_query taskqueue"}});
    return outcome;
  }
  std::vector<std::string> active;
  for (const auto& job_id : queue->job_ids) {
    const HanchoJobInfo* job = snap.find_job(job_id);
    if (job != nullptr && !is_terminal_state(job->state)) {
      active.push_back(job_id);
    }
  }
  if (active.empty()) {
    outcome.state = "finished";
    outcome.lines.push_back("queue " + queue_name + ": idle");
    outcome.data = {{"ok", true}, {"queue", queue_name}, {"idle", true}};
    return outcome;
  }
  outcome = wait_for_jobs(active, timeout_ms);
  outcome.data["queue"] = queue_name;
  return outcome;
}

HanchoWaitOutcome HanchoBridge::wait_for_bt(
    const std::vector<std::string>& ids, int timeout_ms) {
  HanchoWaitOutcome outcome;
  if (ids.empty()) {
    outcome.ok = false;
    outcome.error = normalize_hancho_error(
        {{"ok", false},
         {"error", "bt_wait requires at least one behavior tree id"},
         {"errorClass", "invalid_arguments"},
         {"hint", "pass btIds or use hancho_query bt"}});
    return outcome;
  }
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
  nlohmann::json bt_entries = nlohmann::json::array();
  while (true) {
    const HanchoSnapshot snap = read_wait_snapshot(settings_.data_dir);
    outcome.lines.clear();
    bt_entries = nlohmann::json::array();
    bool all_done = true;
    bool needs_decision = false;
    std::string missing;
    for (const auto& id : ids) {
      const HanchoBtInfo* bt = snap.find_bt(id);
      if (bt == nullptr) {
        missing = id;
        all_done = false;
        continue;
      }
      std::ostringstream line;
      line << bt->id << " [" << (bt->state.empty() ? "unknown" : bt->state)
           << "]";
      if (!bt->summary.empty()) {
        line << " " << one_line(bt->summary, 72);
      }
      if (!bt->running_nodes.empty()) {
        line << " @" << join(bt->running_nodes, ",");
      }
      outcome.lines.push_back(line.str());
      bt_entries.push_back(bt_to_json(*bt));
      const std::string state = lower(bt->state);
      if (state == "waiting_user" || state == "waitinguser" ||
          state == "escalated" || state == "escalate") {
        needs_decision = true;
      } else if (!is_terminal_state(bt->state)) {
        all_done = false;
      }
    }
    if (!missing.empty()) {
      outcome.ok = false;
      outcome.state = "error";
      outcome.error = normalize_hancho_error(
          {{"ok", false},
           {"error", "behavior tree not found: " + missing},
           {"errorClass", "bt_not_found"},
           {"hint", "list trees with hancho_query bt"}});
      return outcome;
    }
    if (needs_decision) {
      outcome.state = "waiting_user";
      break;
    }
    if (all_done) {
      outcome.state = "finished";
      break;
    }
    const auto now = Clock::now();
    if (now >= deadline) {
      outcome.timed_out = true;
      outcome.state = "timeout";
      break;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(
        remaining,
        std::chrono::milliseconds(std::max(10, settings_.poll_interval_ms))));
  }
  outcome.data = {{"ok", true},
                  {"timedOut", outcome.timed_out},
                  {"behaviorTrees", bt_entries}};
  return outcome;
}

nlohmann::json HanchoBridge::query(const std::string& action,
                                   const std::string& id,
                                   const std::string& text,
                                   int limit) const {
  const int cap = limit > 0 ? limit : 20;
  const std::string key = lower(action.empty() ? "status" : action);
  std::string cli_error;

  // When a hancho-cli runner is configured, prefer the live CLI protocol and
  // fall back to the on-disk state if the Hancho core is not reachable.
  if (runner_) {
    HanchoClient client(runner_, settings_.data_dir);
    nlohmann::json cli;
    if (key == "status") {
      cli = client.status(limit);
    } else if (key == "task") {
      cli = id.empty() ? client.call({"task", "list"}, 30000)
                       : client.call({"task", "show", id}, 30000);
    } else if (key == "taskqueue" || key == "queue") {
      cli = client.taskqueue_list(id);
    } else if (key == "bt" || key == "behaviortree") {
      cli = id.empty() ? client.bt_list() : client.bt_get(id);
    } else if (key == "triage") {
      cli = client.triage_list();
    } else if (key == "usage") {
      cli = client.usage_stats();
    } else if (key == "memory") {
      cli = text.empty() ? client.memory_stats()
                         : client.memory_search(text, cap);
    }
    if (cli.is_object() && (!cli.contains("ok") ||
                            (cli.at("ok").is_boolean() &&
                             cli.at("ok").get<bool>()))) {
      cli["source"] = "hancho-cli";
      return cli;
    }
    if (cli.is_object()) {
      cli_error = normalize_hancho_error(cli).summary;
    }
  }

  const HanchoSnapshot snap = snapshot();
  nlohmann::json out = {{"ok", true},
                        {"action", action},
                        {"dataDir", platform::path_to_utf8(settings_.data_dir)},
                        {"mode", settings_.enabled ? "hancho" : "standalone"},
                        {"source", "data-dir"}};
  if (!cli_error.empty()) {
    out["cliError"] = cli_error;
  }
  if (!snap.loaded) {
    out["ok"] = false;
    out["error"] = snap.error;
    return out;
  }

  if (key == "status") {
    out["counts"] = {{"tasks", snap.tasks.size()},
                     {"jobs", snap.jobs.size()},
                     {"running", snap.count_jobs("running")},
                     {"waiting", snap.count_jobs("waiting")},
                     {"blocked", snap.count_jobs("blocked")},
                     {"failed", snap.count_jobs("failed")},
                     {"triage", snap.triage.size()},
                     {"behaviorTrees", snap.bts.size()},
                     {"active", snap.has_active_work()}};
    out["queues"] = nlohmann::json::array();
    for (const auto& queue : snap.queues) {
      out["queues"].push_back({{"name", queue.name},
                              {"concurrency", queue.concurrency},
                              {"paused", queue.paused},
                              {"jobs", queue.job_ids.size()}});
    }
    out["behaviorTrees"] = nlohmann::json::array();
    for (const auto& bt : snap.bts) {
      out["behaviorTrees"].push_back(bt_to_json(bt));
    }
    out["triage"] = nlohmann::json::array();
    for (const auto& card : snap.triage) {
      out["triage"].push_back(triage_to_json(card));
    }
    out["usage"] = usage_to_json(snap.usage);
    out["memory"] = memory_to_json(snap.memory);
    return out;
  }
  if (key == "task") {
    if (!id.empty()) {
      for (const auto& item : snap.tasks) {
        if (item.id == id) {
          out["task"] = task_to_json(item);
          return out;
        }
      }
      out["ok"] = false;
      out["error"] = "task not found: " + id;
      return out;
    }
    out["tasks"] = nlohmann::json::array();
    for (const auto& item : snap.tasks) {
      if (static_cast<int>(out["tasks"].size()) >= cap) {
        break;
      }
      out["tasks"].push_back(task_to_json(item));
    }
    return out;
  }
  if (key == "taskqueue" || key == "queue") {
    out["queues"] = nlohmann::json::array();
    out["jobs"] = nlohmann::json::array();
    for (const auto& queue : snap.queues) {
      if (!id.empty() && queue.name != id) {
        continue;
      }
      out["queues"].push_back({{"name", queue.name},
                              {"concurrency", queue.concurrency},
                              {"paused", queue.paused}});
      for (const auto& job_id : queue.job_ids) {
        const HanchoJobInfo* job = snap.find_job(job_id);
        if (job != nullptr &&
            static_cast<int>(out["jobs"].size()) < cap) {
          out["jobs"].push_back(job_to_json(*job));
        }
      }
    }
    return out;
  }
  if (key == "bt" || key == "behaviortree") {
    if (!id.empty()) {
      for (const auto& bt : snap.bts) {
        if (bt.id == id) {
          out["behaviorTree"] = bt_to_json(bt);
          return out;
        }
      }
      out["ok"] = false;
      out["error"] = "behavior tree not found: " + id;
      return out;
    }
    out["behaviorTrees"] = nlohmann::json::array();
    for (const auto& bt : snap.bts) {
      if (static_cast<int>(out["behaviorTrees"].size()) >= cap) {
        break;
      }
      out["behaviorTrees"].push_back(bt_to_json(bt));
    }
    return out;
  }
  if (key == "triage") {
    out["triage"] = nlohmann::json::array();
    for (const auto& card : snap.triage) {
      if (!id.empty() && card.id != id) {
        continue;
      }
      if (static_cast<int>(out["triage"].size()) >= cap) {
        break;
      }
      out["triage"].push_back(triage_to_json(card));
    }
    return out;
  }
  if (key == "usage") {
    out["usage"] = usage_to_json(snap.usage);
    return out;
  }
  if (key == "memory") {
    out["memory"] = memory_to_json(snap.memory);
    if (!text.empty()) {
      out["matches"] = nlohmann::json::array();
      for (const auto& match : search_hancho_memory(settings_.data_dir, text, cap)) {
        out["matches"].push_back(match);
      }
    }
    return out;
  }
  out["ok"] = false;
  out["error"] =
      "unknown hancho action: " + action +
      " (use status, task, taskqueue, bt, triage, usage or memory)";
  return out;
}

std::vector<task::Task> HanchoBridge::project_tasks() const {
  const HanchoSnapshot snap = snapshot();
  std::vector<task::Task> result;
  if (!snap.loaded) {
    return result;
  }
  const std::string data_dir = platform::path_to_utf8(settings_.data_dir);

  std::vector<std::string> mirrored_task_ids;
  for (const auto& info : snap.tasks) {
    task::Task item;
    item.id = "HT-" + task::sanitize_id(info.id);
    mirrored_task_ids.push_back(item.id);
    item.title = info.title.empty() ? info.id : info.title;
    item.status = map_task_status(info.state);
    item.labels = {"hancho", "hancho-task"};
    item.backend = {{"type", "hancho"},
                    {"kind", "task"},
                    {"dataDir", data_dir},
                    {"hanchoTaskId", info.id}};
    item.spec = {{"intent", info.intent}};
    item.execution = {{"state", info.state},
                      {"rev", info.rev},
                      {"updatedAt", info.updated_at}};
    result.push_back(std::move(item));
  }

  for (const auto& job : snap.jobs) {
    task::Task item;
    item.id = "H-" + task::sanitize_id(job.id);
    item.title = job.summary.empty() ? job.id : job.summary;
    item.status = map_task_status(job.state);
    for (const auto& dependency : job.depends_on) {
      item.depends_on.push_back("H-" + task::sanitize_id(dependency));
    }
    if (!job.task_id.empty()) {
      const std::string parent = "HT-" + task::sanitize_id(job.task_id);
      if (std::find(mirrored_task_ids.begin(), mirrored_task_ids.end(),
                    parent) != mirrored_task_ids.end()) {
        item.parent_id = parent;
      }
    }
    item.labels = {"hancho", job.queue};
    item.backend = {{"type", "hancho"},
                    {"kind", "job"},
                    {"dataDir", data_dir},
                    {"jobId", job.id},
                    {"queue", job.queue},
                    {"btId", job.bt_id},
                    {"btNode", job.bt_node},
                    {"hanchoTaskId", job.task_id}};
    item.spec = {{"command", job.command}, {"cwd", job.cwd}};
    item.execution = {{"state", job.state},
                      {"attempts", job.attempts},
                      {"exitCode", job.exit_code},
                      {"updatedAt", job.updated_at}};
    result.push_back(std::move(item));
  }
  return result;
}

int merge_hancho_tasks(task::TaskStore& store,
                       const std::vector<task::Task>& tasks,
                       std::string* error) {
  int changed = 0;
  for (const auto& item : tasks) {
    std::string local_error;
    const auto existing = store.get_task(item.id, &local_error);
    if (!existing.has_value()) {
      const task::Task created = store.create_task(item, &local_error);
      if (!created.id.empty()) {
        ++changed;
      } else if (error != nullptr && error->empty()) {
        *error = local_error;
      }
      continue;
    }
    task::Task merged = *existing;
    bool dirty = false;
    if (merged.title != item.title) {
      merged.title = item.title;
      dirty = true;
    }
    if (merged.status != item.status) {
      merged.status = item.status;
      dirty = true;
    }
    if (merged.depends_on != item.depends_on) {
      merged.depends_on = item.depends_on;
      dirty = true;
    }
    if (merged.labels != item.labels) {
      merged.labels = item.labels;
      dirty = true;
    }
    if (merged.parent_id != item.parent_id) {
      merged.parent_id = item.parent_id;
      dirty = true;
    }
    if (merged.backend != item.backend) {
      merged.backend = item.backend;
      dirty = true;
    }
    if (merged.spec != item.spec) {
      merged.spec = item.spec;
      dirty = true;
    }
    if (merged.execution != item.execution) {
      merged.execution = item.execution;
      dirty = true;
    }
    if (!dirty) {
      continue;
    }
    if (store.update_task(merged, &local_error)) {
      ++changed;
    } else if (error != nullptr && error->empty()) {
      *error = local_error;
    }
  }
  return changed;
}

}  // namespace kantoku::hancho
