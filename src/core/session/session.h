#pragma once

#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::session {

enum class EntryType {
  Session,
  Message,
  ModelChange,
  HarnessChange,
  Compaction,
  BranchSummary,
  ProjectMove,
  ParentChange,
  SessionInput,
  SessionOutput,
  ContextEdit,
  TaskLink,
  Usage,
  Label,
  CommandSuggestion,
  CommandDecision,
  Unknown,
};

std::string_view entry_type_name(EntryType type);
EntryType entry_type_from_string(std::string_view name);

// One-to-one session <-> git worktree binding stored in the session header.
// The JSON keys follow the harness worktree data model (snake_case).
struct SessionWorktree {
  std::string session_id;
  // "worktree" (isolated worktree) or "standard" (parent repo / folder).
  std::string mode = "worktree";
  std::string repo_root;
  // Current working directory for the session (worktree path or repo root).
  std::string active_cwd;
  // Empty / null when the session is in standard mode.
  std::string worktree_path;
  std::string branch_name;
  std::string base_branch;
  std::string status = "active";
  std::string created_at;

  bool empty() const {
    return session_id.empty() && repo_root.empty() && worktree_path.empty() &&
           branch_name.empty() && active_cwd.empty();
  }
  bool uses_worktree() const {
    return mode == "worktree" && !worktree_path.empty();
  }
  nlohmann::json to_json() const;
  static SessionWorktree from_json(const nlohmann::json& value);
};

struct SessionHeader {
  int version = 1;
  std::string id;
  std::string title;
  std::string cwd;
  std::string createdAt;
  std::string projectId;
  std::string parentSessionId;
  // Default harness for the session (harness-switching spec §5.1). Optional:
  // old session files without it load fine and fall back to "coding".
  std::string harness;
  // Persisted active leaf id. Optional for backward compatibility: old files
  // without it fall back to the last entry in the file.
  std::string activeLeaf;
  std::vector<std::string> tags;
  // Optional 1:1 git worktree binding for this session.
  std::optional<SessionWorktree> worktree;

  nlohmann::json to_json() const;
  static SessionHeader from_json(const nlohmann::json& value);
};

struct SessionEntry {
  EntryType type = EntryType::Unknown;
  nlohmann::json value;

  std::string id() const;
  std::string parent_id() const;
  std::string timestamp() const;
  bool has_parent() const;

  static SessionEntry from_json(const nlohmann::json& value);
  nlohmann::json to_json() const { return value; }
};

struct ContextItem {
  std::string entryId;
  std::string type;
  nlohmann::json message;
};

struct UsageTotals {
  std::int64_t inputTokens = 0;
  std::int64_t outputTokens = 0;
  std::int64_t cacheReadTokens = 0;
  std::int64_t cacheWriteTokens = 0;
  double cost = 0.0;
  bool hasUsage = false;
  // True only when every contributing usage record explicitly reported cost.
  // If any record is missing cost, the aggregate cost is considered unknown.
  bool costKnown = false;

  std::int64_t total_tokens() const {
    return inputTokens + outputTokens + cacheReadTokens + cacheWriteTokens;
  }

  UsageTotals& operator+=(const UsageTotals& other);
  bool operator==(const UsageTotals& other) const;
  bool operator!=(const UsageTotals& other) const { return !(*this == other); }
};

std::filesystem::path sessions_directory(const std::filesystem::path& dataDir);
std::filesystem::path make_session_path(const std::filesystem::path& dataDir,
                                        const std::string& id);
// Session files stored for `directory` (virtual `<directory>/<name>.jsonl`
// paths backed by sessions.db). Imports and archives any legacy JSONL files
// that are still sitting in the directory first.
std::vector<std::filesystem::path> list_session_files(
    const std::filesystem::path& directory);
std::string make_session_id();
std::string iso8601_now();

class Session {
 public:
  Session() = default;
  explicit Session(SessionHeader header);

  const SessionHeader& header() const { return header_; }
  SessionHeader& header() { return header_; }

  const std::filesystem::path& path() const { return path_; }
  void set_path(std::filesystem::path path) { path_ = std::move(path); }

  static Session create(SessionHeader header);
  static Session create_in(const std::filesystem::path& dataDir,
                           std::string title, std::string cwd = {},
                           std::string projectId = {});
  static std::optional<Session> load(const std::filesystem::path& path,
                                     std::string* error = nullptr);

  bool save(const std::filesystem::path& path, std::string* error = nullptr);
  bool save(std::string* error = nullptr);
  bool append_to_file(const std::filesystem::path& path,
                      const SessionEntry& entry, std::string* error = nullptr) const;

