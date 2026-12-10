#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kantoku::tui {

enum class SessionStatus { Idle, Working, NeedsAttention, Unread, Failed, Done };

std::string_view session_status_symbol(SessionStatus status);
std::string_view session_status_name(SessionStatus status);

struct SessionView {
  std::string id;
  std::string title;
  std::string project;
  std::string parent_id;
  SessionStatus status = SessionStatus::Idle;
  int unread = 0;
  bool pinned = false;
  bool current = false;
  int depth = 0;
};

enum class TimelineKind {
  User,
  Assistant,
  Supervisor,
  Tool,
  Notice,
  Escalation,
  Triage,
  System,
};

std::string_view timeline_kind_name(TimelineKind kind);

struct TimelineView {
  TimelineKind kind = TimelineKind::Notice;
  std::string title;
  std::string body;
  std::string meta;
  std::string source_id;
  bool folded = false;
  bool expanded = false;
};

struct TaskView {
  std::string id;
  std::string title;
  std::string status;
  int done = 0;
  int total = 0;
  std::string detail;
};

struct AttentionView {
  enum class Kind { Escalation, Triage };
  Kind kind = Kind::Escalation;
  std::string id;
  std::string task_id;
  std::string summary;
  std::string detail;
  std::string status = "open";
};

struct McpServerView {
  std::string name;
  std::string status;
  int tools = 0;
  bool enabled = true;
};

struct WorkerView {
  std::string name;
  std::string model;
  std::string status;
  long tokens = 0;
};

struct WorkspaceView {
  std::string path;
  bool pinned = false;
  bool current = false;
};

struct ProjectView {
  std::string id;
  std::string name;
  std::string goal;
  bool pinned = false;
  int sessions = 0;
};

struct HeaderView {
  std::string workspace;
  std::string project;
  std::string model;
  std::string mode = "Supervise";
  long supervisor_tokens = 0;
  long worker_tokens = 0;
  double cache_rate = 0.0;
  long context_used = 0;
  long context_limit = 0;
};

struct TuiModel {
  HeaderView header;
  std::vector<WorkspaceView> workspaces;
  std::vector<ProjectView> projects;
  std::vector<SessionView> sessions;
  std::vector<TimelineView> timeline;
  std::vector<TaskView> tasks;
  std::vector<AttentionView> attention;
  std::vector<McpServerView> mcp_servers;
  std::vector<WorkerView> workers;
  std::vector<std::string> models;
  std::string status;
};

int unread_session_count(const TuiModel& model);
int attention_session_count(const TuiModel& model);
int open_attention_count(const TuiModel& model);
const SessionView* current_session(const TuiModel& model);
SessionView* current_session(TuiModel& model);

std::string format_token_count(long tokens);
std::string format_percent(double rate);
std::string trim_copy(std::string_view text);
std::string lower_copy(std::string_view text);

}  // namespace kantoku::tui
