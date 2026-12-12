#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"
#include "core/supervisor/concurrency.h"
#include "core/task/task.h"

namespace kantoku::supervisor {

enum class JobState { Queued, Running, Succeeded, Failed, Cancelled };

std::string_view job_state_name(JobState state);
bool is_terminal(JobState state);

struct WorkerJob {
  std::string id;
  std::string task_id;
  JobState state = JobState::Queued;
  int exit_code = 0;
  std::string summary;
  std::string output_ref;
  std::string error;
  llm::Usage usage;
  std::int64_t started_ms = 0;
  std::int64_t finished_ms = 0;
};

struct DispatchRequest {
  std::vector<std::string> task_ids;
  std::string worker;
  std::string model;
  // Work-backend dispatch (harness-switching spec §5.5). The session and
  // Hancho backends read the fields they support and ignore the rest.
  std::string backend;     // "session" | "hancho" (empty = default)
  std::string goal;        // worker instructions when no task ids are given
  std::string title;       // task / child session title
  std::string queue;       // Hancho jobs file (taskqueue add --file)
  std::string bt;          // Hancho behavior tree file (bt start --file)
  std::string session_id;  // parent (supervisor) session id
};

enum class SupervisorEventKind {
  JobSucceeded,
  JobFailed,
  EscalationArrived,
  TriageArrived,
  ApprovalRequested,
  ApprovalDecided,
  UserMessage,
  SessionOutput,
  TimerTick,
};

std::string_view event_kind_name(SupervisorEventKind kind);

struct SupervisorEvent {
  SupervisorEventKind kind = SupervisorEventKind::TimerTick;
  std::string id;
  std::string task_id;
  std::string job_id;
  std::string detail;
  nlohmann::json data = nlohmann::json::object();
};

class IEventSource {
 public:
  virtual ~IEventSource() = default;
  // Blocks for at most timeout_ms.  nullopt means the timeout elapsed.
  virtual std::optional<SupervisorEvent> wait_for_event(int timeout_ms) = 0;
  virtual bool has_pending_events() const = 0;
};

// The supervisor's view of the world: tasks, worker jobs, escalations and
// triage.  The real implementation wraps a TaskStore; tests provide a fake.
class ISupervisorRuntime {
 public:
  virtual ~ISupervisorRuntime() = default;

  virtual std::vector<task::Task> list_tasks() const = 0;
  virtual std::optional<task::Task> get_task(const std::string& id) const = 0;
  virtual task::Task create_task(const std::string& title,
                                 const std::vector<std::string>& depends_on,
                                 std::string* error) = 0;
  virtual bool update_task_status(const std::string& id,
                                  task::TaskStatus status,
                                  std::string* error) = 0;
  virtual bool retry_task(const std::string& id, std::string* error) = 0;

  virtual std::vector<WorkerJob> dispatch(const DispatchRequest& request,
                                         std::string* error) = 0;
  virtual std::vector<WorkerJob> jobs() const = 0;

  virtual std::vector<task::Escalation> escalations() const = 0;
  virtual std::vector<task::TriageCard> triage_cards() const = 0;
  virtual bool resolve_escalation(const std::string& id,
                                  const std::string& answer,
                                  const std::string& rationale,
                                  std::string* error) = 0;
  virtual bool create_escalation(const std::string& task_id,
                                 const std::string& question,
                                 const std::string& guidance,
                                 const std::vector<std::string>& expect,
                                 std::string* error) = 0;

  virtual bool has_running_jobs() const = 0;
  virtual bool all_tasks_terminal() const = 0;
  virtual int open_task_count() const = 0;
  virtual std::string isolation_level() const { return "host-guarded"; }

  // Upserts tasks owned by an external backend (Hancho).  The default ignores
  // them so lightweight test runtimes do not need a Task Store.
  virtual int merge_tasks(const std::vector<task::Task>& tasks,
                          std::string* error) {
    (void)tasks;
    (void)error;
    return 0;
  }
};

struct WorkerLaunchResult {
  bool ok = true;
  int exit_code = 0;
  std::string summary;
  std::string output_ref;
  std::string error;
};

using WorkerLauncher = std::function<WorkerLaunchResult(const task::Task&)>;

// TaskStore-backed runtime.  Dispatch launches worker threads, bounded by the
// worker job limit, and posts completion events into the event queue.
class TaskWorkerRuntime : public ISupervisorRuntime, public IEventSource {
 public:
  TaskWorkerRuntime(task::TaskStore& store, WorkerLauncher launcher,
                    ConcurrencyLimits limits = {});
  ~TaskWorkerRuntime() override;

  TaskWorkerRuntime(const TaskWorkerRuntime&) = delete;
  TaskWorkerRuntime& operator=(const TaskWorkerRuntime&) = delete;

  void post_event(SupervisorEvent event);

  // ISupervisorRuntime
  std::vector<task::Task> list_tasks() const override;
  std::optional<task::Task> get_task(const std::string& id) const override;
  task::Task create_task(const std::string& title,
                         const std::vector<std::string>& depends_on,
                         std::string* error) override;
  bool update_task_status(const std::string& id, task::TaskStatus status,
                          std::string* error) override;
  bool retry_task(const std::string& id, std::string* error) override;

  std::vector<WorkerJob> dispatch(const DispatchRequest& request,
                                 std::string* error) override;
  std::vector<WorkerJob> jobs() const override;

  std::vector<task::Escalation> escalations() const override;
  std::vector<task::TriageCard> triage_cards() const override;
  bool resolve_escalation(const std::string& id, const std::string& answer,
                          const std::string& rationale,
                          std::string* error) override;
  bool create_escalation(const std::string& task_id,
                         const std::string& question,
                         const std::string& guidance,
                         const std::vector<std::string>& expect,
                         std::string* error) override;

  bool has_running_jobs() const override;
  bool all_tasks_terminal() const override;
  int open_task_count() const override;
  int merge_tasks(const std::vector<task::Task>& tasks,
                  std::string* error) override;

  // IEventSource
  std::optional<SupervisorEvent> wait_for_event(int timeout_ms) override;
  bool has_pending_events() const override;

 private:
  void worker_main(std::string job_id);

  task::TaskStore& store_;
  WorkerLauncher launcher_;
  int max_parallel_ = 4;

  mutable std::mutex store_mutex_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::map<std::string, WorkerJob> jobs_;
  std::deque<std::string> pending_jobs_;
  std::deque<SupervisorEvent> events_;
  int running_ = 0;
  int next_job_ = 1;
  bool stopping_ = false;
  std::vector<std::thread> threads_;
};

std::int64_t now_millis();

}  // namespace kantoku::supervisor
