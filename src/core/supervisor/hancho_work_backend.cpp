#include "core/supervisor/hancho_work_backend.h"

#include <algorithm>
#include <cctype>

#include "core/exec/text.h"

namespace kantoku::supervisor {
namespace {

std::string first_string(const nlohmann::json& value,
                         const std::vector<const char*>& keys) {
  if (!value.is_object()) {
    return {};
  }
  for (const char* key : keys) {
    if (value.contains(key) && value.at(key).is_string()) {
      return value.at(key).get<std::string>();
    }
  }
  return {};
}

std::string extract_id(const nlohmann::json& value) {
  const std::string direct =
      first_string(value, {"id", "taskId", "jobId", "btId", "task_id"});
  if (!direct.empty()) {
    return direct;
  }
  for (const char* key : {"task", "job", "bt", "result"}) {
    if (value.contains(key)) {
      const std::string nested = extract_id(value.at(key));
      if (!nested.empty()) {
        return nested;
      }
    }
  }
  return {};
}

std::string compact_json(const nlohmann::json& value) {
  std::string text = value.dump();
  constexpr std::size_t kMaxBytes = 400;
  if (text.size() > kMaxBytes) {
    text = exec::truncate_utf8_head(text, kMaxBytes) + "...";
  }
  return text;
}

}  // namespace

HanchoWorkBackend::HanchoWorkBackend(hancho::HanchoBridge& bridge,
                                     hancho::HanchoCommandRunner runner)
    : bridge_(bridge), runner_(std::move(runner)) {}

WorkRef HanchoWorkBackend::dispatch(const DispatchRequest& request,
                                    std::string* error) {
  if (!bridge_.enabled()) {
    if (error != nullptr) {
      *error = "the Hancho bridge is not enabled";
    }
    return {};
  }
  if (!runner_) {
    if (error != nullptr) {
      *error = "hancho-cli is not configured";
    }
    return {};
  }

  hancho::HanchoClient client(runner_, bridge_.data_dir());
  const std::string title = request.title.empty() ? request.goal : request.title;
  if (title.empty() && request.task_ids.empty()) {
    if (error != nullptr) {
      *error = "hancho dispatch requires a title, goal or taskIds";
    }
    return {};
  }

  if (request.bt.empty() && request.queue.empty()) {
    if (error != nullptr) {
      *error =
          "hancho dispatch requires bt (behavior tree file) or queue (jobs "
          "file); write the definition under .hancho/ first";
    }
    return {};
  }

  std::string task_id = request.task_ids.empty() ? std::string()
                                                : request.task_ids.front();
  if (task_id.empty()) {
    hancho::HanchoError cli_error;
    const nlohmann::json created =
        client.call({"task", "create", "--title", title, "--intent",
                     request.goal.empty() ? title : request.goal},
                    30000, &cli_error);
    if (created.contains("ok") && created.at("ok").is_boolean() &&
        !created.at("ok").get<bool>()) {
      if (error != nullptr) {
        *error = cli_error.summary.empty() ? "hancho task creation failed"
                                          : cli_error.summary;
      }
      return {};
    }
    task_id = extract_id(created);
  }

  // hancho-cli submits work from a definition file: `bt start --file` for a
  // behavior tree, `taskqueue add --file` for a jobs file.
  std::vector<std::string> start_args;
  if (!request.bt.empty()) {
    start_args = {"bt", "start", "--file", request.bt};
  } else {
    start_args = {"taskqueue", "add", "--file", request.queue};
  }
  if (!task_id.empty()) {
    start_args.push_back("--task");
    start_args.push_back(task_id);
  }

  hancho::HanchoError start_error;
  const nlohmann::json started = client.call(start_args, 30000, &start_error);
  if (started.contains("ok") && started.at("ok").is_boolean() &&
      !started.at("ok").get<bool>()) {
    if (error != nullptr) {
      *error = start_error.summary.empty() ? "hancho job submission failed"
                                          : start_error.summary;
    }
    return {};
  }

  WorkRef ref;
  ref.backend = name();
  ref.id = extract_id(started);
  if (ref.id.empty()) {
    ref.id = task_id;
  }
  if (ref.id.empty()) {
    if (error != nullptr) {
      *error = "hancho returned no job or task id";
    }
    return {};
  }
  return ref;
}

std::vector<SupervisorEvent> HanchoWorkBackend::wait(
    const std::vector<WorkRef>& refs, int timeout_ms) {
  std::vector<SupervisorEvent> events;
  std::vector<std::string> ids;
  for (const auto& ref : refs) {
    if (!ref.id.empty()) {
      ids.push_back(ref.id);
    }
  }
  if (ids.empty()) {
    return events;
  }
  const hancho::HanchoWaitOutcome outcome =
      bridge_.wait_for_bt(ids, std::max(0, timeout_ms));
  if (!outcome.ok && !outcome.error.summary.empty()) {
    SupervisorEvent event;
    event.kind = SupervisorEventKind::JobFailed;
    event.id = ids.front();
    event.detail = outcome.error.summary;
    events.push_back(std::move(event));
    return events;
  }
  if (!outcome.lines.empty() || !outcome.state.empty()) {
    SupervisorEvent event;
    const bool failed = outcome.state == "failed" || outcome.state == "error";
    event.kind = failed ? SupervisorEventKind::JobFailed
                        : SupervisorEventKind::JobSucceeded;
    event.id = ids.front();
    event.detail = outcome.state;
    if (!outcome.lines.empty()) {
      event.detail += ": " + outcome.lines.back();
    }
    events.push_back(std::move(event));
  }
  return events;
}

WorkStatus HanchoWorkBackend::status(const WorkRef& ref) const {
  WorkStatus work;
  if (!bridge_.enabled()) {
    work.summary = "the Hancho bridge is not enabled";
    return work;
  }
  const nlohmann::json result = bridge_.query("bt", ref.id, "", 0);
  if (result.contains("ok") && result.at("ok").is_boolean() &&
      !result.at("ok").get<bool>()) {
    work.state = "failed";
    work.summary = compact_json(result);
    return work;
  }
  work.state = first_string(result, {"state", "status"});
  if (work.state.empty() && result.contains("bt") &&
      result.at("bt").is_object()) {
    work.state = first_string(result.at("bt"), {"state", "status"});
  }
  if (work.state.empty()) {
    work.state = "unknown";
  }
  std::string summary =
      first_string(result, {"summary", "report", "message", "detail"});
  if (summary.empty() && result.contains("bt") && result.at("bt").is_object()) {
    summary = first_string(result.at("bt"),
                           {"summary", "message", "lastEvent", "detail"});
  }
  if (summary.empty()) {
    summary = "state=" + work.state;
  }
  work.summary = summary;
  work.report_status = parse_report_status(summary);
  return work;
}

}  // namespace kantoku::supervisor
