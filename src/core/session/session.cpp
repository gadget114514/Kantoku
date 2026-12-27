#include "core/session/session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "core/session/session_store.h"
#include "platform/platform.h"

namespace kantoku::session {
namespace {

constexpr std::string_view kTypeSession = "session";
constexpr std::string_view kTypeMessage = "message";
constexpr std::string_view kTypeModelChange = "model_change";
constexpr std::string_view kTypeHarnessChange = "harness_change";
constexpr std::string_view kTypeCompaction = "compaction";
constexpr std::string_view kTypeBranchSummary = "branch_summary";
constexpr std::string_view kTypeProjectMove = "project_move";
constexpr std::string_view kTypeParentChange = "parent_change";
constexpr std::string_view kTypeSessionInput = "session_input";
constexpr std::string_view kTypeSessionOutput = "session_output";
constexpr std::string_view kTypeContextEdit = "context_edit";
constexpr std::string_view kTypeTaskLink = "task_link";
constexpr std::string_view kTypeUsage = "usage";
constexpr std::string_view kTypeLabel = "label";
constexpr std::string_view kTypeCommandSuggestion = "command_suggestion";
constexpr std::string_view kTypeCommandDecision = "command_decision";

// Session files must always be valid UTF-8 even when a tool captured output
// in the Windows ANSI codepage. Invalid bytes are replaced, never thrown.
std::string dump_json_line(const nlohmann::json& value) {
  return value.dump(-1, ' ', false,
                    nlohmann::json::error_handler_t::replace);
}

std::string string_field(const nlohmann::json& value, const char* key) {
  if (!value.is_object()) {
    return {};
  }
  const auto it = value.find(key);
  if (it == value.end() || it->is_null()) {
    return {};
  }
  if (it->is_string()) {
    return it->get<std::string>();
  }
  return it->dump();
}

nlohmann::json optional_string_json(const std::string& value) {
  if (value.empty()) {
    return nullptr;
  }
  return value;
}

std::int64_t int_field(const nlohmann::json& value,
                       std::initializer_list<const char*> keys) {
  for (const char* key : keys) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_number()) {
      return it->get<std::int64_t>();
    }
  }
  return 0;
}

double number_field(const nlohmann::json& value,
                    std::initializer_list<const char*> keys) {
  for (const char* key : keys) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_number()) {
      return it->get<double>();
    }
  }
  return 0.0;
}

std::string trim_cr(std::string line) {
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  return line;
}

}  // namespace

std::string_view entry_type_name(EntryType type) {
  switch (type) {
    case EntryType::Session:
      return kTypeSession;
    case EntryType::Message:
      return kTypeMessage;
    case EntryType::ModelChange:
      return kTypeModelChange;
    case EntryType::HarnessChange:
      return kTypeHarnessChange;
    case EntryType::Compaction:
      return kTypeCompaction;
    case EntryType::BranchSummary:
      return kTypeBranchSummary;
    case EntryType::ProjectMove:
      return kTypeProjectMove;
    case EntryType::ParentChange:
      return kTypeParentChange;
    case EntryType::SessionInput:
      return kTypeSessionInput;
    case EntryType::SessionOutput:
      return kTypeSessionOutput;
    case EntryType::ContextEdit:
      return kTypeContextEdit;
    case EntryType::TaskLink:
      return kTypeTaskLink;
    case EntryType::Usage:
      return kTypeUsage;
    case EntryType::Label:
      return kTypeLabel;
    case EntryType::CommandSuggestion:
      return kTypeCommandSuggestion;
    case EntryType::CommandDecision:
      return kTypeCommandDecision;
    case EntryType::Unknown:
      break;
  }
  return "unknown";
}

EntryType entry_type_from_string(std::string_view name) {
  if (name == kTypeSession) return EntryType::Session;
  if (name == kTypeMessage) return EntryType::Message;
  if (name == kTypeModelChange) return EntryType::ModelChange;
  if (name == kTypeHarnessChange) return EntryType::HarnessChange;
  if (name == kTypeCompaction) return EntryType::Compaction;
  if (name == kTypeBranchSummary) return EntryType::BranchSummary;
  if (name == kTypeProjectMove) return EntryType::ProjectMove;
  if (name == kTypeParentChange) return EntryType::ParentChange;
  if (name == kTypeSessionInput) return EntryType::SessionInput;
  if (name == kTypeSessionOutput) return EntryType::SessionOutput;
  if (name == kTypeContextEdit) return EntryType::ContextEdit;
  if (name == kTypeTaskLink) return EntryType::TaskLink;
  if (name == kTypeUsage) return EntryType::Usage;
  if (name == kTypeLabel) return EntryType::Label;
  if (name == kTypeCommandSuggestion) return EntryType::CommandSuggestion;
  if (name == kTypeCommandDecision) return EntryType::CommandDecision;
  return EntryType::Unknown;
}

