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
// Session paths stored for `directory`, sorted by file name.
bool store_list(const std::filesystem::path& directory,
                std::vector<std::filesystem::path>* paths, std::string* error);
bool store_page(const std::filesystem::path& path, const PageQuery& query,
                PageResult* result, std::string* error);
// The whole session as JSON lines (header, then one line per entry): the text
// format the indexer and the tests read. Empty when the session is missing.
std::string store_jsonl_text(const std::filesystem::path& path);

}  // namespace kantoku::session
