#include "core/session/session_store.h"

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "platform/platform.h"
#include "sqlite3.h"

namespace kantoku::session {
namespace {

namespace fs = std::filesystem;

constexpr const char* kSchemaVersionSql = "PRAGMA user_version = 1;";

constexpr const char* kSchemaSql = R"sql(
CREATE TABLE IF NOT EXISTS sessions (
  file        TEXT PRIMARY KEY,
  id          TEXT NOT NULL,
  header_json TEXT NOT NULL,
  active_leaf TEXT NOT NULL DEFAULT '',
  updated_at  TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS entries (
  file      TEXT    NOT NULL,
  seq       INTEGER NOT NULL,
  entry_id  TEXT    NOT NULL,
  parent_id TEXT    NOT NULL DEFAULT '',
  type      TEXT    NOT NULL,
  json      TEXT    NOT NULL,
  PRIMARY KEY (file, seq)
);
CREATE INDEX IF NOT EXISTS entries_by_id ON entries (file, entry_id);
CREATE INDEX IF NOT EXISTS entries_by_parent ON entries (file, parent_id);
)sql";

struct Db {
  sqlite3* handle = nullptr;
  std::mutex mutex;

  ~Db() {
    if (handle != nullptr) {
      sqlite3_close_v2(handle);
    }
  }
};

std::mutex& registry_mutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<std::string, std::shared_ptr<Db>>& registry() {
  static std::map<std::string, std::shared_ptr<Db>> instances;
  return instances;
}

std::string utf8(const fs::path& path) {
  return platform::path_to_utf8(path);
}

fs::path path_from_utf8(const std::string& text) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()),
                                text.size()));
}

void set_error(std::string* error, const std::string& message) {
  if (error != nullptr) {
    *error = message;
  }
}

bool exec_sql(sqlite3* db, const char* sql, std::string* error) {
  char* message = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
  if (rc != SQLITE_OK) {
    set_error(error, message != nullptr ? message : sqlite3_errmsg(db));
    sqlite3_free(message);
    return false;
  }
  return true;
}

// Thin RAII wrapper over a prepared statement.
class Statement {
 public:
  Statement(sqlite3* db, const std::string& sql) : db_(db) {
    rc_ = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt_, nullptr);
  }
  ~Statement() {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
    }
  }
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  bool ok() const { return rc_ == SQLITE_OK && stmt_ != nullptr; }
  sqlite3_stmt* get() const { return stmt_; }
  std::string message() const { return sqlite3_errmsg(db_); }

  void bind_text(int index, const std::string& value) {
    sqlite3_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()),
                      SQLITE_TRANSIENT);
  }
  void bind_int(int index, std::int64_t value) {
    sqlite3_bind_int64(stmt_, index, value);
  }

  // Runs a statement that returns no rows.
  bool run() {
    const int rc = sqlite3_step(stmt_);
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
  }

 private:
  sqlite3* db_;
  sqlite3_stmt* stmt_ = nullptr;
  int rc_ = SQLITE_ERROR;
};

std::string column_text(sqlite3_stmt* stmt, int index) {
  const unsigned char* text = sqlite3_column_text(stmt, index);
  const int size = sqlite3_column_bytes(stmt, index);
  if (text == nullptr || size <= 0) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(text),
                     static_cast<std::size_t>(size));
}

// Opens (or returns the cached) database for `directory`.
std::shared_ptr<Db> open_db(const fs::path& directory, std::string* error) {
  const fs::path file = session_store_file(directory);
  const std::string key = utf8(file);
  std::lock_guard<std::mutex> guard(registry_mutex());
  auto& instances = registry();
  const auto found = instances.find(key);
  if (found != instances.end()) {
    return found->second;
  }

  std::error_code code;
  fs::create_directories(directory, code);

  auto db = std::make_shared<Db>();
  const int rc = sqlite3_open_v2(
      key.c_str(), &db->handle,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
      nullptr);
  if (rc != SQLITE_OK) {
    set_error(error, "failed to open session database: " + key);
    return nullptr;
  }
  sqlite3_busy_timeout(db->handle, 5000);
  if (!exec_sql(db->handle, "PRAGMA journal_mode = WAL;", error) ||
      !exec_sql(db->handle, "PRAGMA synchronous = NORMAL;", error) ||
      !exec_sql(db->handle, kSchemaSql, error) ||
      !exec_sql(db->handle, kSchemaVersionSql, error)) {
    return nullptr;
  }
  instances[key] = db;
  return db;
}

