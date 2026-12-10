#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::project {

// A Project is an optional partition of a Workspace (design §6.0).
struct Project {
  std::string id;
  std::string title;
  std::string goal;
  std::string status = "active";  // active | running | completed | archived
  bool pinned = false;
  int pinOrder = 0;
  std::vector<std::string> tasks;
  std::string createdAt;
  std::string updatedAt;

  nlohmann::json to_json() const;
  static Project from_json(const nlohmann::json& value);
  bool has_goal() const { return !goal.empty(); }
};

// CRUD for `<data-dir>/projects/<project-id>.json` (design §6.0.6).
class ProjectStore {
 public:
  explicit ProjectStore(std::filesystem::path data_dir);

  bool initialize(std::string* error = nullptr);
  std::filesystem::path directory() const;
  std::filesystem::path project_path(const std::string& id) const;

  std::vector<Project> list(std::string* error = nullptr) const;
  // Pinned projects first (pinOrder), then most recently updated.
  std::vector<Project> ordered(std::string* error = nullptr) const;
  std::optional<Project> get(const std::string& id,
                             std::string* error = nullptr) const;
  std::optional<Project> create(const std::string& title,
                               const std::string& goal = {},
                               std::string* error = nullptr,
                               const std::string& explicit_id = {});
  bool save(const Project& project, std::string* error = nullptr);
  bool update(const std::string& id, const nlohmann::json& fields,
              std::string* error = nullptr);
  bool merge(const std::string& source_id, const std::string& target_id,
             std::string* error = nullptr);
  bool archive(const std::string& id, std::string* error = nullptr);
  bool remove(const std::string& id, std::string* error = nullptr);
  bool set_pin(const std::string& id, bool pinned, int order = -1,
               std::string* error = nullptr);

  std::string next_id(std::string* error = nullptr) const;

 private:
  std::filesystem::path data_dir_;
};

// One entry of the user-wide `workspaces.json` file (design §6.0.5).
struct WorkspaceEntry {
  std::string path;
  bool pinned = false;
  int pinOrder = 0;
  std::string lastOpenedAt;

  nlohmann::json to_json() const;
  static WorkspaceEntry from_json(const nlohmann::json& value);
};

// Recent Workspaces and their pins.  Lives in the user config directory, not
// in a Workspace's `.kantoku/`, because it spans directories.
class WorkspaceRegistry {
 public:
  static constexpr std::size_t kMaxRecent = 20;

  explicit WorkspaceRegistry(std::filesystem::path file);

  // Uses `<config-dir>/workspaces.json`.
  static WorkspaceRegistry user_default();

  const std::filesystem::path& file() const { return file_; }
  bool load(std::string* error = nullptr);
  bool save(std::string* error = nullptr) const;

  std::vector<WorkspaceEntry> entries() const { return entries_; }
  // Pinned first (pinOrder), then by recency; unpinned recents capped at 20.
  std::vector<WorkspaceEntry> ordered() const;

  void record_open(const std::string& path);
  bool set_pin(const std::string& path, bool pinned, int order = -1);

 private:
  std::filesystem::path file_;
  std::vector<WorkspaceEntry> entries_;
  bool loaded_ = false;
};

}  // namespace kantoku::project
