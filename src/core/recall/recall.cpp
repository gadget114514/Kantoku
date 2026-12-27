#include "core/recall/recall.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "core/session/session.h"
#include "core/session/session_store.h"
#include "platform/platform.h"

namespace kantoku::recall {
namespace {

constexpr std::size_t kLogChunkLines = 40;
constexpr std::size_t kLogChunkBytes = 4096;

bool is_ascii_alnum(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
         (c >= 'A' && c <= 'Z');
}

char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::size_t utf8_length(unsigned char lead) {
  if ((lead & 0x80) == 0) {
    return 1;
  }
  if ((lead & 0xE0) == 0xC0) {
    return 2;
  }
  if ((lead & 0xF0) == 0xE0) {
    return 3;
  }
  if ((lead & 0xF8) == 0xF0) {
    return 4;
  }
  return 1;
}

std::string ascii_lower_copy(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(ascii_lower(c));
  }
  return out;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  const std::string hay = ascii_lower_copy(haystack);
  const std::string pin = ascii_lower_copy(needle);
  return hay.find(pin) != std::string::npos;
}

std::vector<std::string> split_lines(std::string_view text) {
  std::vector<std::string> lines;
  std::string current;
  for (const char c : text) {
    if (c == '\n') {
      if (!current.empty() && current.back() == '\r') {
        current.pop_back();
      }
      lines.push_back(std::move(current));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) {
    if (current.back() == '\r') {
      current.pop_back();
    }
    lines.push_back(std::move(current));
  }
  return lines;
}

std::string read_file(const Path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

void collect_ids(const nlohmann::json& value, const std::string& key,
                 std::string* out) {
  if (out == nullptr) {
    return;
  }
  if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (it.key() == key && it.value().is_string()) {
        if (out->empty()) {
          *out = it.value().get<std::string>();
        }
      } else {
        collect_ids(it.value(), key, out);
      }
    }
  } else if (value.is_array()) {
    for (const auto& item : value) {
      collect_ids(item, key, out);
    }
  }
}

std::string extract_id(const nlohmann::json& value, const std::string& key) {
  std::string out;
  collect_ids(value, key, &out);
  return out;
}

}  // namespace

std::vector<std::string> tokenize(std::string_view text) {
  std::vector<std::string> tokens;
  std::string current;
  auto flush = [&]() {
    if (!current.empty()) {
      tokens.push_back(current);
      current.clear();
    }
  };
  for (std::size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      if (is_ascii_alnum(c) || c == '_') {
        current.push_back(ascii_lower(static_cast<char>(c)));
      } else {
        flush();
      }
      ++i;
    } else {
      flush();
      std::size_t length = utf8_length(c);
      if (i + length > text.size()) {
        length = 1;
      }
      tokens.emplace_back(text.substr(i, length));
      i += length;
    }
  }
  flush();
  return tokens;
}

std::string truncate_utf8(std::string_view text, std::size_t max_bytes,
                          bool* truncated) {
  if (truncated != nullptr) {
    *truncated = false;
  }
  if (text.size() <= max_bytes) {
    return std::string(text);
  }
  if (truncated != nullptr) {
    *truncated = true;
  }
  std::size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  return std::string(text.substr(0, cut));
}

void KeywordSearchBackend::clear() {
  docs_.clear();
  index_by_id_.clear();
  postings_.clear();
  active_count_ = 0;
  total_length_ = 0;
  dirty_ = false;
}

void KeywordSearchBackend::upsert(TextDocument document) {
  remove(document.source_id);

  Doc doc;
  doc.source = std::move(document);
  const std::vector<std::string> tokens = tokenize(doc.source.text);
  doc.length = tokens.size();
  for (const auto& token : tokens) {
    ++doc.terms[token];
  }

  const std::size_t index = docs_.size();
  docs_.push_back(std::move(doc));
  index_by_id_[docs_.back().source.source_id] = index;
  ++active_count_;
  total_length_ += docs_.back().length;
  dirty_ = true;

  for (const auto& [term, tf] : docs_.back().terms) {
    postings_[term].push_back(Posting{index, tf});
  }
}

