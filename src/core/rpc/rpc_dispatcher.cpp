#include "core/rpc/rpc_dispatcher.h"

#include "core/fs/file_browser.h"

#ifndef KANTOKU_VERSION
#define KANTOKU_VERSION "0.0.0"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>

#include "core/exec/json_utf8.h"
#include "core/exec/process.h"
#include "core/exec/text.h"
#include "core/git/worktree.h"
#include "core/agent/context_assembler.h"
#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_manager.h"
#include "core/recall/recall.h"
#include "core/session/session_store.h"
#include "core/rpc/rpc_catalog.h"
#include "core/rpc/rpc_util.h"
#include "core/secrets/key_store.h"
#include "core/secrets/provider_keys.h"
#include "core/supervisor/runtime.h"
#include "core/tools/builtin_tools.h"

namespace kantoku::rpc {
namespace {

namespace project = kantoku::project;
namespace session = kantoku::session;
namespace supervisor = kantoku::supervisor;
namespace task = kantoku::task;

// Holds the dispatcher's state lock and reports how long the request waited
// for it and how long it held it, when either reaches kLockLogMs.
constexpr std::int64_t kLockLogMs = 5;

class StateLock {
 public:
  StateLock(std::mutex& mutex, const RpcDispatcher::LockObserver& observer,
            const char* method)
      : observer_(observer), method_(method) {
    const auto requested = std::chrono::steady_clock::now();
    lock_ = std::unique_lock<std::mutex>(mutex);
    acquired_ = std::chrono::steady_clock::now();
    waitMs_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                  acquired_ - requested)
                  .count();
  }
  StateLock(const StateLock&) = delete;
  StateLock& operator=(const StateLock&) = delete;

  ~StateLock() {
    lock_.unlock();
    const std::int64_t holdMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - acquired_)
            .count();
    if (observer_ && (waitMs_ >= kLockLogMs || holdMs >= kLockLogMs)) {
      observer_(method_, waitMs_, holdMs);
    }
  }

 private:
  std::unique_lock<std::mutex> lock_;
  const RpcDispatcher::LockObserver& observer_;
  const char* method_;
  std::chrono::steady_clock::time_point acquired_{};
  std::int64_t waitMs_ = 0;
};

struct RpcFailure {
  RpcError error;
};

[[noreturn]] void fail(ErrorCode code, std::string message,
                       nlohmann::json data = nullptr) {
  RpcFailure failure;
  failure.error.code = error_code_value(code);
  failure.error.message = std::move(message);
  failure.error.data = std::move(data);
  throw failure;
}

std::string command_decision_key(const std::string& session_id,
                                 const std::string& suggestion_id) {
  return session_id + "\x1f" + suggestion_id;
}

std::string require_string(const nlohmann::json& params, const char* key) {
  const auto value = param_optional_string(params, key);
  if (!value.has_value() || value->empty()) {
    fail(ErrorCode::InvalidParams,
         std::string("missing required string parameter: ") + key);
  }
  return *value;
}

int require_int(const nlohmann::json& params, const char* key) {
  if (!params.is_object() || !params.contains(key) ||
      !params.at(key).is_number_integer()) {
    fail(ErrorCode::InvalidParams,
         std::string("missing required integer parameter: ") + key);
  }
  return params.at(key).get<int>();
}

nlohmann::json status_usage_json(const session::UsageTotals& totals) {
  return usage_totals_to_json(totals);
}

nlohmann::json port_value_json(const project::PortValue& value) {
  return {{"version", value.version},
          {"value", value.value},
          {"updatedAt", value.updatedAt}};
}

nlohmann::json received_input_json(const project::ReceivedInput& input) {
  nlohmann::json value = {{"fromSession", input.fromSession},
                          {"port", input.port},
                          {"version", input.version},
                          {"value", input.value},
                          {"at", input.at}};
  if (!input.attachments.empty()) {
    value["attachments"] = input.attachments;
  }
  return value;
}

std::string session_content_text(const nlohmann::json& value) {
  if (value.is_string()) {
    return value.get<std::string>();
  }
  if (value.is_array()) {
    std::string out;
    for (const auto& item : value) {
      std::string piece;
      if (item.is_string()) {
        piece = item.get<std::string>();
      } else if (item.is_object()) {
        for (const char* key : {"text", "content"}) {
          if (item.contains(key) && item.at(key).is_string()) {
            piece = item.at(key).get<std::string>();
            break;
          }
        }
      }
      if (piece.empty()) {
        continue;
      }
      if (!out.empty()) {
        out.push_back(' ');
      }
      out += piece;
    }
    return out;
  }
  if (value.is_object()) {
    for (const char* key : {"text", "content", "summary", "note", "message"}) {
      if (value.contains(key)) {
        const std::string nested = session_content_text(value.at(key));
        if (!nested.empty()) {
          return nested;
        }
      }
    }
  }
  return {};
}

std::string session_preview_text(const std::string& text,
                                 std::size_t max_length = 120) {
  std::string collapsed;
  bool pending_space = false;
  for (const char c : text) {
    if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
      pending_space = !collapsed.empty();
      continue;
    }
    if (pending_space) {
      collapsed.push_back(' ');
      pending_space = false;
    }
    collapsed.push_back(c);
  }
  if (collapsed.size() > max_length) {
    collapsed.resize(max_length);
    collapsed += "...";
  }
  return collapsed;
}

nlohmann::json session_leaves_json(const session::Session& loaded) {
  const std::string active = loaded.active_leaf();
  nlohmann::json leaves = nlohmann::json::array();
  for (const auto& leaf_id : loaded.leaves()) {
    const session::SessionEntry* leaf_entry = loaded.find(leaf_id);
    if (leaf_entry == nullptr) {
      continue;
    }
    const std::vector<std::string> path = loaded.path_to(leaf_id);
    int message_count = 0;
    const session::SessionEntry* last_message = nullptr;
    std::string label;
    for (const auto& id : path) {
      const session::SessionEntry* entry = loaded.find(id);
      if (entry == nullptr) {
        continue;
      }
      if (entry->type == session::EntryType::Message) {
        ++message_count;
        last_message = entry;
      } else if (entry->type == session::EntryType::Label) {
        const auto note = entry->value.find("note");
        if (note != entry->value.end() && note->is_string() &&
            !note->get<std::string>().empty()) {
          label = note->get<std::string>();
        }
      }
    }
    std::string role;
    std::string preview;
    if (last_message != nullptr) {
      role = last_message->value.value("role", std::string());
      if (last_message->value.contains("content")) {
        preview = session_preview_text(
            session_content_text(last_message->value.at("content")));
      }
    }
    if (preview.empty() && leaf_entry->value.contains("content")) {
      preview = session_preview_text(
          session_content_text(leaf_entry->value.at("content")));
    }
    if (preview.empty() && leaf_entry->value.contains("note") &&
        leaf_entry->value.at("note").is_string()) {
      preview = session_preview_text(
          leaf_entry->value.at("note").get<std::string>());
    }
    if (role.empty()) {
      role = leaf_entry->value.value("role", std::string());
    }
    nlohmann::json parent = leaf_entry->parent_id().empty()
                                ? nlohmann::json(nullptr)
                                : nlohmann::json(leaf_entry->parent_id());
    leaves.push_back({{"entryId", leaf_id},
                      {"isActive", leaf_id == active},
                      {"parentId", std::move(parent)},
                      {"ts", leaf_entry->timestamp()},
                      {"role", std::move(role)},
                      {"preview", std::move(preview)},
                      {"label", std::move(label)},
                      {"messageCount", message_count},
                      {"path", path}});
  }
  return leaves;
}

nlohmann::json session_branch_points_json(const session::Session& loaded) {
  nlohmann::json points = nlohmann::json::object();
  const std::vector<std::string> path = loaded.path_to(loaded.active_leaf());
  for (std::size_t i = 0; i < path.size(); ++i) {
    const std::string& id = path[i];
    const std::vector<std::string> child_ids = loaded.children(id);
    if (child_ids.size() <= 1) {
      continue;
    }
    int active_child_index = 0;
    if (i + 1 < path.size()) {
      const auto found =
          std::find(child_ids.begin(), child_ids.end(), path[i + 1]);
      if (found != child_ids.end()) {
        active_child_index =
            static_cast<int>(std::distance(child_ids.begin(), found));
      }
    }
    points[id] = {{"children", child_ids},
                  {"activeChildIndex", active_child_index}};
  }
  return points;
}

// The tree shape of a stored session (see session::store_graph). It answers the
// same questions as session::Session for leaves, paths and children, so the
// leaf and branch summaries can be built without parsing every entry.
class StoredSessionGraph {
 public:
  StoredSessionGraph(std::vector<session::GraphRow> rows, std::string stored_leaf)
      : rows_(std::move(rows)), stored_leaf_(std::move(stored_leaf)) {
    for (std::size_t i = 0; i < rows_.size(); ++i) {
      // First occurrence wins, as in Session::ensure_index.
      index_.emplace(rows_[i].entryId, i);
      children_[rows_[i].parentId].push_back(i);
    }
  }

  const session::GraphRow* find(const std::string& id) const {
    if (id.empty()) {
      return nullptr;
    }
    const auto found = index_.find(id);
    return found == index_.end() ? nullptr : &rows_[found->second];
  }

  std::vector<std::string> path_to(const std::string& leaf) const {
    std::vector<std::string> result;
    std::unordered_set<std::string> seen;
    std::string current = leaf;
    while (!current.empty()) {
      const session::GraphRow* row = find(current);
      if (row == nullptr || !seen.insert(current).second) {
        break;
      }
      result.push_back(current);
      current = row->parentId;
    }
    std::reverse(result.begin(), result.end());
    return result;
  }

  std::vector<std::string> children(const std::string& id) const {
    std::vector<std::string> result;
    const auto found = children_.find(id);
    if (found == children_.end()) {
      return result;
    }
    result.reserve(found->second.size());
    for (const std::size_t index : found->second) {
      result.push_back(rows_[index].entryId);
    }
    return result;
  }

  std::vector<std::string> leaves() const {
    std::unordered_set<std::string> parents;
    for (const auto& row : rows_) {
      if (!row.parentId.empty()) {
        parents.insert(row.parentId);
      }
    }
    std::vector<std::string> result;
    for (const auto& row : rows_) {
      if (parents.find(row.entryId) == parents.end()) {
        result.push_back(row.entryId);
      }
    }
    return result;
  }

  // Same rule as Session::active_leaf.
  std::string active_leaf() const {
    if (!stored_leaf_.empty() && find(stored_leaf_) != nullptr) {
      return stored_leaf_;
    }
    if (rows_.empty()) {
      return {};
    }
    return rows_.back().entryId;
  }

  std::size_t size() const { return rows_.size(); }

 private:
  std::vector<session::GraphRow> rows_;
  std::string stored_leaf_;
  std::unordered_map<std::string, std::size_t> index_;
  std::unordered_map<std::string, std::vector<std::size_t>> children_;
};

// Leaves and branch points of a stored session. Same output as
// session_leaves_json and session_branch_points_json, but it reads only the
// bodies of the leaves, their last messages and the label entries.
struct StoredSessionSummary {
  nlohmann::json leaves = nlohmann::json::array();
  nlohmann::json branchPoints = nlohmann::json::object();
  std::string activeLeaf;
  std::size_t leafCount = 0;
};

bool summarize_stored_session(const std::filesystem::path& path,
                              const StoredSessionGraph& graph,
                              StoredSessionSummary* summary,
                              std::string* error) {
  summary->activeLeaf = graph.active_leaf();
  const std::vector<std::string> leaf_ids = graph.leaves();
  summary->leafCount = leaf_ids.size();

  struct LeafPlan {
    std::string id;
    std::vector<std::string> path;
    std::string lastMessage;
    int messageCount = 0;
  };
  std::vector<LeafPlan> plans;
  std::vector<std::string> wanted = leaf_ids;
  for (const auto& leaf : leaf_ids) {
    if (graph.find(leaf) == nullptr) {
      continue;
    }
    LeafPlan plan;
    plan.id = leaf;
    plan.path = graph.path_to(leaf);
    for (const auto& id : plan.path) {
      const session::GraphRow* row = graph.find(id);
      if (row != nullptr && row->type == "message") {
        ++plan.messageCount;
        plan.lastMessage = id;
      }
    }
    if (!plan.lastMessage.empty()) {
      wanted.push_back(plan.lastMessage);
    }
    plans.push_back(std::move(plan));
  }

  std::unordered_map<std::string, nlohmann::json> bodies;
  if (!session::store_bodies(path, wanted, {"label"}, &bodies, error)) {
    return false;
  }
  const auto body_of = [&bodies](const std::string& id) -> const nlohmann::json& {
    static const nlohmann::json kEmpty = nlohmann::json::object();
    const auto found = bodies.find(id);
    return found == bodies.end() ? kEmpty : found->second;
  };

  nlohmann::json leaves = nlohmann::json::array();
  for (const auto& plan : plans) {
    std::string label;
    for (const auto& id : plan.path) {
      const session::GraphRow* row = graph.find(id);
      if (row == nullptr || row->type != "label") {
        continue;
      }
      const nlohmann::json& body = body_of(id);
      const auto note = body.find("note");
      if (note != body.end() && note->is_string() &&
          !note->get<std::string>().empty()) {
        label = note->get<std::string>();
      }
    }
    std::string role;
    std::string preview;
    if (!plan.lastMessage.empty()) {
      const nlohmann::json& last = body_of(plan.lastMessage);
      role = last.value("role", std::string());
      if (last.contains("content")) {
        preview = session_preview_text(session_content_text(last.at("content")));
      }
    }
    const nlohmann::json& leaf_body = body_of(plan.id);
    if (preview.empty() && leaf_body.contains("content")) {
      preview = session_preview_text(
          session_content_text(leaf_body.at("content")));
    }
    if (preview.empty() && leaf_body.contains("note") &&
        leaf_body.at("note").is_string()) {
      preview = session_preview_text(
          leaf_body.at("note").get<std::string>());
    }
    if (role.empty()) {
      role = leaf_body.value("role", std::string());
    }
    const session::GraphRow* leaf_row = graph.find(plan.id);
    nlohmann::json parent = leaf_row->parentId.empty()
                                ? nlohmann::json(nullptr)
                                : nlohmann::json(leaf_row->parentId);
    std::string ts;
    if (leaf_body.contains("ts") && leaf_body.at("ts").is_string()) {
      ts = leaf_body.at("ts").get<std::string>();
    }
    leaves.push_back({{"entryId", plan.id},
                      {"isActive", plan.id == summary->activeLeaf},
                      {"parentId", std::move(parent)},
                      {"ts", std::move(ts)},
                      {"role", std::move(role)},
                      {"preview", std::move(preview)},
                      {"label", std::move(label)},
                      {"messageCount", plan.messageCount},
                      {"path", plan.path}});
  }
  summary->leaves = std::move(leaves);

  nlohmann::json points = nlohmann::json::object();
  const std::vector<std::string> active_path = graph.path_to(summary->activeLeaf);
  for (std::size_t i = 0; i < active_path.size(); ++i) {
    const std::string& id = active_path[i];
    const std::vector<std::string> child_ids = graph.children(id);
    if (child_ids.size() <= 1) {
      continue;
    }
    int active_child_index = 0;
    if (i + 1 < active_path.size()) {
      const auto found =
          std::find(child_ids.begin(), child_ids.end(), active_path[i + 1]);
      if (found != child_ids.end()) {
        active_child_index =
            static_cast<int>(std::distance(child_ids.begin(), found));
      }
    }
    points[id] = {{"children", child_ids},
                  {"activeChildIndex", active_child_index}};
  }
  summary->branchPoints = std::move(points);
  return true;
}

nlohmann::json session_info_json(const supervisor::SessionNodeInfo& info,
                                 const project::WorkspaceGraph& graph) {
  std::string project_id = graph.project_of(info.id);
  if (project_id.empty()) {
    project_id = info.project_id;
  }
  nlohmann::json value = {
      {"sessionId", info.id},
      {"parentSessionId", info.parent_id},
      {"projectId", project_id},
      {"purpose", info.purpose},
      {"taskIds", info.task_ids},
      {"scope", info.scope},
      {"addedBy", info.added_by},
      {"depth", info.depth},
      {"status", info.status},
      {"path", info.path},
      {"outputVersion", info.output_version},
      {"lastSeenOutputVersion", info.last_seen_output_version},
      {"inputPorts", info.input_ports},
      {"outputPorts", info.output_ports},
      {"children", info.children},
      {"unread", info.unread},
      {"attention", info.attention},
      {"statusSymbol", graph.status_symbol(info.id)},
      {"statusLabel", graph.status_label(info.id)},
  };
  return value;
}

nlohmann::json task_status_transition(task::TaskStore& store,
                                      const std::string& id,
                                      task::TaskStatus status,
                                      const std::string& actor,
                                      const std::string& reason) {
  std::string error;
  if (!store.set_status(id, status, &error, actor, reason)) {
    fail(ErrorCode::Conflict,
         error.empty() ? "invalid task status transition" : error,
         {{"taskId", id}, {"status", std::string(task::to_string(status))}});
  }
  return {{"taskId", id}, {"status", std::string(task::to_string(status))}};
}

std::string next_task_id(task::TaskStore& store) {
  int maximum = 0;
  for (const auto& item : store.list_tasks(nullptr)) {
    if (item.id.rfind("T-", 0) != 0) {
      continue;
    }
    try {
      maximum = std::max(maximum, std::stoi(item.id.substr(2)));
    } catch (const std::exception&) {
      continue;
    }
  }
  return "T-" + std::to_string(maximum + 1);
}

std::string session_status_name(const std::string& status) {
  if (status == "active" || status == "idle" || status == "dormant" ||
      status == "archived") {
    return status;
  }
  return {};
}

const char* write_permission_name(harness::WritePermission value) {
  switch (value) {
    case harness::WritePermission::None:
      return "none";
    case harness::WritePermission::Scoped:
      return "scoped";
    case harness::WritePermission::Session:
      return "session";
  }
  return "session";
}

const char* exec_permission_name(harness::ExecPermission value) {
  switch (value) {
    case harness::ExecPermission::None:
      return "none";
    case harness::ExecPermission::ReadOnly:
      return "read_only";
    case harness::ExecPermission::Full:
      return "full";
  }
  return "full";
}

nlohmann::json task_totals_json(const std::vector<task::Task>& tasks) {
  std::map<std::string, int> by_status;
  int open = 0;
  for (const auto& item : tasks) {
    ++by_status[std::string(task::to_string(item.status))];
    if (!task::is_terminal(item.status)) {
      ++open;
    }
  }
  return {{"count", tasks.size()}, {"open", open}, {"byStatus", by_status}};
}

}  // namespace

// ---------------------------------------------------------------------------
// PTY service (backs the pty.* methods)
// ---------------------------------------------------------------------------

