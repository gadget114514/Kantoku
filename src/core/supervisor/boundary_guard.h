#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kantoku::supervisor {

// Structural brake against the supervisor turning into a worker (design §8.3).
struct ExecGuardOptions {
  int default_timeout_ms = 15000;
  int max_timeout_ms = 30000;
  int max_consecutive_investigation = 4;
};

struct ExecVerdict {
  bool allowed = true;
  int effective_timeout_ms = 15000;
  std::string error_class;
  std::string reason;
  std::vector<std::string> next_actions;
  std::string note;
};

// Classifies exec commands as read-only investigation and enforces the
// timeout cap plus the consecutive read/exec budget.
class SupervisorBoundaryGuard {
 public:
  explicit SupervisorBoundaryGuard(ExecGuardOptions options = {});

  ExecVerdict inspect_exec(std::string_view command,
                           int requested_timeout_ms = 0) const;

  // Returns false once the consecutive investigation budget is exceeded.
  bool record_investigation();
  void record_productive();
  int consecutive_investigation() const { return consecutive_; }
  bool over_investigation_limit() const;

  const ExecGuardOptions& options() const { return options_; }

 private:
  ExecGuardOptions options_;
  int consecutive_ = 0;
};

// True when the command is read-only investigation (no writes, builds,
// package installs or destructive operations).
bool is_read_only_command(std::string_view command, std::string* reason = nullptr);

}  // namespace kantoku::supervisor
