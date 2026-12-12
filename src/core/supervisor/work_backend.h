#pragma once

#include <string>
#include <vector>

#include "core/supervisor/runtime.h"

namespace kantoku::supervisor {

// A handle to one unit of dispatched work (harness-switching spec §5.5).
struct WorkRef {
  std::string backend;  // "session" | "hancho"
  std::string id;       // job / task / behavior tree id
};

// Compact status projection.  Raw worker logs are never returned.
struct WorkStatus {
  std::string state = "unknown";  // queued/running/succeeded/failed/escalated
  std::string summary;
  std::string report_status;  // DONE | BLOCKED | FAILED
};

// Abstracts where supervisor work is dispatched: a worker session or a Hancho
// task/behavior tree.
class IWorkBackend {
 public:
  virtual ~IWorkBackend() = default;

  virtual std::string name() const = 0;
  virtual bool available() const = 0;
  virtual WorkRef dispatch(const DispatchRequest& request,
                           std::string* error) = 0;
  virtual std::vector<SupervisorEvent> wait(const std::vector<WorkRef>& refs,
                                           int timeout_ms) = 0;
  virtual WorkStatus status(const WorkRef& ref) const = 0;
};

// Parses the first line of the form "Status: DONE|BLOCKED|FAILED" from a
// worker report or final output. Returns an empty string when absent.
std::string parse_report_status(const std::string& text);

// Maps a worker job state onto the compact WorkStatus vocabulary.
std::string work_state_from_job(JobState state);

// Selects a backend by name. An empty request selects hancho when available,
// otherwise session. On failure returns nullptr and fills `error` with a
// message that lists the available backends.
IWorkBackend* select_work_backend(const std::vector<IWorkBackend*>& backends,
                                  const std::string& requested,
                                  std::string* error);

}  // namespace kantoku::supervisor
