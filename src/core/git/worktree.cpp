#include "core/git/worktree.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>

#include <nlohmann/json.hpp>

#include "platform/platform.h"

namespace kantoku::git {
namespace {

std::string trim(std::string value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return {};
  }
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

std::string output_text(const exec::ProcessResult& result) {
  std::string text = trim(result.std_err);
  if (text.empty()) {
    text = trim(result.std_out);
  }
  if (text.empty()) {
    text = result.error;
  }
  return text;
}

exec::ProcessResult run_git(exec::IProcessRunner& runner,
                            const std::filesystem::path& working_directory,
                            std::vector<std::string> args) {
  exec::ProcessRequest request;
  request.argv.push_back("git");
  if (!working_directory.empty()) {
    request.argv.push_back("-C");
    request.argv.push_back(platform::path_to_utf8(working_directory));
    request.working_directory = working_directory;
  }
  for (auto& arg : args) {
    request.argv.push_back(std::move(arg));
  }
  request.timeout_ms = 30000;
  request.create_no_window = true;
  return runner.run(request);
}

bool directory_exists(const std::filesystem::path& path) {
  std::error_code ec;
  return std::filesystem::is_directory(path, ec);
}

std::string sanitize_component(std::string value) {
  for (char& ch : value) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    if (!(std::isalnum(byte) || ch == '_' || ch == '-' || ch == '.')) {
      ch = '_';
    }
  }
  while (!value.empty() && (value.back() == '.' || value.back() == ' ')) {
    value.pop_back();
  }
  if (value.empty()) {
    value = "session";
  }
  return value;
}

std::string compact_timestamp() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t ticks = std::chrono::system_clock::to_time_t(now);
  std::tm parts{};
#ifdef _WIN32
  gmtime_s(&parts, &ticks);
#else
  gmtime_r(&ticks, &parts);
#endif
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y%m%d_%H%M%S", &parts);
  return buffer;
}

std::string normalized_key(const std::string& raw) {
  std::error_code ec;
  std::filesystem::path path = platform::path_from_utf8(raw);
  path = std::filesystem::weakly_canonical(path, ec);
  if (ec) {
    path = path.lexically_normal();
  }
  std::string key = platform::path_to_utf8(path);
  std::replace(key.begin(), key.end(), '\\', '/');
#ifdef _WIN32
  std::transform(key.begin(), key.end(), key.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
#endif
  while (key.size() > 1 && key.back() == '/') {
    key.pop_back();
  }
  return key;
}

bool branch_exists(const std::filesystem::path& repo_root,
                   const std::string& branch,
                   exec::IProcessRunner& runner) {
  const auto result = run_git(
      runner, repo_root,
      {"rev-parse", "--verify", "--quiet", "refs/heads/" + branch});
  return result.ok();
}

void ensure_worktrees_excluded(const std::filesystem::path& repo_root) {
  const std::filesystem::path git_dir = repo_root / ".git";
  if (!directory_exists(git_dir)) {
    return;
  }
  std::error_code ec;
  const std::filesystem::path info_dir = git_dir / "info";
  std::filesystem::create_directories(info_dir, ec);
  const std::filesystem::path exclude = info_dir / "exclude";
  std::string existing;
  {
    std::ifstream in(exclude, std::ios::binary);
    if (in) {
      std::ostringstream buffer;
      buffer << in.rdbuf();
      existing = buffer.str();
    }
  }
  std::istringstream lines(existing);
  std::string line;
  while (std::getline(lines, line)) {
    line = trim(line);
    if (line == ".worktrees/" || line == ".worktrees") {
      return;
    }
  }
  std::ofstream out(exclude, std::ios::binary | std::ios::app);
  if (!out) {
    return;
  }
  if (!existing.empty() && existing.back() != '\n') {
    out << "\n";
  }
  out << ".worktrees/\n";
}

bool path_is_under(const std::filesystem::path& child,
                   const std::filesystem::path& parent) {
  const std::string child_key = normalized_key(platform::path_to_utf8(child));
  const std::string parent_key = normalized_key(platform::path_to_utf8(parent));
  if (child_key == parent_key) {
    return true;
  }
  if (parent_key.empty()) {
    return false;
  }
  return child_key.size() > parent_key.size() &&
         child_key.compare(0, parent_key.size(), parent_key) == 0 &&
         child_key[parent_key.size()] == '/';
}

}  // namespace