namespace {

struct RpcPtyInfo {
  std::string id;
  std::string command;
  std::string session_id;
  std::int64_t created_at = 0;
  std::uint64_t seq = 0;
  int columns = 80;
  int rows = 24;
  bool running = false;
  bool attached = false;
  bool exited = false;
  int exit_code = -1;
};

std::int64_t pty_now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

nlohmann::json pty_info_json(const RpcPtyInfo& info) {
  return {{"ptyId", info.id},
          {"command", info.command},
          {"sessionId", info.session_id},
          {"createdAt", info.created_at},
          {"seq", info.seq},
          {"columns", info.columns},
          {"rows", info.rows},
          {"running", info.running},
          {"attached", info.attached},
          {"exited", info.exited},
          {"exitCode", info.exit_code}};
}

std::string pty_base64_encode(std::string_view bytes) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 3 <= bytes.size()) {
    const unsigned int value =
        (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i])) << 16) |
        (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i + 1])) << 8) |
        static_cast<unsigned int>(static_cast<unsigned char>(bytes[i + 2]));
    out.push_back(kTable[(value >> 18) & 0x3F]);
    out.push_back(kTable[(value >> 12) & 0x3F]);
    out.push_back(kTable[(value >> 6) & 0x3F]);
    out.push_back(kTable[value & 0x3F]);
    i += 3;
  }
  const std::size_t remaining = bytes.size() - i;
  if (remaining == 1) {
    const unsigned int value =
        static_cast<unsigned int>(static_cast<unsigned char>(bytes[i])) << 16;
    out.push_back(kTable[(value >> 18) & 0x3F]);
    out.push_back(kTable[(value >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (remaining == 2) {
    const unsigned int value =
        (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i])) << 16) |
        (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i + 1])) << 8);
    out.push_back(kTable[(value >> 18) & 0x3F]);
    out.push_back(kTable[(value >> 12) & 0x3F]);
    out.push_back(kTable[(value >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

}  // namespace

// Owns the PTY sessions of one dispatcher and pumps their output into
// `pty.output` / `pty.exit` event notifications.  A single poll thread drains
// every host; output is only streamed while a viewer is attached because the
// backend keeps buffering for later snapshots.
class RpcPtyService {
 public:
  using EventSink =
      std::function<void(const std::string& type, nlohmann::json params)>;

  RpcPtyService(PtyHostFactory factory, EventSink sink)
      : factory_(std::move(factory)), sink_(std::move(sink)) {
    if (factory_) {
      thread_ = std::thread([this] { run(); });
    }
  }

  ~RpcPtyService() { stop(); }

  RpcPtyService(const RpcPtyService&) = delete;
  RpcPtyService& operator=(const RpcPtyService&) = delete;

  bool available() const { return static_cast<bool>(factory_); }

  static constexpr std::size_t kMaxPtysPerWorkspace = 16;

  std::string spawn(const PtyLaunchOptions& options,
                    const std::string& session_id, std::string* error,
                    bool reuse = false, bool* out_reused = nullptr) {
    if (out_reused != nullptr) {
      *out_reused = false;
    }
    if (!factory_) {
      if (error != nullptr) {
        *error = "PTY backend is not available in this build";
      }
      return {};
    }
    std::string reserved_id;
    std::vector<std::shared_ptr<Entry>> stale;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (!it->second) {
          it = entries_.erase(it);
          continue;
        }
        if (it->second->host && it->second->host->running()) {
          if (reuse) {
            if (out_reused != nullptr) {
              *out_reused = true;
            }
            return it->first;
          }
          ++it;
          continue;
        }
        // Keep exited entries only if we have room; otherwise prune them.
        if (entries_.size() + pending_spawns_ >= kMaxPtysPerWorkspace) {
          stale.push_back(it->second);
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
      if (entries_.size() + pending_spawns_ >= kMaxPtysPerWorkspace) {
        if (error != nullptr) {
          *error = "maximum number of PTYs per workspace reached";
        }
        return {};
      }
      reserved_id = "pty-" + std::to_string(++next_id_);
      ++pending_spawns_;
    }
    stale.clear();

    bool reservation_active = true;
    const auto release_reservation = [&]() {
      if (!reservation_active) {
        return;
      }
      reservation_active = false;
      std::lock_guard<std::mutex> lock(mutex_);
      if (pending_spawns_ > 0) {
        --pending_spawns_;
      }
    };

    std::unique_ptr<IPtyHost> host;
    try {
      host = factory_();
    } catch (const std::exception& failure) {
      release_reservation();
      if (error != nullptr) {
        *error = failure.what();
      }
      return {};
    }
    if (!host) {
      release_reservation();
      if (error != nullptr) {
        *error = "PTY backend could not create a terminal";
      }
      return {};
    }
    PtyLaunchOptions launch_options = options;
    launch_options.enable_vt_buffer = false;
    std::string start_error;
    if (!host->start(launch_options, &start_error)) {
      release_reservation();
      if (error != nullptr) {
        *error = start_error.empty() ? "failed to start PTY" : start_error;
      }
      return {};
    }
    // Streaming is opt-in through pty.attach.
    host->detach();

    auto entry = std::make_shared<Entry>();
    entry->id = reserved_id;
    entry->command = options.command;
    entry->session_id = session_id;
    entry->created_at = pty_now_ms();
    entry->columns = options.size.columns;
    entry->rows = options.size.rows;
    entry->host = std::move(host);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (reservation_active && pending_spawns_ > 0) {
        --pending_spawns_;
        reservation_active = false;
      }
      entries_[reserved_id] = entry;
    }
    wakeup_.notify_all();
    return reserved_id;
  }

  bool write(const std::string& id, std::string_view data, std::string* error) {
    const auto entry = find(id, error);
    if (!entry) {
      return false;
    }
    if (!entry->host->write(data)) {
      if (error != nullptr) {
        *error = "PTY is not running: " + id;
      }
      return false;
    }
    return true;
  }

  // Sends a shell command to every live PTY owned by a session (used when a
  // session switches between standard and worktree working directories).
  // Explicit non-shell commands are skipped so we never type a `cd` command
  // into an editor/REPL started as the PTY command.
  bool send_to_session(const std::string& session_id, std::string_view data) {
    std::vector<std::shared_ptr<Entry>> targets;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& [id, entry] : entries_) {
        (void)id;
        if (entry && entry->session_id == session_id && entry->host &&
            entry->host->running() && entry->command.empty()) {
          targets.push_back(entry);
        }
      }
    }
    bool sent = false;
    for (const auto& entry : targets) {
      if (entry && entry->host && entry->host->write(data)) {
        sent = true;
      }
    }
    return sent;
  }

  bool resize(const std::string& id, PtySize size, std::string* error) {
    const auto entry = find(id, error);
    if (!entry) {
      return false;
    }
    const PtySize clamped{std::clamp(size.columns, 20, 500),
                          std::clamp(size.rows, 5, 200)};
    if (!entry->host->resize(clamped)) {
      if (error != nullptr) {
        *error = "PTY is not running: " + id;
      }
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entry->columns = clamped.columns;
    entry->rows = clamped.rows;
    return true;
  }

  bool attach(const std::string& id, std::string* replay,
              std::uint64_t* seq, int* columns, int* rows, bool* running,
              bool* history_truncated, std::string* error) {
    const auto entry = find(id, error);
    if (!entry) {
      return false;
    }
    entry->host->attach();
    std::lock_guard<std::mutex> lock(mutex_);
    if (seq != nullptr) {
      *seq = entry->seq;
    }
    if (columns != nullptr) {
      *columns = entry->columns;
    }
    if (rows != nullptr) {
      *rows = entry->rows;
    }
    if (running != nullptr) {
      *running = entry->host->running();
    }
    if (history_truncated != nullptr) {
      *history_truncated = entry->history_truncated;
    }
    if (replay != nullptr) {
      replay->clear();
      replay->reserve(entry->history_bytes);
      for (const auto& chunk : entry->history_chunks) {
        replay->append(chunk);
      }
    }
    return true;
  }

  bool detach(const std::string& id, std::string* error) {
    const auto entry = find(id, error);
    if (!entry) {
      return false;
    }
    entry->host->detach();
    return true;
  }

  bool kill(const std::string& id, int exit_code, std::string* error) {
    std::shared_ptr<Entry> entry;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = entries_.find(id);
      if (it == entries_.end() || !it->second) {
        if (error != nullptr) {
          *error = "PTY not found: " + id;
        }
        return false;
      }
      entry = it->second;
      entries_.erase(it);
    }
    if (entry->host->running()) {
      entry->host->kill(exit_code);
    }
    bool emit = false;
    std::uint64_t seq = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!entry->exit_emitted) {
        entry->exit_emitted = true;
        entry->exit_code = exit_code;
        seq = ++entry->seq;
        emit = true;
      }
    }
    if (emit && sink_) {
      sink_("pty.exit", {{"ptyId", id},
                         {"sessionId", entry->session_id},
                         {"seq", seq},
                         {"exitCode", exit_code},
                         {"killed", true}});
    }
    return true;
  }

  std::vector<RpcPtyInfo> list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<RpcPtyInfo> result;
    result.reserve(entries_.size());
    for (const auto& item : entries_) {
      if (!item.second) {
        continue;
      }
      result.push_back(info_of(*item.second));
    }
    return result;
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_) {
        return;
      }
      stop_ = true;
    }
    wakeup_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
    std::map<std::string, std::shared_ptr<Entry>> entries;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      entries.swap(entries_);
    }
    // Host destructors (and their process cleanup) run outside the lock.
  }

 private:
  struct Entry {
    std::string id;
    std::string command;
    std::string session_id;
    std::int64_t created_at = 0;
    std::uint64_t seq = 0;
    int columns = 80;
    int rows = 24;
    // Raw PTY byte stream kept for re-attaching a fresh xterm.js frontend.
    // Chunks are dropped oldest-first once the cap is exceeded.
    std::deque<std::string> history_chunks;
    std::size_t history_bytes = 0;
    bool history_truncated = false;
    bool exit_emitted = false;
    int exit_code = -1;
    std::unique_ptr<IPtyHost> host;
  };

  static constexpr std::size_t kHistoryLimit = 1024 * 1024;

  static void append_history(Entry& entry, const std::string& data) {
    if (data.empty()) {
      return;
    }
    entry.history_chunks.push_back(data);
    entry.history_bytes += data.size();
    while (entry.history_bytes > kHistoryLimit && !entry.history_chunks.empty()) {
      const std::size_t excess = entry.history_bytes - kHistoryLimit;
      std::string& front = entry.history_chunks.front();
      if (front.size() <= excess) {
        entry.history_bytes -= front.size();
        entry.history_chunks.pop_front();
      } else {
        std::size_t cut = excess;
        // Advance past UTF-8 continuation bytes so we don't split a character.
        while (cut < front.size() &&
               (static_cast<unsigned char>(front[cut]) & 0xC0) == 0x80) {
          ++cut;
        }
        // Prefer cutting at a newline boundary to avoid splitting ANSI escapes.
        const std::size_t nl = front.find('\n', cut);
        if (nl != std::string::npos && nl + 1 - cut <= 4096) {
          cut = nl + 1;
        }
        if (cut >= front.size()) {
          entry.history_bytes -= front.size();
          entry.history_chunks.pop_front();
        } else {
          front.erase(0, cut);
          entry.history_bytes -= cut;
        }
      }
      entry.history_truncated = true;
    }
  }

  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
      std::vector<std::shared_ptr<Entry>> entries;
      entries.reserve(entries_.size());
      for (auto& item : entries_) {
        if (item.second) {
          entries.push_back(item.second);
        }
      }
      lock.unlock();
      for (auto& entry : entries) {
        pump(*entry);
      }
      lock.lock();
      wakeup_.wait_for(lock, std::chrono::milliseconds(20),
                       [this] { return stop_; });
    }
  }

  void pump(Entry& entry) {
    // Drain a bounded batch so one chatty terminal cannot starve the others.
    for (int i = 0; i < 64; ++i) {
      std::optional<PtyEvent> event = entry.host->poll(0);
      if (!event.has_value()) {
        break;
      }
      if (event->type == PtyEventType::Exit) {
        bool emit = false;
        std::uint64_t seq = 0;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (!entry.exit_emitted) {
            entry.exit_emitted = true;
            entry.exit_code = event->exit_code;
            seq = ++entry.seq;
            emit = true;
          }
        }
        if (emit && sink_) {
          sink_("pty.exit", {{"ptyId", entry.id},
                             {"sessionId", entry.session_id},
                             {"seq", seq},
                             {"exitCode", event->exit_code}});
        }
        continue;
      }
      if (event->data.empty()) {
        continue;
      }
      std::uint64_t seq = 0;
      bool emit = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        append_history(entry, event->data);
        if (entry.host->attached()) {
          seq = ++entry.seq;
          emit = true;
        }
      }
      if (emit && sink_) {
        sink_("pty.output", {{"ptyId", entry.id},
                             {"sessionId", entry.session_id},
                             {"seq", seq},
                             {"bytes", event->data.size()},
                             {"dataBase64", pty_base64_encode(event->data)}});
      }
    }
  }

  std::shared_ptr<Entry> find(const std::string& id,
                              std::string* error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(id);
    if (it == entries_.end() || !it->second) {
      if (error != nullptr) {
        *error = "PTY not found: " + id;
      }
      return nullptr;
    }
    return it->second;
  }

  RpcPtyInfo info_of(const Entry& entry) const {
    RpcPtyInfo info;
    info.id = entry.id;
    info.command = entry.command;
    info.session_id = entry.session_id;
    info.created_at = entry.created_at;
    info.seq = entry.seq;
    info.columns = entry.columns;
    info.rows = entry.rows;
    info.running = entry.host->running();
    info.attached = entry.host->attached();
    info.exited = entry.exit_emitted || !info.running;
    info.exit_code =
        entry.exit_emitted ? entry.exit_code : entry.host->exit_code();
    return info;
  }

  PtyHostFactory factory_;
  EventSink sink_;

  mutable std::mutex mutex_;
  std::condition_variable wakeup_;
  std::map<std::string, std::shared_ptr<Entry>> entries_;
  std::size_t pending_spawns_ = 0;
  unsigned long long next_id_ = 0;
  bool stop_ = false;
  std::thread thread_;
};

namespace {

bool is_path_within_root(const std::filesystem::path& root,
                         const std::filesystem::path& candidate) {
  const std::filesystem::path canonical_root =
      platform::canonicalize_for_security(root);
  const std::filesystem::path canonical_candidate =
      platform::canonicalize_for_security(candidate);
  if (canonical_root.empty() || canonical_candidate.empty()) {
    return false;
  }
  std::string root_text = platform::path_to_utf8(canonical_root);
  std::string cand_text = platform::path_to_utf8(canonical_candidate);
  std::replace(root_text.begin(), root_text.end(), '\\', '/');
  std::replace(cand_text.begin(), cand_text.end(), '\\', '/');
  if (platform::os_name() == "windows") {
    std::transform(root_text.begin(), root_text.end(), root_text.begin(),
                   [](unsigned char c) {
                     return static_cast<char>(std::tolower(c));
                   });
    std::transform(cand_text.begin(), cand_text.end(), cand_text.begin(),
                   [](unsigned char c) {
                     return static_cast<char>(std::tolower(c));
                   });
  }
  if (cand_text == root_text) {
    return true;
  }
  if (!root_text.empty() && root_text.back() != '/') {
    root_text.push_back('/');
  }
  return cand_text.rfind(root_text, 0) == 0;
}

std::string workspace_allowlist_key(const std::filesystem::path& workspace,
                                    const std::filesystem::path& data_dir) {
  const std::filesystem::path target =
      workspace.empty() ? data_dir : workspace;
  const std::filesystem::path canonical =
      platform::canonicalize_for_security(target);
  std::string key = platform::path_to_utf8(canonical.empty() ? target : canonical);
  std::replace(key.begin(), key.end(), '\\', '/');
  if (platform::os_name() == "windows") {
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
  }
  return key.empty() ? std::string("default") : key;
}

std::filesystem::path user_command_allowlist_path(
    const kantoku::rpc::RpcDispatcherOptions& options) {
  if (!options.catalog_config_dir.empty()) {
    return options.catalog_config_dir / "command-allowlist.json";
  }
  const std::filesystem::path config_dir = platform::resolve_config_dir();
  if (!config_dir.empty()) {
    return config_dir / "command-allowlist.json";
  }
  return options.data_dir / "command-allowlist.json";
}

}  // namespace

RpcDispatcher::RpcDispatcher(RpcDispatcherOptions options)
    : options_(std::move(options)),
      harness_registry_(options_.harness_registry),
      sessions_([&]() {
        supervisor::SessionManagerOptions session_options;
        session_options.data_dir = options_.data_dir;
        session_options.workspace = options_.workspace;
        return session_options;
      }()),
      tasks_(options_.data_dir) {
  approvals_ = options_.approvals != nullptr ? options_.approvals
                                             : &owned_approvals_;
  mcp_ = options_.mcp;
  recall_ = options_.recall;
  agent_ = options_.agent;
  default_session_id_ = options_.session_id;

  const std::filesystem::path catalog_config_dir =
      options_.catalog_config_dir.empty()
          ? kantoku::catalog::default_config_dir()
          : options_.catalog_config_dir;
  CatalogRpcOptions catalog_options;
  catalog_options.config_dir = catalog_config_dir;
  catalog_options.data_dir = options_.data_dir;
  catalog_options.keys.write = options_.catalog_key_write;
  catalog_options.keys.read = options_.catalog_key_read;
  catalog_options.keys.erase = options_.catalog_key_erase;
  catalog_options.resolve_secret = options_.catalog_resolve_secret;
  catalog_options.apply_provider_config = [this](std::string* error) {
    auto* service = dynamic_cast<SessionAgentService*>(agent_);
    if (service == nullptr) {
      if (error != nullptr) {
        *error = "agent runtime is not available; restart to apply";
      }
      return false;
    }
    const auto loaded = agent::load_agent_config(options_.data_dir);
    if (!loaded.ok) {
      if (error != nullptr) {
        *error = loaded.error;
      }
      return false;
    }
    if (!service->update_config(loaded.config, error)) {
      return false;
    }
    set_default_model(loaded.config.provider.model);
    return true;
  };
  catalog_ = std::make_unique<CatalogRpcService>(std::move(catalog_options));
  catalog_->set_event_sink(
      [this](const std::string& type, nlohmann::json params) {
        emit_event(type, std::move(params));
      });

  proxy_ = std::make_unique<proxy::LlmProxyServer>(
      [this](const proxy::ProxyConfig& cfg,
             const std::string& requested_model) {
        std::vector<proxy::ProxyTarget> targets;
        auto append_resolved = [&](const std::string& pid,
                                   const std::string& model_override) {
          if (pid.empty()) return;
          for (const auto& existing : targets) {
            if (existing.provider_id == pid) return;
          }
          if (catalog_->is_builtin_provider_id(pid)) {
            agent::AgentConfig builtin_cfg =
                agent::default_agent_config(options_.data_dir);
            agent::apply_provider_override(builtin_cfg, pid, false, false,
                                           !model_override.empty());
            proxy::ProxyTarget target;
            target.provider_id = pid;
            target.model = !model_override.empty()
                               ? model_override
                               : (builtin_cfg.provider.model.empty()
                                      ? requested_model
                                      : builtin_cfg.provider.model);
            target.provider = builtin_cfg.provider.provider;
            if (!target.provider.base_url.empty()) {
              targets.push_back(std::move(target));
            }
            return;
          }
          nlohmann::json req = {{"providerId", pid}};
          if (!model_override.empty()) {
            req["model"] = model_override;
          }
          const nlohmann::json resolved = catalog_->resolve_provider(req);
          if (!resolved.value("ok", false)) return;
          proxy::ProxyTarget target;
          target.provider_id = pid;
          target.model = resolved.value("model", std::string());
          if (target.model.empty()) target.model = requested_model;
          const std::string kind = resolved.value("kind", std::string("openai"));
          target.provider.kind = kind == "anthropic"
                                     ? llm::ProviderKind::Anthropic
                                     : llm::ProviderKind::OpenAi;
          target.provider.base_url = resolved.value("baseUrl", std::string());
          target.provider.api_key_spec =
              resolved.value("apiKeySpec", std::string());
          if (!target.provider.base_url.empty()) {
            targets.push_back(std::move(target));
          }
        };

        if (!cfg.primary_provider.empty()) {
          append_resolved(cfg.primary_provider, cfg.primary_model);
        }
        if (cfg.fallback_free || cfg.primary_provider.empty()) {
          const nlohmann::json listed =
              catalog_->provider_list({{"includeHidden", false}});
          const auto providers =
              listed.value("providers", nlohmann::json::array());
          // Prefer full-free / anonymous providers first, then other free tiers.
          for (int pass = 0; pass < 2; ++pass) {
            for (const auto& entry : providers) {
              if (!entry.is_object() || !entry.value("usable", false)) continue;
              const std::string free_tier =
                  entry.value("free", std::string("paid"));
              if (free_tier == "paid") continue;
              const bool is_full = free_tier == "full";
              if ((pass == 0 && !is_full) || (pass == 1 && is_full)) continue;
              append_resolved(entry.value("id", std::string()), std::string());
            }
          }
        }
        return targets;
      });
  {
    std::lock_guard<std::mutex> cfg_guard(platform::config_file_mutex());
    const std::filesystem::path cfg_path = options_.data_dir / "config.json";
    std::ifstream in(cfg_path, std::ios::binary);
    if (in) {
      const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
      if (doc.is_object() && doc.contains("proxy") &&
          doc.at("proxy").is_object()) {
        const auto pcfg = proxy::ProxyConfig::from_json(doc.at("proxy"));
        proxy_->set_config(pcfg);
        if (pcfg.enabled) {
          std::string proxy_err;
          proxy_->start(&proxy_err);
        }
      }
    }
  }

  if (harness_registry_.size() == 0) {
    harness_registry_ = harness::HarnessRegistry::load(
        {options_.data_dir, options_.workspace, options_.workspace_trusted},
        &harness_errors_);
  }

  std::string error;
  tasks_.initialize(&error);

  if (!default_session_id_.empty()) {
    const std::filesystem::path path =
        find_session_file(options_.data_dir, default_session_id_);
    if (!path.empty() && sessions_.node(default_session_id_) == nullptr) {
      auto loaded = session::Session::load(path, &error);
      if (loaded.has_value()) {
        sessions_.attach_root(std::move(*loaded), "rpc client");
      }
    }
  }
  register_methods();
}

RpcDispatcher::~RpcDispatcher() {
  // Join the PTY poll thread before the event sink and mutexes go away.
  pty_.reset();
}

void RpcDispatcher::set_pty_host_factory(PtyHostFactory factory) {
  pty_.reset();
  if (!factory) {
    return;
  }
  pty_ = std::make_unique<RpcPtyService>(
      std::move(factory),
      [this](const std::string& type, nlohmann::json params) {
        emit_event(type, std::move(params));
      });
}

void RpcDispatcher::register_method(std::string method, Handler handler) {
  methods_.emplace(std::move(method), std::move(handler));
}