void KeywordSearchBackend::remove(std::string_view source_id) {
  const auto it = index_by_id_.find(std::string(source_id));
  if (it == index_by_id_.end()) {
    return;
  }
  Doc& doc = docs_[it->second];
  if (doc.active) {
    doc.active = false;
    --active_count_;
    total_length_ -= doc.length;
    dirty_ = true;
  }
  index_by_id_.erase(it);
}

void KeywordSearchBackend::finalize() {
  if (!dirty_) {
    return;
  }
  std::vector<Doc> compacted;
  compacted.reserve(active_count_);
  std::unordered_map<std::string, std::size_t> new_index;
  for (auto& doc : docs_) {
    if (!doc.active) {
      continue;
    }
    const std::size_t index = compacted.size();
    new_index[doc.source.source_id] = index;
    compacted.push_back(std::move(doc));
  }
  docs_ = std::move(compacted);
  index_by_id_ = std::move(new_index);
  postings_.clear();
  total_length_ = 0;
  for (std::size_t index = 0; index < docs_.size(); ++index) {
    total_length_ += docs_[index].length;
    for (const auto& [term, tf] : docs_[index].terms) {
      postings_[term].push_back(Posting{index, tf});
    }
  }
  dirty_ = false;
}

nlohmann::json KeywordSearchBackend::to_json() const {
  nlohmann::json documents = nlohmann::json::array();
  for (const auto& doc : docs_) {
    if (!doc.active) {
      continue;
    }
    nlohmann::json terms = nlohmann::json::object();
    for (const auto& [term, tf] : doc.terms) {
      terms[term] = tf;
    }
    documents.push_back({{"id", doc.source.source_id},
                         {"kind", doc.source.kind},
                         {"path", doc.source.path},
                         {"task", doc.source.task_id},
                         {"job", doc.source.job_id},
                         {"line", doc.source.start_line},
                         {"text", doc.source.text},
                         {"length", doc.length},
                         {"terms", std::move(terms)}});
  }
  return documents;
}

bool KeywordSearchBackend::load_json(const nlohmann::json& value) {
  if (!value.is_array()) {
    return false;
  }
  clear();
  docs_.reserve(value.size());
  for (const auto& item : value) {
    Doc doc;
    doc.source.source_id = item.at("id").get<std::string>();
    doc.source.kind = item.at("kind").get<std::string>();
    doc.source.path = item.at("path").get<std::string>();
    doc.source.task_id = item.at("task").get<std::string>();
    doc.source.job_id = item.at("job").get<std::string>();
    doc.source.start_line = item.at("line").get<std::size_t>();
    doc.source.text = item.at("text").get<std::string>();
    doc.length = item.at("length").get<std::size_t>();
    for (const auto& entry : item.at("terms").items()) {
      doc.terms[entry.key()] = entry.value().get<std::uint32_t>();
    }
    docs_.push_back(std::move(doc));
  }
  for (std::size_t index = 0; index < docs_.size(); ++index) {
    index_by_id_[docs_[index].source.source_id] = index;
    total_length_ += docs_[index].length;
    for (const auto& [term, tf] : docs_[index].terms) {
      postings_[term].push_back(Posting{index, tf});
    }
  }
  active_count_ = docs_.size();
  dirty_ = false;
  return true;
}