RepositoryInfo detect_repository(const std::filesystem::path& path,
                                 exec::IProcessRunner& runner) {
  RepositoryInfo info;
  if (path.empty()) {
    info.error = "path is empty";
    return info;
  }
  if (!directory_exists(path)) {
    return info;
  }
  const auto result = run_git(runner, path, {"rev-parse", "--show-toplevel"});
  if (!result.spawned() || result.timed_out()) {
    info.error = output_text(result);
    if (info.error.empty()) {
      info.error = "failed to run git";
    }
    return info;
  }
  if (!result.ok()) {
    // Ordinary "not a git repository" is not an error; callers fall back to
    // the normal non-worktree session path.
    return info;
  }
  const std::string root_text = trim(result.std_out);
  if (root_text.empty()) {
    return info;
  }
  std::error_code ec;
  std::filesystem::path root = platform::path_from_utf8(root_text);
  const auto canonical = std::filesystem::weakly_canonical(root, ec);
  if (!ec) {
    root = canonical;
  }
  info.is_repository = true;
  info.repo_root = root.lexically_normal();

  const auto branch =
      run_git(runner, info.repo_root, {"rev-parse", "--abbrev-ref", "HEAD"});
  if (branch.ok()) {
    info.base_branch = trim(branch.std_out);
  }
  // Detached HEAD reports "HEAD" as the symbolic name. Record the actual
  // commit SHA so later operations (notably transfer/merge diffs) still have
  // the branch point even after commits are created in the worktree.
  if (info.base_branch.empty() || info.base_branch == "HEAD") {
    const auto head = run_git(runner, info.repo_root, {"rev-parse", "HEAD"});
    if (head.ok()) {
      const std::string sha = trim(head.std_out);
      if (!sha.empty()) {
        info.base_branch = sha;
      }
    }
  }
  if (info.base_branch.empty()) {
    info.base_branch = "HEAD";
  }
  return info;
}

std::optional<session::SessionWorktree> create_worktree(
    const std::string& session_id,
    const std::filesystem::path& source_path,
    exec::IProcessRunner& runner,
    std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();

  const RepositoryInfo repo = detect_repository(source_path, runner);
  if (!repo.is_repository) {
    *target_error = repo.error.empty()
                        ? "not a git repository: " +
                              platform::path_to_utf8(source_path)
                        : repo.error;
    return std::nullopt;
  }

  const std::string safe_id = sanitize_component(session_id);
  const std::filesystem::path worktree_path =
      repo.repo_root / ".worktrees" / safe_id;
  if (std::filesystem::exists(worktree_path)) {
    *target_error =
        "worktree path already exists: " + platform::path_to_utf8(worktree_path);
    return std::nullopt;
  }

  std::string branch = "wt/" + safe_id;
  if (branch_exists(repo.repo_root, branch, runner)) {
    const std::string stamp = compact_timestamp();
    branch = "wt/" + safe_id + "-" + stamp;
    int suffix = 1;
    while (branch_exists(repo.repo_root, branch, runner)) {
      branch = "wt/" + safe_id + "-" + stamp + "-" + std::to_string(suffix++);
      if (suffix > 100) {
        *target_error = "unable to allocate a unique worktree branch name";
        return std::nullopt;
      }
    }
  }

  ensure_worktrees_excluded(repo.repo_root);
  std::error_code ec;
  std::filesystem::create_directories(worktree_path.parent_path(), ec);

  const std::string base = repo.base_branch.empty() ? "HEAD" : repo.base_branch;
  const auto added = run_git(
      runner, repo.repo_root,
      {"worktree", "add", "-b", branch, platform::path_to_utf8(worktree_path),
       base});
  if (!added.ok()) {
    *target_error = output_text(added);
    if (target_error->empty()) {
      *target_error = "git worktree add failed";
    }
    return std::nullopt;
  }

  session::SessionWorktree worktree;
  worktree.session_id = session_id;
  worktree.mode = "worktree";
  worktree.repo_root = platform::path_to_utf8(repo.repo_root);
  worktree.active_cwd = platform::path_to_utf8(worktree_path);
  worktree.worktree_path = platform::path_to_utf8(worktree_path);
  worktree.branch_name = branch;
  worktree.base_branch = base;
  worktree.status = "active";
  worktree.created_at = session::iso8601_now();
  return worktree;
}

