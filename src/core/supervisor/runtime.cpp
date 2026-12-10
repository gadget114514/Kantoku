#include "core/supervisor/runtime.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "core/hancho/hancho_bridge.h"

namespace kantoku::supervisor {
namespace {

bool is_hancho_managed(const task::Task& item) {
  return item.backend.is_object() && item.backend.contains("type") &&
         item.backend.at("type").is_string() &&
         item.backend.at("type").get<std::string>() == "hancho";
}

}  // namespace

std::string_view job_state_name(JobState state) {
  switch (state) {
    case JobState::Queued:
      return "queued";
    case JobState::Running:
      return "running";
    case JobState::Succeeded:
      return "succeeded";
    case JobState::Failed:
      return "failed";
    case JobState::Cancelled:
      return "cancelled";
  }
  return "unknown";
}

bool is_terminal(JobState state) {
  return state == JobState::Succeeded || state == JobState::Failed ||
         state == JobState::Cancelled;
}

std::string_view event_kind_name(SupervisorEventKind kind) {
  switch (kind) {
    case SupervisorEventKind::JobSucceeded:
      return "job_succeeded";
    case SupervisorEventKind::JobFailed:
      return "job_failed";
    case SupervisorEventKind::EscalationArrived:
      return "escalation_arrived";
    case SupervisorEventKind::TriageArrived:
      return "triage_arrived";
    case SupervisorEventKind::ApprovalRequested:
      return "approval_requested";
    case SupervisorEventKind::ApprovalDecided:
      return "approval_decided";
    case SupervisorEventKind::UserMessage:
      return "user_message";
    case SupervisorEventKind::SessionOutput:
      return "session_output";
    case SupervisorEventKind::TimerTick:
      return "timer_tick";
  }
  return "timer_tick";
}

std::int64_t now_millis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

TaskWorkerRuntime::TaskWorkerRuntime(task::TaskStore& store,
                                     WorkerLauncher launcher,
                                     ConcurrencyLimits limits)
    : store_(store),
      launcher_(std::move(launcher)),
      max_parallel_(std::max(1, limits.worker_jobs)) {}

TaskWorkerRuntime::~TaskWorkerRuntime() {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  for (auto& thread : threads_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

void TaskWorkerRuntime::post_event(SupervisorEvent event) {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    events_.push_back(std::move(event));
  }
  cv_.notify_all();
}

std::vector<task::Task> TaskWorkerRuntime::list_tasks() const {
  std::lock_guard<std::mutex> guard(store_mutex_);
  return store_.list_tasks();
}

std::optional<task::Task> TaskWorkerRuntime::get_task(
    const std::string& id) const {
  std::lock_guard<std::mutex> guard(store_mutex_);
  return store_.get_task(id);
}

task::Task TaskWorkerRuntime::create_task(
    const std::string& title, const std::vector<std::string>& depends_on,
    std::string* error) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  task::Task created;
  created.title = title;
  created.status = task::TaskStatus::Ready;
  created.depends_on = depends_on;
  return store_.create_task(std::move(created), error);
}

bool TaskWorkerRuntime::update_task_status(const std::string& id,
                                           task::TaskStatus status,
                                           std::string* error) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  const auto current = store_.get_task(id);
  if (current.has_value() && is_hancho_managed(*current)) {
    if (error != nullptr) {
      *error = "task is managed by Hancho; use the Hancho tools instead";
    }
    return false;
  }
  return store_.set_status(id, status, error, "supervisor", "task_manage");
}

bool TaskWorkerRuntime::retry_task(const std::string& id, std::string* error) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  const auto current = store_.get_task(id, error);
  if (!current.has_value()) {
    if (error != nullptr && error->empty()) {
      *error = "task not found: " + id;
    }
    return false;
  }
  if (is_hancho_managed(*current)) {
    if (error != nullptr) {
      *error = "task is managed by Hancho; retry it with taskqueue_retry";
    }
    return false;
  }
  return store_.set_status(id, task::TaskStatus::Queued, error, "supervisor",
                           "retry requested");
}

std::vector<WorkerJob> TaskWorkerRuntime::dispatch(
    const DispatchRequest& request, std::string* error) {
  std::vector<WorkerJob> launched;
  std::lock_guard<std::mutex> store_guard(store_mutex_);
  for (const auto& task_id : request.task_ids) {
    const auto found = store_.get_task(task_id, error);
    if (!found.has_value()) {
      if (error != nullptr && error->empty()) {
        *error = "task not found: " + task_id;
      }
      continue;
    }
    task::Task current = *found;
    if (is_hancho_managed(current)) {
      if (error != nullptr) {
        *error = "task is managed by Hancho; use the Hancho tools instead";
      }
      continue;
    }
    if (task::is_terminal(current.status)) {
      if (error != nullptr) {
        *error = "task is already terminal: " + task_id;
      }
      continue;
    }
    if (current.status != task::TaskStatus::Running) {
      std::string status_error;
      if (!store_.set_status(task_id, task::TaskStatus::Running, &status_error,
                             "supervisor", "dispatch")) {
        if (error != nullptr) {
          *error = status_error;
        }
        continue;
      }
    }

    WorkerJob job;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      job.id = "J-" + std::to_string(next_job_++);
      job.task_id = task_id;
      job.state = JobState::Queued;
      jobs_[job.id] = job;
      pending_jobs_.push_back(job.id);
    }
    launched.push_back(job);
    threads_.emplace_back([this, job_id = job.id]() { worker_main(job_id); });
    cv_.notify_all();
  }
  return launched;
}