void RpcDispatcher::register_methods() {
  // workspace.*
  register_method("workspace.status",
                  [this](const auto& p) { return workspace_status(p); });
  register_method("workspace.graph",
                  [this](const auto& p) { return workspace_graph(p); });
  register_method("workspace.list",
                  [this](const auto& p) { return workspace_list(p); });
  register_method("workspace.pin",
                  [this](const auto& p) { return workspace_pin(p); });
  register_method("workspace.trust.get", [this](const auto& p) {
    return workspace_trust_get(p);
  });
  register_method("workspace.trust.set", [this](const auto& p) {
    return workspace_trust_set(p);
  });
  register_method("workspace.trust.list", [this](const auto& p) {
    return workspace_trust_list(p);
  });

  // memory.*
  register_method("memory.query",
                  [this](const auto& p) { return memory_query(p); });

  // skill.*
  register_method("skill.list",
                  [this](const auto& p) { return skill_list(p); });
  register_method("skill.load",
                  [this](const auto& p) { return skill_load(p); });

  // project.*
  register_method("project.list",
                  [this](const auto& p) { return project_list(p); });
  register_method("project.get",
                  [this](const auto& p) { return project_get(p); });
  register_method("project.create",
                  [this](const auto& p) { return project_create(p); });
  register_method("project.update",
                  [this](const auto& p) { return project_update(p); });
  register_method("project.pin",
                  [this](const auto& p) { return project_pin(p); });
  register_method("project.archive",
                  [this](const auto& p) { return project_archive(p); });
  register_method("project.merge",
                  [this](const auto& p) { return project_merge(p); });

  // session.*
  register_method("session.list",
                  [this](const auto& p) { return session_list(p); });
  register_method("session.get",
                  [this](const auto& p) { return session_get(p); });
  register_method("session.read",
                  [this](const auto& p) { return session_read(p); });
  register_method("session.tree",
                  [this](const auto& p) { return session_tree(p); });
  register_method("session.branches",
                  [this](const auto& p) { return session_tree(p); });
  register_method("session.command.run", [this](const auto& p) {
    return session_command_run(p);
  });
  register_method("session.command.decide", [this](const auto& p) {
    return session_command_decide(p);
  });
  register_method("session.output",
                  [this](const auto& p) { return session_output(p); });
  register_method("session.use",
                  [this](const auto& p) { return session_use(p); });
  register_method("session.create", [this](const auto& p) {
    return session_manage("create", p);
  });
  register_method("session.fork", [this](const auto& p) {
    return session_manage("fork", p);
  });
  register_method("session.branch", [this](const auto& p) {
    return session_manage("branch", p);
  });
  register_method("session.switch", [this](const auto& p) {
    return session_manage("switch", p);
  });
  register_method("session.rename", [this](const auto& p) {
    return session_manage("rename", p);
  });
  register_method("session.generate_title",
                  [this](const auto& p) { return session_generate_title(p); });
  register_method("session.translate_text",
                  [this](const auto& p) { return session_translate_text(p); });
  register_method("session.paraphrase_text",
                  [this](const auto& p) { return session_paraphrase_text(p); });
  register_method("session.proofread_text",
                  [this](const auto& p) { return session_proofread_text(p); });
  register_method("session.summarize_context",
                  [this](const auto& p) { return session_summarize_context(p); });
  register_method("session.plan", [this](const auto& p) {
    return session_manage("plan", p);
  });
  register_method("session.move", [this](const auto& p) {
    return session_manage("move", p);
  });
  register_method("session.send", [this](const auto& p) {
    return session_manage("send", p);
  });
  register_method("session.publish", [this](const auto& p) {
    return session_manage("publish_output", p);
  });
  register_method("session.connect", [this](const auto& p) {
    return session_manage("connect", p);
  });
  register_method("session.disconnect", [this](const auto& p) {
    return session_manage("disconnect", p);
  });
  register_method("session.archive", [this](const auto& p) {
    return session_manage("archive", p);
  });
  register_method("session.pin",
                  [this](const auto& p) { return session_pin(p); });
  register_method("session.status",
                  [this](const auto& p) { return session_set_status(p); });
  register_method("session.layout",
                  [this](const auto& p) { return session_layout(p); });
  register_method("session.harness.get",
                  [this](const auto& p) { return session_harness_get(p); });
  register_method("session.harness.set",
                  [this](const auto& p) { return session_harness_set(p); });

  // worktree.*
  register_method("worktree.detect",
                  [this](const auto& p) { return worktree_detect(p); });
  register_method("worktree.status",
                  [this](const auto& p) { return worktree_status(p); });
  register_method("worktree.attach",
                  [this](const auto& p) { return worktree_attach(p); });
  register_method("worktree.detach",
                  [this](const auto& p) { return worktree_detach(p); });
  register_method("worktree.close",
                  [this](const auto& p) { return worktree_close(p); });
  register_method("worktree.orphans",
                  [this](const auto& p) { return worktree_orphans(p); });
  register_method("worktree.prune",
                  [this](const auto& p) { return worktree_prune(p); });

  // harness.*
  register_method("harness.list",
                  [this](const auto& p) { return harness_list(p); });

  // port.*
  register_method("port.list",
                  [this](const auto& p) { return port_list(p); });
  register_method("port.set",
                  [this](const auto& p) { return port_set(p); });
  register_method("port.publish", [this](const auto& p) {
    return session_manage("publish_output", p);
  });
  register_method("port.connect", [this](const auto& p) {
    return session_manage("connect", p);
  });
  register_method("port.disconnect", [this](const auto& p) {
    return session_manage("disconnect", p);
  });

  // task.*
  register_method("task.list",
                  [this](const auto& p) { return task_list(p); });
  register_method("task.get", [this](const auto& p) { return task_get(p); });
  register_method("task.create",
                  [this](const auto& p) { return task_create(p); });
  register_method("task.update",
                  [this](const auto& p) { return task_update(p); });
  register_method("task.delete",
                  [this](const auto& p) { return task_delete(p); });
  register_method("task.status",
                  [this](const auto& p) { return task_set_status(p); });
  register_method("task.depends.add", [this](const auto& p) {
    return task_dependency("add", p);
  });
  register_method("task.depends.remove", [this](const auto& p) {
    return task_dependency("remove", p);
  });
  register_method("task.import",
                  [this](const auto& p) { return task_import(p); });
  register_method("task.events",
                  [this](const auto& p) { return task_events(p); });

  // agent.*
  register_method("agent.prompt",
                  [this](const auto& p) { return agent_prompt(p); });
  register_method("session.topic_shift.resolve",
                  [this](const auto& p) { return topic_shift_resolve(p); });
  register_method("agent.steer", [this](const auto& p) {
    return agent_control("steer", p);
  });
  register_method("agent.follow_up", [this](const auto& p) {
    return agent_control("follow_up", p);
  });
  register_method("agent.follow_up_cancel", [this](const auto& p) {
    return agent_control("follow_up_cancel", p);
  });
  register_method("agent.cancel", [this](const auto& p) {
    return agent_control("cancel", p);
  });
  register_method("agent.background", [this](const auto& p) {
    return agent_background(p);
  });
  register_method("agent.status",
                  [this](const auto& p) { return agent_status(p); });

  // mcp.*
  register_method("mcp.list",
                  [this](const auto& p) { return mcp_list(p); });
  register_method("mcp.enable", [this](const auto& p) {
    return mcp_enable(p, true);
  });
  register_method("mcp.disable", [this](const auto& p) {
    return mcp_enable(p, false);
  });
  register_method("mcp.register",
                  [this](const auto& p) { return mcp_register(p); });
  register_method("mcp.tools",
                  [this](const auto& p) { return mcp_tools(p); });
  register_method("mcp.call",
                  [this](const auto& p) { return mcp_call(p); });

  // escalate.*
  register_method("escalate.list",
                  [this](const auto& p) { return escalate_list(p); });
  register_method("escalate.get",
                  [this](const auto& p) { return escalate_get(p); });
  register_method("escalate.create",
                  [this](const auto& p) { return escalate_create(p); });
  register_method("escalate.answer",
                  [this](const auto& p) { return escalate_answer(p); });

  // triage.*
  register_method("triage.list",
                  [this](const auto& p) { return triage_list(p); });
  register_method("triage.create",
                  [this](const auto& p) { return triage_create(p); });
  register_method("triage.resolve",
                  [this](const auto& p) { return triage_resolve(p); });

  // usage.*
  register_method("usage.get",
                  [this](const auto& p) { return usage_get(p); });

  // catalog.*
  register_method("catalog.list_loaders", [this](const auto& p) {
    return catalog_list_loaders(p);
  });
  register_method("catalog.load",
                  [this](const auto& p) { return catalog_load(p); });
  register_method("catalog.commit",
                  [this](const auto& p) { return catalog_commit(p); });
  register_method("catalog.discard",
                  [this](const auto& p) { return catalog_discard(p); });
  register_method("catalog.open_definition", [this](const auto& p) {
    return catalog_open_definition(p);
  });
  register_method("catalog.reload",
                  [this](const auto& p) { return catalog_reload(p); });
  register_method("catalog.providers", [this](const auto& p) {
    return catalog_providers(p);
  });
  register_method("catalog.open_key_page", [this](const auto& p) {
    return catalog_open_key_page(p);
  });
  register_method("catalog.open_url", [this](const auto& p) {
    return catalog_open_url(p);
  });
  register_method("catalog.models", [this](const auto& p) {
    return catalog_models(p);
  });
  register_method("catalog.set_key",
                  [this](const auto& p) { return catalog_set_key(p); });
  register_method("catalog.delete_key",
                  [this](const auto& p) { return catalog_delete_key(p); });
  register_method("catalog.probe",
                  [this](const auto& p) { return catalog_probe(p); });
  register_method("catalog.use",
                  [this](const auto& p) { return catalog_use(p); });

  // secrets.*
  register_method("secrets.migrate_credentials", [this](const auto& p) {
    return secrets_migrate_credentials(p);
  });
  register_method("provider.list",
                  [this](const auto& p) { return provider_list(p); });
  register_method("provider.resolve",
                  [this](const auto& p) { return provider_resolve(p); });
  register_method("provider.settings.get", [this](const auto& p) {
    return catalog_->provider_settings_get(p);
  });
  register_method("provider.settings.set", [this](const auto& p) {
    return catalog_->provider_settings_set(p);
  });

  // proxy.*
  register_method("proxy.status",
                  [this](const auto& p) { return proxy_status(p); });
  register_method("proxy.config.get",
                  [this](const auto& p) { return proxy_config_get(p); });
  register_method("proxy.config.set",
                  [this](const auto& p) { return proxy_config_set(p); });
  register_method("proxy.start",
                  [this](const auto& p) { return proxy_start(p); });
  register_method("proxy.stop",
                  [this](const auto& p) { return proxy_stop(p); });
  register_method("provider.hide",
                  [this](const auto& p) { return catalog_->set_hidden(p); });

  // approval.*
  register_method("approval.list",
                  [this](const auto& p) { return approval_list(p); });
  register_method("approval.decide",
                  [this](const auto& p) { return approval_decide(p); });

  // pty.*
  register_method("pty.spawn",
                  [this](const auto& p) { return pty_spawn(p); });
  register_method("pty.write",
                  [this](const auto& p) { return pty_write(p); });
  register_method("pty.resize",
                  [this](const auto& p) { return pty_resize(p); });
  register_method("pty.attach",
                  [this](const auto& p) { return pty_attach(p); });
  register_method("pty.detach",
                  [this](const auto& p) { return pty_detach(p); });
  register_method("pty.kill",
                  [this](const auto& p) { return pty_kill(p); });
  register_method("pty.list",
                  [this](const auto& p) { return pty_list(p); });

  // rpc.*
  register_method("rpc.ping",
                  [this](const auto& p) { return rpc_ping(p); });
  register_method("rpc.version",
                  [this](const auto& p) { return rpc_version(p); });
  register_method("gui.fs.roots",
                  [this](const auto& p) { return gui_fs_roots(p); });
  register_method("gui.fs.list",
                  [this](const auto& p) { return gui_fs_list(p); });
  register_method("gui.fs.read",
                  [this](const auto& p) { return gui_fs_read(p); });
  register_method("gui.fs.reveal",
                  [this](const auto& p) { return gui_fs_reveal(p); });
  register_method("rpc.shutdown",
                  [this](const auto& p) { return rpc_shutdown(p); });
}

std::vector<std::string> RpcDispatcher::method_names() const {
  std::vector<std::string> names;
  names.reserve(methods_.size());
  for (const auto& [name, handler] : methods_) {
    (void)handler;
    names.push_back(name);
  }
  return names;
}

std::optional<nlohmann::json> RpcDispatcher::handle(
    const nlohmann::json& message) {
  const RpcParseResult parsed = parse_request(message);
  if (!parsed.ok) {
    return make_error_response(nullptr, parsed.error);
  }
  const RpcRequest& request = parsed.request;
  const auto it = methods_.find(request.method);
  if (it == methods_.end()) {
    if (!request.has_id) {
      return std::nullopt;
    }
    return make_error_response(
        request.id, RpcError{error_code_value(ErrorCode::MethodNotFound),
                             "unknown method: " + request.method,
                             {{"method", request.method}}});
  }
  try {
    nlohmann::json result = it->second(request.params);
    if (!request.has_id) {
      return std::nullopt;
    }
    return make_response(request.id, std::move(result));
  } catch (const RpcFailure& failure) {
    if (!request.has_id) {
      return std::nullopt;
    }
    return make_error_response(request.id, failure.error);
  } catch (const std::exception& error) {
    if (!request.has_id) {
      return std::nullopt;
    }
    std::string message = error.what();
    if (!request.method.empty()) {
      message = request.method + ": " + message;
    }
    if (auto issue = exec::find_invalid_utf8(request.params, "params")) {
      message += " [" + exec::describe_utf8_issue(*issue) + "]";
    }
    return make_error_response(
        request.id, RpcError{error_code_value(ErrorCode::InternalError),
                             std::move(message)});
  }
}

std::optional<nlohmann::json> RpcDispatcher::handle_line(
    std::string_view line, RpcError* parse_error) {
  RpcError error;
  const auto decoded = decode_line(line, &error);
  if (!decoded.has_value()) {
    if (parse_error != nullptr) {
      *parse_error = error;
    }
    return make_error_response(nullptr, error);
  }
  return handle(*decoded);
}

void RpcDispatcher::set_event_sink(RpcNotificationSink sink) {
  std::lock_guard<std::mutex> guard(event_mutex_);
  event_sink_ = std::move(sink);
}

void RpcDispatcher::emit_event(const std::string& type,
                               nlohmann::json params) {
  std::lock_guard<std::mutex> guard(event_mutex_);
  const std::int64_t seq = ++event_seq_;
  if (!event_sink_) {
    return;
  }
  event_sink_(make_event(type, std::move(params), seq));
}

int RpcDispatcher::pump_events(supervisor::IEventSource& source,
                               int max_events) {
  int forwarded = 0;
  while (forwarded < max_events && source.has_pending_events()) {
    const std::optional<supervisor::SupervisorEvent> event =
        source.wait_for_event(0);
    if (!event.has_value()) {
      break;
    }
    emit_event("supervisor." + std::string(
                                  supervisor::event_kind_name(event->kind)),
               {{"eventId", event->id},
                {"taskId", event->task_id},
                {"jobId", event->job_id},
                {"detail", event->detail},
                {"data", event->data}});
    ++forwarded;
  }
  return forwarded;
}

nlohmann::json RpcDispatcher::session_manage_result_json(
    const supervisor::SessionManageResult& result) {
  return {{"ok", result.ok},
          {"needsConfirmation", result.needs_confirmation},
          {"sessionId", result.session_id},
          {"errorClass", result.error_class},
          {"error", result.error},
          {"nextActions", result.next_actions},
          {"data", result.data}};
}

std::string RpcDispatcher::session_id_param(
    const nlohmann::json& params) const {
  return param_string(params, "sessionId", default_session_id_);
}

std::optional<session::Session> RpcDispatcher::load_session(
    const std::string& id, std::string* error) const {
  const std::filesystem::path path = find_session_file(options_.data_dir, id);
  if (path.empty()) {
    if (error != nullptr) {
      *error = "session not found: " + id;
    }
    return std::nullopt;
  }
  return session::Session::load(path, error);
}

// ---------------------------------------------------------------------------
// workspace.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::workspace_status(const nlohmann::json& params) {
  (void)params;
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string error;
  const auto project_list = sessions_.projects().list(&error);
  const auto task_list = tasks_.list_tasks(&error);
  nlohmann::json result = {
      {"workspace", kantoku::platform::path_to_utf8(options_.workspace)},
      {"dataDir", kantoku::platform::path_to_utf8(options_.data_dir)},
      {"privateDir",
       kantoku::platform::path_to_utf8(
           kantoku::platform::resolve_private_dir())},
      {"protocolVersion", std::string(kProtocolVersion)},
      {"model", options_.model},
      {"sessionId", default_session_id_},
      {"sessions", sessions_.nodes().size()},
      {"sessionRoots", sessions_.graph().roots()},
      {"projects", project_list.size()},
      {"tasks", task_list.size()},
      {"taskSummary", task_totals_json(task_list)},
      {"escalations", tasks_.list_escalations(&error).size()},
      {"triage", tasks_.list_triage(&error).size()},
      {"pendingApprovals", approvals_->pending().size()},
      {"mcpServers", mcp_ == nullptr ? 0 : mcp_->servers().size()},
      {"workspaceTrusted",
       options_.workspace_trusted ||
           mcp::WorkspaceTrustStore(platform::resolve_config_dir())
               .is_trusted(options_.workspace)},
      {"agentConfigured", agent_ != nullptr},
  };
  if (agent_ != nullptr) {
    result["agent"] = agent_->status();
  }
  return result;
}

nlohmann::json RpcDispatcher::workspace_graph(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string project_filter = param_string(params, "projectId");
  nlohmann::json nodes = nlohmann::json::array();
  for (const auto& [id, node] : sessions_.graph().nodes()) {
    if (!project_filter.empty() &&
        sessions_.graph().project_of(id) != project_filter) {
      continue;
    }
    nlohmann::json value = node.to_json();
    value["statusSymbol"] = sessions_.graph().status_symbol(id);
    value["statusLabel"] = sessions_.graph().status_label(id);
    value["unread"] = node.unread();
    nodes.push_back(std::move(value));
  }
  nlohmann::json edges = nlohmann::json::array();
  for (const auto& edge : sessions_.graph().edges()) {
    if (project_filter.empty() ||
        (sessions_.graph().project_of(edge.fromSession) == project_filter &&
         sessions_.graph().project_of(edge.toSession) == project_filter)) {
      edges.push_back(edge.to_json());
    }
  }
  const std::size_t node_count = nodes.size();
  return {{"nodes", std::move(nodes)},
          {"edges", std::move(edges)},
          {"count", node_count}};
}

// ---------------------------------------------------------------------------
// project.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::project_list(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string error;
  std::vector<project::Project> items =
      param_bool(params, "ordered", true) ? sessions_.projects().ordered(&error)
                                          : sessions_.projects().list(&error);
  nlohmann::json result = nlohmann::json::array();
  for (const auto& item : items) {
    result.push_back(item.to_json());
  }
  return {{"projects", std::move(result)}};
}

nlohmann::json RpcDispatcher::project_get(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "projectId");
  std::string error;
  const auto found = sessions_.projects().get(id, &error);
  if (!found.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "project not found: " + id
                                           : error);
  }
  return found->to_json();
}

nlohmann::json RpcDispatcher::project_create(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string title = require_string(params, "title");
  const std::string goal = param_string(params, "goal");
  const std::string explicit_id = param_string(params, "projectId");
  std::string error;
  const auto created =
      sessions_.projects().create(title, goal, &error, explicit_id);
  if (!created.has_value()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to create project" : error);
  }
  emit_event("project.created", created->to_json());
  return created->to_json();
}

nlohmann::json RpcDispatcher::project_update(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "projectId");
  nlohmann::json fields = nlohmann::json::object();
  for (const auto& [key, value] : params.items()) {
    if (key != "projectId") {
      fields[key] = value;
    }
  }
  std::string error;
  if (!sessions_.projects().update(id, fields, &error)) {
    fail(ErrorCode::NotFound,
         error.empty() ? "project not found: " + id : error);
  }
  const auto updated = sessions_.projects().get(id, &error);
  emit_event("project.updated", updated.has_value() ? updated->to_json()
                                                    : nlohmann::json::object());
  return updated.has_value() ? updated->to_json() : nlohmann::json(nullptr);
}

nlohmann::json RpcDispatcher::project_pin(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "projectId");
  const bool pinned = param_bool(params, "pinned", true);
  int order = param_int(params, "order", -1);
  if (pinned && order < 0) {
    int maximum = 0;
    for (const auto& item : sessions_.projects().list(nullptr)) {
      if (item.pinned) {
        maximum = std::max(maximum, item.pinOrder + 1);
      }
    }
    order = maximum;
  }
  std::string error;
  if (!sessions_.projects().set_pin(id, pinned, order, &error)) {
    fail(ErrorCode::NotFound,
         error.empty() ? "project not found: " + id : error);
  }
  const auto updated = sessions_.projects().get(id, &error);
  emit_event("project.pinned", {{"projectId", id}, {"pinned", pinned}});
  return updated.has_value() ? updated->to_json() : nlohmann::json(nullptr);
}

nlohmann::json RpcDispatcher::project_archive(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "projectId");
  std::string error;
  if (!sessions_.projects().archive(id, &error)) {
    fail(ErrorCode::NotFound,
         error.empty() ? "project not found: " + id : error);
  }
  emit_event("project.archived", {{"projectId", id}});
  return {{"projectId", id}, {"archived", true}};
}

nlohmann::json RpcDispatcher::project_merge(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string source = require_string(params, "sourceId");
  const std::string target = require_string(params, "targetId");
  std::string error;
  if (!sessions_.projects().merge(source, target, &error)) {
    fail(ErrorCode::Conflict,
         error.empty() ? "failed to merge projects" : error);
  }
  for (const auto& root : sessions_.graph().in_project(source)) {
    sessions_.graph().set_project(root, target, &error);
  }
  sessions_.graph().save(&error);
  emit_event("project.merged", {{"sourceId", source}, {"targetId", target}});
  return {{"sourceId", source}, {"targetId", target}, {"merged", true}};
}

// ---------------------------------------------------------------------------
// session.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::session_list(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string project_filter = param_string(params, "projectId");
  const std::string parent_filter = param_string(params, "parentSessionId");
  const bool include_archived = param_bool(params, "includeArchived", false);
  nlohmann::json items = nlohmann::json::array();
  for (const auto& [id, info] : sessions_.nodes()) {
    const auto* graph_node = sessions_.graph().find(id);
    const std::string status = graph_node == nullptr ? info.status
                                                     : graph_node->status;
    if (!include_archived && status == "archived") {
      continue;
    }
    if (!project_filter.empty() &&
        sessions_.graph().project_of(id) != project_filter) {
      continue;
    }
    if (!parent_filter.empty() && info.parent_id != parent_filter) {
      continue;
    }
    nlohmann::json item = session_info_json(info, sessions_.graph());
    if (const auto header = sessions_.session_header(id);
        header.has_value() && header->worktree.has_value()) {
      item["worktree"] = header->worktree->to_json();
    }
    items.push_back(std::move(item));
  }
  const std::size_t count = items.size();
  return {{"sessions", std::move(items)}, {"count", count}};
}

std::shared_ptr<const StoredSessionSnapshot> RpcDispatcher::stored_snapshot(
    const std::filesystem::path& path) const {
  const std::string key = kantoku::platform::path_to_utf8(path);
  bool found = false;
  session::StoredVersion version;
  std::string error;
  if (!session::store_version(path, &found, &version, &error) || !found) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> guard(stored_cache_mutex_);
    const auto cached = stored_cache_.find(key);
    if (cached != stored_cache_.end() && cached->second->version == version) {
      return cached->second;
    }
  }
  // The version is read before the data, so a write that lands in between
  // only makes the next call rebuild the snapshot.
  auto snapshot = std::make_shared<StoredSessionSnapshot>();
  snapshot->version = version;
  bool loaded = false;
  if (!session::store_load(path, &loaded, &snapshot->header, nullptr, nullptr,
                           &error) ||
      !loaded) {
    return nullptr;
  }
  bool graph_found = false;
  if (!session::store_graph(path, &graph_found, &snapshot->activeLeaf,
                            &snapshot->rows, &error) ||
      !graph_found) {
    return nullptr;
  }
  if (!session::store_usage_values(path, &snapshot->usage, &error)) {
    return nullptr;
  }
  std::shared_ptr<const StoredSessionSnapshot> result = std::move(snapshot);
  std::lock_guard<std::mutex> guard(stored_cache_mutex_);
  stored_cache_[key] = result;
  return result;
}

nlohmann::json RpcDispatcher::session_get(const nlohmann::json& params) {
  // The session's own data is read without the state lock; the lock is taken
  // only for the graph and node lookups at the end, which are shared state.
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  // A session stored in SQLite is described from its header, its tree shape
  // and its usage fields, so no entry body is parsed except the few the
  // summaries need. A session not yet in SQLite loads through the parsed
  // Session, which imports it.
  nlohmann::json result;
  std::optional<session::SessionHeader> header;
  const std::filesystem::path stored_path =
      find_session_file(options_.data_dir, id);
  std::string store_error;
  const auto snapshot =
      stored_path.empty() ? nullptr : stored_snapshot(stored_path);
  if (snapshot) {
    const StoredSessionGraph graph(snapshot->rows, snapshot->activeLeaf);
    StoredSessionSummary summary;
    if (!summarize_stored_session(stored_path, graph, &summary, &store_error)) {
      fail(ErrorCode::InternalError, store_error);
    }
    session::UsageTotals usage;
    for (const auto& stored : snapshot->usage) {
      usage += session::usage_from_json(stored.value);
    }
    header = session::SessionHeader::from_json(snapshot->header);
    result = {
        {"session", header->to_json()},
        {"path", kantoku::platform::path_to_utf8(stored_path)},
        {"entryCount", graph.size()},
        {"activeLeaf", summary.activeLeaf},
        {"leafCount", summary.leafCount},
        {"leaves", std::move(summary.leaves)},
        {"branchPoints", std::move(summary.branchPoints)},
        {"usage", status_usage_json(usage)},
    };
  } else {
    std::string error;
    const auto loaded = load_session(id, &error);
    if (!loaded.has_value()) {
      fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                             : error);
    }
    header = loaded->header();
    result = {
        {"session", loaded->header().to_json()},
        {"path", kantoku::platform::path_to_utf8(loaded->path())},
        {"entryCount", loaded->entries().size()},
        {"activeLeaf", loaded->active_leaf()},
        {"leafCount", loaded->leaves().size()},
        {"leaves", session_leaves_json(*loaded)},
        {"branchPoints", session_branch_points_json(*loaded)},
        {"usage", status_usage_json(loaded->aggregate_usage())},
    };
  }
  StateLock guard(state_mutex_, lock_observer_, __func__);
  if (const auto* node = sessions_.graph().find(id)) {
    nlohmann::json node_json = node->to_json();
    node_json["statusSymbol"] = sessions_.graph().status_symbol(id);
    node_json["statusLabel"] = sessions_.graph().status_label(id);
    node_json["unread"] = node->unread();
    result["node"] = std::move(node_json);
  }
  if (const auto* info = sessions_.node(id)) {
    result["info"] = session_info_json(*info, sessions_.graph());
  }
  if (header->worktree.has_value()) {
    result["worktree"] = header->worktree->to_json();
  } else {
    result["worktree"] = nullptr;
  }
  return result;
}