WorktreeStatus worktree_status(const session::SessionWorktree& worktree,
                               exec::IProcessRunner& runner) {
  WorktreeStatus status;
  const std::filesystem::path path =
      platform::path_from_utf8(worktree.worktree_path);
  if (worktree.worktree_path.empty() || !directory_exists(path)) {
    status.error = "worktree directory not found: " + worktree.worktree_path;
    return status;
  }
  const auto result = run_git(runner, path, {"status", "--porcelain"});
  if (!result.ok()) {
    status.error = output_text(result);
    if (status.error.empty()) {
      status.error = "git status failed";
    }
    return status;
  }
  std::istringstream lines(result.std_out);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    status.changes.push_back(line);
  }
  status.changed_files = static_cast<int>(status.changes.size());
  status.dirty = status.changed_files > 0;
  return status;
}

namespace {

exec::ProcessResult run_git_with_input(exec::IProcessRunner& runner,
                                       const std::filesystem::path& working_directory,
                                       std::vector<std::string> args,
                                       std::string input) {
  exec::ProcessRequest request;
  request.argv.push_back("git");
  if (!working_directory.empty()) {
    request.argv.push_back("-C");
    request.argv.push_back(platform::path_to_utf8(working_directory));
    request.working_directory = working_directory;
  }
  for (auto& arg : args) {
    request.argv.push_back(std::move(arg));
  }
  request.stdin_data = std::move(input);
  request.close_stdin = true;
  request.timeout_ms = 30000;
  request.create_no_window = true;
  return runner.run(request);
}

bool remove_worktree_force(const std::filesystem::path& repo,
                           const std::filesystem::path& path,
                           exec::IProcessRunner& runner,
                           std::string* error) {
  if (directory_exists(path)) {
    const auto removed = run_git(
        runner, repo,
        {"worktree", "remove", "--force", platform::path_to_utf8(path)});
    if (!removed.ok()) {
      if (error != nullptr) {
        *error = output_text(removed);
        if (error->empty()) {
          *error = "git worktree remove failed";
        }
      }
      return false;
    }
  }
  run_git(runner, repo, {"worktree", "prune"});
  return true;
}

bool auto_commit_worktree(const session::SessionWorktree& worktree,
                          const std::filesystem::path& path,
                          exec::IProcessRunner& runner,
                          const std::string& message,
                          std::string* error) {
  const auto staged = run_git(runner, path, {"add", "-A"});
  if (!staged.ok()) {
    *error = output_text(staged);
    return false;
  }
  const auto committed = run_git(runner, path, {"commit", "-m", message});
  if (!committed.ok()) {
    *error = output_text(committed);
    if (error->empty()) {
      *error = "failed to commit worktree changes";
    }
    return false;
  }
  return true;
}

}  // namespace

