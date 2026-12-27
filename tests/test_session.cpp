#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/session/session.h"
#include "core/session/session_store.h"
#include "test_support.h"

namespace {

using kantoku::session::EntryType;
using kantoku::session::Session;
using kantoku::session::SessionHeader;
using kantoku::session::UsageTotals;

std::filesystem::path unique_dir(const std::string& name) {
  const auto dir =
      std::filesystem::path(KANTOKU_TEST_TEMP_DIR) / ("session_" + name);
  std::error_code code;
  std::filesystem::remove_all(dir, code);
  std::filesystem::create_directories(dir, code);
  return dir;
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

Session make_session(const std::string& id = "sess_test") {
  SessionHeader header;
  header.id = id;
  header.title = "Session Test";
  header.cwd = ".";
  header.createdAt = kantoku::session::iso8601_now();
  return Session::create(header);
}

bool has_item(const std::vector<kantoku::session::ContextItem>& items,
              const std::string& entryId) {
  for (const auto& item : items) {
    if (item.entryId == entryId) {
      return true;
    }
  }
  return false;
}

void test_entry_type_roundtrip() {
  using kantoku::session::entry_type_from_string;
  using kantoku::session::entry_type_name;

  const std::vector<EntryType> types = {
      EntryType::Session,       EntryType::Message,     EntryType::ModelChange,
      EntryType::HarnessChange, EntryType::Compaction,  EntryType::BranchSummary,
      EntryType::ProjectMove,   EntryType::ParentChange, EntryType::SessionInput,
      EntryType::SessionOutput, EntryType::ContextEdit, EntryType::TaskLink,
      EntryType::Usage,         EntryType::Label,
  };
  for (const EntryType type : types) {
    CHECK(entry_type_from_string(entry_type_name(type)) == type);
  }
}

void test_serialize_all_entry_types() {
  const auto dir = unique_dir("roundtrip");
  const std::vector<std::string> types = {
      "message",      "model_change",  "harness_change", "compaction",
      "branch_summary", "project_move", "parent_change",  "session_input",
      "session_output", "context_edit", "task_link",       "usage",
      "label",
  };

  int index = 0;
  for (const auto& type : types) {
    Session session = make_session("sess_rt_" + std::to_string(index));
    session.append_entry({{"type", type}, {"payload", index}, {"custom", type}});
    const auto path = dir / (type + ".jsonl");
    CHECK(session.save(path));

    const auto loaded = Session::load(path);
    CHECK(loaded.has_value());
    CHECK_EQ(loaded->entries().size(), std::size_t{1});
    CHECK(loaded->entries()[0].type == kantoku::session::entry_type_from_string(type));
    CHECK_EQ(loaded->entries()[0].value.at("payload").get<int>(), index);
    CHECK_EQ(loaded->entries()[0].value.at("custom").get<std::string>(), type);
    CHECK_EQ(loaded->header().id, std::string("sess_rt_" + std::to_string(index)));
    index += 1;
  }
}

void test_tree_branch_and_rewind() {
  Session session = make_session();
  const std::string m1 = session.append_message("user", "hello");
  const std::string m2 = session.append_message("assistant", "hi");
  const std::string m3 = session.append_message("user", "third");

  CHECK_EQ(session.path_to(m3).size(), std::size_t{3});
  CHECK_EQ(session.children(m1).size(), std::size_t{1});
  CHECK_EQ(session.active_leaf(), m3);

  CHECK(session.set_active_leaf(m1));
  const std::string m4 = session.append_message("user", "branch");
  CHECK_EQ(session.active_leaf(), m4);

  const auto branch_path = session.path_to(m4);
  CHECK_EQ(branch_path.size(), std::size_t{2});
  CHECK_EQ(branch_path[0], m1);
  CHECK_EQ(branch_path[1], m4);

  CHECK_EQ(session.path_to(m3).size(), std::size_t{3});
  CHECK_EQ(session.children(m1).size(), std::size_t{2});
  CHECK(session.is_ancestor(m1, m3));
  CHECK(session.is_ancestor(m1, m4));
  CHECK(!session.is_ancestor(m2, m4));
  CHECK_EQ(session.leaves().size(), std::size_t{2});

  CHECK(!session.set_active_leaf("missing"));
}

void test_context_edit_is_non_destructive() {
  const auto dir = unique_dir("context_edit");
  Session session = make_session();
  const std::string m1 = session.append_message("user", "secret original");
  const std::string m2 = session.append_message("assistant", "answer two");

  session.append_context_edit(m1, "[redacted]");
  auto context = session.build_context();
  CHECK_EQ(context.size(), std::size_t{2});
  CHECK_EQ(context[0].entryId, m1);
  CHECK_EQ(context[0].message.at("content").get<std::string>(), std::string("[redacted]"));

  session.append_context_edit(m2, nullptr, true);
  context = session.build_context();
  CHECK_EQ(context.size(), std::size_t{1});
  CHECK_EQ(context[0].entryId, m1);
  CHECK(!has_item(context, m2));

  const auto path = dir / "context_edit.jsonl";
  CHECK(session.save(path));

  const std::string raw = kantoku::session::store_jsonl_text(path);
  CHECK(raw.find("secret original") != std::string::npos);
  CHECK(raw.find("answer two") != std::string::npos);

  const auto loaded = Session::load(path);
  CHECK(loaded.has_value());
  const auto reloaded_context = loaded->build_context();
  CHECK_EQ(reloaded_context.size(), std::size_t{1});
  CHECK_EQ(reloaded_context[0].message.at("content").get<std::string>(),
           std::string("[redacted]"));
}

void test_compaction_first_kept_entry() {
  Session session = make_session();
  const std::string m1 = session.append_message("user", "one");
  const std::string m2 = session.append_message("assistant", "two");
  const std::string m3 = session.append_message("user", "three");

  const std::string compaction = session.append_compaction("SUMMARY", m2, 1000);
  const std::string m4 = session.append_message("user", "four");

  const auto context = session.build_context();
  CHECK_EQ(context.size(), std::size_t{4});
  CHECK_EQ(context[0].entryId, compaction);
  CHECK_EQ(context[0].type, std::string("compaction_summary"));
  CHECK_EQ(context[0].message.at("content").get<std::string>(), std::string("SUMMARY"));
  CHECK_EQ(context[1].entryId, m2);
  CHECK_EQ(context[2].entryId, m3);
  CHECK_EQ(context[3].entryId, m4);
  CHECK(!has_item(context, m1));

  const auto early = session.build_context(m1);
  CHECK_EQ(early.size(), std::size_t{1});
  CHECK_EQ(early[0].entryId, m1);
}

void test_branch_summary_and_session_input_injected() {
  Session session = make_session();
  session.append_message("user", "work");
  const std::string branch = session.append_branch_summary("branch knowledge");
  const std::string input = session.append_session_input("upstream output");

  const auto context = session.build_context();
  CHECK_EQ(context.size(), std::size_t{3});
  CHECK(has_item(context, branch));
  CHECK(has_item(context, input));
  CHECK_EQ(context[1].type, std::string("branch_summary"));
  CHECK_EQ(context[1].message.at("content").get<std::string>(),
           std::string("branch knowledge"));
  CHECK_EQ(context[2].type, std::string("session_input"));
}

void test_usage_aggregation() {
  Session session = make_session();
  const std::string m1 = session.append_message(
      "user", "prompt",
      "model-a", {{"input", 10}, {"output", 5}, {"cacheRead", 2}, {"cost", 0.1}});

  session.append_usage({{"input", 3}, {"output", 4}, {"cacheWrite", 1}, {"cost", 0.2}},
                       "supervisor");
  const std::string branch_a = session.active_leaf();

  CHECK(session.set_active_leaf(m1));
  session.append_usage({{"input", 1}, {"output", 1}, {"cost", 0.05}}, "compaction");
  const std::string branch_b = session.active_leaf();

  const UsageTotals whole = session.aggregate_usage();
  CHECK_EQ(whole.inputTokens, std::int64_t{14});
  CHECK_EQ(whole.outputTokens, std::int64_t{10});
  CHECK_EQ(whole.cacheReadTokens, std::int64_t{2});
  CHECK_EQ(whole.cacheWriteTokens, std::int64_t{1});
  CHECK_EQ(whole.total_tokens(), std::int64_t{27});
  CHECK(std::abs(whole.cost - 0.35) < 1e-9);

  const UsageTotals on_a = session.aggregate_branch_usage(branch_a);
  CHECK_EQ(on_a.inputTokens, std::int64_t{13});
  CHECK_EQ(on_a.outputTokens, std::int64_t{9});
  CHECK_EQ(on_a.cacheWriteTokens, std::int64_t{1});
  CHECK(std::abs(on_a.cost - 0.3) < 1e-9);

  const UsageTotals on_b = session.aggregate_branch_usage(branch_b);
  CHECK_EQ(on_b.inputTokens, std::int64_t{11});
  CHECK_EQ(on_b.outputTokens, std::int64_t{6});
  CHECK_EQ(on_b.cacheReadTokens, std::int64_t{2});
  CHECK_EQ(on_b.cacheWriteTokens, std::int64_t{0});
  CHECK(std::abs(on_b.cost - 0.15) < 1e-9);
}

void test_fork_clone_branch_to_new_file() {
  const auto dir = unique_dir("fork");
  Session session = make_session("sess_original");
  const std::string m1 = session.append_message("user", "one");
  const std::string m2 = session.append_message("assistant", "two");
  const std::string m3 = session.append_message("user", "three");

  CHECK(session.set_active_leaf(m2));
  const std::string m3b = session.append_message("user", "three-b");
  CHECK_EQ(session.path_to(m3b).size(), std::size_t{3});

  const auto path = dir / "fork.jsonl";
  CHECK(session.fork_to_file(path));
  const auto fork = Session::load(path);
  CHECK(fork.has_value());
  CHECK_EQ(fork->header().parentSessionId, std::string("sess_original"));
  CHECK(fork->header().id != std::string("sess_original"));
  CHECK_EQ(fork->entries().size(), std::size_t{3});
  CHECK(fork->find(m1) != nullptr);
  CHECK(fork->find(m2) != nullptr);
  CHECK(fork->find(m3b) != nullptr);
  CHECK(fork->find(m3) == nullptr);
  CHECK_EQ(fork->active_leaf(), m3b);
  CHECK_EQ(session.entries().size(), std::size_t{4});
}

void test_session_path_layout() {
  const auto dir = unique_dir("paths");
  const auto path = kantoku::session::make_session_path(dir, "sess_custom");
  CHECK_EQ(path.parent_path().filename().string(), std::string("sessions"));
  CHECK_EQ(path.extension().string(), std::string(".jsonl"));
  CHECK(path.filename().string().find("sess_custom") != std::string::npos);

  Session session = Session::create_in(dir, "Created", "D:/wsgit/Proj", "P-3");
  CHECK(!session.path().empty());
  CHECK(Session::load(session.path()).has_value());
  CHECK_EQ(session.header().projectId, std::string("P-3"));

  const std::string entry = session.append_message("user", "persisted");
  CHECK(Session::load(session.path()).has_value());

  const auto loaded = Session::load(session.path());
  CHECK(loaded.has_value());
  CHECK_EQ(loaded->header().title, std::string("Created"));
  CHECK_EQ(loaded->entries().size(), std::size_t{1});
  CHECK_EQ(loaded->entries()[0].id(), entry);
}

void test_append_only_incremental_write() {
  const auto dir = unique_dir("append_only");
  Session session = Session::create_in(dir, "Append Only");
  const auto path = session.path();
  const auto before = Session::load(path);
  CHECK(before.has_value());
  const std::size_t before_count = before ? before->entries().size() : 0;

  const std::string entry = session.append_message("user", "appended");
  const auto after = Session::load(path);
  CHECK(after.has_value());
  if (after.has_value()) {
    CHECK_EQ(after->entries().size(), before_count + 1);
    CHECK_EQ(after->entries().back().id(), entry);
  }
}

// A one-file-per-session JSONL left in the sessions directory is imported into
// sessions.db and the file is moved into _jsonl_archive.
void test_legacy_jsonl_import_archives_file() {
  const auto dir = unique_dir("legacy_import");
  const auto sessions = kantoku::session::sessions_directory(dir);
  std::filesystem::create_directories(sessions);
  const auto legacy_path = sessions / "20260101T000000Z_sess_old.jsonl";
  {
    std::ofstream stream(legacy_path, std::ios::binary);
    stream << R"({"type":"session","version":1,"id":"sess_old","title":"old","cwd":".","createdAt":"2026-01-01T00:00:00Z"})"
           << "\n"
           << R"({"type":"message","id":"e1","parentId":null,"role":"user","content":"first"})"
           << "\n"
           << R"({"type":"message","id":"e2","parentId":"e1","role":"assistant","content":"second"})"
           << "\n";
  }

  const auto listed = kantoku::session::list_session_files(sessions);
  CHECK_EQ(listed.size(), std::size_t{1});
  CHECK(!std::filesystem::exists(legacy_path));
  CHECK(std::filesystem::exists(sessions / "_jsonl_archive" /
                                "20260101T000000Z_sess_old.jsonl"));

  const auto loaded = Session::load(legacy_path);
  CHECK(loaded.has_value());
  if (loaded.has_value()) {
    CHECK_EQ(loaded->header().id, std::string("sess_old"));
    CHECK_EQ(loaded->entries().size(), std::size_t{2});
    CHECK_EQ(loaded->active_leaf(), std::string("e2"));
  }
}

// Tail pages, the `before` cursor and branch-only filtering on the store.
void test_store_paged_tail_and_branch() {
  using kantoku::session::PageQuery;
  using kantoku::session::PageResult;
  using kantoku::session::store_page;

  const auto dir = unique_dir("paged_read");
  Session session = Session::create_in(dir, "Paged");
  const std::string m1 = session.append_message("user", "one");
  const std::string m2 = session.append_message("assistant", "two");
  const std::string m3 = session.append_message("user", "three");
  const std::string m4 = session.append_message("assistant", "four");
  const std::string m5 = session.append_message("user", "five");
  CHECK(session.set_active_leaf(m2));
  const std::string b3 = session.append_message("user", "branch");
  CHECK(session.save());

  // Newest two rows of the whole file (seq 1 is the header-less first entry).
  PageQuery tail;
  tail.limit = 2;
  PageResult page;
  std::string error;
  CHECK(store_page(session.path(), tail, &page, &error));
  CHECK_EQ(page.rows.size(), std::size_t{2});
  CHECK_EQ(page.rows.back().entry.id, b3);
  CHECK(page.hasMore);
  CHECK_EQ(page.matched, std::int64_t{6});

  // The page before the first row of the tail.
  PageQuery older = tail;
  older.beforeSeq = page.rows.front().seq;
  PageResult older_page;
  CHECK(store_page(session.path(), older, &older_page, &error));
  CHECK_EQ(older_page.rows.size(), std::size_t{2});
  CHECK_EQ(older_page.rows.front().entry.id, m3);
  CHECK_EQ(older_page.rows.back().entry.id, m4);
  CHECK(older_page.hasMore);

  // Branch-only: the root-to-leaf path of the branch, newest two.
  PageQuery branch;
  branch.limit = 0;
  branch.branchOnly = true;
  branch.branchLeaf = b3;
  PageResult branch_page;
  CHECK(store_page(session.path(), branch, &branch_page, &error));
  CHECK_EQ(branch_page.rows.size(), std::size_t{3});
  CHECK_EQ(branch_page.rows[0].entry.id, m1);
  CHECK_EQ(branch_page.rows[1].entry.id, m2);
  CHECK_EQ(branch_page.rows[2].entry.id, b3);
  CHECK(!branch_page.hasMore);
  (void)m3;
  (void)m4;
}

void test_effective_harness_and_header() {
  using kantoku::session::effective_harness;

  Session session = make_session("sess_harness");
  // No header value and no change entries: coding is the default.
  CHECK_EQ(effective_harness(session), std::string("coding"));

  session.header().harness = "design";
  CHECK_EQ(effective_harness(session), std::string("design"));

  const std::string message = session.append_message("user", "hello");
  const std::string change =
      session.append_harness_change("coding", "design", "user");
  CHECK_EQ(effective_harness(session), std::string("coding"));
  // The change entry is state, not a message.
  const auto context = session.build_context();
  CHECK(!has_item(context, change));
  CHECK(has_item(context, message));

  // A branch from before the change keeps the header default.
  CHECK(session.set_active_leaf(message));
  const std::string branch_message = session.append_message("user", "branch");
  CHECK_EQ(effective_harness(session), std::string("design"));
  CHECK_EQ(effective_harness(session, message), std::string("design"));
  CHECK_EQ(effective_harness(session, branch_message),
           std::string("design"));
  CHECK_EQ(effective_harness(session, change), std::string("coding"));

  // Nearest change wins when the path has several.
  const std::string second =
      session.append_harness_change("supervisor", "design", "user");
  CHECK_EQ(effective_harness(session), std::string("supervisor"));
  CHECK_EQ(effective_harness(session, second), std::string("supervisor"));
  CHECK_EQ(effective_harness(session, branch_message),
           std::string("design"));
}

void test_header_harness_roundtrip() {
  const auto dir = unique_dir("harness_header");
  Session session = make_session("sess_header");
  session.header().harness = "design";
  session.append_message("user", "hi");
  const auto path = dir / "with_harness.jsonl";
  CHECK(session.save(path));

  const auto loaded = Session::load(path);
  CHECK(loaded.has_value());
  CHECK_EQ(loaded->header().harness, std::string("design"));

  // Old files without the field still load and fall back to coding.
  const auto legacy_path = dir / "legacy.jsonl";
  {
    std::ofstream stream(legacy_path, std::ios::binary);
    stream << R"({"type":"session","version":1,"id":"sess_legacy","title":"old","cwd":".","createdAt":"2026-01-01T00:00:00Z"})"
           << "\n";
  }
  const auto legacy = Session::load(legacy_path);
  CHECK(legacy.has_value());
  CHECK(legacy->header().harness.empty());
  CHECK_EQ(kantoku::session::effective_harness(*legacy), std::string("coding"));
}

void test_header_worktree_roundtrip() {
  const auto dir = unique_dir("worktree_header");
  Session session = make_session("sess_wt");
  session.header().cwd = "C:/Projects/MyRepo/.worktrees/sess_wt";
  kantoku::session::SessionWorktree worktree;
  worktree.session_id = "sess_wt";
  worktree.mode = "worktree";
  worktree.repo_root = "C:/Projects/MyRepo";
  worktree.active_cwd = "C:/Projects/MyRepo/.worktrees/sess_wt";
  worktree.worktree_path = "C:/Projects/MyRepo/.worktrees/sess_wt";
  worktree.branch_name = "wt/sess_wt";
  worktree.base_branch = "main";
  worktree.status = "active";
  worktree.created_at = "2026-12-16T08:30:00+09:00";
  session.header().worktree = worktree;
  session.append_message("user", "work in worktree");
  const auto path = dir / "with_worktree.jsonl";
  CHECK(session.save(path));

  const auto loaded = Session::load(path);
  CHECK(loaded.has_value());
  if (loaded.has_value()) {
    CHECK(loaded->header().worktree.has_value());
    const auto& restored = *loaded->header().worktree;
    CHECK_EQ(restored.session_id, std::string("sess_wt"));
    CHECK_EQ(restored.mode, std::string("worktree"));
    CHECK_EQ(restored.repo_root, std::string("C:/Projects/MyRepo"));
    CHECK_EQ(restored.active_cwd,
             std::string("C:/Projects/MyRepo/.worktrees/sess_wt"));
    CHECK_EQ(restored.worktree_path,
             std::string("C:/Projects/MyRepo/.worktrees/sess_wt"));
    CHECK_EQ(restored.branch_name, std::string("wt/sess_wt"));
    CHECK_EQ(restored.base_branch, std::string("main"));
    CHECK_EQ(restored.status, std::string("active"));
    CHECK_EQ(restored.created_at, std::string("2026-12-16T08:30:00+09:00"));
  }

  // Standard-mode records keep repo_root/active_cwd and emit worktree_path=null.
  kantoku::session::SessionWorktree standard;
  standard.session_id = "sess_wt";
  standard.mode = "standard";
  standard.repo_root = "C:/Projects/MyRepo";
  standard.active_cwd = "C:/Projects/MyRepo";
  standard.status = "standard";
  const auto standard_json = standard.to_json();
  CHECK_EQ(standard_json.value("mode", std::string()), std::string("standard"));
  CHECK_EQ(standard_json.value("active_cwd", std::string()),
           std::string("C:/Projects/MyRepo"));
  CHECK(standard_json.at("worktree_path").is_null());

  // Forks never inherit the 1:1 worktree binding and reset cwd to repo_root.
  Session parent = make_session("sess_fork_parent");
  parent.header().cwd = "C:/Projects/MyRepo/.worktrees/sess_wt";
  parent.header().worktree = worktree;
  Session forked = parent.fork_branch("", "sess_fork_child");
  CHECK(!forked.header().worktree.has_value());
  CHECK_EQ(forked.header().cwd, std::string("C:/Projects/MyRepo"));
}

void test_active_leaf_persistence_and_branch_append() {
  const auto dir = unique_dir("active_leaf");
  const auto path = dir / "active_leaf.jsonl";

  Session session = Session::create_in(dir, "Active Leaf");
  const std::string m1 = session.append_message("user", "one");
  const std::string m2 = session.append_message("assistant", "two");
  const std::string m3 = session.append_message("user", "three");

  // Explicit branch selection survives save/load.
  CHECK(session.set_active_leaf(m1));
  CHECK(session.save(path));
  {
    const auto loaded = Session::load(path);
    CHECK(loaded.has_value());
    if (loaded.has_value()) {
      CHECK_EQ(loaded->active_leaf(), m1);
    }
  }

  // Appending off the branched leaf must persist the new active leaf and keep
  // the other branch entries intact.
  const std::string m4 = session.append_message("user", "branch");
  CHECK_EQ(session.active_leaf(), m4);
  CHECK(session.save(path));
  {
    const auto loaded = Session::load(path);
    CHECK(loaded.has_value());
    if (loaded.has_value()) {
      CHECK_EQ(loaded->active_leaf(), m4);
      CHECK(loaded->find(m1) != nullptr);
      CHECK(loaded->find(m2) != nullptr);
      CHECK(loaded->find(m3) != nullptr);
      CHECK(loaded->find(m4) != nullptr);
      CHECK_EQ(loaded->entries().size(), std::size_t{4});
    }
  }

  // A subsequent linear append after loading a header with an explicit
  // activeLeaf still advances active_leaf on the next load.
  Session branch_again = Session::load(path).value();
  CHECK(branch_again.set_active_leaf(m2));
  const std::string m5 = branch_again.append_message("assistant", "five");
  CHECK(branch_again.save(path));
  {
    const auto loaded = Session::load(path);
    CHECK(loaded.has_value());
    if (loaded.has_value()) {
      CHECK_EQ(loaded->active_leaf(), m5);
      CHECK(loaded->find(m3) != nullptr);
      CHECK_EQ(loaded->path_to(m5).size(), std::size_t{3});
    }
  }
}

}  // namespace

int run_session_tests() {
  test_legacy_jsonl_import_archives_file();
  test_store_paged_tail_and_branch();
  test_entry_type_roundtrip();
  test_serialize_all_entry_types();
  test_tree_branch_and_rewind();
  test_context_edit_is_non_destructive();
  test_compaction_first_kept_entry();
  test_branch_summary_and_session_input_injected();
  test_usage_aggregation();
  test_fork_clone_branch_to_new_file();
  test_session_path_layout();
  test_append_only_incremental_write();
  test_effective_harness_and_header();
  test_header_harness_roundtrip();
  test_header_worktree_roundtrip();
  test_active_leaf_persistence_and_branch_append();
  return kantoku_test::failures();
}