nlohmann::json RpcDispatcher::session_use(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "sessionId");
  // Already attached to the session graph: only the default pointer changes.
  // Parsing the whole session here cost seconds on large sessions, and the
  // path is all the response needs.
  if (sessions_.node(id) != nullptr) {
    const std::filesystem::path path = find_session_file(options_.data_dir, id);
    if (path.empty()) {
      fail(ErrorCode::NotFound, "session not found: " + id);
    }
    default_session_id_ = id;
    sessions_.graph().mark_seen(id);
    std::string save_error;
    sessions_.graph().save(&save_error);
    return {{"sessionId", id},
            {"path", kantoku::platform::path_to_utf8(path)},
            {"default", true}};
  }
  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  if (sessions_.node(id) == nullptr) {
    sessions_.attach_root(*loaded, "rpc default session");
  }
  default_session_id_ = id;
  sessions_.graph().mark_seen(id);
  sessions_.graph().save(&error);
  return {{"sessionId", id},
          {"path", kantoku::platform::path_to_utf8(loaded->path())},
          {"default", true}};
}

nlohmann::json RpcDispatcher::session_read(const nlohmann::json& params) {
  // No state lock: this reads one session's file and touches no shared state.
  // Holding the lock for the read made every other request wait behind it.
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const std::vector<std::string> types = param_strings(params, "types");
  const int requested_limit = param_int(params, "limit", 50);
  // limit <= 0 means "return every matching entry" (used by the chat view).
  const bool all_entries = requested_limit <= 0;
  const int limit =
      all_entries
          ? 0
          : std::clamp(requested_limit, 1,
                       std::max(1, options_.max_session_entries));
  const bool from_start = param_bool(params, "fromStart", false);
  const bool branch_only = param_bool(params, "branchOnly", false);

  // Paged read straight from sessions.db: the newest `limit` rows, or the
  // newest rows older than `before` (a seq cursor returned as `firstSeq`).
  // The whole session is not parsed: the tree shape comes from the id, parent
  // and type columns, and only the summary bodies are read.
  if (!all_entries && !from_start) {
    const std::filesystem::path path = find_session_file(options_.data_dir, id);
    std::string store_error;
    const auto snapshot = path.empty() ? nullptr : stored_snapshot(path);
    if (snapshot) {
      const StoredSessionGraph graph(snapshot->rows, snapshot->activeLeaf);
      session::PageQuery query;
      query.limit = limit;
      query.beforeSeq = param_int(params, "before", 0);
      query.branchOnly = branch_only;
      query.branchLeaf = graph.active_leaf();
      query.types = types;
      session::PageResult page;
      if (!session::store_page(path, query, &page, &store_error)) {
        fail(ErrorCode::InternalError, store_error);
      }
      StoredSessionSummary summary;
      if (!summarize_stored_session(path, graph, &summary, &store_error)) {
        fail(ErrorCode::InternalError, store_error);
      }
      nlohmann::json entries = nlohmann::json::array();
      for (const auto& row : page.rows) {
        entries.push_back(row.entry.value);
      }
      const std::int64_t first_seq =
          page.rows.empty() ? 0 : page.rows.front().seq;
      return {{"sessionId", id},
              {"entries", std::move(entries)},
              {"matched", page.matched},
              {"total", graph.size()},
              {"firstSeq", first_seq},
              {"hasMore", page.hasMore},
              {"activeLeaf", summary.activeLeaf},
              {"leafCount", summary.leafCount},
              {"leaves", std::move(summary.leaves)},
              {"branchPoints", std::move(summary.branchPoints)}};
    }
  }

  // Everything else (and sessions not yet in SQLite, which import on load)
  // works on the parsed session.
  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  if (!all_entries && !from_start) {
    session::PageQuery query;
    query.limit = limit;
    query.beforeSeq = param_int(params, "before", 0);
    query.branchOnly = branch_only;
    query.branchLeaf = loaded->active_leaf();
    query.types = types;
    session::PageResult page;
    std::string store_error;
    if (!session::store_page(loaded->path(), query, &page, &store_error)) {
      fail(ErrorCode::InternalError, store_error);
    }
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& row : page.rows) {
      entries.push_back(row.entry.value);
    }
    const std::int64_t first_seq =
        page.rows.empty() ? 0 : page.rows.front().seq;
    return {{"sessionId", id},
            {"entries", std::move(entries)},
            {"matched", page.matched},
            {"total", loaded->entries().size()},
            {"firstSeq", first_seq},
            {"hasMore", page.hasMore},
            {"activeLeaf", loaded->active_leaf()},
            {"leafCount", loaded->leaves().size()},
            {"leaves", session_leaves_json(*loaded)},
            {"branchPoints", session_branch_points_json(*loaded)}};
  }
  std::unordered_set<std::string> branch_ids;
  if (branch_only) {
    for (const auto& id : loaded->path_to(loaded->active_leaf())) {
      branch_ids.insert(id);
    }
  }

  std::vector<nlohmann::json> matched;
  for (const auto& entry : loaded->entries()) {
    if (branch_only && branch_ids.find(entry.id()) == branch_ids.end()) {
      continue;
    }
    if (!types.empty()) {
      const std::string type(entry_type_name(entry.type));
      if (std::find(types.begin(), types.end(), type) == types.end()) {
        continue;
      }
    }
    matched.push_back(entry.to_json());
  }
  std::vector<nlohmann::json> selected;
  if (all_entries) {
    selected = matched;
  } else if (from_start) {
    for (std::size_t i = 0;
         i < matched.size() && static_cast<int>(i) < limit; ++i) {
      selected.push_back(matched[i]);
    }
  } else {
    const std::size_t begin =
        matched.size() > static_cast<std::size_t>(limit)
            ? matched.size() - static_cast<std::size_t>(limit)
            : 0;
    for (std::size_t i = begin; i < matched.size(); ++i) {
      selected.push_back(matched[i]);
    }
  }
  return {{"sessionId", id},
          {"entries", selected},
          {"matched", matched.size()},
          {"total", loaded->entries().size()},
          {"activeLeaf", loaded->active_leaf()},
          {"leafCount", loaded->leaves().size()},
          {"leaves", session_leaves_json(*loaded)},
          {"branchPoints", session_branch_points_json(*loaded)}};
}

nlohmann::json RpcDispatcher::session_tree(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  return {{"sessionId", id},
          {"activeLeaf", loaded->active_leaf()},
          {"entryCount", loaded->entries().size()},
          {"leafCount", loaded->leaves().size()},
          {"leaves", session_leaves_json(*loaded)},
          {"branchPoints", session_branch_points_json(*loaded)}};
}

nlohmann::json RpcDispatcher::session_command_run(
    const nlohmann::json& params) {
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const std::string suggestion_id = require_string(params, "suggestionId");
  std::optional<session::Session> loaded;
  {
    StateLock guard(state_mutex_, lock_observer_, __func__);
    std::string error;
    loaded = load_session(id, &error);
    if (!loaded.has_value()) {
      fail(ErrorCode::NotFound,
           error.empty() ? "session not found: " + id : error);
    }
  }
  const session::SessionEntry* suggestion = nullptr;
  for (const auto& entry : loaded->entries()) {
    if (entry.type == session::EntryType::CommandSuggestion &&
        entry.id() == suggestion_id) {
      suggestion = &entry;
      break;
    }
  }
  if (suggestion == nullptr) {
    fail(ErrorCode::NotFound,
         "command suggestion not found: " + suggestion_id,
         {{"suggestionId", suggestion_id}});
  }
  const auto string_value = [&](const char* key) -> std::string {
    const auto it = suggestion->value.find(key);
    if (it == suggestion->value.end() || !it->is_string()) {
      return {};
    }
    return it->get<std::string>();
  };
  const std::string command = string_value("command");
  if (command.empty()) {
    fail(ErrorCode::InvalidParams, "command suggestion has no command");
  }
  if (platform::text_mentions_private_dir(command)) {
    fail(ErrorCode::InvalidParams,
         "command mentions the private secrets folder");
  }

  std::filesystem::path workspace = options_.workspace;
  if (!loaded->header().cwd.empty()) {
    std::filesystem::path candidate =
        platform::path_from_utf8(loaded->header().cwd);
    if (candidate.is_relative()) {
      candidate = options_.workspace / candidate;
    }
    std::error_code cwd_error;
    if (std::filesystem::is_directory(candidate, cwd_error)) {
      workspace = candidate;
    }
  }
  std::filesystem::path cwd =
      platform::canonicalize_for_security(workspace);
  const std::string stored_cwd = string_value("cwd");
  if (!stored_cwd.empty()) {
    std::filesystem::path candidate = platform::path_from_utf8(stored_cwd);
    if (candidate.is_relative()) {
      candidate = workspace / candidate;
    }
    std::error_code cwd_error;
    if (!platform::path_is_in_private_dir(candidate) &&
        is_path_within_root(workspace, candidate) &&
        std::filesystem::is_directory(candidate, cwd_error)) {
      cwd = platform::canonicalize_for_security(candidate);
    }
  }

  auto runner = exec::make_process_runner();
  if (!runner) {
    fail(ErrorCode::Unsupported, "process runner unavailable");
  }
  const int timeout_ms = std::clamp(param_int(params, "timeoutMs", 60000),
                                    1000, 300000);
  exec::ProcessRequest request;
#if defined(_WIN32)
  const std::filesystem::path ps = exec::find_powershell();
  const std::string ps_command =
      "[Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "
      "$OutputEncoding = [System.Text.Encoding]::UTF8; " +
      command;
  request.argv = {ps.empty() ? std::string("powershell.exe")
                             : platform::path_to_utf8(ps),
                  "-NoProfile", "-NonInteractive", "-Command", ps_command};
#else
  request.argv = {"/bin/sh", "-c", command};
#endif
  request.working_directory = cwd;
  request.timeout_ms = timeout_ms;
  request.create_no_window = true;

  const exec::ProcessResult result = runner->run(request);
  std::string combined = exec::ensure_valid_utf8(result.std_out);
  if (!result.std_err.empty()) {
    if (!combined.empty() && combined.back() != '\n') {
      combined.push_back('\n');
    }
    combined += "--- stderr ---\n" + exec::ensure_valid_utf8(result.std_err);
  }
  constexpr std::size_t kMaxOutputBytes = 32768;
  const bool truncated = combined.size() > kMaxOutputBytes;
  if (truncated) {
    combined = exec::truncate_utf8_head(combined, kMaxOutputBytes) +
               "\n... [truncated]";
  }

  nlohmann::json response = {
      {"ok", result.spawned() && !result.timed_out() && result.exit_code == 0},
      {"suggestionId", suggestion_id},
      {"command", command},
      {"cwd", platform::path_to_utf8(cwd)},
      {"exitCode", result.exit_code},
      {"output", combined},
      {"timedOut", result.timed_out()},
      {"spawned", result.spawned()},
      {"truncated", truncated},
  };
  if (!result.spawned()) {
    response["error"] =
        result.error.empty() ? "failed to spawn shell" : result.error;
  }
  return response;
}

void RpcDispatcher::ensure_command_allowlist_loaded_locked() {
  if (command_allowlist_loaded_) {
    return;
  }
  command_allowlist_loaded_ = true;
  const std::filesystem::path path =
      user_command_allowlist_path(options_);
  std::lock_guard<std::mutex> file_guard(platform::config_file_mutex());
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  const nlohmann::json document = nlohmann::json::parse(input, nullptr, false);
  if (document.is_discarded()) {
    return;
  }
  const std::string key =
      workspace_allowlist_key(options_.workspace, options_.data_dir);
  const nlohmann::json* commands = nullptr;
  if (document.is_object() && document.contains("workspaces") &&
      document.at("workspaces").is_object() &&
      document.at("workspaces").contains(key)) {
    commands = &document.at("workspaces").at(key);
  } else if (document.is_object() && document.contains("commands")) {
    commands = &document.at("commands");
  } else if (document.is_array()) {
    commands = &document;
  }
  if (commands == nullptr || !commands->is_array()) {
    return;
  }
  for (const auto& item : *commands) {
    if (item.is_string()) {
      command_allowlist_.insert(item.get<std::string>());
    }
  }
}

bool RpcDispatcher::command_is_allowlisted(const std::string& command) {
  if (command.empty()) {
    return false;
  }
  std::lock_guard<std::mutex> guard(command_allowlist_mutex_);
  ensure_command_allowlist_loaded_locked();
  return command_allowlist_.count(command) != 0;
}

bool RpcDispatcher::allowlist_command(const std::string& command) {
  if (command.empty()) {
    return false;
  }
  std::lock_guard<std::mutex> guard(command_allowlist_mutex_);
  ensure_command_allowlist_loaded_locked();
  if (!command_allowlist_.insert(command).second) {
    return true;
  }
  const std::filesystem::path path =
      user_command_allowlist_path(options_);
  const std::string key =
      workspace_allowlist_key(options_.workspace, options_.data_dir);
  std::lock_guard<std::mutex> file_guard(platform::config_file_mutex());
  nlohmann::json document = {{"workspaces", nlohmann::json::object()}};
  {
    std::ifstream input(path, std::ios::binary);
    if (input) {
      const nlohmann::json parsed = nlohmann::json::parse(input, nullptr, false);
      if (parsed.is_object()) {
        document = parsed;
      }
    }
  }
  if (!document.contains("workspaces") ||
      !document.at("workspaces").is_object()) {
    document["workspaces"] = nlohmann::json::object();
  }
  nlohmann::json list = nlohmann::json::array();
  for (const auto& item : command_allowlist_) {
    list.push_back(item);
  }
  document["workspaces"][key] = std::move(list);
  platform::ensure_directory(path.parent_path());
  std::string error;
  const bool ok = platform::write_file_atomic(
      path, document.dump(2) + "\n", &error);
  if (!ok) {
    command_allowlist_.erase(command);
  }
  return ok;
}