std::optional<session::SessionWorktree> attach_worktree(
    const std::string& session_id,
    const std::filesystem::path& source_path,
    exec::IProcessRunner& runner,
    bool carry_changes,
    std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  const RepositoryInfo repo = detect_repository(source_path, runner);
  if (!repo.is_repository) {
    *target_error = repo.error.empty()
                        ? "not a git repository: " +
                              platform::path_to_utf8(source_path)
                        : repo.error;
    return std::nullopt;
  }

  bool stashed = false;
  if (carry_changes) {
    const auto status = run_git(runner, repo.repo_root, {"status", "--porcelain"});
    if (!status.ok()) {
      *target_error = output_text(status);
      return std::nullopt;
    }
    if (!trim(status.std_out).empty()) {
      const auto stash = run_git(
          runner, repo.repo_root,
          {"stash", "push", "--include-untracked", "-m",
           "kantoku pre-worktree " + session_id});
      if (!stash.ok()) {
        *target_error = output_text(stash);
        return std::nullopt;
      }
      stashed = true;
    }
  }

  auto worktree = create_worktree(session_id, repo.repo_root, runner, target_error);
  if (!worktree.has_value()) {
    if (stashed) {
      run_git(runner, repo.repo_root, {"stash", "pop"});
    }
    return std::nullopt;
  }

  if (stashed) {
    const std::filesystem::path worktree_path =
        platform::path_from_utf8(worktree->worktree_path);
    const auto popped =
        run_git(runner, worktree_path, {"stash", "pop"});
    if (!popped.ok()) {
      *target_error = output_text(popped);
      if (target_error->empty()) {
        *target_error = "failed to pop stashed changes into the worktree";
      }
      // Keep the stash intact for the user; remove only the fresh worktree.
      remove_worktree_force(repo.repo_root, worktree_path, runner, nullptr);
      run_git(runner, repo.repo_root, {"branch", "-D", worktree->branch_name});
      return std::nullopt;
    }
  }
  return worktree;
}

