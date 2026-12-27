#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::recall {

using Path = std::filesystem::path;

// A unit of searchable material derived from a log file or a session entry.
struct TextDocument {
  std::string source_id;  // stable id, e.g. "log:<path>:<chunk>"
  std::string kind;       // "log" or "session"
  std::string path;       // UTF-8 path of the originating file
  std::string task_id;    // optional Task association
  std::string job_id;     // optional Job association
  std::size_t start_line = 1;  // 1-based line number of the first line
  std::string text;
};

struct ScoredDocument {
  std::string source_id;
  double score = 0.0;
};

// Pluggable search backend. The keyword/BM25 implementation is the default,
// but a local-embedding backend can be dropped in without touching callers.
class ISearchBackend {
 public:
  virtual ~ISearchBackend() = default;

  virtual std::string_view name() const = 0;
  virtual void clear() = 0;
  virtual void upsert(TextDocument document) = 0;
  virtual void remove(std::string_view source_id) = 0;
  // Called once after a batch of upsert/remove operations.
  virtual void finalize() {}
  virtual std::vector<ScoredDocument> search(std::string_view query_text,
                                             const std::string& task_id,
                                             const std::string& job_id,
                                             std::size_t max_results) = 0;
  virtual std::optional<TextDocument> document(
      std::string_view source_id) const = 0;
};

// Lightweight incremental keyword index using BM25 ranking.
class KeywordSearchBackend : public ISearchBackend {
 public:
  std::string_view name() const override { return "keyword-bm25"; }

  void clear() override;
  void upsert(TextDocument document) override;
  void remove(std::string_view source_id) override;
  void finalize() override;
  std::vector<ScoredDocument> search(std::string_view query_text,
                                     const std::string& task_id,
                                     const std::string& job_id,
                                     std::size_t max_results) override;
  std::optional<TextDocument> document(
      std::string_view source_id) const override;

  std::size_t size() const { return active_count_; }

  // Cache support. to_json() writes the active documents (call finalize()
  // first); postings and totals are rebuilt by load_json(), so the cache does
  // not store them. load_json() returns false and leaves the index empty on a
  // malformed value.
  nlohmann::json to_json() const;
  bool load_json(const nlohmann::json& value);

 private:
  struct Posting {
    std::size_t doc = 0;
    std::uint32_t tf = 0;
  };

  struct Doc {
    TextDocument source;
    std::unordered_map<std::string, std::uint32_t> terms;
    std::size_t length = 0;
    bool active = true;
  };

  std::vector<Doc> docs_;
  std::unordered_map<std::string, std::size_t> index_by_id_;
  std::unordered_map<std::string, std::vector<Posting>> postings_;
  std::size_t active_count_ = 0;
  std::size_t total_length_ = 0;
  bool dirty_ = false;
};

struct RecallQuery {
  std::string text;      // free-form keywords
  std::string task_id;   // optional Task filter
  std::string job_id;    // optional Job filter
  std::size_t limit = 5;
  std::size_t context_lines = 2;   // lines before/after the best match
  std::size_t max_bytes = 4096;    // total byte cap over all fragments
};

struct RecallFragment {
  std::string source_id;
  std::string kind;
  std::string path;
  std::string task_id;
  std::string job_id;
  std::size_t start_line = 1;
  std::size_t end_line = 1;
  std::string text;  // surrounding-lines snippet, byte-capped
  double score = 0.0;
  bool truncated = false;
};

struct RecallResult {
  std::vector<RecallFragment> fragments;
  std::size_t total_bytes = 0;
  std::size_t documents_considered = 0;
};

struct RefreshStats {
  std::size_t files_scanned = 0;
  std::size_t files_reindexed = 0;
  std::size_t documents_indexed = 0;
};

// Owns the index over <data-dir>/logs/ and the session history.
class RecallService {
 public:
  explicit RecallService(Path data_dir,
                         std::shared_ptr<ISearchBackend> backend = nullptr);
  ~RecallService();

  void set_backend(std::shared_ptr<ISearchBackend> backend);
  ISearchBackend& backend();
  const ISearchBackend& backend() const;

  // Incrementally indexes session history. Files whose size and modification
  // time are unchanged are skipped. Synchronous; search() does not call it.
  RefreshStats refresh();

  // Never blocks on indexing. The first call starts a background build; until
  // it finishes (or while it holds the index) the result is empty.
  RecallResult search(const RecallQuery& query);
  std::size_t document_count() const;
  const Path& data_dir() const { return data_dir_; }

 private:
  struct FileState {
    std::uintmax_t size = 0;
    std::int64_t modified = 0;
    std::vector<std::string> doc_ids;
  };

  // Worker body: loads the cache, then refreshes. Runs on worker_.
  void build_index();
  // refresh() without taking mutex_; the caller must hold it.
  RefreshStats refresh_locked();

  void index_file(const Path& path, std::string_view kind,
                  std::vector<TextDocument>* out);
  void index_session_text(const std::string& path_utf8, std::string_view text,
                          std::vector<TextDocument>* out);

  // The index is cached in <data-dir>/recall/index.json. It is loaded on the
  // first search, then refresh() only re-reads files whose size or mtime moved.
  Path cache_path() const;
  void load_cache();
  void save_cache() const;

  Path data_dir_;
  std::shared_ptr<ISearchBackend> backend_;
  std::map<std::string, FileState> files_;
  bool refreshed_ = false;
  bool cache_loaded_ = false;
  bool build_started_ = false;

  // Guards the backend, files_ and the flags above. The worker holds it for
  // the whole build; search() only try-locks, so a query never waits for it.
  mutable std::mutex mutex_;
  std::thread worker_;
  std::atomic<bool> stop_{false};
};

// Tokenization helper shared by the index and snippet extraction.
std::vector<std::string> tokenize(std::string_view text);

// Truncates UTF-8 text to at most `max_bytes` without splitting a codepoint.
std::string truncate_utf8(std::string_view text, std::size_t max_bytes,
                          bool* truncated = nullptr);

}  // namespace kantoku::recall