nlohmann::json RpcDispatcher::session_command_decide(
    const nlohmann::json& params) {
  const std::string session_id = session_id_param(params);
  if (session_id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const std::string suggestion_id = require_string(params, "suggestionId");
  std::string raw_decision = require_string(params, "decision");
  std::transform(raw_decision.begin(), raw_decision.end(),
                 raw_decision.begin(), [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  std::string decision;
  if (raw_decision == "approved" || raw_decision == "approve" ||
      raw_decision == "allow" || raw_decision == "yes") {
    decision = "approved";
  } else if (raw_decision == "always" || raw_decision == "always_allow" ||
             raw_decision == "allow_always") {
    decision = "always";
  } else if (raw_decision == "denied" || raw_decision == "deny" ||
             raw_decision == "reject" || raw_decision == "no") {
    decision = "denied";
  } else {
    fail(ErrorCode::InvalidParams,
         "decision must be approved, always or denied");
  }
  bool found = false;
  const std::string key = command_decision_key(session_id, suggestion_id);
  {
    StateLock guard(state_mutex_, lock_observer_, __func__);
    const auto it = pending_command_decisions_.find(key);
    if (it != pending_command_decisions_.end()) {
      it->second = decision;
      found = true;
    }
  }
  if (!found) {
    fail(ErrorCode::NotFound,
         "no pending command approval: " + suggestion_id,
         {{"suggestionId", suggestion_id}, {"sessionId", session_id}});
  }
  approval_cv_.notify_all();
  const nlohmann::json result = {{"sessionId", session_id},
                                 {"suggestionId", suggestion_id},
                                 {"decision", decision}};
  emit_event("command.decided", result);
  return result;
}

SessionTitleOptions RpcDispatcher::text_llm_options(
    const nlohmann::json& params) const {
  SessionTitleOptions options;
  options.model = param_string(params, "model", options_.model);
  options.provider = param_string(params, "provider");
  options.api_key_spec = param_string(params, "apiKeySpec");
  options.provider_kind = param_string(params, "providerKind");
  options.provider_base_url = param_string(params, "providerBaseUrl");
  options.clear_api_key = param_bool(params, "clearApiKey", false);
  if (params.contains("providerHeaders") &&
      params["providerHeaders"].is_object()) {
    for (const auto& [name, value] : params["providerHeaders"].items()) {
      if (value.is_string()) {
        options.provider_headers.emplace_back(name, value.get<std::string>());
      }
    }
  }
  // Resolve catalog provider ids exactly like agent.prompt does.
  if (!options.provider.empty() && catalog_ != nullptr &&
      !catalog_->is_builtin_provider_id(options.provider)) {
    const nlohmann::json resolved = catalog_->resolve_provider(
        {{"providerId", options.provider}, {"model", options.model}});
    if (resolved.value("ok", false)) {
      options.provider_kind = resolved.value("kind", std::string());
      options.provider_base_url = resolved.value("baseUrl", std::string());
      if (resolved.contains("headers") && resolved.at("headers").is_object()) {
        options.provider_headers.clear();
        for (const auto& [name, value] : resolved.at("headers").items()) {
          if (value.is_string()) {
            options.provider_headers.emplace_back(name, value.get<std::string>());
          }
        }
      }
      if (options.api_key_spec.empty()) {
        options.api_key_spec = resolved.value("apiKeySpec", std::string());
      }
      options.clear_api_key = resolved.value("anonymous", false);
      if (options.model.empty() || !param_has(params, "model")) {
        const std::string catalog_model =
            resolved.value("model", std::string());
        if (!catalog_model.empty()) {
          options.model = catalog_model;
        }
      }
    }
  }
  return options;
}

nlohmann::json RpcDispatcher::session_translate_text(
    const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string text = require_string(params, "text");
  std::string target = param_string(params, "targetLanguage");
  if (target.empty()) {
    target = param_string(params, "locale");
  }
  const SessionTitleOptions options = text_llm_options(params);
  const std::string session_id = session_id_param(params);
  std::string error;
  const std::string translation_id = agent_->translate_text_async(
      text, target, options,
      [this, session_id](const std::string& type, nlohmann::json event_params) {
        if (!session_id.empty() && !event_params.contains("sessionId")) {
          event_params["sessionId"] = session_id;
        }
        emit_event(type, std::move(event_params));
      },
      &error);
  if (translation_id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to start translation" : error);
  }
  return {{"ok", true},
          {"status", "pending"},
          {"translationId", translation_id},
          {"translation_id", translation_id},
          {"sessionId", session_id},
          {"targetLanguage", target}};
}

nlohmann::json RpcDispatcher::session_paraphrase_text(
    const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string text = require_string(params, "text");
  std::string target = param_string(params, "targetLanguage");
  if (target.empty()) {
    target = param_string(params, "locale");
  }
  const SessionTitleOptions options = text_llm_options(params);
  const std::string session_id = session_id_param(params);
  std::string error;
  const std::string paraphrase_id = agent_->paraphrase_text_async(
      text, target, options,
      [this, session_id](const std::string& type, nlohmann::json event_params) {
        if (!session_id.empty() && !event_params.contains("sessionId")) {
          event_params["sessionId"] = session_id;
        }
        emit_event(type, std::move(event_params));
      },
      &error);
  if (paraphrase_id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to start paraphrase" : error);
  }
  return {{"ok", true},
          {"status", "pending"},
          {"paraphraseId", paraphrase_id},
          {"paraphrase_id", paraphrase_id},
          {"sessionId", session_id},
          {"targetLanguage", target}};
}

nlohmann::json RpcDispatcher::session_proofread_text(
    const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string text = require_string(params, "text");
  const SessionTitleOptions options = text_llm_options(params);
  const std::string session_id = session_id_param(params);
  std::string error;
  const std::string proofread_id = agent_->proofread_text_async(
      text, options,
      [this, session_id](const std::string& type, nlohmann::json event_params) {
        if (!session_id.empty() && !event_params.contains("sessionId")) {
          event_params["sessionId"] = session_id;
        }
        emit_event(type, std::move(event_params));
      },
      &error);
  if (proofread_id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to start prompt proofreading" : error);
  }
  return {{"ok", true},
          {"status", "pending"},
          {"proofreadId", proofread_id},
          {"proofread_id", proofread_id},
          {"sessionId", session_id}};
}

nlohmann::json RpcDispatcher::session_generate_title(
    const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  // Use the opening message of the active branch so the LLM names the
  // session from its first sentence/prompt rather than the latest turns.
  const std::vector<std::string> path_ids = loaded->path_to(loaded->active_leaf());
  std::string first_user;
  std::string first_any;
  const auto strip_context = [](std::string text) {
    while (true) {
      const auto first = text.find_first_not_of(" \t\r\n");
      if (first == std::string::npos) return std::string();
      text = text.substr(first);
      const bool context_block =
          text.rfind("[Session folders]", 0) == 0 ||
          text.rfind("[Session info]", 0) == 0 ||
          text.rfind("[Session harness]", 0) == 0 ||
          text.rfind("[Session mode]", 0) == 0 ||
          text.rfind("[Attached files]", 0) == 0 ||
          text.rfind("[Timestamp]", 0) == 0 ||
          text.rfind("[CLAUDE.md", 0) == 0 ||
          text.rfind("[Attached:", 0) == 0 ||
          text.rfind("[SESSION PURPOSE]", 0) == 0;
      if (!context_block) return text;
      const std::size_t next = text.find("\n\n");
      if (next == std::string::npos) return std::string();
      text = text.substr(next + 2);
    }
  };
  for (const std::string& entry_id : path_ids) {
    const session::SessionEntry* entry = loaded->find(entry_id);
    if (entry == nullptr || entry->type != session::EntryType::Message) {
      continue;
    }
    const std::string role = entry->value.value("role", std::string());
    if (role != "user" && role != "assistant" && role != "supervisor") {
      continue;
    }
    std::string content = agent::ContextAssembler::content_to_text(
        entry->value.contains("content") ? entry->value.at("content")
                                         : nlohmann::json());
    content = strip_context(std::move(content));
    if (content.empty()) continue;
    if (content.rfind("[TOOL ", 0) == 0) continue;
    if (first_any.empty()) first_any = content;
    if (role == "user" && first_user.empty()) {
      first_user = content;
      break;
    }
  }
  std::string source = !first_user.empty() ? first_user : first_any;
  source = platform::truncate_utf8_bytes(source, 4000);
  if (source.empty()) {
    fail(ErrorCode::InvalidParams,
         "session has no conversation content to name");
  }
  const SessionTitleOptions title_options = text_llm_options(params);
  std::string title_error;
  const std::string title =
      agent_->suggest_session_title(source, title_options, &title_error);
  if (title.empty()) {
    fail(ErrorCode::ApplicationError,
         title_error.empty() ? "failed to generate session title" : title_error);
  }
  const nlohmann::json renamed =
      session_manage("rename", {{"sessionId", id}, {"title", title}},
                     "llm");
  nlohmann::json result = renamed;
  if (result.is_object()) {
    result["title"] = title;
  }
  return result;
}

nlohmann::json RpcDispatcher::session_summarize_context(
    const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  const nlohmann::json result = agent_->summarize_context(id, &error);
  if (result.is_null()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to summarize session context" : error);
  }
  emit_event("session.compacted",
             {{"sessionId", id},
              {"tokensBefore", result.value("tokensBefore", 0)},
              {"tokensAfter", result.value("tokensAfter", 0)},
              {"usedLlm", result.value("usedLlm", false)}});
  return result;
}

namespace {

std::filesystem::path resolve_worktree_path(
    const std::string& raw, const std::filesystem::path& workspace) {
  if (raw.empty()) {
    return {};
  }
  std::filesystem::path path = platform::path_from_utf8(raw);
  if (path.is_relative()) {
    path = workspace / path;
  }
  return path.lexically_normal();
}

std::string pty_change_directory_command(const std::string& cwd) {
  // Only default interactive shells receive this (explicit PTY commands are
  // skipped in RpcPtyService::send_to_session). Windows defaults to
  // PowerShell, where a single-quoted -LiteralPath avoids `$` expansion and
  // backtick escaping; POSIX shells use single-quote escaping.
#ifdef _WIN32
  std::string escaped;
  escaped.reserve(cwd.size() + 4);
  for (const char ch : cwd) {
    if (ch == '\'') {
      escaped += "''";
    } else {
      escaped.push_back(ch);
    }
  }
  return "Set-Location -LiteralPath '" + escaped + "'\r";
#else
  std::string escaped;
  escaped.reserve(cwd.size() + 4);
  for (const char ch : cwd) {
    if (ch == '\'') {
      escaped += "'\\''";
    } else {
      escaped.push_back(ch);
    }
  }
  return "cd '" + escaped + "'\r";
#endif
}

}  // namespace

nlohmann::json RpcDispatcher::worktree_detect(const nlohmann::json& params) {
  std::string raw = param_string(params, "path");
  if (raw.empty()) {
    raw = param_string(params, "cwd", param_string(params, "folder"));
  }
  std::filesystem::path path = options_.workspace;
  if (!raw.empty()) {
    path = resolve_worktree_path(raw, options_.workspace);
  }
  auto runner = exec::make_process_runner();
  const git::RepositoryInfo info = git::detect_repository(path, *runner);
  return {{"ok", true},
          {"isRepository", info.is_repository},
          {"repoRoot",
           info.is_repository ? platform::path_to_utf8(info.repo_root)
                              : std::string()},
          {"baseBranch", info.base_branch},
          {"error", info.error}};
}

nlohmann::json RpcDispatcher::worktree_status(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  nlohmann::json result = {{"ok", true},
                           {"sessionId", id},
                           {"mode", "standard"},
                           {"active", false},
                           {"dirty", false},
                           {"changedFiles", 0},
                           {"changes", nlohmann::json::array()},
                           {"exists", false}};
  const auto& worktree = loaded->header().worktree;
  if (!worktree.has_value()) {
    result["worktree"] = nullptr;
    return result;
  }
  const std::string mode =
      worktree->mode.empty()
          ? (worktree->worktree_path.empty() ? "standard" : "worktree")
          : worktree->mode;
  result["worktree"] = worktree->to_json();
  result["mode"] = mode;
  result["active"] = worktree->uses_worktree();
  if (!worktree->uses_worktree()) {
    return result;
  }
  const std::filesystem::path wt_path =
      platform::path_from_utf8(worktree->worktree_path);
  std::error_code ec;
  result["exists"] = std::filesystem::is_directory(wt_path, ec);
  auto runner = exec::make_process_runner();
  const git::WorktreeStatus status =
      git::worktree_status(*worktree, *runner);
  result["dirty"] = status.dirty;
  result["changedFiles"] = status.changed_files;
  nlohmann::json changes = nlohmann::json::array();
  for (std::size_t i = 0;
       i < status.changes.size() && i < 100; ++i) {
    changes.push_back(status.changes[i]);
  }
  result["changes"] = std::move(changes);
  if (!status.error.empty()) {
    result["error"] = status.error;
  }
  return result;
}

nlohmann::json RpcDispatcher::worktree_attach(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  auto& header = loaded->header();
  if (header.worktree.has_value() && header.worktree->uses_worktree()) {
    return {{"ok", true},
            {"sessionId", id},
            {"alreadyAttached", true},
            {"mode", "worktree"},
            {"cwd", header.cwd},
            {"worktree", header.worktree->to_json()}};
  }

  std::string raw_source = param_string(params, "path");
  if (raw_source.empty()) {
    raw_source = param_string(params, "cwd");
  }
  std::filesystem::path source_path;
  if (!raw_source.empty()) {
    source_path = resolve_worktree_path(raw_source, options_.workspace);
  } else if (header.worktree.has_value() &&
             !header.worktree->repo_root.empty()) {
    source_path = platform::path_from_utf8(header.worktree->repo_root);
  } else if (!header.cwd.empty()) {
    source_path = platform::path_from_utf8(header.cwd);
  } else {
    source_path = options_.workspace;
  }

  bool carry_changes = param_bool(params, "carryChanges", true);
  if (params.contains("carry_changes")) {
    carry_changes = param_bool(params, "carry_changes", carry_changes);
  }
  auto runner = exec::make_process_runner();
  std::string attach_error;
  auto worktree =
      git::attach_worktree(id, source_path, *runner, carry_changes,
                           &attach_error);
  if (!worktree.has_value()) {
    fail(ErrorCode::ApplicationError,
         attach_error.empty() ? "failed to create git worktree" : attach_error,
         {{"errorClass", "worktree_attach_failed"}});
  }
  worktree->session_id = id;
  worktree->mode = "worktree";
  worktree->status = "active";
  worktree->active_cwd = worktree->worktree_path;
  header.cwd = worktree->worktree_path;
  header.worktree = *worktree;
  std::string save_error;
  if (!loaded->save(&save_error)) {
    fail(ErrorCode::ApplicationError,
         save_error.empty() ? "failed to save session" : save_error);
  }
  sessions_.update_session_header(id, header, nullptr);
  if (pty_ && pty_->available()) {
    pty_->send_to_session(id, pty_change_directory_command(header.cwd));
  }
  const nlohmann::json worktree_json = worktree->to_json();
  emit_event("session.worktree_changed",
             {{"sessionId", id},
              {"mode", "worktree"},
              {"cwd", header.cwd},
              {"worktree", worktree_json}});
  return {{"ok", true},
          {"sessionId", id},
          {"alreadyAttached", false},
          {"mode", "worktree"},
          {"cwd", header.cwd},
          {"worktree", worktree_json}};
}

nlohmann::json RpcDispatcher::leave_worktree_locked(
    const std::string& id, bool closing, const std::string& action,
    const std::string& message) {
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  auto& header = loaded->header();
  if (!header.worktree.has_value() || !header.worktree->uses_worktree()) {
    fail(ErrorCode::InvalidParams,
         "session is not using a git worktree",
         {{"errorClass", "worktree_not_active"}});
  }
  const session::SessionWorktree original = *header.worktree;
  const session::SessionHeader original_header = header;
  const std::string repo_root = original.repo_root;

  // Move the session cwd out of the worktree and notify PTYs before removing
  // the directory; Windows refuses to delete a directory that is a shell's
  // current directory. If the git operation fails we restore the header and
  // notify PTYs back to the worktree.
  header.cwd = repo_root;
  if (header.worktree.has_value()) {
    header.worktree->mode = "standard";
    header.worktree->active_cwd = repo_root;
    header.worktree->worktree_path.clear();
  }
  if (!loaded->save(&error)) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to save session" : error);
  }
  sessions_.update_session_header(id, header, nullptr);
  if (pty_ && pty_->available()) {
    pty_->send_to_session(id, pty_change_directory_command(repo_root));
  }

  auto runner = exec::make_process_runner();
  bool branch_deleted = false;
  bool auto_committed = false;
  std::string operation_error;
  const bool ok =
      closing
          ? git::close_worktree(original, *runner, action, message,
                                &branch_deleted, &operation_error)
          : git::detach_worktree(original, *runner, action, message,
                                 &branch_deleted, &auto_committed,
                                 &operation_error);
  if (!ok) {
    loaded->header() = original_header;
    loaded->save(nullptr);
    sessions_.update_session_header(id, original_header, nullptr);
    std::error_code ec;
    if (pty_ && pty_->available() &&
        std::filesystem::is_directory(
            platform::path_from_utf8(original.worktree_path), ec)) {
      pty_->send_to_session(
          id, pty_change_directory_command(original.worktree_path));
    }
    const char* default_message =
        closing ? "failed to close git worktree"
                : "failed to detach git worktree";
    fail(ErrorCode::ApplicationError,
         operation_error.empty() ? std::string(default_message)
                                 : operation_error,
         {{"errorClass",
           closing ? "worktree_close_failed" : "worktree_detach_failed"}});
  }

  auto& updated = *loaded->header().worktree;
  updated.mode = "standard";
  updated.active_cwd = repo_root;
  updated.worktree_path.clear();
  updated.status = closing ? "closed" : "standard";
  if (branch_deleted || action == "discard") {
    updated.branch_name.clear();
  }
  if (!loaded->save(&error)) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to save session" : error);
  }
  sessions_.update_session_header(id, loaded->header(), nullptr);
  const nlohmann::json worktree_json = loaded->header().worktree->to_json();
  nlohmann::json event_params = {{"sessionId", id},
                                 {"mode", "standard"},
                                 {"cwd", repo_root},
                                 {"branchDeleted", branch_deleted},
                                 {"autoCommitted", auto_committed},
                                 {"worktree", worktree_json}};
  if (closing) {
    event_params["closed"] = true;
  }
  emit_event("session.worktree_changed", event_params);
  nlohmann::json result = {{"ok", true},
                           {"sessionId", id},
                           {"mode", "standard"},
                           {"cwd", repo_root},
                           {"branchDeleted", branch_deleted},
                           {"autoCommitted", auto_committed},
                           {"worktree", worktree_json}};
  if (closing) {
    result["closed"] = true;
  }
  return result;
}

nlohmann::json RpcDispatcher::worktree_detach(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  std::string strategy = param_string(params, "strategy");
  if (strategy.empty()) {
    strategy = param_string(params, "action");
  }
  if (strategy.empty()) {
    strategy = "keep";
  }
  return leave_worktree_locked(id, false, strategy,
                               param_string(params, "message"));
}

nlohmann::json RpcDispatcher::worktree_close(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  std::string action = param_string(params, "action");
  if (action.empty()) {
    action = param_string(params, "strategy");
  }
  return leave_worktree_locked(id, true, action,
                               param_string(params, "message"));
}

nlohmann::json RpcDispatcher::worktree_orphans(const nlohmann::json& params) {
  (void)params;
  auto runner = exec::make_process_runner();
  const std::vector<git::OrphanWorktree> orphans =
      git::find_orphan_worktrees(options_.data_dir, options_.workspace,
                                 *runner);
  nlohmann::json items = nlohmann::json::array();
  for (const auto& orphan : orphans) {
    items.push_back({{"repo_root", orphan.repo_root},
                     {"worktree_path", orphan.worktree_path},
                     {"branch_name", orphan.branch_name}});
  }
  return {{"ok", true}, {"orphans", items}, {"count", items.size()}};
}

nlohmann::json RpcDispatcher::worktree_prune(const nlohmann::json& params) {
  auto runner = exec::make_process_runner();
  const std::vector<git::OrphanWorktree> detected =
      git::find_orphan_worktrees(options_.data_dir, options_.workspace,
                                 *runner);
  std::vector<git::OrphanWorktree> orphans;
  if (params.contains("orphans") && params["orphans"].is_array()) {
    for (const auto& item : params["orphans"]) {
      if (!item.is_object()) {
        continue;
      }
      const std::string repo_root = item.value("repo_root", std::string());
      const std::string worktree_path =
          item.value("worktree_path", std::string());
      if (repo_root.empty() || worktree_path.empty()) {
        continue;
      }
      const auto found = std::find_if(
          detected.begin(), detected.end(), [&](const git::OrphanWorktree& d) {
            return d.repo_root == repo_root &&
                   d.worktree_path == worktree_path;
          });
      if (found == detected.end()) {
        fail(ErrorCode::InvalidParams,
             "worktree path is not an orphan worktree: " + worktree_path);
      }
      orphans.push_back(*found);
    }
  } else {
    orphans = detected;
  }
  if (orphans.empty()) {
    return {{"ok", true}, {"pruned", 0}};
  }
  std::string error;
  if (!git::prune_worktrees(orphans, *runner, &error)) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to prune orphan worktrees" : error);
  }
  emit_event("worktree.pruned", {{"count", orphans.size()}});
  return {{"ok", true}, {"pruned", orphans.size()}};
}

nlohmann::json RpcDispatcher::session_output(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                           : error);
  }
  const session::SessionEntry* latest = nullptr;
  for (const auto& entry : loaded->entries()) {
    if (entry.type == session::EntryType::SessionOutput) {
      latest = &entry;
    }
  }
  if (latest == nullptr) {
    return {{"sessionId", id}, {"found", false}};
  }
  const auto& value = latest->value;
  return {{"sessionId", id},
          {"found", true},
          {"entryId", latest->id()},
          {"version", value.contains("version") ? value.at("version")
                                                : nlohmann::json(0)},
          {"output", value.contains("output") ? value.at("output")
                                              : nlohmann::json(nullptr)}};
}

nlohmann::json RpcDispatcher::session_pin(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  auto* node = sessions_.graph().find(id);
  if (node == nullptr) {
    fail(ErrorCode::NotFound, "session not found in graph: " + id);
  }
  const bool pinned = param_bool(params, "pinned", true);
  node->pinned = pinned;
  if (pinned) {
    int order = param_int(params, "order", -1);
    if (order < 0) {
      int maximum = 0;
      for (const auto& [other_id, item] : sessions_.graph().nodes()) {
        (void)other_id;
        if (item.pinned) {
          maximum = std::max(maximum, item.pinOrder + 1);
        }
      }
      order = maximum;
    }
    node->pinOrder = order;
  } else {
    node->pinOrder = 0;
  }
  std::string error;
  sessions_.graph().save(&error);
  emit_event("session.pinned", {{"sessionId", id}, {"pinned", pinned}});
  return {{"sessionId", id},
          {"pinned", node->pinned},
          {"pinOrder", node->pinOrder}};
}

nlohmann::json RpcDispatcher::session_set_status(
    const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const std::string raw = require_string(params, "status");
  const std::string status = session_status_name(raw);
  if (status.empty()) {
    fail(ErrorCode::InvalidParams,
         "status must be active, idle, dormant or archived",
         {{"status", raw}});
  }
  if (!sessions_.graph().set_status(id, status)) {
    fail(ErrorCode::NotFound, "session not found in graph: " + id);
  }
  if (status == "active") {
    sessions_.graph().wake(id);
  }
  std::string error;
  sessions_.graph().save(&error);
  emit_event("session.status", {{"sessionId", id}, {"status", status}});
  return {{"sessionId", id}, {"status", status}};
}

nlohmann::json RpcDispatcher::session_layout(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  if (param_bool(params, "reset", false)) {
    const std::string explicit_id = param_string(params, "sessionId");
    const std::string project_id = param_string(params, "projectId");
    std::string error;
    if (!explicit_id.empty()) {
      if (!sessions_.graph().set_layout(explicit_id, std::nullopt, std::nullopt,
                                        &error)) {
        fail(ErrorCode::NotFound, error);
      }
      if (!sessions_.graph().save(&error)) {
        fail(ErrorCode::InternalError, error);
      }
      emit_event("session.layout", {{"sessionId", explicit_id},
                                    {"layoutX", nullptr},
                                    {"layoutY", nullptr},
                                    {"reset", true}});
      return {{"ok", true},
              {"sessionId", explicit_id},
              {"layoutX", nullptr},
              {"layoutY", nullptr},
              {"reset", true}};
    }
    const std::vector<std::string> cleared =
        sessions_.graph().clear_layouts(project_id);
    if (!sessions_.graph().save(&error)) {
      fail(ErrorCode::InternalError, error);
    }
    emit_event("session.layout",
               {{"reset", true}, {"projectId", project_id}, {"cleared", cleared}});
    return {{"ok", true}, {"reset", true}, {"cleared", cleared}};
  }

  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }

  auto read_coord = [&](const char* primary, const char* fallback) {
    struct Coord {
      bool present = false;
      bool is_null = false;
      bool valid_number = false;
      double value = 0.0;
    };
    Coord out;
    if (!params.is_object()) {
      return out;
    }
    const char* key = nullptr;
    if (params.contains(primary)) {
      key = primary;
    } else if (params.contains(fallback)) {
      key = fallback;
    }
    if (key == nullptr) {
      return out;
    }
    out.present = true;
    const auto& field = params.at(key);
    if (field.is_null()) {
      out.is_null = true;
    } else if (field.is_number()) {
      const double v = field.get<double>();
      if (std::isfinite(v)) {
        out.valid_number = true;
        out.value = v;
      }
    }
    return out;
  };

  const auto cx = read_coord("layoutX", "x");
  const auto cy = read_coord("layoutY", "y");
  std::optional<double> layout_x;
  std::optional<double> layout_y;
  if (cx.present && cy.present && cx.is_null && cy.is_null) {
    // Clear layout for this node.
  } else if (cx.present && cy.present && cx.valid_number && cy.valid_number) {
    layout_x = cx.value;
    layout_y = cy.value;
  } else {
    fail(ErrorCode::InvalidParams,
         "layoutX and layoutY must both be finite numbers or null");
  }

  std::string error;
  if (!sessions_.graph().set_layout(id, layout_x, layout_y, &error)) {
    if (sessions_.graph().find(id) == nullptr) {
      fail(ErrorCode::NotFound, error);
    }
    fail(ErrorCode::InvalidParams, error);
  }
  if (!sessions_.graph().save(&error)) {
    fail(ErrorCode::InternalError, error);
  }
  const nlohmann::json jx =
      layout_x.has_value() ? nlohmann::json(*layout_x) : nlohmann::json(nullptr);
  const nlohmann::json jy =
      layout_y.has_value() ? nlohmann::json(*layout_y) : nlohmann::json(nullptr);
  emit_event("session.layout",
             {{"sessionId", id}, {"layoutX", jx}, {"layoutY", jy}});
  return {{"ok", true}, {"sessionId", id}, {"layoutX", jx}, {"layoutY", jy}};
}

nlohmann::json RpcDispatcher::session_harness_get(
    const nlohmann::json& params) {
  // No state lock: this reads one session and touches no shared state. Holding
  // the lock for the whole read made every other request wait behind it.
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const std::string leaf = param_string(params, "leaf");

  // A session stored in SQLite is resolved from its tree shape, its harness
  // change bodies and its header, without parsing every entry. The rules are
  // the same as session::effective_harness and the source lookup below.
  const std::filesystem::path stored_path =
      find_session_file(options_.data_dir, id);
  std::string store_error;
  const auto snapshot =
      stored_path.empty() ? nullptr : stored_snapshot(stored_path);
  if (snapshot) {
    const StoredSessionGraph graph(snapshot->rows, snapshot->activeLeaf);
    const std::string target = leaf.empty() ? graph.active_leaf() : leaf;
    const std::vector<std::string> path = graph.path_to(target);
    std::unordered_map<std::string, nlohmann::json> bodies;
    if (!session::store_bodies(stored_path, {}, {"harness_change"}, &bodies,
                               &store_error)) {
      fail(ErrorCode::InternalError, store_error);
    }
    const std::string header_harness =
        session::SessionHeader::from_json(snapshot->header).harness;

    // Source: the nearest harness change on the path, whatever it holds.
    std::string source = "default";
    std::string entry_id;
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
      const session::GraphRow* row = graph.find(*it);
      if (row != nullptr && row->type == "harness_change") {
        source = "change";
        entry_id = row->entryId;
        break;
      }
    }
    if (source == "default" && !header_harness.empty()) {
      source = "header";
    }

    // Effective harness: the nearest change that names one, else the header,
    // else "coding".
    std::string effective;
    for (auto it = path.rbegin(); it != path.rend() && effective.empty(); ++it) {
      const session::GraphRow* row = graph.find(*it);
      if (row == nullptr || row->type != "harness_change") {
        continue;
      }
      const auto found = bodies.find(*it);
      if (found == bodies.end()) {
        continue;
      }
      const auto harness = found->second.find("harness");
      if (harness != found->second.end() && harness->is_string()) {
        effective = harness->get<std::string>();
      }
    }
    if (effective.empty()) {
      effective = header_harness.empty() ? "coding" : header_harness;
    }
    return {{"sessionId", id},
            {"harness", effective},
            {"source", source},
            {"entryId", entry_id},
            {"leaf", target}};
  }

  std::string error;
  const auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound,
         error.empty() ? "session not found: " + id : error);
  }
  const std::string target =
      leaf.empty() ? loaded->active_leaf() : leaf;
  const std::string effective = session::effective_harness(*loaded, leaf);

  std::string source = "default";
  std::string entry_id;
  const std::vector<std::string> path = loaded->path_to(target);
  for (auto it = path.rbegin(); it != path.rend(); ++it) {
    const session::SessionEntry* entry = loaded->find(*it);
    if (entry != nullptr && entry->type == session::EntryType::HarnessChange) {
      source = "change";
      entry_id = entry->id();
      break;
    }
  }
  if (source == "default" && !loaded->header().harness.empty()) {
    source = "header";
  }
  return {{"sessionId", id},
          {"harness", effective},
          {"source", source},
          {"entryId", entry_id},
          {"leaf", target}};
}

