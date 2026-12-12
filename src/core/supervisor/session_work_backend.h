#pragma once

#include <map>
#include <string>

#include "core/supervisor/runtime.h"
#include "core/supervisor/session_manager.h"
#include "core/supervisor/work_backend.h"

namespace kantoku::supervisor {

// Dispatches work to a worker session. The worker is created as a child
// session of the supervisor session through SessionManager (when one is
// available) and executed through the existing ISupervisorRuntime dispatch
// path; completion is observed through the runtime event source.
class SessionWorkBackend final : public IWorkBackend {
 public:
  SessionWorkBackend(ISupervisorRuntime& runtime,
                     SessionManager* sessions = nullptr,
                     IEventSource* events = nullptr);

  std::string name() const override { return "session"; }
  bool available() const override { return true; }

  WorkRef dispatch(const DispatchRequest& request, std::string* error) override;
  std::vector<SupervisorEvent> wait(const std::vector<WorkRef>& refs,
                                   int timeout_ms) override;
  WorkStatus status(const WorkRef& ref) const override;

 private:
  WorkStatus session_status(const std::string& session_id) const;

  ISupervisorRuntime& runtime_;
  SessionManager* sessions_ = nullptr;
  IEventSource* events_ = nullptr;
  std::map<std::string, std::string> session_by_job_;
};

}  // namespace kantoku::supervisor