bool detach_worktree(const session::SessionWorktree& worktree,
                     exec::IProcessRunner& runner,
                     const std::string& raw_strategy,
                     const std::string& message,
                     bool* branch_deleted,
                     bool* auto_committed,
                     std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (branch_deleted != nullptr) {
    *branch_deleted = false;
  }
  if (auto_committed != nullptr) {
    *auto_committed = false;
  }

  std::string strategy = raw_strategy;
  if (strategy == "keep-branch") {
    strategy = "keep";
  }
  if (strategy != "merge" && strategy != "transfer" &&
      strategy != "keep" && strategy != "discard") {
    *target_error =
        "strategy must be merge, transfer, keep, or discard";
    return false;
  }
  if (worktree.worktree_path.empty() || worktree.repo_root.empty()) {
    *target_error = "worktree metadata is incomplete";
    return false;
  }
  const std::filesystem::path path =
      platform::path_from_utf8(worktree.worktree_path);
  const std::filesystem::path repo =
      platform::path_from_utf8(worktree.repo_root);

  if (strategy != "discard" && directory_exists(path)) {
    const WorktreeStatus status = worktree_status(worktree, runner);
    if (!status.error.empty()) {
      *target_error = status.error;
      return false;
    }
    if (status.dirty && (strategy == "merge" || strategy == "keep")) {
      const std::string commit_message =
          message.empty() ? "Kantoku session " + worktree.session_id : message;
      if (!auto_commit_worktree(worktree, path, runner, commit_message,
                                target_error)) {
        return false;
      }
      if (auto_committed != nullptr) {
        *auto_committed = true;
      }
    }
  }

  if (strategy == "merge") {
    const auto parent_status = run_git(runner, repo, {"status", "--porcelain"});
    if (!parent_status.ok()) {
      *target_error = output_text(parent_status);
      return false;
    }
    if (!trim(parent_status.std_out).empty()) {
      *target_error =
          "parent repository has uncommitted changes; commit or stash them first";
      return false;
    }
    if (!worktree.base_branch.empty() && worktree.base_branch != "HEAD") {
      const auto branch =
          run_git(runner, repo, {"rev-parse", "--abbrev-ref", "HEAD"});
      const std::string current = branch.ok() ? trim(branch.std_out) : "";
      if (current == "HEAD") {
        // The repository was created from a detached base commit.
        const auto head = run_git(runner, repo, {"rev-parse", "HEAD"});
        const std::string head_sha = head.ok() ? trim(head.std_out) : "";
        if (!head_sha.empty() && head_sha != worktree.base_branch) {
          *target_error = "parent repository is detached at '" + head_sha +
                          "', expected base commit '" +
                          worktree.base_branch + "'";
          return false;
        }
      } else if (!current.empty() && current != worktree.base_branch) {
        *target_error = "parent repository is on branch '" + current +
                        "', expected '" + worktree.base_branch + "'";
        return false;
      }
    }
    const auto merged =
        run_git(runner, repo, {"merge", "--no-edit", worktree.branch_name});
    if (!merged.ok()) {
      run_git(runner, repo, {"merge", "--abort"});
      *target_error = output_text(merged);
      if (target_error->empty()) {
        *target_error = "failed to merge worktree branch into parent";
      }
      return false;
    }
    if (!remove_worktree_force(repo, path, runner, target_error)) {
      return false;
    }
    if (!worktree.branch_name.empty()) {
      const auto deleted =
          run_git(runner, repo, {"branch", "-d", worktree.branch_name});
      if (branch_deleted != nullptr) {
        *branch_deleted = deleted.ok();
      }
    }
    return true;
  }

  if (strategy == "keep") {
    return remove_worktree_force(repo, path, runner, target_error);
  }

  if (strategy == "discard") {
    if (!remove_worktree_force(repo, path, runner, target_error)) {
      return false;
    }
    if (!worktree.branch_name.empty()) {
      const auto deleted =
          run_git(runner, repo, {"branch", "-D", worktree.branch_name});
      if (branch_deleted != nullptr) {
        *branch_deleted = deleted.ok();
      }
    }
    return true;
  }

  // transfer: apply every change from the branch point (committed and
  // uncommitted, including new files) onto the parent checkout's worktree.
  if (directory_exists(path)) {
    const std::string base = worktree.base_branch.empty()
                                 ? std::string("HEAD")
                                 : worktree.base_branch;
    std::string base_ref = base;
    const auto merge_base =
        run_git(runner, path, {"merge-base", base, "HEAD"});
    if (merge_base.ok() && !trim(merge_base.std_out).empty()) {
      base_ref = trim(merge_base.std_out);
    }
    run_git(runner, path, {"add", "-N", "."});
    const auto diff =
        run_git(runner, path, {"diff", "--binary", base_ref});
    if (!diff.ok()) {
      *target_error = output_text(diff);
      return false;
    }
    if (!diff.std_out.empty()) {
      const auto applied =
          run_git_with_input(runner, repo,
                             {"apply", "--binary", "--whitespace=nowarn", "-"},
                             diff.std_out);
      if (!applied.ok()) {
        *target_error = output_text(applied);
        if (target_error->empty()) {
          *target_error = "failed to apply worktree changes to parent repository";
        }
        return false;
      }
    }
    if (!remove_worktree_force(repo, path, runner, target_error)) {
      return false;
    }
    if (!worktree.branch_name.empty()) {
      const auto deleted =
          run_git(runner, repo, {"branch", "-D", worktree.branch_name});
      if (branch_deleted != nullptr) {
        *branch_deleted = deleted.ok();
      }
    }
    return true;
  }
  return true;
}