nlohmann::json SessionWorktree::to_json() const {
  const std::string resolved_mode =
      mode.empty() ? (worktree_path.empty() ? "standard" : "worktree") : mode;
  std::string resolved_cwd = active_cwd;
  if (resolved_cwd.empty()) {
    resolved_cwd = worktree_path.empty() ? repo_root : worktree_path;
  }
  return {
      {"session_id", session_id},
      {"mode", resolved_mode},
      {"repo_root", repo_root},
      {"active_cwd", resolved_cwd},
      {"worktree_path",
       worktree_path.empty() ? nlohmann::json(nullptr)
                             : nlohmann::json(worktree_path)},
      {"branch_name", branch_name},
      {"base_branch", base_branch},
      {"status", status.empty() ? std::string("active") : status},
      {"created_at", created_at},
  };
}

SessionWorktree SessionWorktree::from_json(const nlohmann::json& value) {
  SessionWorktree worktree;
  if (!value.is_object()) {
    return worktree;
  }
  worktree.session_id = string_field(value, "session_id");
  worktree.mode = string_field(value, "mode");
  worktree.repo_root = string_field(value, "repo_root");
  worktree.active_cwd = string_field(value, "active_cwd");
  worktree.worktree_path = string_field(value, "worktree_path");
  worktree.branch_name = string_field(value, "branch_name");
  worktree.base_branch = string_field(value, "base_branch");
  worktree.status = string_field(value, "status");
  if (worktree.status.empty()) {
    worktree.status = "active";
  }
  if (worktree.mode.empty()) {
    worktree.mode =
        worktree.worktree_path.empty() ? "standard" : "worktree";
  }
  if (worktree.active_cwd.empty()) {
    worktree.active_cwd = worktree.worktree_path.empty()
                              ? worktree.repo_root
                              : worktree.worktree_path;
  }
  worktree.created_at = string_field(value, "created_at");
  return worktree;
}

nlohmann::json SessionHeader::to_json() const {
  nlohmann::json value = {
      {"type", std::string(kTypeSession)},
      {"version", version},
      {"id", id},
      {"title", title},
      {"cwd", cwd},
      {"createdAt", createdAt},
  };
  if (!projectId.empty()) {
    value["projectId"] = projectId;
  }
  if (!parentSessionId.empty()) {
    value["parentSessionId"] = parentSessionId;
  }
  if (!harness.empty()) {
    value["harness"] = harness;
  }
  if (!activeLeaf.empty()) {
    value["activeLeaf"] = activeLeaf;
  }
  if (!tags.empty()) {
    value["tags"] = tags;
  }
  if (worktree.has_value() && !worktree->empty()) {
    value["worktree"] = worktree->to_json();
  }
  return value;
}

SessionHeader SessionHeader::from_json(const nlohmann::json& value) {
  SessionHeader header;
  header.version = value.value("version", 1);
  header.id = string_field(value, "id");
  header.title = string_field(value, "title");
  header.cwd = string_field(value, "cwd");
  header.createdAt = string_field(value, "createdAt");
  header.projectId = string_field(value, "projectId");
  header.parentSessionId = string_field(value, "parentSessionId");
  header.harness = string_field(value, "harness");
  header.activeLeaf = string_field(value, "activeLeaf");
  if (value.contains("tags") && value["tags"].is_array()) {
    for (const auto& tag : value["tags"]) {
      if (tag.is_string()) {
        header.tags.push_back(tag.get<std::string>());
      }
    }
  }
  if (value.contains("worktree") && value["worktree"].is_object()) {
    SessionWorktree worktree =
        SessionWorktree::from_json(value["worktree"]);
    if (!worktree.empty()) {
      header.worktree = std::move(worktree);
    }
  }
  return header;
}

std::string SessionEntry::id() const { return string_field(value, "id"); }

std::string SessionEntry::parent_id() const {
  return string_field(value, "parentId");
}

std::string SessionEntry::timestamp() const { return string_field(value, "ts"); }

bool SessionEntry::has_parent() const {
  return value.contains("parentId") && !value["parentId"].is_null();
}

SessionEntry SessionEntry::from_json(const nlohmann::json& value) {
  SessionEntry entry;
  entry.type = entry_type_from_string(string_field(value, "type"));
  entry.value = value;
  return entry;
}

