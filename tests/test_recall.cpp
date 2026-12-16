#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/recall/recall.h"
#include "core/tools/recall_tool.h"
#include "core/tools/tool_registry.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using kantoku::recall::RecallQuery;
using kantoku::recall::RecallResult;
using kantoku::recall::RecallService;
using kantoku::recall::RefreshStats;
using kantoku::recall::TextDocument;

int g_counter = 0;

fs::path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return fs::path(KANTOKU_TEST_TEMP_DIR);
#else
  return fs::current_path() / "test-tmp";
#endif
}

fs::path fresh_root(const std::string& name) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir = test_root() / "recall-tests" /
                       (name + "-" + std::to_string(++g_counter) + "-" +
                        std::to_string(stamp));
  std::error_code code;
  fs::remove_all(dir, code);
  fs::create_directories(dir / "logs", code);
  fs::create_directories(dir / "sessions", code);
  return dir;
}

void write_file(const fs::path& path, const std::string& content) {
  std::error_code code;
  fs::create_directories(path.parent_path(), code);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(stream)),
                     std::istreambuf_iterator<char>());
}

bool any_fragment_contains(const RecallResult& result, std::string_view needle) {
  for (const auto& fragment : result.fragments) {
    if (fragment.text.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

class FakeBackend : public kantoku::recall::ISearchBackend {
 public:
  std::string_view name() const override { return "fake-embedding"; }
  void clear() override { docs_.clear(); }
  void upsert(TextDocument document) override {
    docs_[document.source_id] = std::move(document);
  }
  void remove(std::string_view source_id) override {
    docs_.erase(std::string(source_id));
  }
  std::vector<kantoku::recall::ScoredDocument> search(
      std::string_view, const std::string&, const std::string&,
      std::size_t max_results) override {
    std::vector<kantoku::recall::ScoredDocument> out;
    for (const auto& [id, doc] : docs_) {
      (void)doc;
      if (out.size() >= max_results) {
        break;
      }
      out.push_back(kantoku::recall::ScoredDocument{id, 1.0});
    }
    return out;
  }
  std::optional<TextDocument> document(
      std::string_view source_id) const override {
    const auto it = docs_.find(std::string(source_id));
    if (it == docs_.end()) {
      return std::nullopt;
    }
    return it->second;
  }

 private:
  std::map<std::string, TextDocument> docs_;
};

void test_large_log_returns_only_bounded_fragments() {
  const fs::path root = fresh_root("large-log");
  std::string raw;
  for (int i = 0; i < 4000; ++i) {
    if (i == 1999) {
      raw += "JOB job-77 FATAL linker error undefined symbol\n";
    } else {
      raw += "filler build output line ";
      raw += std::to_string(i);
      raw += "\n";
    }
  }
  raw += "UNIQUE_TAIL_MARKER_ZZZ\n";
  const fs::path log_path = root / "logs" / "worker.log";
  write_file(log_path, raw);

  RecallService service(root);
  const RefreshStats stats = service.refresh();
  CHECK_EQ(stats.files_reindexed, std::size_t{1});
  CHECK(service.document_count() > 0);

  RecallQuery query;
  query.text = "linker error";
  query.job_id = "job-77";
  query.limit = 3;
  query.context_lines = 2;
  query.max_bytes = 240;

  const RecallResult result = service.search(query);
  CHECK(!result.fragments.empty());
  CHECK(result.total_bytes <= query.max_bytes);
  CHECK(result.fragments.size() <= query.limit);
  CHECK(any_fragment_contains(result, "linker error"));
  CHECK(any_fragment_contains(result, "job-77"));

  std::size_t returned = 0;
  for (const auto& fragment : result.fragments) {
    returned += fragment.text.size();
    CHECK(fragment.start_line >= 1998);
    CHECK(fragment.start_line <= 2001);
  }
  CHECK_EQ(returned, result.total_bytes);
  CHECK(result.total_bytes < raw.size() / 4);
  CHECK(!any_fragment_contains(result, "UNIQUE_TAIL_MARKER_ZZZ"));
  CHECK(result.fragments.front().text.size() <= query.max_bytes);
}

void test_incremental_indexing() {
  const fs::path root = fresh_root("incremental");
  write_file(root / "logs" / "first.log", "alpha job-1 started\n");

  RecallService service(root);
  const RefreshStats first = service.refresh();
  CHECK_EQ(first.files_reindexed, std::size_t{1});

  const RefreshStats unchanged = service.refresh();
  CHECK_EQ(unchanged.files_scanned, std::size_t{1});
  CHECK_EQ(unchanged.files_reindexed, std::size_t{0});
  CHECK_EQ(unchanged.documents_indexed, std::size_t{0});

  write_file(root / "logs" / "second.log", "omega job-2 finished\n");
  const RefreshStats added = service.refresh();
  CHECK_EQ(added.files_reindexed, std::size_t{1});
  CHECK_EQ(added.documents_indexed, std::size_t{1});

  write_file(root / "logs" / "first.log",
             "alpha job-1 started\nbeta job-1 outdated path\n");
  const RefreshStats modified = service.refresh();
  CHECK_EQ(modified.files_reindexed, std::size_t{1});

  RecallQuery query;
  query.text = "outdated path";
  const RecallResult result = service.search(query);
  CHECK(any_fragment_contains(result, "outdated path"));

  RecallQuery removed_query;
  removed_query.text = "alpha job-1";
  const RecallResult after_removal = service.search(removed_query);
  CHECK(any_fragment_contains(after_removal, "alpha job-1"));
}

void test_session_history_task_lookup() {
  const fs::path root = fresh_root("sessions");
  const std::string session =
      R"({"type":"session","version":1,"id":"sess_1","title":"Auth"})" "\n"
      R"({"type":"task_link","id":"e002","parentId":null,"action":"attach","taskId":"T-12"})" "\n"
      R"({"type":"message","id":"e003","parentId":"e002","role":"assistant","content":"auth refactor completed successfully"})" "\n";
  write_file(root / "sessions" / "sess_1.jsonl", session);

  RecallService service(root);
  service.refresh();

  RecallQuery query;
  query.task_id = "T-12";
  query.text = "auth refactor";
  const RecallResult result = service.search(query);
  CHECK(!result.fragments.empty());
  CHECK(any_fragment_contains(result, "auth refactor"));
  CHECK_EQ(result.fragments.front().kind, std::string("session"));

  bool found_task = false;
  for (const auto& fragment : result.fragments) {
    if (fragment.task_id == "T-12") {
      found_task = true;
    }
  }
  CHECK(found_task);

  RecallQuery missing;
  missing.task_id = "T-999";
  missing.text = "auth refactor";
  CHECK(service.search(missing).fragments.empty());
}

void test_swappable_backend() {
  const fs::path root = fresh_root("backend-swap");
  RecallService service(root);

  auto backend = std::make_shared<FakeBackend>();
  service.set_backend(backend);

  TextDocument document;
  document.source_id = "fake:1";
  document.kind = "log";
  document.path = "fake/path.log";
  document.start_line = 10;
  document.text = "custom backend hit";
  service.backend().upsert(std::move(document));
  service.backend().finalize();

  RecallQuery query;
  query.text = "custom backend";
  const RecallResult result = service.search(query);
  CHECK_EQ(result.fragments.size(), std::size_t{1});
  if (!result.fragments.empty()) {
    CHECK_EQ(result.fragments.front().source_id, std::string("fake:1"));
    CHECK(any_fragment_contains(result, "custom backend hit"));
  }
}

void test_memory_tool() {
  const fs::path root = fresh_root("tool");
  std::string raw;
  for (int i = 0; i < 500; ++i) {
    raw += "noise ";
    raw += std::to_string(i);
    raw += "\n";
  }
  raw += "TASK T-42 job-9 failure: assertion failed in auth\n";
  for (int i = 0; i < 500; ++i) {
    raw += "after ";
    raw += std::to_string(i);
    raw += "\n";
  }
  write_file(root / "logs" / "build.log", raw);

  auto service = std::make_shared<RecallService>(root);
  service->refresh();

  kantoku::tools::ToolRegistry registry;
  kantoku::tools::register_memory_tool(registry, service);

  CHECK_EQ(registry.size(), std::size_t{1});
  CHECK(registry.find("memory") != nullptr);
  CHECK(registry.find("memory_query") == nullptr);
  CHECK(registry.find("missing") == nullptr);

  kantoku::tools::ToolContext context;
  context.workspace = root;
  context.data_dir = root;

  const kantoku::tools::ToolResult result = registry.invoke(
      "memory",
      nlohmann::json{{"action", "query"},
                     {"query", "assertion failed"},
                     {"taskId", "T-42"},
                     {"maxBytes", 128},
                     {"limit", 2}},
      context);
  CHECK(result.ok);
  const nlohmann::json output = nlohmann::json::parse(result.content);
  CHECK(output.at("totalBytes").get<std::size_t>() <= 128);
  CHECK(!output.at("fragments").empty());
  CHECK(output.at("fragments").front().at("text").get<std::string>().find(
            "assertion failed") != std::string::npos);

  const kantoku::tools::ToolResult missing_action =
      registry.invoke("memory", nlohmann::json{{"query", "auth"}}, context);
  CHECK(!missing_action.ok);
  CHECK_EQ(missing_action.error_class, std::string("invalid_arguments"));

  const kantoku::tools::ToolResult unknown_action = registry.invoke(
      "memory", nlohmann::json{{"action", "stats"}}, context);
  CHECK(!unknown_action.ok);
  CHECK_EQ(unknown_action.error_class, std::string("invalid_arguments"));

  const kantoku::tools::ToolResult missing =
      registry.invoke("memory", nlohmann::json{{"action", "query"},
                                              {"maxBytes", 100}},
                      context);
  CHECK(!missing.ok);
  CHECK(!missing.error.empty());
}

void test_truncate_utf8_is_safe() {
  const std::string text = "日本語テキスト";
  bool truncated = false;
  const std::string cut = kantoku::recall::truncate_utf8(text, 4, &truncated);
  CHECK(truncated);
  CHECK(cut.size() <= 4);
  CHECK_EQ(cut, std::string("日"));

  const std::string whole = kantoku::recall::truncate_utf8(text, 100);
  CHECK_EQ(whole, text);
}

void run_tests() {
  test_large_log_returns_only_bounded_fragments();
  test_incremental_indexing();
  test_session_history_task_lookup();
  test_swappable_backend();
  test_memory_tool();
  test_truncate_utf8_is_safe();
}

}  // namespace

int main() {
  run_tests();
  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " recall test check(s) failed\n";
    return 1;
  }
  std::cout << "All recall tests passed\n";
  return 0;
}