bool close_worktree(const session::SessionWorktree& worktree,
                    exec::IProcessRunner& runner,
                    const std::string& action,
                    const std::string& commit_message,
                    bool* branch_deleted,
                    std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (branch_deleted != nullptr) {
    *branch_deleted = false;
  }

  const std::filesystem::path path =
      platform::path_from_utf8(worktree.worktree_path);
  const std::filesystem::path repo =
      platform::path_from_utf8(worktree.repo_root);
  if (worktree.worktree_path.empty() || worktree.repo_root.empty()) {
    *target_error = "worktree metadata is incomplete";
    return false;
  }

  if (directory_exists(path)) {
    const WorktreeStatus status = worktree_status(worktree, runner);
    if (!status.error.empty()) {
      *target_error = status.error;
      return false;
    }
    if (status.dirty) {
      if (action == "commit") {
        const auto staged = run_git(runner, path, {"add", "-A"});
        if (!staged.ok()) {
          *target_error = output_text(staged);
          return false;
        }
        const std::string message =
            commit_message.empty() ? "Kantoku session " + worktree.session_id
                                   : commit_message;
        const auto committed =
            run_git(runner, path, {"commit", "-m", message});
        if (!committed.ok()) {
          *target_error = output_text(committed);
          return false;
        }
      } else if (action == "stash") {
        const std::string message =
            commit_message.empty() ? "kantoku " + worktree.session_id
                                   : commit_message;
        const auto stashed = run_git(
            runner, path,
            {"stash", "push", "--include-untracked", "-m", message});
        if (!stashed.ok()) {
          *target_error = output_text(stashed);
          return false;
        }
      } else if (action == "discard") {
        const auto reset = run_git(runner, path, {"reset", "--hard", "HEAD"});
        if (!reset.ok()) {
          *target_error = output_text(reset);
          return false;
        }
        const auto cleaned = run_git(runner, path, {"clean", "-fd"});
        if (!cleaned.ok()) {
          *target_error = output_text(cleaned);
          return false;
        }
      } else {
        *target_error =
            "worktree has uncommitted changes; choose commit, stash, or discard";
        return false;
      }
    }
    const auto removed = run_git(
        runner, repo,
        {"worktree", "remove", "--force",
         platform::path_to_utf8(path)});
    if (!removed.ok()) {
      *target_error = output_text(removed);
      if (target_error->empty()) {
        *target_error = "git worktree remove failed";
      }
      return false;
    }
  }

  run_git(runner, repo, {"worktree", "prune"});
  if (!worktree.branch_name.empty()) {
    const auto deleted =
        run_git(runner, repo, {"branch", "-d", worktree.branch_name});
    if (branch_deleted != nullptr) {
      *branch_deleted = deleted.ok();
    }
  }
  return true;
}

std::vector<OrphanWorktree> find_orphan_worktrees(
    const std::filesystem::path& data_dir,
    const std::filesystem::path& workspace,
    exec::IProcessRunner& runner) {
  std::vector<OrphanWorktree> orphans;
  std::set<std::string> active_paths;
  std::set<std::string> repo_keys;
  std::vector<std::filesystem::path> repos;

  const auto add_repo = [&](const std::string& raw) {
    if (raw.empty()) {
      return;
    }
    const std::string key = normalized_key(raw);
    if (key.empty() || !repo_keys.insert(key).second) {
      return;
    }
    repos.push_back(platform::path_from_utf8(raw));
  };

  const auto add_session_header = [&](const nlohmann::json& value) {
    if (!value.is_object()) {
      return;
    }
    const session::SessionHeader header = session::SessionHeader::from_json(value);
    if (!header.worktree.has_value()) {
      return;
    }
    add_repo(header.worktree->repo_root);
    if (header.worktree->status == "active" &&
        !header.worktree->worktree_path.empty()) {
      active_paths.insert(normalized_key(header.worktree->worktree_path));
    }
  };

  const std::filesystem::path sessions_dir =
      session::sessions_directory(data_dir);
  std::error_code ec;
  if (std::filesystem::is_directory(sessions_dir, ec)) {
    for (const auto& entry :
         std::filesystem::directory_iterator(sessions_dir, ec)) {
      if (ec) {
        break;
      }
      std::error_code item_ec;
      if (!entry.is_regular_file(item_ec) || item_ec ||
          entry.path().extension() != ".jsonl") {
        continue;
      }
      std::ifstream in(entry.path(), std::ios::binary);
      std::string first_line;
      if (!in || !std::getline(in, first_line)) {
        continue;
      }
      const auto parsed = nlohmann::json::parse(first_line, nullptr, false);
      if (!parsed.is_discarded()) {
        add_session_header(parsed);
      }
    }
  }

  if (!workspace.empty()) {
    const RepositoryInfo workspace_repo = detect_repository(workspace, runner);
    if (workspace_repo.is_repository) {
      add_repo(platform::path_to_utf8(workspace_repo.repo_root));
    }
  }

  std::set<std::string> seen;
  for (const auto& repo : repos) {
    const auto listed =
        run_git(runner, repo, {"worktree", "list", "--porcelain"});
    if (!listed.ok()) {
      continue;
    }
    std::filesystem::path base = repo / ".worktrees";
    std::istringstream blocks(listed.std_out);
    std::string line;
    std::string worktree_path;
    std::string branch_name;
    const auto flush = [&]() {
      if (worktree_path.empty()) {
        return;
      }
      const std::filesystem::path candidate =
          platform::path_from_utf8(worktree_path);
      if (path_is_under(candidate, base)) {
        const std::string key = normalized_key(worktree_path);
        if (!active_paths.count(key) && seen.insert(key).second) {
          OrphanWorktree orphan;
          orphan.repo_root = platform::path_to_utf8(repo);
          orphan.worktree_path =
              platform::path_to_utf8(candidate.lexically_normal());
          orphan.branch_name = branch_name;
          orphans.push_back(std::move(orphan));
        }
      }
      worktree_path.clear();
      branch_name.clear();
    };
    while (std::getline(blocks, line)) {
      line = trim(line);
      if (line.empty()) {
        flush();
        continue;
      }
      if (line.rfind("worktree ", 0) == 0) {
        worktree_path = trim(line.substr(9));
      } else if (line.rfind("branch ", 0) == 0) {
        branch_name = trim(line.substr(7));
        const std::string prefix = "refs/heads/";
        if (branch_name.rfind(prefix, 0) == 0) {
          branch_name = branch_name.substr(prefix.size());
        }
      }
    }
    flush();
  }
  return orphans;
}