UsageTotals& UsageTotals::operator+=(const UsageTotals& other) {
  if (!other.hasUsage) {
    return *this;
  }
  if (!hasUsage) {
    *this = other;
    return *this;
  }
  inputTokens += other.inputTokens;
  outputTokens += other.outputTokens;
  cacheReadTokens += other.cacheReadTokens;
  cacheWriteTokens += other.cacheWriteTokens;
  cost += other.cost;
  costKnown = costKnown && other.costKnown;
  hasUsage = true;
  return *this;
}

bool UsageTotals::operator==(const UsageTotals& other) const {
  return inputTokens == other.inputTokens &&
         outputTokens == other.outputTokens &&
         cacheReadTokens == other.cacheReadTokens &&
         cacheWriteTokens == other.cacheWriteTokens && cost == other.cost &&
         hasUsage == other.hasUsage && costKnown == other.costKnown;
}

UsageTotals usage_from_json(const nlohmann::json& value) {
  UsageTotals totals;
  if (!value.is_object()) {
    return totals;
  }
  const nlohmann::json* source = &value;
  if (value.contains("usage")) {
    if (!value["usage"].is_object()) {
      return totals;
    }
    source = &value["usage"];
  }
  totals.hasUsage = true;
  totals.inputTokens =
      int_field(*source, {"input", "inputTokens", "input_tokens",
                          "prompt_tokens", "promptTokens"});
  totals.outputTokens =
      int_field(*source, {"output", "outputTokens", "output_tokens",
                          "completion_tokens", "completionTokens"});
  totals.cacheReadTokens =
      int_field(*source, {"cacheRead", "cacheReadTokens", "cache_read",
                          "cache_read_input_tokens"});
  totals.cacheWriteTokens =
      int_field(*source, {"cacheWrite", "cacheWriteTokens", "cache_write",
                          "cache_creation_input_tokens"});
  bool hasCostField = false;
  for (const char* key : {"cost", "costUsd", "cost_usd", "totalCost"}) {
    if (source->contains(key) && source->at(key).is_number()) {
      hasCostField = true;
      break;
    }
  }
  totals.costKnown = hasCostField;
  if (hasCostField) {
    totals.cost =
        number_field(*source, {"cost", "costUsd", "cost_usd", "totalCost"});
  }
  return totals;
}

std::filesystem::path sessions_directory(const std::filesystem::path& dataDir) {
  return dataDir / "sessions";
}

std::filesystem::path make_session_path(const std::filesystem::path& dataDir,
                                        const std::string& id) {
  std::string stamp = iso8601_now();
  std::string compact;
  compact.reserve(stamp.size());
  for (char c : stamp) {
    if (c == '-' || c == ':') {
      continue;
    }
    compact.push_back(c);
  }
  return sessions_directory(dataDir) / (compact + "_" + id + ".jsonl");
}

std::string make_session_id() {
  static std::atomic<std::uint64_t> counter{0};
  const auto ticks = std::chrono::system_clock::now().time_since_epoch().count();
  std::ostringstream stream;
  stream << "sess_" << std::hex << static_cast<std::uint64_t>(ticks) << '_'
         << (counter.fetch_add(1) % 100000);
  return stream.str();
}

std::string iso8601_now() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t ticks = std::chrono::system_clock::to_time_t(now);
  std::tm parts{};
#ifdef _WIN32
  gmtime_s(&parts, &ticks);
#else
  gmtime_r(&ticks, &parts);
#endif
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &parts);
  return buffer;
}

Session::Session(SessionHeader header) : header_(std::move(header)) {}

Session Session::create(SessionHeader header) {
  if (header.id.empty()) {
    header.id = make_session_id();
  }
  if (header.createdAt.empty()) {
    header.createdAt = iso8601_now();
  }
  return Session(std::move(header));
}

Session Session::create_in(const std::filesystem::path& dataDir,
                           std::string title, std::string cwd,
                           std::string projectId) {
  SessionHeader header;
  header.id = make_session_id();
  header.title = std::move(title);
  header.cwd = std::move(cwd);
  header.projectId = std::move(projectId);
  header.createdAt = iso8601_now();
  Session created(std::move(header));
  created.path_ = make_session_path(dataDir, created.header_.id);
  created.save();
  return created;
}

namespace {

StoredEntry to_stored(const SessionEntry& entry) {
  return StoredEntry{entry.id(), entry.parent_id(),
                     std::string(entry_type_name(entry.type)), entry.value};
}

// Moves an imported JSONL file out of the sessions directory so it is never
// read again. Failures are ignored: the database copy is authoritative.
void archive_legacy_file(const std::filesystem::path& path) {
  std::error_code code;
  const std::filesystem::path archive = path.parent_path() / "_jsonl_archive";
  std::filesystem::create_directories(archive, code);
  std::filesystem::path target = archive / path.filename();
  for (int index = 1; std::filesystem::exists(target, code); ++index) {
    target = archive / (path.stem().wstring() + L"_" +
                        std::to_wstring(index) + path.extension().wstring());
  }
  std::filesystem::rename(path, target, code);
}

}  // namespace