std::vector<ScoredDocument> KeywordSearchBackend::search(
    std::string_view query_text, const std::string& task_id,
    const std::string& job_id, std::size_t max_results) {
  std::vector<ScoredDocument> results;
  if (active_count_ == 0 || max_results == 0) {
    return results;
  }

  // The Task/Job ids are retrieval filters, not ranking terms, unless the
  // caller supplied no free-form text at all.
  std::vector<std::string> terms = tokenize(query_text);
  if (terms.empty()) {
    std::string ids;
    if (!task_id.empty()) {
      ids += task_id;
    }
    if (!job_id.empty()) {
      if (!ids.empty()) {
        ids += " ";
      }
      ids += job_id;
    }
    terms = tokenize(ids);
  }
  std::sort(terms.begin(), terms.end());
  terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
  if (terms.empty()) {
    return results;
  }

  const double total = static_cast<double>(active_count_);
  const double average_length =
      total > 0.0 ? static_cast<double>(total_length_) / total : 0.0;
  constexpr double k1 = 1.2;
  constexpr double b = 0.75;

  // Task/Job associations are attached to a file (a session entry or a log
  // line) and not necessarily repeated on every chunk, so a filter selects the
  // whole file that mentions the id rather than only the exact matching line.
  std::unordered_set<std::string> task_paths;
  std::unordered_set<std::string> job_paths;
  if (!task_id.empty() || !job_id.empty()) {
    for (const auto& doc : docs_) {
      if (!doc.active) {
        continue;
      }
      if (!task_id.empty() && (contains_ci(doc.source.text, task_id) ||
                               contains_ci(doc.source.task_id, task_id))) {
        task_paths.insert(doc.source.path);
      }
      if (!job_id.empty() && (contains_ci(doc.source.text, job_id) ||
                              contains_ci(doc.source.job_id, job_id))) {
        job_paths.insert(doc.source.path);
      }
    }
    if ((!task_id.empty() && task_paths.empty()) ||
        (!job_id.empty() && job_paths.empty())) {
      return results;
    }
  }

  auto eligible = [&](const Doc& doc) {
    if (!task_id.empty() && task_paths.find(doc.source.path) == task_paths.end()) {
      return false;
    }
    if (!job_id.empty() && job_paths.find(doc.source.path) == job_paths.end()) {
      return false;
    }
    return true;
  };

  std::unordered_map<std::size_t, double> scores;
  for (const auto& term : terms) {
    const auto posting_it = postings_.find(term);
    if (posting_it == postings_.end() || posting_it->second.empty()) {
      continue;
    }
    const double df = static_cast<double>(posting_it->second.size());
    const double idf = std::log(1.0 + (total - df + 0.5) / (df + 0.5));
    for (const auto& posting : posting_it->second) {
      if (posting.doc >= docs_.size() || !docs_[posting.doc].active) {
        continue;
      }
      if (!eligible(docs_[posting.doc])) {
        continue;
      }
      const double dl = static_cast<double>(docs_[posting.doc].length);
      const double tf = static_cast<double>(posting.tf);
      const double norm =
          average_length > 0.0 ? dl / average_length : 0.0;
      const double score =
          idf * (tf * (k1 + 1.0)) /
          (tf + k1 * (1.0 - b + b * norm));
      scores[posting.doc] += score;
    }
  }

  std::vector<ScoredDocument> ranked;
  ranked.reserve(scores.size());
  for (const auto& [index, score] : scores) {
    const Doc& doc = docs_[index];
    ranked.push_back(ScoredDocument{doc.source.source_id, score});
  }

  std::sort(ranked.begin(), ranked.end(),
            [](const ScoredDocument& a, const ScoredDocument& b) {
              if (a.score != b.score) {
                return a.score > b.score;
              }
              return a.source_id < b.source_id;
            });
  if (ranked.size() > max_results) {
    ranked.resize(max_results);
  }
  return ranked;
}

std::optional<TextDocument> KeywordSearchBackend::document(
    std::string_view source_id) const {
  const auto it = index_by_id_.find(std::string(source_id));
  if (it == index_by_id_.end()) {
    return std::nullopt;
  }
  return docs_[it->second].source;
}

RecallService::RecallService(Path data_dir,
                             std::shared_ptr<ISearchBackend> backend)
    : data_dir_(std::move(data_dir)),
      backend_(backend != nullptr ? std::move(backend)
                                  : std::make_shared<KeywordSearchBackend>()) {}