// Serialises writers with BEGIN IMMEDIATE; commits on success.
class Transaction {
 public:
  explicit Transaction(sqlite3* db) : db_(db) {
    char* message = nullptr;
    begun_ = sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &message) ==
             SQLITE_OK;
    sqlite3_free(message);
  }
  bool begun() const { return begun_; }
  bool commit(std::string* error) {
    if (!begun_ || done_) {
      return false;
    }
    done_ = true;
    return exec_sql(db_, "COMMIT;", error);
  }
  ~Transaction() {
    if (begun_ && !done_) {
      sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
  }

 private:
  sqlite3* db_;
  bool begun_ = false;
  bool done_ = false;
};

std::string file_key(const fs::path& path) {
  return utf8(path.filename());
}

// Builds the WHERE clause shared by count and page queries. Parameters are
// appended to `params` in placeholder order.
struct Param {
  bool isInt = false;
  std::int64_t integer = 0;
  std::string text;
};

// The ids on the path from `leaf` up to its root, as a JSON array. Walks an
// in-memory parent map built from one narrow query. A recursive CTE over the
// entries table was tried first and took minutes on a 10k-entry session.
bool branch_chain_json(sqlite3* handle, const fs::path& path,
                       const std::string& leaf, std::string* json,
                       std::string* error) {
  Statement rows(handle,
                 "SELECT entry_id, parent_id FROM entries WHERE file = ?;");
  if (!rows.ok()) {
    set_error(error, rows.message());
    return false;
  }
  rows.bind_text(1, file_key(path));
  std::unordered_map<std::string, std::string> parents;
  while (true) {
    const int rc = sqlite3_step(rows.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      set_error(error, rows.message());
      return false;
    }
    parents.emplace(column_text(rows.get(), 0), column_text(rows.get(), 1));
  }
  nlohmann::json chain = nlohmann::json::array();
  std::unordered_set<std::string> seen;
  std::string current = leaf;
  while (!current.empty() && seen.insert(current).second) {
    const auto found = parents.find(current);
    if (found == parents.end()) {
      break;
    }
    chain.push_back(current);
    current = found->second;
  }
  *json = chain.dump();
  return true;
}

std::string build_filter(const fs::path& path, const PageQuery& query,
                         const std::string& branch_json,
                         std::vector<Param>& params) {
  std::string where = "e.file = ?";
  params.push_back({false, 0, file_key(path)});
  if (query.branchOnly) {
    where += " AND e.entry_id IN (SELECT value FROM json_each(?))";
    params.push_back({false, 0, branch_json});
  }
  if (!query.types.empty()) {
    where += " AND e.type IN (";
    for (std::size_t i = 0; i < query.types.size(); ++i) {
      where += (i == 0 ? "?" : ",?");
      params.push_back({false, 0, query.types[i]});
    }
    where += ")";
  }
  return where;
}

bool bind_params(Statement& statement, const std::vector<Param>& params) {
  int index = 1;
  for (const auto& param : params) {
    if (param.isInt) {
      statement.bind_int(index, param.integer);
    } else {
      statement.bind_text(index, param.text);
    }
    ++index;
  }
  return true;
}

}  // namespace

fs::path session_store_file(const fs::path& directory) {
  return directory / "sessions.db";
}