std::optional<Session> Session::load(const std::filesystem::path& path,
                                     std::string* error) {
  bool found = false;
  nlohmann::json header;
  std::string active_leaf;
  std::vector<StoredRow> rows;
  if (!store_load(path, &found, &header, &active_leaf, &rows, error)) {
    return std::nullopt;
  }
  if (!found) {
    std::error_code code;
    if (path.extension() != ".jsonl" ||
        !std::filesystem::is_regular_file(path, code)) {
      if (error) {
        *error = "failed to open session file";
      }
      return std::nullopt;
    }
    // Legacy JSONL: import it once, then archive the file.
    auto legacy = parse_legacy_file(path, error);
    if (!legacy.has_value()) {
      return std::nullopt;
    }
    legacy->path_ = path;
    if (!legacy->save(error)) {
      return std::nullopt;
    }
    archive_legacy_file(path);
    return legacy;
  }

  Session session;
  session.path_ = path;
  session.header_ = SessionHeader::from_json(header);
  if (session.header_.id.empty()) {
    if (error) {
      *error = "session header is missing";
    }
    return std::nullopt;
  }
  session.entries_.reserve(rows.size());
  for (const auto& row : rows) {
    session.entries_.push_back(SessionEntry::from_json(row.entry.value));
  }
  if (!session.header_.activeLeaf.empty() &&
      session.find(session.header_.activeLeaf) != nullptr) {
    session.activeLeaf_ = session.header_.activeLeaf;
  } else if (!session.entries_.empty()) {
    session.activeLeaf_ = session.entries_.back().id();
  }
  session.persistedActiveLeaf_ = session.header_.activeLeaf;
  session.sequence_ = static_cast<std::int64_t>(session.entries_.size()) + 1;
  return session;
}

std::vector<std::filesystem::path> list_session_files(
    const std::filesystem::path& directory) {
  std::error_code code;
  if (std::filesystem::is_directory(directory, code)) {
    std::vector<std::filesystem::path> legacy;
    for (const auto& item :
         std::filesystem::directory_iterator(directory, code)) {
      if (code) {
        break;
      }
      std::error_code item_code;
      if (!item.is_regular_file(item_code) ||
          item.path().extension() != ".jsonl") {
        continue;
      }
      legacy.push_back(item.path());
    }
    for (const auto& path : legacy) {
      bool found = false;
      std::string error;
      if (!store_exists(path, &found, &error)) {
        continue;
      }
      if (found) {
        archive_legacy_file(path);
      } else {
        Session::load(path, &error);
      }
    }
  }
  std::vector<std::filesystem::path> paths;
  std::string error;
  store_list(directory, &paths, &error);
  return paths;
}

std::optional<Session> Session::parse_legacy_file(
    const std::filesystem::path& path, std::string* error) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    if (error) {
      *error = "failed to open session file";
    }
    return std::nullopt;
  }

  Session session;
  session.path_ = path;
  std::string line;
  std::size_t line_number = 0;
  while (std::getline(stream, line)) {
    line_number += 1;
    line = trim_cr(std::move(line));
    if (line.empty()) {
      continue;
    }
    nlohmann::json parsed;
    try {
      parsed = nlohmann::json::parse(line);
    } catch (const std::exception& exception) {
      if (error) {
        *error = "invalid json on line " + std::to_string(line_number) + ": " +
                 exception.what();
      }
      return std::nullopt;
    }
    const auto type = entry_type_from_string(string_field(parsed, "type"));
    if (line_number == 1 && type == EntryType::Session) {
      session.header_ = SessionHeader::from_json(parsed);
      continue;
    }
    session.entries_.push_back(SessionEntry::from_json(parsed));
  }

  if (session.header_.id.empty()) {
    if (error) {
      *error = "session header is missing";
    }
    return std::nullopt;
  }
  if (!session.header_.activeLeaf.empty() &&
      session.find(session.header_.activeLeaf) != nullptr) {
    session.activeLeaf_ = session.header_.activeLeaf;
  } else if (!session.entries_.empty()) {
    session.activeLeaf_ = session.entries_.back().id();
  }
  session.persistedActiveLeaf_ = session.header_.activeLeaf;
  session.sequence_ = static_cast<std::int64_t>(session.entries_.size()) + 1;
  return session;
}

bool Session::save(const std::filesystem::path& path, std::string* error) {
  path_ = path;
  return save(error);
}