void RecallService::set_backend(std::shared_ptr<ISearchBackend> backend) {
  backend_ = backend != nullptr ? std::move(backend)
                                : std::make_shared<KeywordSearchBackend>();
  files_.clear();
}

ISearchBackend& RecallService::backend() { return *backend_; }

const ISearchBackend& RecallService::backend() const { return *backend_; }

std::size_t RecallService::document_count() const {
  const auto* keyword =
      dynamic_cast<const KeywordSearchBackend*>(backend_.get());
  if (keyword != nullptr) {
    return keyword->size();
  }
  return files_.size();
}

void RecallService::index_log_text(const std::string& path_utf8,
                                   std::string_view text,
                                   std::vector<TextDocument>* out) {
  const std::vector<std::string> lines = split_lines(text);
  std::size_t index = 0;
  std::size_t chunk_number = 0;
  while (index < lines.size()) {
    std::size_t end = index;
    std::size_t bytes = 0;
    while (end < lines.size() && (end - index) < kLogChunkLines) {
      bytes += lines[end].size() + 1;
      ++end;
      if (bytes >= kLogChunkBytes) {
        break;
      }
    }
    if (end == index) {
      ++end;
    }

    std::string body;
    for (std::size_t i = index; i < end; ++i) {
      if (i != index) {
        body.push_back('\n');
      }
      body += lines[i];
    }

    TextDocument doc;
    doc.source_id = "log:" + path_utf8 + ":" + std::to_string(chunk_number);
    doc.kind = "log";
    doc.path = path_utf8;
    doc.start_line = index + 1;
    doc.text = std::move(body);
    out->push_back(std::move(doc));

    ++chunk_number;
    index = end;
  }
}

void RecallService::index_session_text(const std::string& path_utf8,
                                       std::string_view text,
                                       std::vector<TextDocument>* out) {
  const std::vector<std::string> lines = split_lines(text);
  const std::size_t first = out->size();
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].empty()) {
      continue;
    }
    TextDocument doc;
    doc.source_id = "session:" + path_utf8 + ":" + std::to_string(i + 1);
    doc.kind = "session";
    doc.path = path_utf8;
    doc.start_line = i + 1;
    doc.text = lines[i];

    nlohmann::json parsed = nlohmann::json::parse(lines[i], nullptr, false);
    if (!parsed.is_discarded()) {
      doc.task_id = extract_id(parsed, "taskId");
      if (doc.task_id.empty()) {
        doc.task_id = extract_id(parsed, "task_id");
      }
      doc.job_id = extract_id(parsed, "jobId");
      if (doc.job_id.empty()) {
        doc.job_id = extract_id(parsed, "job_id");
      }
    }
    out->push_back(std::move(doc));
  }

  // A session's task/job link is recorded on a dedicated entry, so propagate
  // the association to the other entries of the same session file.
  std::string file_task;
  std::string file_job;
  for (std::size_t i = first; i < out->size(); ++i) {
    if (file_task.empty()) {
      file_task = (*out)[i].task_id;
    }
    if (file_job.empty()) {
      file_job = (*out)[i].job_id;
    }
  }
  if (!file_task.empty() || !file_job.empty()) {
    for (std::size_t i = first; i < out->size(); ++i) {
      if ((*out)[i].task_id.empty()) {
        (*out)[i].task_id = file_task;
      }
      if ((*out)[i].job_id.empty()) {
        (*out)[i].job_id = file_job;
      }
    }
  }
}

void RecallService::index_file(const Path& path, std::string_view kind,
                               std::vector<TextDocument>* out) {
  const std::string path_utf8 = platform::path_to_utf8(path);
  if (kind == "log") {
    index_log_text(path_utf8, read_file(path), out);
  } else {
    index_session_text(path_utf8, session::store_jsonl_text(path), out);
  }
}