bool prune_worktrees(const std::vector<OrphanWorktree>& orphans,
                     exec::IProcessRunner& runner,
                     std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  bool ok = true;
  std::set<std::string> repos_pruned;
  for (const auto& orphan : orphans) {
    if (orphan.repo_root.empty() || orphan.worktree_path.empty()) {
      if (target_error->empty()) {
        *target_error = "orphan worktree entry is missing repo_root or worktree_path";
      }
      ok = false;
      continue;
    }
    const std::filesystem::path repo =
        platform::path_from_utf8(orphan.repo_root);
    const std::filesystem::path path =
        platform::path_from_utf8(orphan.worktree_path);
    const std::filesystem::path base = repo / ".worktrees";
    if (!path_is_under(path, base) ||
        normalized_key(platform::path_to_utf8(path)) ==
            normalized_key(platform::path_to_utf8(base))) {
      if (target_error->empty()) {
        *target_error =
            "refusing to prune worktree outside " +
            platform::path_to_utf8(base) + ": " + orphan.worktree_path;
      }
      ok = false;
      continue;
    }
    if (directory_exists(path)) {
      const auto removed = run_git(
          runner, repo,
          {"worktree", "remove", "--force", orphan.worktree_path});
      if (!removed.ok()) {
        if (target_error->empty()) {
          *target_error = output_text(removed);
        }
        ok = false;
        continue;
      }
    }
    if (!orphan.branch_name.empty() &&
        orphan.branch_name.rfind("wt/", 0) == 0) {
      run_git(runner, repo, {"branch", "-D", orphan.branch_name});
    }
    repos_pruned.insert(orphan.repo_root);
  }
  for (const auto& raw_repo : repos_pruned) {
    const std::filesystem::path repo = platform::path_from_utf8(raw_repo);
    const auto pruned = run_git(runner, repo, {"worktree", "prune"});
    if (!pruned.ok()) {
      if (target_error->empty()) {
        *target_error = output_text(pruned);
      }
      ok = false;
    }
  }
  return ok;
}

}  // namespace kantoku::git