std::vector<WorkerJob> TaskWorkerRuntime::jobs() const {
  std::lock_guard<std::mutex> guard(mutex_);
  std::vector<WorkerJob> result;
  result.reserve(jobs_.size());
  for (const auto& [id, job] : jobs_) {
    (void)id;
    result.push_back(job);
  }
  return result;
}

std::vector<task::Escalation> TaskWorkerRuntime::escalations() const {
  std::lock_guard<std::mutex> guard(store_mutex_);
  return store_.list_escalations();
}

std::vector<task::TriageCard> TaskWorkerRuntime::triage_cards() const {
  std::lock_guard<std::mutex> guard(store_mutex_);
  return store_.list_triage();
}

bool TaskWorkerRuntime::resolve_escalation(const std::string& id,
                                           const std::string& answer,
                                           const std::string& rationale,
                                           std::string* error) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  return store_.answer_escalation(id, answer, rationale, error);
}

bool TaskWorkerRuntime::create_escalation(
    const std::string& task_id, const std::string& question,
    const std::string& guidance, const std::vector<std::string>& expect,
    std::string* error) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  store_.create_escalation(task_id, question, guidance, expect,
                           nlohmann::json::object(), error);
  return error == nullptr || error->empty();
}

bool TaskWorkerRuntime::has_running_jobs() const {
  std::lock_guard<std::mutex> guard(mutex_);
  for (const auto& [id, job] : jobs_) {
    (void)id;
    if (job.state == JobState::Running || job.state == JobState::Queued) {
      return true;
    }
  }
  return false;
}

bool TaskWorkerRuntime::all_tasks_terminal() const {
  std::lock_guard<std::mutex> guard(store_mutex_);
  for (const auto& item : store_.list_tasks()) {
    if (!task::is_terminal(item.status)) {
      return false;
    }
  }
  return true;
}

int TaskWorkerRuntime::open_task_count() const {
  std::lock_guard<std::mutex> guard(store_mutex_);
  int count = 0;
  for (const auto& item : store_.list_tasks()) {
    if (!task::is_terminal(item.status)) {
      ++count;
    }
  }
  return count;
}

int TaskWorkerRuntime::merge_tasks(const std::vector<task::Task>& tasks,
                                   std::string* error) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  return hancho::merge_hancho_tasks(store_, tasks, error);
}

std::optional<SupervisorEvent> TaskWorkerRuntime::wait_for_event(
    int timeout_ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  const bool has_event = cv_.wait_for(
      lock, std::chrono::milliseconds(std::max(0, timeout_ms)),
      [this]() { return !events_.empty() || stopping_; });
  if (!has_event || events_.empty()) {
    return std::nullopt;
  }
  SupervisorEvent event = std::move(events_.front());
  events_.pop_front();
  return event;
}

bool TaskWorkerRuntime::has_pending_events() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return !events_.empty();
}

void TaskWorkerRuntime::worker_main(std::string job_id) {
  std::string task_id;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]() {
      return stopping_ || running_ < max_parallel_;
    });
    if (stopping_) {
      return;
    }
    ++running_;
    const auto job_it = jobs_.find(job_id);
    if (job_it != jobs_.end()) {
      job_it->second.state = JobState::Running;
      job_it->second.started_ms = now_millis();
      task_id = job_it->second.task_id;
    }
    pending_jobs_.erase(
        std::remove(pending_jobs_.begin(), pending_jobs_.end(), job_id),
        pending_jobs_.end());
  }

  task::Task current;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    const auto found = store_.get_task(task_id);
    if (found.has_value()) {
      current = *found;
    }
  }

  WorkerLaunchResult result;
  if (launcher_ && !current.id.empty()) {
    result = launcher_(current);
  } else {
    result.ok = false;
    result.error = "no worker launcher configured";
  }

  std::string triage_id;
  {
    std::lock_guard<std::mutex> guard(store_mutex_);
    if (result.ok && result.exit_code == 0) {
      store_.complete_task(task_id, "worker", result.summary);
    } else {
      store_.set_status(task_id, task::TaskStatus::Failed, nullptr, "worker",
                        result.error.empty() ? "worker failed" : result.error);
      task::ExecResult exec_result;
      exec_result.exit_code = result.exit_code;
      exec_result.output = result.summary;
      triage_id =
          store_
              .create_triage(
                  task_id, task::classify_failure(exec_result),
                  result.error.empty() ? result.summary : result.error,
                  task::default_recommendations(
                      task::classify_failure(exec_result)))
              .id;
    }
  }

  {
    std::lock_guard<std::mutex> guard(mutex_);
    --running_;
    const auto job_it = jobs_.find(job_id);
    if (job_it != jobs_.end()) {
      job_it->second.state =
          result.ok && result.exit_code == 0 ? JobState::Succeeded
                                             : JobState::Failed;
      job_it->second.exit_code = result.exit_code;
      job_it->second.summary = result.summary;
      job_it->second.output_ref = result.output_ref;
      job_it->second.error = result.error;
      job_it->second.finished_ms = now_millis();

      SupervisorEvent event;
      event.kind = job_it->second.state == JobState::Succeeded
                       ? SupervisorEventKind::JobSucceeded
                       : SupervisorEventKind::JobFailed;
      event.id = job_id;
      event.task_id = task_id;
      event.job_id = job_id;
      event.detail = result.summary.empty() ? result.error : result.summary;
      events_.push_back(std::move(event));

      if (!triage_id.empty()) {
        SupervisorEvent triage_event;
        triage_event.kind = SupervisorEventKind::TriageArrived;
        triage_event.id = triage_id;
        triage_event.task_id = task_id;
        triage_event.job_id = job_id;
        triage_event.detail = "triage card created for the failed worker";
        events_.push_back(std::move(triage_event));
      }
    }
  }
  cv_.notify_all();
}

}  // namespace kantoku::supervisor