  const std::vector<SessionEntry>& entries() const { return entries_; }
  const SessionEntry* find(const std::string& id) const;

  std::vector<std::string> path_to(const std::string& leafId) const;
  std::vector<std::string> children(const std::string& id) const;
  std::vector<std::string> leaves() const;
  bool is_ancestor(const std::string& ancestor, const std::string& node) const;

  std::string active_leaf() const;
  bool set_active_leaf(const std::string& id);
  bool branch(const std::string& fromId);
  void rewind(const std::string& id) { set_active_leaf(id); }

  std::string append_entry(nlohmann::json value, std::string* error = nullptr);

  std::string append_message(
      const std::string& role, const nlohmann::json& content,
      const std::string& model = {},
      const nlohmann::json& usage = nlohmann::json());
  std::string append_model_change(const std::string& model,
                                  const std::string& reasoning = {});
  std::string append_harness_change(const std::string& harness,
                                    const std::string& previous,
                                    const std::string& reason = {});
  std::string append_compaction(const std::string& summary,
                                const std::string& firstKeptEntryId,
                                std::int64_t tokensBefore = 0,
                                std::int64_t tokensAfter = 0);
  std::string append_branch_summary(const std::string& summary,
                                    const std::string& fromSession = {},
                                    const std::string& fromEntry = {});
  std::string append_context_edit(const std::string& targetId,
                                  const nlohmann::json& replacement,
                                  bool exclude = false);
  std::string append_usage(const nlohmann::json& usage,
                           const std::string& role = {});
  std::string append_agent_error(const std::string& message,
                                 const std::string& errorClass = {});
  std::string append_label(const std::string& targetId,
                           const std::string& note = {});
  std::string append_command_suggestion(const std::string& command,
                                        const std::string& cwd,
                                        const std::string& reason = {},
                                        const std::string& tool = {},
                                        bool requires_approval = false);
  std::string append_command_decision(const std::string& suggestion_id,
                                      const std::string& decision);
  std::string append_task_link(const std::string& action,
                               const std::string& taskId,
                               const std::string& note = {});
  std::string append_session_input(const std::string& content,
                                   const std::string& fromSession = {},
                                   const std::string& port = {},
                                   int version = 0,
                                   const nlohmann::json& extra = nlohmann::json());
  std::string append_session_output(const nlohmann::json& output,
                                    int version = 1);
  std::string append_project_move(const std::string& fromProject,
                                  const std::string& toProject,
                                  const std::string& actor = {});
  std::string append_parent_change(const std::string& fromParent,
                                   const std::string& toParent,
                                   const std::string& actor = {});

  std::vector<ContextItem> build_context(const std::string& leaf = {}) const;

  UsageTotals aggregate_usage() const;
  UsageTotals aggregate_branch_usage(const std::string& leaf = {}) const;

  Session fork_branch(const std::string& leaf = {},
                      const std::string& newSessionId = {}) const;
  bool fork_to_file(const std::filesystem::path& destination,
                    std::string* error = nullptr) const;

 private:
  std::string next_entry_id();
  SessionEntry prepare_entry(nlohmann::json value);
  // Parses a legacy one-file-per-session JSONL file (import only).
  static std::optional<Session> parse_legacy_file(
      const std::filesystem::path& path, std::string* error);

  // Lookup indexes over entries_. Entries are only appended, so the indexes
  // are rebuilt lazily whenever the entry count changes. Without them find()
  // and children() scan the whole session, and path walks become O(n^2).
  void ensure_index() const;

  SessionHeader header_;
  std::vector<SessionEntry> entries_;
  mutable std::unordered_map<std::string, std::size_t> indexById_;
  mutable std::unordered_map<std::string, std::vector<std::size_t>> indexChildren_;
  mutable std::size_t indexedCount_ = 0;
  std::string activeLeaf_;
  // The activeLeaf value currently present in the file header on disk (empty
  // for legacy append-only files). Used to decide whether an append must
  // rewrite the header to keep the persisted active leaf consistent.
  std::string persistedActiveLeaf_;
  std::filesystem::path path_;
  std::int64_t sequence_ = 1;
};

UsageTotals usage_from_json(const nlohmann::json& value);

// Effective harness for `leaf`: the nearest harness_change on the path from
// the leaf to the root, else the session header default, else "coding"
// (harness-switching spec §5.1). An empty leaf uses the active leaf.
std::string effective_harness(const Session& session,
                              const std::string& leaf = {});

}  // namespace kantoku::session