bool store_replace(const fs::path& path, const nlohmann::json& header,
                   const std::string& activeLeaf,
                   const std::vector<StoredEntry>& entries, std::string* error) {
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Transaction transaction(db->handle);
  if (!transaction.begun()) {
    set_error(error, "failed to begin session transaction");
    return false;
  }
  const std::string file = file_key(path);
  const std::string headerText = header.dump();
  const std::string id = header.value("id", std::string());

  {
    Statement upsert(
        db->handle,
        "INSERT INTO sessions (file, id, header_json, active_leaf, updated_at) "
        "VALUES (?, ?, ?, ?, strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
        "ON CONFLICT(file) DO UPDATE SET id = excluded.id, "
        "header_json = excluded.header_json, "
        "active_leaf = excluded.active_leaf, updated_at = excluded.updated_at;");
    if (!upsert.ok()) {
      set_error(error, upsert.message());
      return false;
    }
    upsert.bind_text(1, file);
    upsert.bind_text(2, id);
    upsert.bind_text(3, headerText);
    upsert.bind_text(4, activeLeaf);
    if (!upsert.run()) {
      set_error(error, upsert.message());
      return false;
    }
  }
  {
    Statement remove(db->handle, "DELETE FROM entries WHERE file = ?;");
    if (!remove.ok()) {
      set_error(error, remove.message());
      return false;
    }
    remove.bind_text(1, file);
    if (!remove.run()) {
      set_error(error, remove.message());
      return false;
    }
  }
  Statement insert(db->handle,
                   "INSERT INTO entries (file, seq, entry_id, parent_id, type, "
                   "json) VALUES (?, ?, ?, ?, ?, ?);");
  if (!insert.ok()) {
    set_error(error, insert.message());
    return false;
  }
  std::int64_t seq = 0;
  for (const auto& entry : entries) {
    ++seq;
    sqlite3_reset(insert.get());
    sqlite3_clear_bindings(insert.get());
    insert.bind_text(1, file);
    insert.bind_int(2, seq);
    insert.bind_text(3, entry.id);
    insert.bind_text(4, entry.parentId);
    insert.bind_text(5, entry.type);
    insert.bind_text(6, entry.value.dump());
    if (!insert.run()) {
      set_error(error, insert.message());
      return false;
    }
  }
  return transaction.commit(error);
}

bool store_append(const fs::path& path, const StoredEntry& entry,
                  std::string* error) {
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Transaction transaction(db->handle);
  if (!transaction.begun()) {
    set_error(error, "failed to begin session transaction");
    return false;
  }
  const std::string file = file_key(path);
  {
    Statement exists(db->handle, "SELECT 1 FROM sessions WHERE file = ?;");
    if (!exists.ok()) {
      set_error(error, exists.message());
      return false;
    }
    exists.bind_text(1, file);
    if (sqlite3_step(exists.get()) != SQLITE_ROW) {
      set_error(error, "session is not stored: " + file);
      return false;
    }
  }
  Statement insert(
      db->handle,
      "INSERT INTO entries (file, seq, entry_id, parent_id, type, json) "
      "VALUES (?, (SELECT COALESCE(MAX(seq), 0) + 1 FROM entries WHERE file = ?),"
      " ?, ?, ?, ?);");
  if (!insert.ok()) {
    set_error(error, insert.message());
    return false;
  }
  insert.bind_text(1, file);
  insert.bind_text(2, file);
  insert.bind_text(3, entry.id);
  insert.bind_text(4, entry.parentId);
  insert.bind_text(5, entry.type);
  insert.bind_text(6, entry.value.dump());
  if (!insert.run()) {
    set_error(error, insert.message());
    return false;
  }
  Statement touch(db->handle,
                  "UPDATE sessions SET updated_at = strftime("
                  "'%Y-%m-%dT%H:%M:%fZ','now') WHERE file = ?;");
  if (!touch.ok()) {
    set_error(error, touch.message());
    return false;
  }
  touch.bind_text(1, file);
  if (!touch.run()) {
    set_error(error, touch.message());
    return false;
  }
  return transaction.commit(error);
}

bool store_version(const fs::path& path, bool* found, StoredVersion* version,
                   std::string* error) {
  if (found != nullptr) {
    *found = false;
  }
  if (version == nullptr) {
    return false;
  }
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  // COUNT and MAX over the (file, seq) primary key read no JSON.
  Statement stamp(
      db->handle,
      "SELECT CAST(strftime('%s', s.updated_at) AS INTEGER), "
      "(SELECT COUNT(*) FROM entries e WHERE e.file = s.file), "
      "(SELECT COALESCE(MAX(e.seq), 0) FROM entries e WHERE e.file = s.file), "
      "s.header_json FROM sessions s WHERE s.file = ?;");
  if (!stamp.ok()) {
    set_error(error, stamp.message());
    return false;
  }
  stamp.bind_text(1, file_key(path));
  if (sqlite3_step(stamp.get()) != SQLITE_ROW) {
    return true;
  }
  if (found != nullptr) {
    *found = true;
  }
  version->modified = sqlite3_column_int64(stamp.get(), 0);
  version->count = sqlite3_column_int64(stamp.get(), 1);
  version->lastSeq = sqlite3_column_int64(stamp.get(), 2);
  version->headerHash =
      std::hash<std::string>{}(column_text(stamp.get(), 3));
  return true;
}