nlohmann::json RpcDispatcher::session_harness_set(
    const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const std::string harness_id = require_string(params, "harness");
  if (harness_registry_.size() > 0 &&
      harness_registry_.find(harness_id) == nullptr) {
    fail(ErrorCode::InvalidParams, "unknown harness: " + harness_id,
         {{"harness", harness_id}});
  }
  const std::string reason = param_string(params, "reason", "user");
  std::string error;
  auto loaded = load_session(id, &error);
  if (!loaded.has_value()) {
    fail(ErrorCode::NotFound,
         error.empty() ? "session not found: " + id : error);
  }
  const std::string previous =
      session::effective_harness(*loaded, loaded->active_leaf());
  const std::string entry_id =
      loaded->append_harness_change(harness_id, previous, reason);
  if (!loaded->save(&error)) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to save session" : error);
  }

  // A harness change only takes effect at the next turn boundary, so an
  // active run reports pending instead of failing.
  bool pending = false;
  if (agent_ != nullptr) {
    const nlohmann::json status = agent_->status();
    const std::string running_session = status.value("sessionId", std::string());
    pending = status.value("running", false) &&
              (running_session.empty() || running_session == id);
  }
  emit_event("session.harness_changed",
             {{"sessionId", id},
              {"harness", harness_id},
              {"previous", previous},
              {"reason", reason},
              {"pending", pending}});
  return {{"sessionId", id},
          {"harness", harness_id},
          {"previous", previous},
          {"pending", pending},
          {"entryId", entry_id}};
}

nlohmann::json RpcDispatcher::harness_list(const nlohmann::json& params) {
  (void)params;
  StateLock guard(state_mutex_, lock_observer_, __func__);
  nlohmann::json items = nlohmann::json::array();
  for (const auto* definition : harness_registry_.list()) {
    items.push_back(
        {{"id", definition->id},
         {"label", definition->label},
         {"driver", definition->driver},
         {"modelRole", definition->model_role},
         {"tools",
          {{"allow", definition->tools.allow},
           {"deny", definition->tools.deny}}},
         {"permissions",
          {{"write", write_permission_name(definition->permissions.write)},
           {"writeScope", definition->permissions.write_scope},
           {"exec", exec_permission_name(definition->permissions.exec)}}},
         {"context",
          {{"brief", definition->context.brief},
           {"foreignToolBlocks", definition->context.foreign_tool_blocks},
           {"topicShift", definition->context.topic_shift}}},
         {"ui",
          {{"color", definition->ui.color},
           {"icon", definition->ui.icon},
           {"order", definition->ui.order}}}});
  }
  return {{"harnesses", std::move(items)}, {"errors", harness_errors_}};
}

nlohmann::json RpcDispatcher::session_manage(const std::string& action,
                                             nlohmann::json params,
                                             const std::string& actor) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  if (!params.is_object()) {
    params = nlohmann::json::object();
  }
  params["action"] = action;

  // Friendly RPC aliases.
  if (params.contains("fromSession")) {
    params["sourceSessionId"] = params.at("fromSession");
  }
  if (params.contains("toSession")) {
    params["sessionId"] = params.at("toSession");
  }
  if (action == "move" && param_bool(params, "root", false)) {
    params.erase("parentSessionId");
    params.erase("sourceSessionId");
    params.erase("projectId");
  }
  if (!params.contains("sessionId") && action != "create" &&
      action != "plan" && !default_session_id_.empty()) {
    params["sessionId"] = default_session_id_;
  }

  const std::string harness_id =
      action == "create" ? param_string(params, "harness") : std::string();
  if (!harness_id.empty() && harness_registry_.size() > 0 &&
      harness_registry_.find(harness_id) == nullptr) {
    fail(ErrorCode::InvalidParams, "unknown harness: " + harness_id,
         {{"harness", harness_id}});
  }

  if (action == "branch" && agent_ != nullptr) {
    const std::string branch_session =
        param_string(params, "sessionId").empty()
            ? sessions_.current_session_id()
            : param_string(params, "sessionId");
    const nlohmann::json status = agent_->status();
    bool active_foreground_run = false;
    const bool has_active_runs =
        status.is_object() && status.contains("activeRuns") &&
        status.at("activeRuns").is_array();
    if (has_active_runs) {
      for (const auto& run : status.at("activeRuns")) {
        if (run.is_object() &&
            run.value("sessionId", std::string()) == branch_session) {
          active_foreground_run = true;
          break;
        }
      }
    } else if (status.is_object() && status.value("running", false)) {
      const std::string running_session =
          status.value("sessionId", std::string());
      active_foreground_run =
          running_session.empty() || running_session == branch_session;
    }
    if (active_foreground_run) {
      fail(ErrorCode::Conflict,
           "cannot switch branch while an agent run is active in this session");
    }
  }

  auto request = supervisor::SessionManageRequest::from_json(params);
  auto result = sessions_.handle(request, actor, request.rationale);

  if (!result.ok) {
    ErrorCode code = ErrorCode::ApplicationError;
    if (result.needs_confirmation) {
      code = ErrorCode::ApprovalRequired;
    } else if (result.error_class == "session_not_found" ||
               result.error_class == "edge_not_found" ||
               result.error_class == "entry_not_found") {
      code = ErrorCode::NotFound;
    } else if (result.error_class == "invalid_arguments" ||
               result.error_class == "invalid_ports" ||
               result.error_class == "invalid_port_value" ||
               result.error_class == "invalid_connection" ||
               result.error_class == "unknown_action") {
      code = ErrorCode::InvalidParams;
    }
    fail(code, result.error.empty() ? "session operation failed" : result.error,
         {{"errorClass", result.error_class},
          {"nextActions", result.next_actions},
          {"needsConfirmation", result.needs_confirmation}});
  }

  if (action == "create" && !result.session_id.empty()) {
    default_session_id_ = result.session_id;
    if (!harness_id.empty()) {
      // SessionManager keeps an in-memory copy of every session, so the
      // harness header must be updated there as well (not only on disk).
      std::string harness_error;
      if (sessions_.set_harness(result.session_id, harness_id, &harness_error)) {
        result.data["harness"] = harness_id;
      } else {
        result.data["harnessError"] = harness_error;
      }
    }
  }

  nlohmann::json event_params = {{"sessionId", result.session_id},
                                 {"data", result.data}};
  if (action == "create") {
    emit_event("session.created", event_params);
  } else if (action == "publish_output" || action == "summarize_back") {
    emit_event("session.output", event_params);
  } else if (action == "send") {
    emit_event("session.input", event_params);
  } else if (action == "connect") {
    emit_event("session.connected", event_params);
  } else if (action == "disconnect") {
    emit_event("session.disconnected", event_params);
  } else if (action == "move") {
    emit_event("session.moved", event_params);
  } else if (action == "rename") {
    emit_event("session.renamed", event_params);
  } else if (action == "archive" || action == "delete") {
    emit_event("session.archived", event_params);
  } else if (action == "plan") {
    emit_event("session.plan", event_params);
  } else if (action == "ports" || action == "port_set") {
    emit_event("session.ports", event_params);
  } else if (action.rfind("project_", 0) == 0) {
    emit_event("project.updated", event_params);
  } else {
    emit_event("session.lifecycle", event_params);
  }

  return session_manage_result_json(result);
}

nlohmann::json RpcDispatcher::session_action(const std::string& action,
                                             nlohmann::json params,
                                             const std::string& actor) {
  try {
    return session_manage(action, std::move(params), actor);
  } catch (const RpcFailure& failure) {
    nlohmann::json result = {{"ok", false},
                             {"error", failure.error.message},
                             {"errorClass", ""}};
    if (failure.error.data.is_object()) {
      result["data"] = failure.error.data;
      if (failure.error.data.contains("errorClass") &&
          failure.error.data.at("errorClass").is_string()) {
        result["errorClass"] =
            failure.error.data.at("errorClass").get<std::string>();
      }
    } else if (!failure.error.data.is_null()) {
      result["data"] = failure.error.data;
    }
    return result;
  } catch (const std::exception& error) {
    return {{"ok", false},
            {"error", error.what()},
            {"errorClass", "internal_error"}};
  }
}

// ---------------------------------------------------------------------------
// port.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::port_list(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  const auto* node = sessions_.graph().find(id);
  if (node == nullptr) {
    fail(ErrorCode::NotFound, "session not found in graph: " + id);
  }
  nlohmann::json in_ports = nlohmann::json::array();
  for (const auto& port : node->inPorts) {
    in_ports.push_back(port.to_json());
  }
  nlohmann::json out_ports = nlohmann::json::array();
  for (const auto& port : node->outPorts) {
    out_ports.push_back(port.to_json());
  }
  nlohmann::json out_values = nlohmann::json::object();
  for (const auto& [name, value] : node->outValues) {
    out_values[name] = port_value_json(value);
  }
  nlohmann::json in_values = nlohmann::json::object();
  for (const auto& [name, values] : node->inValues) {
    nlohmann::json list = nlohmann::json::array();
    for (const auto& value : values) {
      list.push_back(received_input_json(value));
    }
    in_values[name] = std::move(list);
  }
  return {{"sessionId", id},
          {"in", std::move(in_ports)},
          {"out", std::move(out_ports)},
          {"outValues", std::move(out_values)},
          {"inValues", std::move(in_values)},
          {"missingRequired", sessions_.graph().missing_required(id)},
          {"requiredSatisfied", sessions_.graph().required_satisfied(id)}};
}

nlohmann::json RpcDispatcher::port_set(const nlohmann::json& params) {
  if (param_has(params, "portName")) {
    return session_manage("port_set", params);
  }
  return session_manage("ports", params);
}

// ---------------------------------------------------------------------------
// task.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::task_list(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string error;
  std::vector<task::Task> items = tasks_.list_tasks(&error);
  const std::string status_filter = param_string(params, "status");
  const std::string project_filter = param_string(params, "projectId");
  nlohmann::json result = nlohmann::json::array();
  for (const auto& item : items) {
    if (!status_filter.empty() &&
        std::string(task::to_string(item.status)) != status_filter) {
      continue;
    }
    if (!project_filter.empty() &&
        (!item.project_id.has_value() || *item.project_id != project_filter)) {
      continue;
    }
    result.push_back(task::task_to_json(item));
  }
  return {{"tasks", std::move(result)}, {"summary", task_totals_json(items)}};
}

nlohmann::json RpcDispatcher::task_get(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "taskId");
  std::string error;
  const auto found = tasks_.get_task(id, &error);
  if (!found.has_value()) {
    fail(ErrorCode::NotFound,
         error.empty() ? "task not found: " + id : error);
  }
  return task::task_to_json(*found);
}

nlohmann::json RpcDispatcher::task_create(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string id = param_string(params, "taskId", param_string(params, "id"));
  if (id.empty()) {
    id = next_task_id(tasks_);
  }
  nlohmann::json document = {
      {"id", id},
      {"title", require_string(params, "title")},
      {"status", param_string(params, "status", "draft")},
  };
  for (const char* key : {"projectId", "parentId", "priority", "dependsOn",
                         "labels", "linkedSessions", "backend", "spec",
                         "execution", "notes"}) {
    if (param_has(params, key)) {
      document[key] = param_json(params, key);
    }
  }
  if (param_has(params, "success")) {
    document["success"] = param_json(params, "success");
  }
  task::Task created = task::task_from_json(document);
  std::string error;
  created = tasks_.create_task(created, &error);
  if (created.id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to create task" : error);
  }
  emit_event("task.created", task::task_to_json(created));
  return task::task_to_json(created);
}

nlohmann::json RpcDispatcher::task_update(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "taskId");
  std::string error;
  auto existing = tasks_.get_task(id, &error);
  if (!existing.has_value()) {
    fail(ErrorCode::NotFound,
         error.empty() ? "task not found: " + id : error);
  }
  nlohmann::json document = task::task_to_json(*existing);
  std::string new_status;
  for (const auto& [key, value] : params.items()) {
    if (key == "taskId") {
      continue;
    }
    if (key == "status") {
      if (value.is_string()) {
        new_status = value.get<std::string>();
      }
      continue;
    }
    document[key] = value;
  }
  task::Task updated = task::task_from_json(document);
  if (!tasks_.update_task(updated, &error)) {
    fail(ErrorCode::Conflict,
         error.empty() ? "failed to update task" : error);
  }
  if (!new_status.empty()) {
    const auto parsed = task::parse_status(new_status);
    if (!parsed.has_value()) {
      fail(ErrorCode::InvalidParams, "unknown task status: " + new_status);
    }
    task_status_transition(tasks_, id, *parsed,
                           param_string(params, "actor", "user"),
                           param_string(params, "reason"));
  }
  const auto refreshed = tasks_.get_task(id, &error);
  emit_event("task.updated", refreshed.has_value()
                                 ? task::task_to_json(*refreshed)
                                 : nlohmann::json::object());
  return refreshed.has_value() ? task::task_to_json(*refreshed)
                               : nlohmann::json(nullptr);
}

nlohmann::json RpcDispatcher::task_delete(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "taskId");
  std::string error;
  if (!tasks_.delete_task(id, &error)) {
    fail(ErrorCode::NotFound,
         error.empty() ? "task not found: " + id : error);
  }
  emit_event("task.deleted", {{"taskId", id}});
  return {{"taskId", id}, {"deleted", true}};
}

nlohmann::json RpcDispatcher::task_set_status(
    const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "taskId");
  const std::string raw = require_string(params, "status");
  const auto parsed = task::parse_status(raw);
  if (!parsed.has_value()) {
    fail(ErrorCode::InvalidParams, "unknown task status: " + raw);
  }
  const std::string actor = param_string(params, "actor", "user");
  const std::string reason = param_string(params, "reason");
  nlohmann::json result;
  if (*parsed == task::TaskStatus::Done &&
      param_bool(params, "complete", false)) {
    std::string error;
    if (!tasks_.complete_task(id, actor, reason, &error)) {
      fail(ErrorCode::Conflict,
           error.empty() ? "failed to complete task" : error);
    }
    result = {{"taskId", id}, {"status", "done"}};
  } else {
    result = task_status_transition(tasks_, id, *parsed, actor, reason);
  }
  emit_event("task.status", result);
  return result;
}

nlohmann::json RpcDispatcher::task_dependency(const std::string& action,
                                              const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "taskId");
  const std::string dependency = require_string(params, "dependencyId");
  std::string error;
  const bool ok =
      action == "add" ? tasks_.add_dependency(id, dependency, &error)
                      : tasks_.remove_dependency(id, dependency, &error);
  if (!ok) {
    fail(ErrorCode::Conflict,
         error.empty() ? "dependency update failed" : error);
  }
  emit_event("task.dependency", {{"taskId", id},
                                 {"dependencyId", dependency},
                                 {"action", action}});
  return {{"taskId", id}, {"dependencyId", dependency}, {"action", action}};
}

nlohmann::json RpcDispatcher::task_import(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string markdown = require_string(params, "markdown");
  std::string error;
  const task::ImportResult result = tasks_.import_markdown(
      markdown, param_bool(params, "overwrite", false), &error);
  emit_event("task.imported", {{"imported", result.imported_ids},
                               {"errors", result.errors}});
  return {{"ok", result.ok},
          {"importedIds", result.imported_ids},
          {"errors", result.errors}};
}

nlohmann::json RpcDispatcher::task_events(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string error;
  std::vector<task::Event> events = tasks_.read_events(&error);
  int limit = std::clamp(param_int(params, "limit", 100), 1,
                        std::max(1, options_.max_session_entries));
  nlohmann::json result = nlohmann::json::array();
  const std::size_t begin =
      events.size() > static_cast<std::size_t>(limit)
          ? events.size() - static_cast<std::size_t>(limit)
          : 0;
  for (std::size_t i = begin; i < events.size(); ++i) {
    result.push_back(events[i].to_json());
  }
  return {{"events", std::move(result)}, {"total", events.size()}};
}

// ---------------------------------------------------------------------------
// agent.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::agent_prompt(const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  AgentPromptRequest request;
  request.session_id = id;
  request.prompt = require_string(params, "prompt");
  request.model = param_string(params, "model", options_.model);
  request.model_explicit = param_has(params, "model");
  request.harness = param_string(params, "harness");
  request.provider = param_string(params, "provider");
  request.api_key_spec = param_string(params, "apiKeySpec");
  request.mode = param_string(params, "mode");
  request.plan_dir = param_string(params, "planDir");
  // A provider.list entry id from the New Session dialog: built-ins are
  // handled by apply_provider_override; catalog ids resolve to their
  // kind/baseUrl/key here.
  if (!request.provider.empty() && !catalog_->is_builtin_provider_id(request.provider)) {
    const nlohmann::json resolved =
        catalog_->resolve_provider({{"providerId", request.provider},
                                    {"model", request.model}});
    if (resolved.value("ok", false)) {
      request.provider_kind = resolved.value("kind", std::string());
      request.provider_base_url = resolved.value("baseUrl", std::string());
      if (resolved.contains("headers") && resolved.at("headers").is_object()) {
        for (const auto& [name, value] : resolved.at("headers").items()) {
          if (value.is_string()) {
            request.provider_headers.emplace_back(
                name, value.get<std::string>());
          }
        }
      }
      if (request.api_key_spec.empty()) {
        request.api_key_spec = resolved.value("apiKeySpec", std::string());
      }
      request.clear_api_key = resolved.value("anonymous", false);
      if (request.model.empty() || !param_has(params, "model")) {
        const std::string catalog_model = resolved.value("model", std::string());
        if (!catalog_model.empty()) {
          request.model = catalog_model;
          request.model_explicit = true;
        }
      }
    }
  }
  request.max_turns = param_int(params, "maxTurns", 0);
  request.run_id = param_string(params, "runId");
  request.skip_topic_check = param_bool(params, "skipTopicCheck", false);
  if (params.contains("allowedDirs") && params["allowedDirs"].is_array()) {
    for (const auto& item : params["allowedDirs"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        request.allowed_dirs.push_back(item.get<std::string>());
      }
    }
  }
  if (params.contains("allowedReadDirs") &&
      params["allowedReadDirs"].is_array()) {
    for (const auto& item : params["allowedReadDirs"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        request.allowed_read_dirs.push_back(item.get<std::string>());
      }
    }
  }
  if (params.contains("allowedWriteDirs") &&
      params["allowedWriteDirs"].is_array()) {
    for (const auto& item : params["allowedWriteDirs"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        request.allowed_write_dirs.push_back(item.get<std::string>());
      }
    }
  }
  if (params.contains("deniedDirs") && params["deniedDirs"].is_array()) {
    for (const auto& item : params["deniedDirs"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        request.denied_dirs.push_back(item.get<std::string>());
      }
    }
  }
  request.approve_outside_path =
      [this, id](const std::string& tool_name,
                 const std::filesystem::path& target_path,
                 const std::string& reason) -> bool {
    // The private secrets folder can never be approved.
    if (platform::path_is_in_private_dir(target_path)) {
      return false;
    }
    const std::filesystem::path folder = target_path.has_parent_path()
                                             ? target_path.parent_path()
                                             : target_path;
    {
      std::lock_guard<std::mutex> lock(approval_wait_mutex_);
      const auto it = approved_outside_dirs_.find(id);
      if (it != approved_outside_dirs_.end()) {
        std::error_code ec;
        const std::string target_str =
            platform::path_to_utf8(target_path.lexically_normal());
        for (const auto& approved_dir : it->second) {
          std::string prefix =
              platform::path_to_utf8(approved_dir.lexically_normal());
          if (!prefix.empty() && prefix.back() != '\\' && prefix.back() != '/') {
            prefix.push_back(static_cast<char>(
                std::filesystem::path::preferred_separator));
          }
          if (target_str == platform::path_to_utf8(approved_dir.lexically_normal()) ||
              target_str.rfind(prefix, 0) == 0) {
            return true;
          }
        }
      }
    }

    std::string approval_id;
    {
      StateLock guard(state_mutex_, lock_observer_, __func__);
      supervisor::ApprovalRequest req;
      req.tool = tool_name;
      req.arguments = {{"path", platform::path_to_utf8(target_path)},
                       {"folder", platform::path_to_utf8(folder)}};
      req.reason = reason;
      req.session_id = id;
      approvals_->request(req);
      if (!approvals_->pending().empty()) {
        const auto& created = approvals_->pending().back();
        approval_id = created.id;
        emit_event("approval.requested",
                   {{"id", created.id},
                    {"tool", created.tool},
                    {"arguments", created.arguments},
                    {"reason", created.reason},
                    {"sessionId", created.session_id}});
      }
    }
    if (approval_id.empty()) {
      return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(5);
    std::unique_lock<std::mutex> wait_lock(approval_wait_mutex_);
    while (std::chrono::steady_clock::now() < deadline && !stop_.load()) {
      supervisor::ApprovalOutcome resolved =
          supervisor::ApprovalOutcome::Pending;
      {
        StateLock guard(state_mutex_, lock_observer_, __func__);
        for (const auto& [decided_req, outcome] : approvals_->decided()) {
          if (decided_req.id == approval_id) {
            resolved = outcome;
            break;
          }
        }
      }
      if (resolved == supervisor::ApprovalOutcome::Approved) {
        approved_outside_dirs_[id].push_back(folder);
        return true;
      }
      if (resolved == supervisor::ApprovalOutcome::Denied) {
        return false;
      }
      approval_cv_.wait_for(wait_lock, std::chrono::milliseconds(250));
    }
    return false;
  };

  request.is_command_allowed = [this](const std::string& command) {
    return command_is_allowlisted(command);
  };
  request.allow_command = [this](const std::string& command) {
    return allowlist_command(command);
  };
  request.prepare_command_decision =
      [this, id](const std::string& suggestion_id) {
    const std::string key = command_decision_key(id, suggestion_id);
    StateLock guard(state_mutex_, lock_observer_, __func__);
    pending_command_decisions_.try_emplace(key, "");
  };
  request.request_command_decision =
      [this, id](const std::string& suggestion_id,
                 const std::function<bool()>& cancelled) -> std::string {
    const std::string key = command_decision_key(id, suggestion_id);
    {
      StateLock guard(state_mutex_, lock_observer_, __func__);
      pending_command_decisions_.try_emplace(key, "");
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(10);
    std::unique_lock<std::mutex> wait_lock(approval_wait_mutex_);
    while (std::chrono::steady_clock::now() < deadline && !stop_.load()) {
      if (cancelled && cancelled()) {
        {
          StateLock guard(state_mutex_, lock_observer_, __func__);
          pending_command_decisions_.erase(key);
        }
        emit_event("command.decided", {{"sessionId", id},
                                       {"suggestionId", suggestion_id},
                                       {"decision", "cancelled"}});
        return std::string("cancelled");
      }
      {
        StateLock guard(state_mutex_, lock_observer_, __func__);
        const auto it = pending_command_decisions_.find(key);
        if (it != pending_command_decisions_.end() && !it->second.empty()) {
          const std::string decision = it->second;
          pending_command_decisions_.erase(it);
          return decision;
        }
      }
      approval_cv_.wait_for(wait_lock, std::chrono::milliseconds(200));
    }
    {
      StateLock guard(state_mutex_, lock_observer_, __func__);
      pending_command_decisions_.erase(key);
    }
    const std::string status = stop_.load() ? "cancelled" : "expired";
    emit_event("command.decided", {{"sessionId", id},
                                   {"suggestionId", suggestion_id},
                                   {"decision", status}});
    if (stop_.load()) {
      return std::string("cancelled");
    }
    return std::string();
  };

  // Topic-shift check (harness-switching spec §6.4): the agent service decides
  // whether this prompt looks like a different topic. When it proposes a new
  // session the prompt is NOT run; the caller resolves the proposal with
  // session.topic_shift.resolve.
  if (!request.skip_topic_check) {
    topic::TopicProposal proposal;
    std::string topic_error;
    if (agent_->check_topic_shift(request, &proposal, &topic_error)) {
      if (proposal.title.empty()) {
        proposal.title = "New topic";
      }
      if (proposal.harness.empty()) {
        proposal.harness = "coding";
      }
      if (proposal.prompt.empty()) {
        proposal.prompt = request.prompt;
      }
      nlohmann::json proposal_json;
      {
        std::lock_guard<std::mutex> guard(topic_mutex_);
        const auto now = std::chrono::steady_clock::now();
        for (auto it = topic_proposals_.begin(); it != topic_proposals_.end();) {
          if (now - it->second.created_at > std::chrono::minutes(30)) {
            it = topic_proposals_.erase(it);
          } else {
            ++it;
          }
        }
        proposal.id = "topic-" + std::to_string(++topic_proposal_seq_);
        topic_proposals_[proposal.id] = TopicProposalState{
            proposal, request, now};
        proposal_json = {{"proposalId", proposal.id},
                         {"title", proposal.title},
                         {"harness", proposal.harness},
                         {"confidence", proposal.confidence},
                         {"prompt", proposal.prompt}};
      }
      emit_event("session.topic_shift_proposed",
                 {{"sessionId", id}, {"proposal", proposal_json}});
      return {{"status", "topic_shift_proposed"},
              {"proposal", std::move(proposal_json)}};
    }
  }

  return run_agent_prompt(request);
}

nlohmann::json RpcDispatcher::run_agent_prompt(
    const AgentPromptRequest& request) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string id = request.session_id;
  if (!request.harness.empty()) {
    std::string harness_error;
    const auto before = load_session(id, &harness_error);
    if (before.has_value()) {
      const std::string previous =
          session::effective_harness(*before, before->active_leaf());
      if (previous != request.harness) {
        emit_event("session.harness_changed",
                   {{"sessionId", id},
                    {"harness", request.harness},
                    {"previous", previous},
                    {"reason", "user"},
                    {"pending", false}});
      }
    }
  }

  std::string error;
  const nlohmann::json result = agent_->prompt(
      request,
      [this](const std::string& type, nlohmann::json event_params) {
        emit_event(type, std::move(event_params));
      },
      &error);
  if (result.is_null()) {
    if (error.find("already has an active agent run") != std::string::npos) {
      fail(ErrorCode::Busy, error, {{"sessionId", id}});
    }
    fail(ErrorCode::ApplicationError,
         error.empty() ? "agent prompt failed" : error);
  }
  return result;
}