RefreshStats RecallService::refresh() {
  RefreshStats stats;

  struct Candidate {
    Path path;
    std::string key;
    std::string kind;
  };
  std::vector<Candidate> candidates;

  auto gather = [&](const Path& directory, const char* extension,
                    const char* kind) {
    std::error_code code;
    std::filesystem::directory_iterator it(directory, code);
    if (code) {
      return;
    }
    for (const auto& entry : it) {
      const std::string key = platform::path_to_utf8(entry.path());
      if (!entry.is_regular_file(code)) {
        continue;
      }
      if (entry.path().extension() != extension) {
        continue;
      }
      candidates.push_back(Candidate{entry.path(), key, kind});
    }
  };

  gather(data_dir_ / "logs", ".log", "log");
  for (const auto& path :
       session::list_session_files(session::sessions_directory(data_dir_))) {
    candidates.push_back(
        Candidate{path, platform::path_to_utf8(path), "session"});
  }

  std::map<std::string, FileState> next;
  for (const auto& candidate : candidates) {
    ++stats.files_scanned;

    std::error_code code;
    std::uintmax_t size = 0;
    std::int64_t modified = 0;
    if (candidate.kind == "session") {
      // Sessions live in sessions.db, so the stamp comes from the store.
      std::string stamp_error;
      if (!session::store_stamp(candidate.path, &size, &modified,
                                &stamp_error)) {
        continue;
      }
    } else {
      size = std::filesystem::file_size(candidate.path, code);
      if (code) {
        continue;
      }
      const auto write_time =
          std::filesystem::last_write_time(candidate.path, code);
      modified =
          code ? 0
               : std::chrono::duration_cast<std::chrono::seconds>(
                     write_time.time_since_epoch())
                     .count();
    }

    const auto existing = files_.find(candidate.key);
    if (existing != files_.end() && existing->second.size == size &&
        existing->second.modified == modified) {
      next.emplace(candidate.key, existing->second);
      continue;
    }

    if (existing != files_.end()) {
      for (const auto& id : existing->second.doc_ids) {
        backend_->remove(id);
      }
    }

    std::vector<TextDocument> documents;
    index_file(candidate.path, candidate.kind, &documents);

    FileState state;
    state.size = size;
    state.modified = modified;
    state.doc_ids.reserve(documents.size());
    for (auto& document : documents) {
      state.doc_ids.push_back(document.source_id);
      backend_->upsert(std::move(document));
    }
    stats.files_reindexed += 1;
    stats.documents_indexed += state.doc_ids.size();
    next.emplace(candidate.key, std::move(state));
  }

  for (const auto& [key, state] : files_) {
    if (next.find(key) == next.end()) {
      for (const auto& id : state.doc_ids) {
        backend_->remove(id);
      }
    }
  }

  const bool changed =
      stats.files_reindexed > 0 || files_.size() != next.size();
  files_ = std::move(next);
  backend_->finalize();
  refreshed_ = true;
  if (changed) {
    save_cache();
  }
  return stats;
}

Path RecallService::cache_path() const {
  return data_dir_ / "recall" / "index.json";
}

namespace {
constexpr std::int64_t kRecallCacheVersion = 1;
}  // namespace

void RecallService::load_cache() {
  cache_loaded_ = true;
  auto* keyword = dynamic_cast<KeywordSearchBackend*>(backend_.get());
  if (keyword == nullptr) {
    return;
  }
  std::ifstream in(cache_path(), std::ios::binary);
  if (!in) {
    return;
  }
  try {
    const nlohmann::json root = nlohmann::json::parse(in);
    if (root.value("version", std::int64_t{0}) != kRecallCacheVersion) {
      return;
    }
    std::map<std::string, FileState> files;
    for (const auto& entry : root.at("files").items()) {
      FileState state;
      state.size = entry.value().at("size").get<std::uintmax_t>();
      state.modified = entry.value().at("modified").get<std::int64_t>();
      state.doc_ids =
          entry.value().at("docs").get<std::vector<std::string>>();
      files.emplace(entry.key(), std::move(state));
    }
    if (!keyword->load_json(root.at("documents"))) {
      return;
    }
    files_ = std::move(files);
  } catch (const std::exception&) {
    // A damaged cache is ignored: the next refresh rebuilds it from the logs.
    keyword->clear();
    files_.clear();
  }
}