bool store_stamp(const fs::path& path, std::uintmax_t* size,
                 std::int64_t* modified, std::string* error) {
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Statement stamp(
      db->handle,
      "SELECT CAST(strftime('%s', s.updated_at) AS INTEGER), "
      "(SELECT COALESCE(SUM(length(e.json)), 0) FROM entries e "
      "WHERE e.file = s.file) FROM sessions s WHERE s.file = ?;");
  if (!stamp.ok()) {
    set_error(error, stamp.message());
    return false;
  }
  stamp.bind_text(1, file_key(path));
  if (sqlite3_step(stamp.get()) != SQLITE_ROW) {
    set_error(error, "session is not stored: " + file_key(path));
    return false;
  }
  if (modified != nullptr) {
    *modified = sqlite3_column_int64(stamp.get(), 0);
  }
  if (size != nullptr) {
    *size = static_cast<std::uintmax_t>(sqlite3_column_int64(stamp.get(), 1));
  }
  return true;
}

bool store_load(const fs::path& path, bool* found, nlohmann::json* header,
                std::string* activeLeaf, std::vector<StoredRow>* rows,
                std::string* error) {
  if (found != nullptr) {
    *found = false;
  }
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  const std::string file = file_key(path);
  {
    Statement session(db->handle,
                      "SELECT header_json, active_leaf FROM sessions WHERE "
                      "file = ?;");
    if (!session.ok()) {
      set_error(error, session.message());
      return false;
    }
    session.bind_text(1, file);
    if (sqlite3_step(session.get()) != SQLITE_ROW) {
      return true;
    }
    if (found != nullptr) {
      *found = true;
    }
    if (header != nullptr) {
      try {
        *header = nlohmann::json::parse(column_text(session.get(), 0));
      } catch (const std::exception& exception) {
        set_error(error, std::string("corrupt session header: ") +
                             exception.what());
        return false;
      }
    }
    if (activeLeaf != nullptr) {
      *activeLeaf = column_text(session.get(), 1);
    }
  }
  if (rows == nullptr) {
    return true;
  }
  rows->clear();
  Statement select(db->handle,
                   "SELECT seq, entry_id, parent_id, type, json FROM entries "
                   "WHERE file = ? ORDER BY seq ASC;");
  if (!select.ok()) {
    set_error(error, select.message());
    return false;
  }
  select.bind_text(1, file);
  while (true) {
    const int rc = sqlite3_step(select.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      set_error(error, select.message());
      return false;
    }
    StoredRow row;
    row.seq = sqlite3_column_int64(select.get(), 0);
    row.entry.id = column_text(select.get(), 1);
    row.entry.parentId = column_text(select.get(), 2);
    row.entry.type = column_text(select.get(), 3);
    try {
      row.entry.value = nlohmann::json::parse(column_text(select.get(), 4));
    } catch (const std::exception& exception) {
      set_error(error, std::string("corrupt session entry: ") +
                           exception.what());
      return false;
    }
    rows->push_back(std::move(row));
  }
  return true;
}