nlohmann::json RpcDispatcher::topic_shift_resolve(
    const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string proposal_id = require_string(params, "proposalId");
  const bool accept = param_bool(params, "accept", false);

  TopicProposalState state;
  {
    std::lock_guard<std::mutex> guard(topic_mutex_);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = topic_proposals_.begin(); it != topic_proposals_.end();) {
      if (now - it->second.created_at > std::chrono::minutes(30)) {
        it = topic_proposals_.erase(it);
      } else {
        ++it;
      }
    }
    const auto found = topic_proposals_.find(proposal_id);
    if (found == topic_proposals_.end()) {
      fail(ErrorCode::NotFound,
           "topic shift proposal not found or expired: " + proposal_id,
           {{"proposalId", proposal_id}});
    }
    state = found->second;
    topic_proposals_.erase(found);
  }

  const std::string parent_id = state.request.session_id;
  std::string parent_error;
  auto parent = load_session(parent_id, &parent_error);
  if (!parent.has_value()) {
    fail(ErrorCode::NotFound,
         parent_error.empty() ? "session not found: " + parent_id
                              : parent_error,
         {{"sessionId", parent_id}});
  }
  const std::string parent_summary = topic::recent_summary(*parent);

  if (!accept) {
    agent_->note_topic_shift_rejected(parent_id);
    AgentPromptRequest in_place = state.request;
    in_place.skip_topic_check = true;
    nlohmann::json result = run_agent_prompt(in_place);
    result["accepted"] = false;
    result["proposalId"] = proposal_id;
    return result;
  }

  // Make sure SessionManager knows the parent so the child keeps the
  // parentSessionId link and inherits the project/depth.
  {
    StateLock guard(state_mutex_, lock_observer_, __func__);
    if (sessions_.node(parent_id) == nullptr) {
      sessions_.attach_root(std::move(*parent), "topic shift parent");
    }
  }

  nlohmann::json create_params = {{"purpose", state.proposal.title},
                                  {"parentSessionId", parent_id}};
  if (!state.proposal.harness.empty()) {
    create_params["harness"] = state.proposal.harness;
  }
  const nlohmann::json created = session_manage("create", create_params);
  const std::string child_id = created.value("sessionId", std::string());
  if (child_id.empty()) {
    fail(ErrorCode::ApplicationError,
         "failed to create the topic shift child session");
  }

  // SessionManager tracks the parent in its graph; also stamp it on the child
  // header so loaders that only read the file see the relationship.
  {
    auto child_session = load_session(child_id, &parent_error);
    if (child_session.has_value() &&
        child_session->header().parentSessionId != parent_id) {
      child_session->header().parentSessionId = parent_id;
      std::string save_error;
      child_session->save(&save_error);
    }
  }

  // Parent entry pointing at the child (session_output-style label). Load from
  // disk so a just-finished agent run in the parent is never clobbered by a
  // stale SessionManager copy.
  {
    auto parent_session = load_session(parent_id, &parent_error);
    if (parent_session.has_value()) {
      parent_session->append_label(child_id,
                                   "topic_shift: " + state.proposal.title);
      std::string save_error;
      parent_session->save(&save_error);
    }
  }

  AgentPromptRequest child = state.request;
  child.session_id = child_id;
  child.harness.clear();
  child.skip_topic_check = true;
  child.ephemeral_context = parent_summary;
  if (!state.proposal.prompt.empty()) {
    child.prompt = state.proposal.prompt;
  }
  nlohmann::json result = run_agent_prompt(child);
  result["accepted"] = true;
  result["proposalId"] = proposal_id;
  result["parentSessionId"] = parent_id;
  result["childSessionId"] = child_id;
  return result;
}

nlohmann::json RpcDispatcher::agent_background(const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string id = session_id_param(params);
  if (id.empty()) {
    fail(ErrorCode::InvalidParams, "sessionId is required");
  }
  std::string error;
  nlohmann::json result = agent_->background(id, &error);
  if (result.is_null()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to background agent run" : error,
         {{"sessionId", id}});
  }
  return result;
}

nlohmann::json RpcDispatcher::agent_control(const std::string& action,
                                            const nlohmann::json& params) {
  if (agent_ == nullptr) {
    fail(ErrorCode::Unsupported, "agent runtime is not configured");
  }
  const std::string background_id =
      action == "cancel"
          ? param_optional_string(params, "backgroundId").value_or("")
          : "";
  const std::string id =
      background_id.empty()
          ? session_id_param(params)
          : param_optional_string(params, "sessionId").value_or("");
  std::string error;
  bool ok = false;
  int follow_up_id = 0;
  if (action == "steer") {
    ok = agent_->steer(id, require_string(params, "text"), &error);
  } else if (action == "follow_up") {
    ok = agent_->follow_up(id, require_string(params, "text"), &error,
                           &follow_up_id);
  } else if (action == "follow_up_cancel") {
    follow_up_id = require_int(params, "followUpId");
    ok = agent_->cancel_follow_up(id, follow_up_id, &error);
  } else if (!background_id.empty()) {
    ok = agent_->cancel_background(background_id, &error);
  } else {
    ok = agent_->cancel(id, &error);
  }
  if (!ok) {
    nlohmann::json detail = {{"action", action}};
    if (!id.empty()) detail["sessionId"] = id;
    if (!background_id.empty()) detail["backgroundId"] = background_id;
    fail(ErrorCode::Conflict,
         error.empty() ? "agent is not running" : error, std::move(detail));
  }
  nlohmann::json result = {{"ok", true}, {"action", action}};
  if (!id.empty()) result["sessionId"] = id;
  if (!background_id.empty()) result["backgroundId"] = background_id;
  if (action == "follow_up" || action == "follow_up_cancel") {
    result["followUpId"] = follow_up_id;
  }
  return result;
}

nlohmann::json RpcDispatcher::agent_status(const nlohmann::json& params) {
  (void)params;
  if (agent_ == nullptr) {
    return {{"configured", false}, {"running", false}};
  }
  nlohmann::json status = agent_->status();
  status["configured"] = true;
  return status;
}

// ---------------------------------------------------------------------------
// mcp.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::mcp_list(const nlohmann::json& params) {
  (void)params;
  if (mcp_ == nullptr) {
    fail(ErrorCode::Unsupported, "MCP manager is not configured");
  }
  mcp_->reload_config();
  nlohmann::json servers = nlohmann::json::array();
  {
    StateLock guard(state_mutex_, lock_observer_, __func__);
    for (const auto& status : mcp_->statuses()) {
      servers.push_back({{"name", status.name},
                         {"description", status.description},
                         {"transport", status.transport},
                         {"enabled", status.enabled},
                         {"connected", status.connected},
                         {"toolCount", status.tool_count},
                         {"processId", status.process_id},
                         {"error", status.error}});
    }
  }
  return {{"servers", std::move(servers)},
          {"warnings", mcp_->warnings()},
          {"errors", mcp_->errors()}};
}

nlohmann::json RpcDispatcher::mcp_enable(const nlohmann::json& params,
                                         bool enable) {
  if (mcp_ == nullptr) {
    fail(ErrorCode::Unsupported, "MCP manager is not configured");
  }
  const std::string server = require_string(params, "server");
  std::string error;
  if (enable) {
    mcp_->reload_config();
    if (!mcp_->enable(server, &error)) {
      fail(ErrorCode::ApplicationError,
           error.empty() ? "failed to enable MCP server" : error);
    }
  } else if (!mcp_->disable(server)) {
    fail(ErrorCode::NotFound, "unknown MCP server: " + server);
  }
  emit_event("mcp.status", {{"server", server}, {"enabled", enable}});
  return {{"server", server}, {"enabled", enable}};
}

nlohmann::json RpcDispatcher::mcp_register(const nlohmann::json& params) {
  if (mcp_ == nullptr) {
    fail(ErrorCode::Unsupported, "MCP manager is not configured");
  }
  const std::string name = require_string(params, "name");
  nlohmann::json spec = nlohmann::json::object();
  for (const char* key :
       {"command", "args", "url", "pipe", "env", "description"}) {
    if (params.contains(key) && !params.at(key).is_null()) {
      spec[key] = params.at(key);
    }
  }
  std::string error;
  if (!mcp_->register_server(name, spec, true, &error)) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to register MCP server" : error);
  }
  const bool enable = param_bool(params, "enable", true);
  if (enable) {
    if (!mcp_->enable(name, &error)) {
      fail(ErrorCode::ApplicationError,
           error.empty() ? "registered, but failed to enable MCP server"
                         : error);
    }
    emit_event("mcp.status", {{"server", name}, {"enabled", true}});
  }
  return {{"ok", true}, {"server", name}, {"enabled", enable}};
}

nlohmann::json RpcDispatcher::mcp_tools(const nlohmann::json& params) {
  (void)params;
  if (mcp_ == nullptr) {
    fail(ErrorCode::Unsupported, "MCP manager is not configured");
  }
  mcp_->reload_config();
  nlohmann::json tools = nlohmann::json::array();
  {
    StateLock guard(state_mutex_, lock_observer_, __func__);
    for (const auto& tool : mcp_->expanded_tools()) {
      tools.push_back({{"server", tool.server()},
                       {"name", tool.name()},
                       {"qualifiedName", tool.qualified_name()},
                       {"description", tool.info.description},
                       {"inputSchema", tool.info.input_schema},
                       {"readOnly", tool.info.read_only},
                       {"approval", std::string(mcp::approval_decision_name(
                                        tool.approval))}});
    }
  }
  return {{"tools", std::move(tools)}};
}

nlohmann::json RpcDispatcher::mcp_call(const nlohmann::json& params) {
  if (mcp_ == nullptr) {
    fail(ErrorCode::Unsupported, "MCP manager is not configured");
  }
  const std::string qualified = require_string(params, "tool");
  const nlohmann::json arguments = param_json(params, "arguments",
                                              nlohmann::json::object());
  mcp::McpCallOptions call_options;
  call_options.timeout_ms = param_int64(params, "timeoutMs", 0);
  call_options.max_bytes =
      static_cast<std::size_t>(param_int(params, "maxBytes", 0));
  call_options.fields = param_strings(params, "fields");
  const mcp::McpToolResult result =
      mcp_->call_qualified_tool(qualified, arguments, call_options);
  emit_event("mcp.tool_result",
             {{"tool", qualified}, {"ok", result.ok}});
  return result.to_json();
}

// ---------------------------------------------------------------------------
// escalate.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::escalate_list(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string error;
  const bool open_only = param_bool(params, "openOnly", false);
  nlohmann::json items = nlohmann::json::array();
  for (const auto& escalation : tasks_.list_escalations(&error)) {
    if (open_only && escalation.answered) {
      continue;
    }
    items.push_back(task::escalation_to_json(escalation));
  }
  return {{"escalations", std::move(items)}};
}

nlohmann::json RpcDispatcher::escalate_get(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "escalationId");
  std::string error;
  const auto found = tasks_.get_escalation(id, &error);
  if (!found.has_value()) {
    fail(ErrorCode::NotFound,
         error.empty() ? "escalation not found: " + id : error);
  }
  return task::escalation_to_json(*found);
}

nlohmann::json RpcDispatcher::escalate_create(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string task_id = require_string(params, "taskId");
  const std::string question = require_string(params, "question");
  std::string error;
  const task::Escalation escalation = tasks_.create_escalation(
      task_id, question, param_string(params, "guidance"),
      param_strings(params, "expect"),
      param_json(params, "context", nlohmann::json::object()), &error);
  if (escalation.id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to create escalation" : error);
  }
  const nlohmann::json value = task::escalation_to_json(escalation);
  emit_event("escalation.created", value);
  return value;
}

nlohmann::json RpcDispatcher::escalate_answer(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "escalationId");
  const std::string answer = require_string(params, "answer");
  const std::string rationale = require_string(params, "rationale");
  std::string error;
  if (!tasks_.answer_escalation(id, answer, rationale, &error)) {
    fail(ErrorCode::Conflict,
         error.empty() ? "failed to answer escalation" : error);
  }
  const auto updated = tasks_.get_escalation(id, &error);
  nlohmann::json value = updated.has_value()
                             ? task::escalation_to_json(*updated)
                             : nlohmann::json::object();
  emit_event("escalation.answered", value);
  return value;
}

// ---------------------------------------------------------------------------
// triage.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::triage_list(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  std::string error;
  const std::string task_filter = param_string(params, "taskId");
  nlohmann::json items = nlohmann::json::array();
  for (const auto& card : tasks_.list_triage(&error)) {
    if (!task_filter.empty() && card.task_id != task_filter) {
      continue;
    }
    items.push_back(task::triage_to_json(card));
  }
  return {{"triage", std::move(items)}};
}

nlohmann::json RpcDispatcher::triage_create(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string task_id = require_string(params, "taskId");
  std::string error;
  const task::TriageCard card = tasks_.create_triage(
      task_id, param_string(params, "failureClass"),
      param_string(params, "detail"), param_strings(params, "recommendations"),
      &error);
  if (card.id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to create triage card" : error);
  }
  const nlohmann::json value = task::triage_to_json(card);
  emit_event("triage.created", value);
  return value;
}

nlohmann::json RpcDispatcher::triage_resolve(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "triageId");
  const std::string action = require_string(params, "action");
  std::string error;
  std::optional<task::TriageCard> card;
  for (const auto& item : tasks_.list_triage(&error)) {
    if (item.id == id) {
      card = item;
      break;
    }
  }
  if (!card.has_value()) {
    fail(ErrorCode::NotFound, "triage card not found: " + id);
  }
  const std::string task_id = card->task_id;
  const std::string actor = param_string(params, "actor", "user");
  const std::string rationale = param_string(params, "rationale");
  nlohmann::json applied = {{"triageId", id}, {"taskId", task_id},
                            {"action", action}};

  if (action == "takeover") {
    if (!tasks_.take_over(task_id, actor, rationale, &error)) {
      fail(ErrorCode::Conflict,
           error.empty() ? "take over failed" : error);
    }
  } else if (action == "cancel") {
    task_status_transition(tasks_, task_id, task::TaskStatus::Cancelled, actor,
                           rationale);
  } else if (action == "complete") {
    if (!tasks_.complete_task(task_id, actor, rationale, &error)) {
      fail(ErrorCode::Conflict,
           error.empty() ? "complete failed" : error);
    }
  } else if (action == "pause") {
    task_status_transition(tasks_, task_id, task::TaskStatus::Paused, actor,
                           rationale);
  } else if (action == "retry" || action == "retry_raise_timeout" ||
             action == "switch_model") {
    auto current = tasks_.get_task(task_id, &error);
    if (!current.has_value()) {
      fail(ErrorCode::NotFound, "task not found: " + task_id);
    }
    if (action == "retry_raise_timeout") {
      int timeout = 0;
      if (current->execution.is_object() &&
          current->execution.contains("timeoutSec") &&
          current->execution.at("timeoutSec").is_number()) {
        timeout = current->execution.at("timeoutSec").get<int>();
      }
      if (timeout <= 0) {
        timeout = 900;
      }
      current->execution["timeoutSec"] = std::min(timeout * 2, 86400);
      if (!tasks_.update_task(*current, &error)) {
        fail(ErrorCode::Conflict, error);
      }
    } else if (action == "switch_model") {
      const std::string model = param_string(params, "model");
      if (model.empty()) {
        fail(ErrorCode::InvalidParams,
             "switch_model requires the model parameter");
      }
      current->execution["model"] = model;
      if (!tasks_.update_task(*current, &error)) {
        fail(ErrorCode::Conflict, error);
      }
    }
    const task::TaskStatus next =
        current->status == task::TaskStatus::Blocked
            ? task::TaskStatus::Queued
            : task::TaskStatus::Ready;
    task_status_transition(tasks_, task_id, next, actor, rationale);
  } else {
    fail(ErrorCode::InvalidParams, "unknown triage action: " + action);
  }

  applied["ok"] = true;
  emit_event("triage.resolved", applied);
  return applied;
}

// ---------------------------------------------------------------------------
// usage.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::usage_get(const nlohmann::json& params) {
  // No state lock: this only reads session files. Scanning every session under
  // the lock used to stall every other request for a few hundred milliseconds
  // on each workspace switch.
  const std::string id = session_id_param(params);
  session::UsageTotals totals;
  std::map<std::string, session::UsageTotals> by_role_totals;
  int session_count = 0;

  // Sessions stored in SQLite are summed from their usage fields only.
  const auto collect_stored = [&](const std::filesystem::path& path) -> bool {
    const auto snapshot = stored_snapshot(path);
    if (!snapshot) {
      return false;
    }
    ++session_count;
    for (const auto& stored : snapshot->usage) {
      const nlohmann::json& value = stored.value;
      const session::UsageTotals usage = session::usage_from_json(value);
      totals += usage;
      if (!stored.fromUsageEntry || !value.contains("usage")) {
        continue;
      }
      std::string role = "unknown";
      if (value.contains("role") && value.at("role").is_string()) {
        role = value.at("role").get<std::string>();
      }
      by_role_totals[role] +=
          session::usage_from_json(value.at("usage"));
    }
    return true;
  };

  const auto collect = [&](const session::Session& item) {
    totals += item.aggregate_usage();
    ++session_count;
    for (const auto& entry : item.entries()) {
      if (entry.type != session::EntryType::Usage) {
        continue;
      }
      const auto& value = entry.value;
      if (!value.contains("usage")) {
        continue;
      }
      const session::UsageTotals usage = session::usage_from_json(
          value.at("usage"));
      std::string role = "unknown";
      if (value.contains("role") && value.at("role").is_string()) {
        role = value.at("role").get<std::string>();
      }
      by_role_totals[role] += usage;
    }
  };

  if (!id.empty()) {
    const std::filesystem::path path = find_session_file(options_.data_dir, id);
    if (path.empty() || !collect_stored(path)) {
      std::string error;
      const auto loaded = load_session(id, &error);
      if (!loaded.has_value()) {
        fail(ErrorCode::NotFound, error.empty() ? "session not found: " + id
                                               : error);
      }
      collect(*loaded);
    }
  } else {
    const std::filesystem::path directory =
        session::sessions_directory(options_.data_dir);
    for (const auto& path : session::list_session_files(directory)) {
      if (collect_stored(path)) {
        continue;
      }
      std::string error;
      const auto loaded = session::Session::load(path, &error);
      if (loaded.has_value()) {
        collect(*loaded);
      }
    }
  }

  nlohmann::json by_role = nlohmann::json::object();
  for (const auto& [role, role_totals] : by_role_totals) {
    by_role[role] = usage_totals_to_json(role_totals);
  }
  return {{"sessionId", id},
          {"sessions", session_count},
          {"totals", usage_totals_to_json(totals)},
          {"byRole", std::move(by_role)}};
}

// ---------------------------------------------------------------------------
// catalog.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::catalog_list_loaders(
    const nlohmann::json& params) {
  (void)params;
  return catalog_->list_loaders();
}

nlohmann::json RpcDispatcher::catalog_load(const nlohmann::json& params) {
  return catalog_->load(params);
}

nlohmann::json RpcDispatcher::catalog_commit(const nlohmann::json& params) {
  return catalog_->commit(params);
}

nlohmann::json RpcDispatcher::catalog_discard(const nlohmann::json& params) {
  return catalog_->discard(params);
}

nlohmann::json RpcDispatcher::catalog_open_definition(
    const nlohmann::json& params) {
  (void)params;
  return catalog_->open_definition();
}

nlohmann::json RpcDispatcher::catalog_reload(const nlohmann::json& params) {
  (void)params;
  return catalog_->reload();
}

nlohmann::json RpcDispatcher::catalog_providers(
    const nlohmann::json& params) {
  return catalog_->providers(params);
}

nlohmann::json RpcDispatcher::catalog_open_key_page(
    const nlohmann::json& params) {
  return catalog_->open_key_page(params);
}

nlohmann::json RpcDispatcher::catalog_open_url(
    const nlohmann::json& params) {
  return catalog_->open_url(params);
}

nlohmann::json RpcDispatcher::catalog_models(
    const nlohmann::json& params) {
  return catalog_->models(params);
}

nlohmann::json RpcDispatcher::catalog_set_key(const nlohmann::json& params) {
  return catalog_->set_key(params);
}

nlohmann::json RpcDispatcher::catalog_delete_key(
    const nlohmann::json& params) {
  return catalog_->delete_key(params);
}

