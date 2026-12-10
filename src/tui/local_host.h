#pragma once

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/session/session.h"
#include "tui/host.h"
#include "tui/model.h"

namespace kantoku::tui {

struct TuiLaunchOptions {
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  std::string session;
  std::string model;
  bool demo = false;
};

struct LocalHostOptions {
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  std::string session_selector;
  std::string model;
  bool demo = false;
};

// Disk-backed host used by `kantoku-cli tui`: it loads the workspace's
// sessions, task store, escalations and pins, and applies the commands emitted
// by the UI back to those stores.
class LocalTuiHost : public TuiHost {
 public:
  explicit LocalTuiHost(LocalHostOptions options);

  bool initialize(std::string* error);
  void load(TuiModel& model);

  void refresh(TuiModel& model) override;
  void on_prompt(TuiModel& model, std::string_view text, bool steer) override;
  void on_command(TuiModel& model, const UiCommand& command) override;

  const std::filesystem::path& workspace() const { return workspace_; }
  const std::filesystem::path& data_dir() const { return data_dir_; }
  const std::string& current_session_id() const { return current_session_id_; }

 private:
  struct SessionRecord {
    SessionView view;
    std::filesystem::path path;
    std::filesystem::file_time_type modified{};
  };

  void rebuild(TuiModel& model);
  void scan_sessions();
  void load_current_session();
  void load_timeline_from_session();
  void load_tasks();
  void load_attention();
  void load_mcp();
  void load_models();
  void load_state();
  void save_state() const;
  void ensure_workspace_entries();
  void ensure_project_entries();
  void apply_pins_and_depths();
  void seed_demo();

  SessionRecord* find_record(const std::string& id);
  std::optional<kantoku::session::Session> load_session(
      const std::string& id, std::string* error = nullptr);

  void append_runtime(TuiModel& model, TimelineView entry);
  void set_pending_status(std::string status);

  LocalHostOptions options_;
  std::filesystem::path workspace_;
  std::filesystem::path data_dir_;
  std::string model_;
  std::string current_session_id_;
  std::string current_project_;

  std::vector<SessionRecord> sessions_;
  std::optional<kantoku::session::Session> current_;
  std::vector<TimelineView> session_timeline_;
  std::vector<TimelineView> runtime_timeline_;
  std::vector<AttentionView> attention_;
  std::vector<TaskView> tasks_;
  std::vector<McpServerView> mcp_;
  std::vector<WorkerView> workers_;
  std::vector<WorkspaceView> workspaces_;
  std::vector<ProjectView> projects_;
  std::vector<std::string> models_;

  std::set<std::string> pinned_workspaces_;
  std::set<std::string> pinned_projects_;
  std::set<std::string> pinned_sessions_;

  std::string pending_status_;
  bool dirty_ = true;
  bool reload_timeline_ = true;
};

}  // namespace kantoku::tui