bool store_graph(const fs::path& path, bool* found, std::string* activeLeaf,
                 std::vector<GraphRow>* rows, std::string* error) {
  if (found != nullptr) {
    *found = false;
  }
  if (rows != nullptr) {
    rows->clear();
  }
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  const std::string file = file_key(path);
  {
    Statement session(db->handle,
                      "SELECT header_json FROM sessions WHERE file = ?;");
    if (!session.ok()) {
      set_error(error, session.message());
      return false;
    }
    session.bind_text(1, file);
    if (sqlite3_step(session.get()) != SQLITE_ROW) {
      return true;
    }
    if (found != nullptr) {
      *found = true;
    }
    if (activeLeaf != nullptr) {
      // The active leaf that Session::load uses comes from the header.
      nlohmann::json header;
      try {
        header = nlohmann::json::parse(column_text(session.get(), 0));
      } catch (const std::exception& exception) {
        set_error(error, std::string("corrupt session header: ") +
                             exception.what());
        return false;
      }
      const auto leaf = header.find("activeLeaf");
      *activeLeaf = (leaf != header.end() && leaf->is_string())
                        ? leaf->get<std::string>()
                        : std::string();
    }
  }
  if (rows == nullptr) {
    return true;
  }
  Statement select(db->handle,
                   "SELECT entry_id, parent_id, type FROM entries "
                   "WHERE file = ? ORDER BY seq ASC;");
  if (!select.ok()) {
    set_error(error, select.message());
    return false;
  }
  select.bind_text(1, file);
  while (true) {
    const int rc = sqlite3_step(select.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      set_error(error, select.message());
      return false;
    }
    GraphRow row;
    row.entryId = column_text(select.get(), 0);
    row.parentId = column_text(select.get(), 1);
    row.type = column_text(select.get(), 2);
    rows->push_back(std::move(row));
  }
  return true;
}

bool store_bodies(const fs::path& path, const std::vector<std::string>& ids,
                  const std::vector<std::string>& types,
                  std::unordered_map<std::string, nlohmann::json>* bodies,
                  std::string* error) {
  if (bodies == nullptr) {
    return false;
  }
  bodies->clear();
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Statement select(
      db->handle,
      "SELECT entry_id, json FROM entries WHERE file = ? AND "
      "(entry_id IN (SELECT value FROM json_each(?)) OR "
      "type IN (SELECT value FROM json_each(?))) ORDER BY seq ASC;");
  if (!select.ok()) {
    set_error(error, select.message());
    return false;
  }
  select.bind_text(1, file_key(path));
  select.bind_text(2, nlohmann::json(ids).dump());
  select.bind_text(3, nlohmann::json(types).dump());
  while (true) {
    const int rc = sqlite3_step(select.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      set_error(error, select.message());
      return false;
    }
    std::string id = column_text(select.get(), 0);
    if (bodies->find(id) != bodies->end()) {
      continue;
    }
    try {
      bodies->emplace(std::move(id),
                      nlohmann::json::parse(column_text(select.get(), 1)));
    } catch (const std::exception& exception) {
      set_error(error, std::string("corrupt session entry: ") +
                           exception.what());
      return false;
    }
  }
  return true;
}

bool store_usage_values(const fs::path& path,
                        std::vector<StoredUsageValue>* values,
                        std::string* error) {
  if (values == nullptr) {
    return false;
  }
  values->clear();
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Statement select(
      db->handle,
      "SELECT type, CASE WHEN type = 'usage' THEN json "
      "ELSE json_extract(json, '$.usage') END FROM entries "
      "WHERE file = ? AND (type = 'usage' OR "
      "(type = 'message' AND json_type(json, '$.usage') IS NOT NULL)) "
      "ORDER BY seq ASC;");
  if (!select.ok()) {
    set_error(error, select.message());
    return false;
  }
  select.bind_text(1, file_key(path));
  while (true) {
    const int rc = sqlite3_step(select.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      set_error(error, select.message());
      return false;
    }
    const std::string type = column_text(select.get(), 0);
    const std::string text = column_text(select.get(), 1);
    if (text.empty()) {
      continue;
    }
    // A JSON null or a non-JSON scalar parses to nothing and adds no usage.
    nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
      continue;
    }
    StoredUsageValue usage;
    usage.fromUsageEntry = (type == "usage");
    usage.value = usage.fromUsageEntry
                      ? std::move(parsed)
                      : nlohmann::json{{"usage", std::move(parsed)}};
    values->push_back(std::move(usage));
  }
  return true;
}

bool store_exists(const fs::path& path, bool* found, std::string* error) {
  if (found != nullptr) {
    *found = false;
  }
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Statement exists(db->handle, "SELECT 1 FROM sessions WHERE file = ?;");
  if (!exists.ok()) {
    set_error(error, exists.message());
    return false;
  }
  exists.bind_text(1, file_key(path));
  if (found != nullptr) {
    *found = sqlite3_step(exists.get()) == SQLITE_ROW;
  }
  return true;
}