bool Session::save(std::string* error) {
  if (path_.empty()) {
    if (error) {
      *error = "session path is not set";
    }
    return false;
  }
  if (!activeLeaf_.empty() && find(activeLeaf_) != nullptr) {
    header_.activeLeaf = activeLeaf_;
  }
  std::vector<StoredEntry> rows;
  rows.reserve(entries_.size());
  for (const auto& entry : entries_) {
    rows.push_back(to_stored(entry));
  }
  const bool ok = store_replace(path_, header_.to_json(), header_.activeLeaf,
                                rows, error);
  if (ok) {
    persistedActiveLeaf_ = header_.activeLeaf;
  }
  return ok;
}

bool Session::append_to_file(const std::filesystem::path& path,
                             const SessionEntry& entry,
                             std::string* error) const {
  return store_append(path, to_stored(entry), error);
}

void Session::ensure_index() const {
  if (indexedCount_ == entries_.size()) {
    return;
  }
  indexById_.clear();
  indexChildren_.clear();
  indexById_.reserve(entries_.size());
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    // First occurrence wins, the same as the linear scan this replaces.
    indexById_.emplace(entries_[i].id(), i);
    indexChildren_[entries_[i].parent_id()].push_back(i);
  }
  indexedCount_ = entries_.size();
}

const SessionEntry* Session::find(const std::string& id) const {
  if (id.empty()) {
    return nullptr;
  }
  ensure_index();
  const auto found = indexById_.find(id);
  return found == indexById_.end() ? nullptr : &entries_[found->second];
}

std::vector<std::string> Session::path_to(const std::string& leafId) const {
  std::vector<std::string> result;
  std::unordered_set<std::string> seen;
  std::string current = leafId;
  while (!current.empty()) {
    const SessionEntry* entry = find(current);
    if (entry == nullptr || !seen.insert(current).second) {
      break;
    }
    result.push_back(current);
    current = entry->parent_id();
  }
  std::reverse(result.begin(), result.end());
  return result;
}

std::vector<std::string> Session::children(const std::string& id) const {
  std::vector<std::string> result;
  ensure_index();
  const auto found = indexChildren_.find(id);
  if (found == indexChildren_.end()) {
    return result;
  }
  result.reserve(found->second.size());
  for (const std::size_t index : found->second) {
    result.push_back(entries_[index].id());
  }
  return result;
}

std::vector<std::string> Session::leaves() const {
  std::unordered_set<std::string> parents;
  for (const auto& entry : entries_) {
    const std::string parent = entry.parent_id();
    if (!parent.empty()) {
      parents.insert(parent);
    }
  }
  std::vector<std::string> result;
  for (const auto& entry : entries_) {
    if (parents.find(entry.id()) == parents.end()) {
      result.push_back(entry.id());
    }
  }
  return result;
}

bool Session::is_ancestor(const std::string& ancestor,
                          const std::string& node) const {
  if (ancestor.empty() || node.empty()) {
    return false;
  }
  std::unordered_set<std::string> seen;
  std::string current = node;
  while (!current.empty()) {
    if (current == ancestor) {
      return true;
    }
    if (!seen.insert(current).second) {
      return false;
    }
    const SessionEntry* entry = find(current);
    if (entry == nullptr) {
      return false;
    }
    current = entry->parent_id();
  }
  return false;
}

std::string Session::active_leaf() const {
  if (!activeLeaf_.empty() && find(activeLeaf_) != nullptr) {
    return activeLeaf_;
  }
  if (entries_.empty()) {
    return {};
  }
  return entries_.back().id();
}

bool Session::set_active_leaf(const std::string& id) {
  if (find(id) == nullptr) {
    return false;
  }
  activeLeaf_ = id;
  header_.activeLeaf = activeLeaf_;
  return true;
}

bool Session::branch(const std::string& fromId) { return set_active_leaf(fromId); }

std::string Session::next_entry_id() {
  while (true) {
    std::ostringstream stream;
    stream << 'e' << sequence_++;
    const std::string candidate = stream.str();
    if (find(candidate) == nullptr) {
      return candidate;
    }
  }
}

SessionEntry Session::prepare_entry(nlohmann::json value) {
  if (!value.is_object()) {
    value = nlohmann::json::object();
  }
  if (string_field(value, "type").empty()) {
    value["type"] = std::string(kTypeMessage);
  }
  if (string_field(value, "id").empty()) {
    value["id"] = next_entry_id();
  }
  if (!value.contains("parentId")) {
    const std::string parent = active_leaf();
    value["parentId"] = parent.empty() ? nlohmann::json(nullptr)
                                       : nlohmann::json(parent);
  }
  if (string_field(value, "ts").empty()) {
    value["ts"] = iso8601_now();
  }
  return SessionEntry::from_json(value);
}