nlohmann::json RpcDispatcher::catalog_probe(const nlohmann::json& params) {
  return catalog_->probe(params);
}

nlohmann::json RpcDispatcher::catalog_use(const nlohmann::json& params) {
  return catalog_->use(params);
}

nlohmann::json RpcDispatcher::provider_list(const nlohmann::json& params) {
  return catalog_->provider_list(params);
}

nlohmann::json RpcDispatcher::provider_resolve(
    const nlohmann::json& params) {
  return catalog_->resolve_provider(params);
}

// ---------------------------------------------------------------------------
// secrets.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::secrets_migrate_credentials(
    const nlohmann::json& params) {
  (void)params;
  secrets::KeyStore store(options_.secrets_dir);
  secrets::CredentialBackend credentials;
  credentials.read = options_.credential_read;
  credentials.erase = options_.credential_erase;
  secrets::ProviderSecrets provider_secrets(store, std::move(credentials));
  const secrets::CredentialMigration migration =
      provider_secrets.migrate_credentials(options_.data_dir / "config.json");
  nlohmann::json result = {
      {"ok", migration.ok},
      {"migrated", migration.migrated},
      {"providerIds", migration.provider_ids},
  };
  if (!migration.error.empty()) {
    result["error"] = migration.error;
  }
  return result;
}

// ---------------------------------------------------------------------------
// approval.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::approval_list(const nlohmann::json& params) {
  (void)params;
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const auto render = [](const supervisor::ApprovalRequest& request) {
    return nlohmann::json{{"id", request.id},
                          {"tool", request.tool},
                          {"arguments", request.arguments},
                          {"reason", request.reason},
                          {"sessionId", request.session_id}};
  };
  nlohmann::json pending = nlohmann::json::array();
  for (const auto& request : approvals_->pending()) {
    pending.push_back(render(request));
  }
  nlohmann::json decided = nlohmann::json::array();
  for (const auto& [request, outcome] : approvals_->decided()) {
    nlohmann::json item = render(request);
    item["outcome"] =
        std::string(supervisor::approval_outcome_name(outcome));
    decided.push_back(std::move(item));
  }
  return {{"pending", std::move(pending)}, {"decided", std::move(decided)}};
}

nlohmann::json RpcDispatcher::approval_decide(const nlohmann::json& params) {
  StateLock guard(state_mutex_, lock_observer_, __func__);
  const std::string id = require_string(params, "approvalId");
  const std::string decision = require_string(params, "decision");
  supervisor::ApprovalOutcome outcome = supervisor::ApprovalOutcome::Pending;
  if (decision == "approved" || decision == "approve" ||
      decision == "allow") {
    outcome = supervisor::ApprovalOutcome::Approved;
  } else if (decision == "denied" || decision == "deny" ||
             decision == "reject") {
    outcome = supervisor::ApprovalOutcome::Denied;
  } else {
    fail(ErrorCode::InvalidParams,
         "decision must be approved or denied");
  }
  if (!approvals_->decide(id, outcome)) {
    fail(ErrorCode::NotFound, "approval not found: " + id);
  }
  approval_cv_.notify_all();
  const nlohmann::json result = {
      {"approvalId", id},
      {"decision", std::string(supervisor::approval_outcome_name(outcome))}};
  emit_event("approval.decided", result);
  return result;
}

// ---------------------------------------------------------------------------
// pty.*
// ---------------------------------------------------------------------------

namespace {

[[noreturn]] void fail_pty(const std::string& error) {
  const ErrorCode code = error.rfind("PTY not found", 0) == 0
                             ? ErrorCode::NotFound
                             : ErrorCode::Conflict;
  fail(code, error.empty() ? "PTY operation failed" : error);
}

void require_pty_backend(const std::unique_ptr<RpcPtyService>& pty) {
  if (!pty || !pty->available()) {
    fail(ErrorCode::Unsupported,
         "PTY backend is not available in this build");
  }
}

}  // namespace

nlohmann::json RpcDispatcher::pty_spawn(const nlohmann::json& params) {
  require_pty_backend(pty_);

  std::string command_line = param_string(params, "command");
  std::vector<std::string> args = param_strings(params, "args");
  const bool trusted =
      options_.workspace_trusted ||
      mcp::WorkspaceTrustStore(platform::resolve_config_dir())
          .is_trusted(options_.workspace);
  if (!trusted && (!command_line.empty() || !args.empty())) {
    fail(ErrorCode::InvalidParams,
         "custom PTY commands require a trusted workspace");
  }

  PtyLaunchOptions options;
  options.command = std::move(command_line);
  options.args = std::move(args);
  options.shell = param_string(params, "shell");
  const std::string session_id = param_string(params, "sessionId");
  std::string cwd = param_string(params, "cwd");
  if (cwd.empty() && !session_id.empty()) {
    std::string load_error;
    const auto session = load_session(session_id, &load_error);
    if (session.has_value() && !session->header().cwd.empty()) {
      cwd = session->header().cwd;
    }
  }
  std::filesystem::path working_directory = options_.workspace;
  if (!cwd.empty()) {
    working_directory = kantoku::platform::path_from_utf8(cwd);
    if (working_directory.is_relative()) {
      working_directory = options_.workspace / working_directory;
    }
  }
  std::error_code path_error;
  if (kantoku::platform::path_is_in_private_dir(working_directory)) {
    fail(ErrorCode::InvalidParams,
         "working directory is in the private secrets folder");
  }
  const std::filesystem::path canonical_ws =
      kantoku::platform::canonicalize_for_security(options_.workspace);
  const std::filesystem::path canonical_cwd =
      kantoku::platform::canonicalize_for_security(working_directory);
  if (canonical_ws.empty() || canonical_cwd.empty()) {
    fail(ErrorCode::InvalidParams,
         "working directory not found: " +
             kantoku::platform::path_to_utf8(working_directory));
  }
  {
    std::string ws_text = kantoku::platform::path_to_utf8(canonical_ws);
    std::string cwd_text = kantoku::platform::path_to_utf8(canonical_cwd);
    std::replace(ws_text.begin(), ws_text.end(), '\\', '/');
    std::replace(cwd_text.begin(), cwd_text.end(), '\\', '/');
    if (kantoku::platform::os_name() == "windows") {
      std::transform(ws_text.begin(), ws_text.end(), ws_text.begin(),
                     [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                     });
      std::transform(cwd_text.begin(), cwd_text.end(), cwd_text.begin(),
                     [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                     });
    }
    if (!ws_text.empty() && ws_text.back() != '/') {
      ws_text.push_back('/');
    }
    const std::string ws_bare = ws_text.substr(0, ws_text.size() - 1);
    if (cwd_text != ws_bare && cwd_text.rfind(ws_text, 0) != 0) {
      fail(ErrorCode::InvalidParams,
           "working directory escapes workspace");
    }
  }
  if (!std::filesystem::is_directory(canonical_cwd, path_error)) {
    fail(ErrorCode::InvalidParams,
         "working directory not found: " +
             kantoku::platform::path_to_utf8(working_directory));
  }
  options.working_directory =
      kantoku::platform::path_to_utf8(canonical_cwd);
  options.size.columns =
      std::clamp(param_int(params, "cols", param_int(params, "columns", 80)),
                 20, 500);
  options.size.rows = std::clamp(param_int(params, "rows", 24), 5, 200);
  options.scrollback_limit = static_cast<std::size_t>(
      std::clamp(param_int(params, "scrollback", 1000), 100, 10000));

  const bool reuse = param_bool(params, "reuse", false);
  bool reused = false;
  std::string error;
  const std::string id =
      pty_->spawn(options, session_id, &error, reuse, &reused);
  if (id.empty()) {
    fail(ErrorCode::ApplicationError,
         error.empty() ? "failed to start PTY" : error);
  }
  return {{"ptyId", id},
          {"command", options.command},
          {"sessionId", session_id},
          {"columns", options.size.columns},
          {"rows", options.size.rows},
          {"running", true},
          {"attached", false},
          {"reused", reused}};
}

nlohmann::json RpcDispatcher::pty_write(const nlohmann::json& params) {
  require_pty_backend(pty_);
  const std::string id = require_string(params, "ptyId");
  if (!param_has(params, "data")) {
    fail(ErrorCode::InvalidParams,
         "missing required string parameter: data");
  }
  const std::string data = param_string(params, "data");
  std::string error;
  if (!pty_->write(id, data, &error)) {
    fail_pty(error);
  }
  return {{"ptyId", id}, {"written", data.size()}};
}

nlohmann::json RpcDispatcher::pty_resize(const nlohmann::json& params) {
  require_pty_backend(pty_);
  const std::string id = require_string(params, "ptyId");
  PtySize size;
  size.columns =
      std::clamp(param_int(params, "cols", param_int(params, "columns", 80)),
                 20, 500);
  size.rows = std::clamp(param_int(params, "rows", 24), 5, 200);
  std::string error;
  if (!pty_->resize(id, size, &error)) {
    fail_pty(error);
  }
  return {{"ptyId", id}, {"columns", size.columns}, {"rows", size.rows}};
}

nlohmann::json RpcDispatcher::pty_attach(const nlohmann::json& params) {
  require_pty_backend(pty_);
  const std::string id = require_string(params, "ptyId");
  std::string replay;
  std::uint64_t seq = 0;
  int columns = 0;
  int rows = 0;
  bool running = false;
  bool truncated = false;
  std::string error;
  if (!pty_->attach(id, &replay, &seq, &columns, &rows, &running, &truncated,
                    &error)) {
    fail_pty(error);
  }
  return {{"ptyId", id},
          {"attached", true},
          {"seq", seq},
          {"columns", columns},
          {"rows", rows},
          {"running", running},
          {"truncated", truncated},
          {"bytes", replay.size()},
          {"dataBase64", pty_base64_encode(replay)}};
}

nlohmann::json RpcDispatcher::pty_detach(const nlohmann::json& params) {
  require_pty_backend(pty_);
  const std::string id = require_string(params, "ptyId");
  std::string error;
  if (!pty_->detach(id, &error)) {
    fail_pty(error);
  }
  return {{"ptyId", id}, {"attached", false}};
}

nlohmann::json RpcDispatcher::pty_kill(const nlohmann::json& params) {
  require_pty_backend(pty_);
  const std::string id = require_string(params, "ptyId");
  const int exit_code = param_int(params, "exitCode", 0);
  std::string error;
  if (!pty_->kill(id, exit_code, &error)) {
    fail_pty(error);
  }
  return {{"ptyId", id}, {"killed", true}, {"removed", true}};
}

nlohmann::json RpcDispatcher::pty_list(const nlohmann::json& params) {
  (void)params;
  nlohmann::json items = nlohmann::json::array();
  const bool available = pty_ && pty_->available();
  if (pty_) {
    for (const auto& info : pty_->list()) {
      items.push_back(pty_info_json(info));
    }
  }
  return {{"available", available}, {"ptys", std::move(items)}};
}

// ---------------------------------------------------------------------------
// rpc.*
// ---------------------------------------------------------------------------

nlohmann::json RpcDispatcher::rpc_ping(const nlohmann::json& params) {
  (void)params;
  return {{"pong", true},
          {"protocolVersion", std::string(kProtocolVersion)},
          {"serverTime", session::iso8601_now()}};
}

nlohmann::json RpcDispatcher::rpc_version(const nlohmann::json& params) {
  (void)params;
  return {{"name", "kantoku-core-rpc"},
          {"version", std::string(KANTOKU_VERSION)},
          {"protocolVersion", std::string(kProtocolVersion)},
          {"jsonrpc", std::string(kJsonRpcVersion)},
          {"methods", method_names()}};
}

nlohmann::json RpcDispatcher::rpc_shutdown(const nlohmann::json& params) {
  (void)params;
  request_stop();
  emit_event("server.shutdown", nlohmann::json::object());
  return {{"ok", true}, {"stopping", true}};
}

nlohmann::json RpcDispatcher::gui_fs_roots(const nlohmann::json& params) {
  (void)params;
  std::filesystem::path workspace = options_.workspace;
  if (workspace.empty()) {
    workspace = options_.data_dir.parent_path();
  }
  return fs::list_roots(workspace);
}

nlohmann::json RpcDispatcher::gui_fs_list(const nlohmann::json& params) {
  std::filesystem::path workspace = options_.workspace;
  if (workspace.empty()) {
    workspace = options_.data_dir.parent_path();
  }
  const std::string raw = param_string(params, "path");
  const std::filesystem::path target = fs::resolve_path(workspace, raw);
  return fs::list_directory(target,
                            param_int(params, "limit", 5000));
}

nlohmann::json RpcDispatcher::gui_fs_read(const nlohmann::json& params) {
  std::filesystem::path workspace = options_.workspace;
  if (workspace.empty()) {
    workspace = options_.data_dir.parent_path();
  }
  const std::string raw = param_string(params, "path");
  if (raw.empty()) {
    return {{"ok", false}, {"error", "path is required"}};
  }
  const std::filesystem::path target = fs::resolve_path(workspace, raw);
  return fs::read_file(target);
}

nlohmann::json RpcDispatcher::gui_fs_reveal(const nlohmann::json& params) {
  std::filesystem::path workspace = options_.workspace;
  if (workspace.empty()) {
    workspace = options_.data_dir.parent_path();
  }
  const std::string raw = param_string(params, "path");
  if (raw.empty()) {
    return {{"ok", false}, {"error", "path is required"}};
  }
  const std::filesystem::path target = fs::resolve_path(workspace, raw);
  const std::filesystem::path canonical =
      platform::canonicalize_for_security(target);
  if (platform::path_is_in_private_dir(target) ||
      (!canonical.empty() && platform::path_is_in_private_dir(canonical))) {
    return {{"ok", false},
            {"error", "path is in the private secrets folder"}};
  }
  std::string error;
  const bool ok = platform::reveal_in_file_manager(target, &error);
  nlohmann::json result = {{"ok", ok}, {"path", platform::path_to_utf8(target)}};
  if (!ok) {
    result["error"] = error;
  }
  return result;
}

nlohmann::json RpcDispatcher::workspace_list(const nlohmann::json& params) {
  (void)params;
  project::WorkspaceRegistry registry =
      project::WorkspaceRegistry::user_default();
  registry.load();
  if (!options_.workspace.empty()) {
    registry.record_open(platform::path_to_utf8(options_.workspace));
    registry.save();
  }
  nlohmann::json entries = nlohmann::json::array();
  for (const auto& entry : registry.ordered()) {
    entries.push_back(entry.to_json());
  }
  return {{"ok", true},
          {"file", platform::path_to_utf8(registry.file())},
          {"workspaces", std::move(entries)}};
}

nlohmann::json RpcDispatcher::workspace_pin(const nlohmann::json& params) {
  const std::string path = require_string(params, "path");
  const bool pinned = param_bool(params, "pinned", true);
  const int order = param_int(params, "order", -1);
  project::WorkspaceRegistry registry =
      project::WorkspaceRegistry::user_default();
  registry.load();
  registry.set_pin(path, pinned, order);
  registry.save();
  nlohmann::json entries = nlohmann::json::array();
  for (const auto& entry : registry.ordered()) {
    entries.push_back(entry.to_json());
  }
  return {{"ok", true},
          {"path", path},
          {"pinned", pinned},
          {"workspaces", std::move(entries)}};
}

nlohmann::json RpcDispatcher::workspace_trust_get(
    const nlohmann::json& params) {
  std::filesystem::path path = options_.workspace;
  const std::string raw = param_string(params, "path");
  if (!raw.empty()) {
    path = platform::path_from_utf8(raw);
  }
  mcp::WorkspaceTrustStore store(platform::resolve_config_dir());
  return {{"ok", true},
          {"path", platform::path_to_utf8(path)},
          {"trusted", store.is_trusted(path)}};
}

nlohmann::json RpcDispatcher::workspace_trust_set(
    const nlohmann::json& params) {
  std::filesystem::path path = options_.workspace;
  const std::string raw = param_string(params, "path");
  if (!raw.empty()) {
    path = platform::path_from_utf8(raw);
  }
  if (path.empty()) {
    fail(ErrorCode::InvalidParams,
         "workspace.trust.set requires a workspace path");
  }
  const bool trusted = param_bool(params, "trusted", true);
  mcp::WorkspaceTrustStore store(platform::resolve_config_dir());
  if (!store.set_trusted(path, trusted)) {
    fail(ErrorCode::InternalError, "failed to update the workspace trust list");
  }
  if (mcp_ != nullptr) {
    mcp_->reload_config();
  }
  return {{"ok", true},
          {"path", platform::path_to_utf8(path)},
          {"trusted", trusted},
          {"requiresReload", true}};
}

nlohmann::json RpcDispatcher::workspace_trust_list(
    const nlohmann::json& params) {
  (void)params;
  mcp::WorkspaceTrustStore store(platform::resolve_config_dir());
  nlohmann::json paths = nlohmann::json::array();
  for (const auto& path : store.trusted_workspaces()) {
    paths.push_back(platform::path_to_utf8(path));
  }
  return {{"ok", true}, {"trustedWorkspaces", std::move(paths)}};
}

nlohmann::json RpcDispatcher::memory_query(const nlohmann::json& params) {
  if (recall_ == nullptr) {
    return {{"ok", false},
            {"available", false},
            {"fragments", nlohmann::json::array()},
            {"error", "recall service is not configured"}};
  }
  recall_->refresh();
  recall::RecallQuery query;
  query.text = param_string(params, "query");
  query.task_id = param_string(params, "taskId");
  query.job_id = param_string(params, "jobId");
  const int limit = param_int(params, "limit", 12);
  if (limit > 0) {
    query.limit = static_cast<std::size_t>(limit);
  }
  const recall::RecallResult result = recall_->search(query);
  nlohmann::json fragments = nlohmann::json::array();
  for (const auto& frag : result.fragments) {
    fragments.push_back({{"sourceId", frag.source_id},
                         {"kind", frag.kind},
                         {"path", frag.path},
                         {"taskId", frag.task_id},
                         {"jobId", frag.job_id},
                         {"startLine", frag.start_line},
                         {"endLine", frag.end_line},
                         {"score", frag.score},
                         {"truncated", frag.truncated},
                         {"text", frag.text}});
  }
  return {{"ok", true},
          {"available", true},
          {"documentCount", recall_->document_count()},
          {"documentsConsidered", result.documents_considered},
          {"fragments", std::move(fragments)}};
}

nlohmann::json RpcDispatcher::skill_list(const nlohmann::json& params) {
  (void)params;
  const auto entries = tools::scan_skills(options_.data_dir / "skills");
  nlohmann::json items = nlohmann::json::array();
  for (const auto& entry : entries) {
    items.push_back({{"name", entry.name},
                     {"description", entry.description},
                     {"path", platform::path_to_utf8(entry.path)}});
  }
  return {{"ok", true}, {"skills", std::move(items)}};
}

nlohmann::json RpcDispatcher::skill_load(const nlohmann::json& params) {
  const std::string name = require_string(params, "name");
  tools::BuiltinToolOptions opts;
  opts.skills_dir = options_.data_dir / "skills";
  tools::ToolContext ctx;
  ctx.workspace = options_.workspace;
  ctx.data_dir = options_.data_dir;
  const auto res = tools::skill_load_tool({{"name", name}}, ctx, opts);
  if (!res.ok) {
    fail(ErrorCode::NotFound, res.content);
  }
  return {{"ok", true}, {"name", name}, {"content", res.content}};
}

nlohmann::json RpcDispatcher::proxy_status(const nlohmann::json& params) {
  (void)params;
  auto status = proxy_->status_json();
  status["ok"] = true;
  return status;
}

nlohmann::json RpcDispatcher::proxy_config_get(const nlohmann::json& params) {
  (void)params;
  return {{"ok", true}, {"config", proxy_->config().to_json()}};
}

nlohmann::json RpcDispatcher::proxy_config_set(const nlohmann::json& params) {
  const proxy::ProxyConfig prev = proxy_->config();
  nlohmann::json merged = prev.to_json();
  if (params.is_object()) {
    const nlohmann::json& src =
        params.contains("config") && params.at("config").is_object()
            ? params.at("config")
            : params;
    for (const char* key : {"enabled", "port", "apiMode", "primaryProvider",
                            "primaryModel", "fallbackFree"}) {
      if (src.contains(key)) {
        merged[key] = src.at(key);
      }
    }
  }
  const proxy::ProxyConfig next = proxy::ProxyConfig::from_json(merged);
  {
    std::lock_guard<std::mutex> cfg_guard(platform::config_file_mutex());
    const std::filesystem::path cfg_path = options_.data_dir / "config.json";
    nlohmann::json doc = nlohmann::json::object();
    std::error_code ec;
    if (std::filesystem::exists(cfg_path, ec)) {
      std::ifstream in(cfg_path, std::ios::binary);
      if (in) {
        auto parsed = nlohmann::json::parse(in, nullptr, false);
        if (parsed.is_object()) doc = std::move(parsed);
      }
    }
    doc["proxy"] = next.to_json();
    std::string write_err;
    if (!platform::write_file_atomic(cfg_path, doc.dump(2) + "\n",
                                      &write_err)) {
      fail(ErrorCode::InternalError,
           write_err.empty() ? "failed to write config.json" : write_err);
    }
  }

  const bool was_running = proxy_->running();
  const bool port_changed = prev.port != next.port;
  proxy_->set_config(next);
  std::string start_err;
  if (next.enabled) {
    if (!was_running || port_changed) {
      proxy_->stop();
      if (!proxy_->start(&start_err)) {
        return {{"ok", false},
                {"error", start_err},
                {"status", proxy_->status_json()}};
      }
    }
  } else if (was_running) {
    // Disabling the proxy must stop an already-running listener immediately,
    // so the setting acts as a real on/off switch.
    proxy_->stop();
  }
  auto status = proxy_->status_json();
  status["ok"] = true;
  return status;
}

nlohmann::json RpcDispatcher::proxy_start(const nlohmann::json& params) {
  nlohmann::json merged = proxy_->config().to_json();
  if (params.is_object()) {
    for (const char* key : {"port", "apiMode", "primaryProvider",
                            "primaryModel", "fallbackFree"}) {
      if (params.contains(key)) merged[key] = params.at(key);
    }
  }
  proxy::ProxyConfig next = proxy::ProxyConfig::from_json(merged);
  next.enabled = true;
  proxy_->set_config(next);
  if (proxy_->running()) {
    proxy_->stop();
  }
  std::string err;
  if (!proxy_->start(&err)) {
    return {{"ok", false}, {"error", err}, {"status", proxy_->status_json()}};
  }
  auto status = proxy_->status_json();
  status["ok"] = true;
  return status;
}

nlohmann::json RpcDispatcher::proxy_stop(const nlohmann::json& params) {
  (void)params;
  proxy::ProxyConfig next = proxy_->config();
  next.enabled = false;
  proxy_->set_config(next);
  proxy_->stop();
  auto status = proxy_->status_json();
  status["ok"] = true;
  return status;
}

}  // namespace kantoku::rpc