bool store_list(const fs::path& directory, std::vector<fs::path>* paths,
                std::string* error) {
  if (paths == nullptr) {
    return true;
  }
  paths->clear();
  auto db = open_db(directory, error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);
  Statement select(db->handle,
                   "SELECT file FROM sessions ORDER BY file ASC;");
  if (!select.ok()) {
    set_error(error, select.message());
    return false;
  }
  while (sqlite3_step(select.get()) == SQLITE_ROW) {
    paths->push_back(directory / path_from_utf8(column_text(select.get(), 0)));
  }
  return true;
}

bool store_page(const fs::path& path, const PageQuery& query, PageResult* result,
                std::string* error) {
  if (result == nullptr) {
    return false;
  }
  result->rows.clear();
  result->matched = 0;
  result->hasMore = false;
  auto db = open_db(path.parent_path(), error);
  if (db == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> guard(db->mutex);

  std::string branch_json = "[]";
  if (query.branchOnly &&
      !branch_chain_json(db->handle, path, query.branchLeaf, &branch_json,
                         error)) {
    return false;
  }
  std::vector<Param> filter_params;
  const std::string where =
      build_filter(path, query, branch_json, filter_params);

  {
    Statement count(db->handle,
                    "SELECT COUNT(*) FROM entries e WHERE " + where + ";");
    if (!count.ok()) {
      set_error(error, count.message());
      return false;
    }
    bind_params(count, filter_params);
    if (sqlite3_step(count.get()) == SQLITE_ROW) {
      result->matched = sqlite3_column_int64(count.get(), 0);
    }
  }

  std::vector<Param> page_params = filter_params;
  std::string page_where = where;
  if (query.beforeSeq > 0) {
    page_where += " AND e.seq < ?";
    page_params.push_back({true, query.beforeSeq, {}});
  }
  std::string sql =
      "SELECT e.seq, e.entry_id, e.parent_id, e.type, e.json FROM entries e "
      "WHERE " +
      page_where + " ORDER BY e.seq DESC";
  if (query.limit > 0) {
    sql += " LIMIT ?";
    page_params.push_back({true, query.limit, {}});
  }
  sql += ";";

  Statement select(db->handle, sql);
  if (!select.ok()) {
    set_error(error, select.message());
    return false;
  }
  bind_params(select, page_params);
  std::vector<StoredRow> rows;
  while (true) {
    const int rc = sqlite3_step(select.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      set_error(error, select.message());
      return false;
    }
    StoredRow row;
    row.seq = sqlite3_column_int64(select.get(), 0);
    row.entry.id = column_text(select.get(), 1);
    row.entry.parentId = column_text(select.get(), 2);
    row.entry.type = column_text(select.get(), 3);
    try {
      row.entry.value = nlohmann::json::parse(column_text(select.get(), 4));
    } catch (const std::exception& exception) {
      set_error(error, std::string("corrupt session entry: ") +
                           exception.what());
      return false;
    }
    rows.push_back(std::move(row));
  }
  std::reverse(rows.begin(), rows.end());
  result->rows = std::move(rows);

  if (!result->rows.empty() && query.limit > 0) {
    const std::int64_t oldest = result->rows.front().seq;
    std::vector<Param> older_params = filter_params;
    older_params.push_back({true, oldest, {}});
    Statement older(db->handle, "SELECT 1 FROM entries e WHERE " + where +
                                    " AND e.seq < ? LIMIT 1;");
    if (!older.ok()) {
      set_error(error, older.message());
      return false;
    }
    bind_params(older, older_params);
    result->hasMore = sqlite3_step(older.get()) == SQLITE_ROW;
  }
  return true;
}

std::string store_jsonl_text(const fs::path& path) {
  bool found = false;
  nlohmann::json header;
  std::vector<StoredRow> rows;
  std::string error;
  if (!store_load(path, &found, &header, nullptr, &rows, &error) || !found) {
    return {};
  }
  std::string text = header.dump() + "\n";
  for (const auto& row : rows) {
    text += row.entry.value.dump();
    text += '\n';
  }
  return text;
}

}  // namespace kantoku::session
