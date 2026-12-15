#include "core/supervisor/session_work_backend.h"

#include <algorithm>
#include <chrono>

#include "core/exec/text.h"

namespace kantoku::supervisor {
namespace {

std::string content_text(const nlohmann::json& content) {
  if (content.is_string()) {
    return content.get<std::string>();
  }
  std::string text;
  if (content.is_array()) {
    for (const auto& item : content) {
      if (item.is_object() && item.contains("text") &&
          item.at("text").is_string()) {
        if (!text.empty()) {
          text += "\n";
        }
        text += item.at("text").get<std::string>();
      }
    }
  }
  return text;
}

}  // namespace

SessionWorkBackend::SessionWorkBackend(ISupervisorRuntime& runtime,
                                       SessionManager* sessions,
                                       IEventSource* events)
    : runtime_(runtime), sessions_(sessions), events_(events) {}

WorkRef SessionWorkBackend::dispatch(const DispatchRequest& request,
                                     std::string* error) {
  DispatchRequest effective = request;
  if (effective.task_ids.empty()) {
    if (effective.goal.empty() && effective.title.empty()) {
      if (error != nullptr) {
        *error =
            "session dispatch requires taskIds, or a goal/title to create a task";
      }
      return {};
    }
    std::string create_error;
    const std::string title =
        effective.title.empty()
            ? exec::truncate_utf8_head(effective.goal, 120)
            : effective.title;
    const task::Task created =
        runtime_.create_task(title, {}, &create_error);
    if (created.id.empty()) {
      if (error != nullptr) {
        *error = create_error.empty() ? "failed to create a worker task"
                                     : create_error;
      }
      return {};
    }
    effective.task_ids.push_back(created.id);
  }

  std::string child_session;
  if (sessions_ != nullptr) {
    SessionManageRequest create;
    create.action = "create";
    create.purpose = request.title.empty()
                         ? (request.goal.empty() ? "dispatched worker"
                                                : request.goal)
                         : request.title;
    create.task_ids = effective.task_ids;
    if (!request.session_id.empty()) {
      create.session_id = request.session_id;
    }
    const SessionManageResult created =
        sessions_->handle(create, "supervisor", "dispatch worker");
    if (!created.ok) {
      if (error != nullptr) {
        *error = created.error.empty() ? "failed to create the worker session"
                                       : created.error;
      }
      return {};
    }
    child_session = created.session_id;
  }

  std::string dispatch_error;
  const std::vector<WorkerJob> jobs = runtime_.dispatch(effective, &dispatch_error);
  if (jobs.empty()) {
    if (error != nullptr) {
      *error = dispatch_error.empty() ? "the runtime started no worker jobs"
                                      : dispatch_error;
    }
    return {};
  }

  WorkRef ref;
  ref.backend = name();
  ref.id = jobs.front().id;
  session_by_job_[ref.id] = child_session;
  return ref;
}

std::vector<SupervisorEvent> SessionWorkBackend::wait(
    const std::vector<WorkRef>& refs, int timeout_ms) {
  std::vector<SupervisorEvent> collected;
  auto terminal = [&]() {
    for (const auto& ref : refs) {
      const WorkStatus current = status(ref);
      if (current.state == "queued" || current.state == "running") {
        return false;
      }
    }
    return true;
  };
  if (refs.empty() || terminal()) {
    return collected;
  }
  if (events_ == nullptr) {
    return collected;
  }

  const std::int64_t deadline = now_millis() + std::max(0, timeout_ms);
  while (!terminal()) {
    const std::int64_t remaining = deadline - now_millis();
    if (remaining <= 0) {
      break;
    }
    const int slice = static_cast<int>(std::min<std::int64_t>(remaining, 250));
    const auto event = events_->wait_for_event(slice);
    if (!event.has_value()) {
      continue;
    }
    collected.push_back(*event);
    if (now_millis() >= deadline) {
      break;
    }
  }
  return collected;
}

WorkStatus SessionWorkBackend::status(const WorkRef& ref) const {
  if (ref.id.rfind("sess_", 0) == 0) {
    return session_status(ref.id);
  }
  for (const auto& job : runtime_.jobs()) {
    if (job.id != ref.id) {
      continue;
    }
    WorkStatus work;
    work.state = work_state_from_job(job.state);
    work.summary = !job.summary.empty()
                       ? job.summary
                       : (!job.error.empty() ? job.error : work.state);
    work.report_status = parse_report_status(job.summary);
    const auto session = session_by_job_.find(ref.id);
    if (work.report_status.empty() && session != session_by_job_.end()) {
      work.report_status = session_status(session->second).report_status;
    }
    return work;
  }
  return session_status(ref.id);
}

WorkStatus SessionWorkBackend::session_status(const std::string& session_id) const {
  WorkStatus work;
  if (sessions_ == nullptr || session_id.empty()) {
    work.summary = "worker job not found";
    return work;
  }
  const SessionNodeInfo* node = sessions_->node(session_id);
  if (node == nullptr) {
    work.summary = "worker session not found";
    return work;
  }
  work.state = node->status;
  work.summary = node->purpose;
  const auto session = sessions_->session(session_id);
  if (session.has_value()) {
    const auto& entries = session->entries();
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
      if (it->type != session::EntryType::Message) {
        continue;
      }
      const std::string role = it->value.value("role", "");
      if (role != "assistant") {
        continue;
      }
      const std::string text = content_text(
          it->value.contains("content") ? it->value.at("content")
                                        : nlohmann::json());
      work.report_status = parse_report_status(text);
      if (!text.empty()) {
        work.summary = exec::truncate_utf8_head(text, 200);
      }
      break;
    }
  }
  return work;
}

}  // namespace kantoku::supervisor
