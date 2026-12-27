#pragma once

// SQLite persistence for sessions.
//
// Each directory that holds sessions gets one database file,
// `<directory>/sessions.db`. A session is keyed by its file name inside that
// directory (`<ts>_<id>.jsonl` by convention, the name is only a key now).
// The database is opened in WAL mode so the GUI, CLI, TUI and MCP processes
// can share it.

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::session {

struct StoredEntry {
  std::string id;
  std::string parentId;
  std::string type;
  nlohmann::json value;
};

struct StoredRow {
  std::int64_t seq = 0;
  StoredEntry entry;
};

struct PageQuery {
  // 0 returns every matching row. Otherwise the newest `limit` rows (or the
  // newest `limit` rows older than `beforeSeq` when it is non-zero).
  std::int64_t limit = 0;
  std::int64_t beforeSeq = 0;
  // When `branchOnly` is set, only rows on the path from the root to
  // `branchLeaf` are returned.
  bool branchOnly = false;
  std::string branchLeaf;
  // Empty means every entry type.
  std::vector<std::string> types;
};

struct PageResult {
  // Ascending by seq.
  std::vector<StoredRow> rows;
  // Rows matching the filters, ignoring paging.
  std::int64_t matched = 0;
  // True when matching rows older than rows.front() exist.
  bool hasMore = false;
};

// `<directory>/sessions.db`
std::filesystem::path session_store_file(const std::filesystem::path& directory);

// Returns false on a database error (message in *error). *found tells whether
// the session exists.
bool store_replace(const std::filesystem::path& path,
                   const nlohmann::json& header, const std::string& activeLeaf,
                   const std::vector<StoredEntry>& entries, std::string* error);
bool store_append(const std::filesystem::path& path, const StoredEntry& entry,
                  std::string* error);
bool store_load(const std::filesystem::path& path, bool* found,
                nlohmann::json* header, std::string* activeLeaf,
                std::vector<StoredRow>* rows, std::string* error);
bool store_exists(const std::filesystem::path& path, bool* found,
                  std::string* error);
// Change detector for indexing: total stored JSON bytes and last-update time
// (unix seconds). Fails when the session is not stored.
bool store_stamp(const std::filesystem::path& path, std::uintmax_t* size,
                 std::int64_t* modified, std::string* error);
// Cheap change marker of a stored session: update time, entry count and the
// last seq. Reads no JSON, so it can be taken on every request. *found tells
// whether the session is stored.
struct StoredVersion {
  std::int64_t modified = 0;
  std::int64_t count = 0;
  std::int64_t lastSeq = 0;
  // Hash of the header JSON: header-only writes (worktree, harness, active
  // leaf) do not touch the entries, so the count and seq alone cannot see them.
  std::size_t headerHash = 0;
  bool operator==(const StoredVersion& other) const {
    return modified == other.modified && count == other.count &&
           lastSeq == other.lastSeq && headerHash == other.headerHash;
  }
};
bool store_version(const std::filesystem::path& path, bool* found,
                   StoredVersion* version, std::string* error);
// Session paths stored for `directory`, sorted by file name.
bool store_list(const std::filesystem::path& directory,
                std::vector<std::filesystem::path>* paths, std::string* error);
bool store_page(const std::filesystem::path& path, const PageQuery& query,
                PageResult* result, std::string* error);

// One row of a stored session without its JSON body: enough to walk the
// entry tree (leaves, paths, children, branch points).
struct GraphRow {
  std::string entryId;
  std::string parentId;
  std::string type;
};
// Reads the tree shape of a stored session in seq order, and the session's
// active leaf as its header records it (empty when none). *found tells
// whether the session is stored. Does not parse any entry body.
bool store_graph(const std::filesystem::path& path, bool* found,
                 std::string* activeLeaf, std::vector<GraphRow>* rows,
                 std::string* error);
// JSON bodies of the entries whose id is in `ids` or whose type is in
// `types`, keyed by id. When an id occurs more than once, the first entry in
// seq order wins (the same rule as Session::find).
bool store_bodies(const std::filesystem::path& path,
                  const std::vector<std::string>& ids,
                  const std::vector<std::string>& types,
                  std::unordered_map<std::string, nlohmann::json>* bodies,
                  std::string* error);
// One usage value of a stored session, in seq order. `value` is what
// usage_from_json should receive for Session::aggregate_usage: the whole body
// of a `usage` entry (fromUsageEntry = true), or `{"usage": ...}` for a
// `message` entry that carries a usage field. Only that field of a message is
// read, not the whole message body.
struct StoredUsageValue {
  bool fromUsageEntry = false;
  nlohmann::json value;
};
bool store_usage_values(const std::filesystem::path& path,
                        std::vector<StoredUsageValue>* values,
                        std::string* error);
// The whole session as JSON lines (header, then one line per entry): the text
// format the indexer and the tests read. Empty when the session is missing.
std::string store_jsonl_text(const std::filesystem::path& path);

}  // namespace kantoku::session