std::string Session::append_entry(nlohmann::json value, std::string* error) {
  const std::string previous_last_id =
      entries_.empty() ? std::string() : entries_.back().id();
  const std::string persisted_before = persistedActiveLeaf_;
  SessionEntry entry = prepare_entry(std::move(value));
  const std::string entry_id = entry.id();
  const bool branched =
      !previous_last_id.empty() && entry.parent_id() != previous_last_id;
  entries_.push_back(entry);
  activeLeaf_ = entry_id;
  header_.activeLeaf = activeLeaf_;
  if (!path_.empty()) {
    // Plain linear appends can stay append-only when the file header carries no
    // activeLeaf. Branch appends or files whose header already pins an older
    // leaf must rewrite the header atomically or the next load would jump back
    // to the stale branch.
    const bool header_needs_update =
        branched ||
        (!persisted_before.empty() && persisted_before != entry_id);
    if (header_needs_update) {
      save(error);
    } else {
      append_to_file(path_, entries_.back(), error);
    }
  }
  return entry_id;
}

std::string Session::append_message(const std::string& role,
                                    const nlohmann::json& content,
                                    const std::string& model,
                                    const nlohmann::json& usage) {
  nlohmann::json value = {
      {"type", std::string(kTypeMessage)},
      {"role", role},
      {"content", content},
  };
  if (!model.empty()) {
    value["model"] = model;
  }
  if (!usage.is_null()) {
    value["usage"] = usage;
  }
  return append_entry(std::move(value));
}

std::string Session::append_model_change(const std::string& model,
                                         const std::string& reasoning) {
  nlohmann::json value = {
      {"type", std::string(kTypeModelChange)},
      {"model", model},
  };
  if (!reasoning.empty()) {
    value["reasoning"] = reasoning;
  }
  return append_entry(std::move(value));
}

std::string Session::append_harness_change(const std::string& harness,
                                           const std::string& previous,
                                           const std::string& reason) {
  nlohmann::json value = {
      {"type", std::string(kTypeHarnessChange)},
      {"harness", harness},
      {"previous", previous},
  };
  if (!reason.empty()) {
    value["reason"] = reason;
  }
  return append_entry(std::move(value));
}

std::string Session::append_compaction(const std::string& summary,
                                       const std::string& firstKeptEntryId,
                                       std::int64_t tokensBefore,
                                       std::int64_t tokensAfter) {
  nlohmann::json value = {
      {"type", std::string(kTypeCompaction)},
      {"summary", summary},
      {"firstKeptEntryId", firstKeptEntryId},
      {"tokensBefore", tokensBefore},
  };
  if (tokensAfter > 0) {
    value["tokensAfter"] = tokensAfter;
  }
  return append_entry(std::move(value));
}

std::string Session::append_branch_summary(const std::string& summary,
                                           const std::string& fromSession,
                                           const std::string& fromEntry) {
  nlohmann::json value = {
      {"type", std::string(kTypeBranchSummary)},
      {"summary", summary},
  };
  if (!fromSession.empty()) {
    value["fromSession"] = fromSession;
  }
  if (!fromEntry.empty()) {
    value["fromEntry"] = fromEntry;
  }
  return append_entry(std::move(value));
}

std::string Session::append_context_edit(const std::string& targetId,
                                         const nlohmann::json& replacement,
                                         bool exclude) {
  nlohmann::json value = {
      {"type", std::string(kTypeContextEdit)},
      {"targetId", targetId},
  };
  if (exclude) {
    value["exclude"] = true;
  } else {
    value["replacement"] = replacement;
  }
  return append_entry(std::move(value));
}

std::string Session::append_usage(const nlohmann::json& usage,
                                  const std::string& role) {
  nlohmann::json value = {
      {"type", std::string(kTypeUsage)},
      {"usage", usage},
  };
  if (!role.empty()) {
    value["role"] = role;
  }
  return append_entry(std::move(value));
}

std::string Session::append_agent_error(const std::string& message,
                                        const std::string& errorClass) {
  nlohmann::json value = {
      {"type", "agent_error"},
      {"message", message},
  };
  if (!errorClass.empty()) {
    value["errorClass"] = errorClass;
  }
  return append_entry(std::move(value));
}

std::string Session::append_label(const std::string& targetId,
                                  const std::string& note) {
  nlohmann::json value = {
      {"type", std::string(kTypeLabel)},
      {"targetId", targetId},
      {"note", note},
  };
  return append_entry(std::move(value));
}