void RecallService::save_cache() const {
  const auto* keyword = dynamic_cast<const KeywordSearchBackend*>(backend_.get());
  if (keyword == nullptr) {
    return;
  }
  nlohmann::json files = nlohmann::json::object();
  for (const auto& [key, state] : files_) {
    files[key] = {{"size", state.size},
                  {"modified", state.modified},
                  {"docs", state.doc_ids}};
  }
  const nlohmann::json root = {{"version", kRecallCacheVersion},
                               {"files", std::move(files)},
                               {"documents", keyword->to_json()}};
  const Path path = cache_path();
  std::error_code code;
  std::filesystem::create_directories(path.parent_path(), code);
  Path temp = path;
  temp += ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      return;
    }
    out << root.dump(-1, ' ', false,
                     nlohmann::json::error_handler_t::replace);
  }
  // Writes go to a temp file first so a crash never leaves a half-written
  // cache behind.
  std::filesystem::rename(temp, path, code);
}

RecallResult RecallService::search(const RecallQuery& query) {
  RecallResult result;
  if (query.max_bytes == 0 || query.limit == 0) {
    return result;
  }
  if (!cache_loaded_) {
    load_cache();
  }
  if (!refreshed_) {
    refresh();
  }

  const std::vector<ScoredDocument> matches = backend_->search(
      query.text, query.task_id, query.job_id, query.limit);
  result.documents_considered = matches.size();

  std::vector<std::string> query_tokens = tokenize(query.text);
  if (query_tokens.empty()) {
    if (!query.task_id.empty()) {
      const auto ids = tokenize(query.task_id);
      query_tokens.insert(query_tokens.end(), ids.begin(), ids.end());
    }
    if (!query.job_id.empty()) {
      const auto ids = tokenize(query.job_id);
      query_tokens.insert(query_tokens.end(), ids.begin(), ids.end());
    }
  }
  const std::unordered_set<std::string> terms(query_tokens.begin(),
                                              query_tokens.end());

  for (const auto& match : matches) {
    if (result.total_bytes >= query.max_bytes) {
      break;
    }
    const auto document = backend_->document(match.source_id);
    if (!document.has_value()) {
      continue;
    }

    const std::vector<std::string> lines = split_lines(document->text);
    if (lines.empty()) {
      continue;
    }

    std::size_t best_line = 0;
    std::size_t best_hits = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
      std::size_t hits = 0;
      for (const auto& token : tokenize(lines[i])) {
        if (terms.find(token) != terms.end()) {
          ++hits;
        }
      }
      if (hits > best_hits) {
        best_hits = hits;
        best_line = i;
      }
    }

    const std::size_t first =
        best_line > query.context_lines ? best_line - query.context_lines : 0;
    const std::size_t last =
        std::min(lines.size() - 1, best_line + query.context_lines);

    std::string snippet;
    for (std::size_t i = first; i <= last; ++i) {
      if (i != first) {
        snippet.push_back('\n');
      }
      snippet += lines[i];
    }

    const std::size_t remaining = query.max_bytes - result.total_bytes;
    bool truncated = false;
    std::string bounded = truncate_utf8(snippet, remaining, &truncated);
    if (bounded.empty()) {
      break;
    }

    RecallFragment fragment;
    fragment.source_id = document->source_id;
    fragment.kind = document->kind;
    fragment.path = document->path;
    fragment.task_id = document->task_id;
    fragment.job_id = document->job_id;
    fragment.start_line = document->start_line + first;
    fragment.end_line = document->start_line + last;
    fragment.score = match.score;
    fragment.text = std::move(bounded);
    fragment.truncated = truncated;

    result.total_bytes += fragment.text.size();
    result.fragments.push_back(std::move(fragment));
  }

  return result;
}

}  // namespace kantoku::recall
