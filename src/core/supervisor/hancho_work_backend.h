#pragma once

#include <string>
#include <vector>

#include "core/hancho/hancho_bridge.h"
#include "core/hancho/hancho_client.h"
#include "core/supervisor/work_backend.h"

namespace kantoku::supervisor {

// Dispatches work to the Hancho backend: creates a Hancho task and starts a
// behavior tree or queue job through hancho-cli. Reads go through the existing
// HanchoBridge so status is always a compact projection, never raw logs.
class HanchoWorkBackend final : public IWorkBackend {
 public:
  HanchoWorkBackend(hancho::HanchoBridge& bridge,
                    hancho::HanchoCommandRunner runner);

  std::string name() const override { return "hancho"; }
  bool available() const override { return bridge_.enabled(); }

  WorkRef dispatch(const DispatchRequest& request, std::string* error) override;
  std::vector<SupervisorEvent> wait(const std::vector<WorkRef>& refs,
                                   int timeout_ms) override;
  WorkStatus status(const WorkRef& ref) const override;

 private:
  hancho::HanchoBridge& bridge_;
  hancho::HanchoCommandRunner runner_;
};

}  // namespace kantoku::supervisor