std::string Session::append_command_suggestion(const std::string& command,
                                               const std::string& cwd,
                                               const std::string& reason,
                                               const std::string& tool,
                                               bool requires_approval) {
  nlohmann::json value = {
      {"type", std::string(kTypeCommandSuggestion)},
      {"command", command},
  };
  if (!cwd.empty()) {
    value["cwd"] = cwd;
  }
  if (!reason.empty()) {
    value["reason"] = reason;
  }
  if (!tool.empty()) {
    value["tool"] = tool;
  }
  if (requires_approval) {
    value["requiresApproval"] = true;
  }
  return append_entry(std::move(value));
}

std::string Session::append_command_decision(
    const std::string& suggestion_id, const std::string& decision) {
  nlohmann::json value = {
      {"type", std::string(kTypeCommandDecision)},
      {"suggestionId", suggestion_id},
      {"decision", decision},
  };
  return append_entry(std::move(value));
}

std::string Session::append_task_link(const std::string& action,
                                      const std::string& taskId,
                                      const std::string& note) {
  nlohmann::json value = {
      {"type", std::string(kTypeTaskLink)},
      {"action", action},
      {"taskId", taskId},
  };
  if (!note.empty()) {
    value["note"] = note;
  }
  return append_entry(std::move(value));
}

std::string Session::append_session_input(const std::string& content,
                                          const std::string& fromSession,
                                          const std::string& port,
                                          int version,
                                          const nlohmann::json& extra) {
  nlohmann::json value = {
      {"type", std::string(kTypeSessionInput)},
      {"content", content},
  };
  if (!fromSession.empty()) {
    value["fromSession"] = fromSession;
  }
  if (!port.empty()) {
    value["port"] = port;
  }
  if (version > 0) {
    value["version"] = version;
  }
  if (extra.is_object()) {
    for (const auto& [key, item] : extra.items()) {
      value[key] = item;
    }
  }
  return append_entry(std::move(value));
}

std::string Session::append_session_output(const nlohmann::json& output,
                                           int version) {
  nlohmann::json value = {
      {"type", std::string(kTypeSessionOutput)},
      {"output", output},
      {"version", version},
  };
  return append_entry(std::move(value));
}

std::string Session::append_project_move(const std::string& fromProject,
                                         const std::string& toProject,
                                         const std::string& actor) {
  nlohmann::json value = {
      {"type", std::string(kTypeProjectMove)},
      {"fromProject", fromProject},
      {"toProject", toProject},
  };
  if (!actor.empty()) {
    value["actor"] = actor;
  }
  return append_entry(std::move(value));
}

std::string Session::append_parent_change(const std::string& fromParent,
                                          const std::string& toParent,
                                          const std::string& actor) {
  nlohmann::json value = {
      {"type", std::string(kTypeParentChange)},
      {"fromParent", fromParent},
      {"toParent", toParent},
  };
  if (!actor.empty()) {
    value["actor"] = actor;
  }
  return append_entry(std::move(value));
}

std::vector<ContextItem> Session::build_context(const std::string& leaf) const {
  const std::string target = leaf.empty() ? active_leaf() : leaf;
  const std::vector<std::string> ids = path_to(target);
  std::unordered_map<std::string, std::size_t> index;
  for (std::size_t i = 0; i < ids.size(); ++i) {
    index[ids[i]] = i;
  }

  const SessionEntry* last_compaction = nullptr;
  for (const auto& id : ids) {
    const SessionEntry* entry = find(id);
    if (entry != nullptr && entry->type == EntryType::Compaction) {
      last_compaction = entry;
    }
  }

  std::size_t start = 0;
  if (last_compaction != nullptr) {
    const std::string first_kept =
        string_field(last_compaction->value, "firstKeptEntryId");
    const auto it = index.find(first_kept);
    if (it != index.end()) {
      start = it->second;
    } else {
      start = ids.size();
    }
  }

  std::vector<ContextItem> items;
  if (last_compaction != nullptr) {
    nlohmann::json message = {
        {"role", "system"},
        {"content", string_field(last_compaction->value, "summary")},
    };
    items.push_back({last_compaction->id(), "compaction_summary", message});
  }

  std::string active_model;
  for (std::size_t i = start; i < ids.size(); ++i) {
    const SessionEntry* entry = find(ids[i]);
    if (entry == nullptr) {
      continue;
    }
    switch (entry->type) {
      case EntryType::Message: {
        nlohmann::json message = {
            {"role", string_field(entry->value, "role")},
            {"content", entry->value.contains("content")
                            ? entry->value["content"]
                            : nlohmann::json(nullptr)},
        };
        if (entry->value.contains("model") && entry->value["model"].is_string()) {
          active_model = entry->value["model"].get<std::string>();
          message["model"] = active_model;
        } else if (!active_model.empty()) {
          message["model"] = active_model;
        }
        if (entry->value.contains("usage")) {
          message["usage"] = entry->value["usage"];
        }
        items.push_back({entry->id(), "message", std::move(message)});
        break;
      }
      case EntryType::ModelChange:
        active_model = string_field(entry->value, "model");
        break;
      case EntryType::HarnessChange:
        // Harness switches are state, not messages: never inject them into
        // the assembled context.
        break;
      case EntryType::BranchSummary: {
        nlohmann::json message = {
            {"role", "system"},
            {"content", string_field(entry->value, "summary")},
        };
        items.push_back({entry->id(), "branch_summary", std::move(message)});
        break;
      }
      case EntryType::SessionInput: {
        nlohmann::json message = {
            {"role", "system"},
            {"content", string_field(entry->value, "content")},
        };
        items.push_back({entry->id(), "session_input", std::move(message)});
        break;
      }
      default:
        break;
    }
  }

  for (const auto& id : ids) {
    const SessionEntry* entry = find(id);
    if (entry == nullptr || entry->type != EntryType::ContextEdit) {
      continue;
    }
    const std::string edit_target = string_field(entry->value, "targetId");
    const auto item = std::find_if(
        items.begin(), items.end(),
        [&](const ContextItem& candidate) {
          return candidate.entryId == edit_target;
        });
    if (item == items.end()) {
      continue;
    }
    const bool exclude =
        entry->value.contains("exclude") && entry->value["exclude"].is_boolean() &&
        entry->value["exclude"].get<bool>();
    const bool has_replacement =
        entry->value.contains("replacement") && !entry->value["replacement"].is_null();
    if (exclude || !has_replacement) {
      items.erase(item);
      continue;
    }
    item->message["content"] = entry->value["replacement"];
  }

  return items;
}

UsageTotals Session::aggregate_usage() const {
  UsageTotals totals;
  for (const auto& entry : entries_) {
    if (entry.type == EntryType::Usage) {
      totals += usage_from_json(entry.value);
    } else if (entry.type == EntryType::Message && entry.value.contains("usage")) {
      totals += usage_from_json(entry.value);
    }
  }
  return totals;
}

UsageTotals Session::aggregate_branch_usage(const std::string& leaf) const {
  UsageTotals totals;
  for (const auto& id : path_to(leaf.empty() ? active_leaf() : leaf)) {
    const SessionEntry* entry = find(id);
    if (entry == nullptr) {
      continue;
    }
    if (entry->type == EntryType::Usage) {
      totals += usage_from_json(entry->value);
    } else if (entry->type == EntryType::Message && entry->value.contains("usage")) {
      totals += usage_from_json(entry->value);
    }
  }
  return totals;
}

Session Session::fork_branch(const std::string& leaf,
                             const std::string& newSessionId) const {
  const std::string target = leaf.empty() ? active_leaf() : leaf;
  const std::vector<std::string> ids = path_to(target);

  Session fork;
  fork.header_ = header_;
  fork.header_.id = newSessionId.empty() ? make_session_id() : newSessionId;
  fork.header_.parentSessionId = header_.id;
  fork.header_.createdAt = iso8601_now();
  // A worktree is bound 1:1 to its owning session; forks get their own later.
  // Move cwd out of the (possibly soon deleted) worktree back to the repo root.
  if (header_.worktree.has_value()) {
    fork.header_.cwd = header_.worktree->repo_root;
  }
  fork.header_.worktree.reset();
  if (!header_.title.empty()) {
    fork.header_.title = header_.title + " (fork)";
  }
  for (const auto& id : ids) {
    const SessionEntry* entry = find(id);
    if (entry != nullptr) {
      fork.entries_.push_back(*entry);
    }
  }
  fork.activeLeaf_ = ids.empty() ? std::string() : ids.back();
  fork.header_.activeLeaf = fork.activeLeaf_;
  // Continue numbering after the source session's sequence so appended entries
  // in the fork never reuse IDs that exist elsewhere in the source history.
  fork.sequence_ =
      std::max(sequence_, static_cast<std::int64_t>(fork.entries_.size()) + 1);
  return fork;
}

bool Session::fork_to_file(const std::filesystem::path& destination,
                           std::string* error) const {
  Session fork = fork_branch();
  return fork.save(destination, error);
}

std::string effective_harness(const Session& session,
                              const std::string& leaf) {
  const std::string target =
      leaf.empty() ? session.active_leaf() : leaf;
  const std::vector<std::string> ids = session.path_to(target);
  for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
    const SessionEntry* entry = session.find(*it);
    if (entry == nullptr || entry->type != EntryType::HarnessChange) {
      continue;
    }
    const std::string harness = string_field(entry->value, "harness");
    if (!harness.empty()) {
      return harness;
    }
  }
  if (!session.header().harness.empty()) {
    return session.header().harness;
  }
  return "coding";
}

}  // namespace kantoku::session
