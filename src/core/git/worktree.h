#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/exec/process.h"
#include "core/session/session.h"

namespace kantoku::git {

struct RepositoryInfo {
  bool is_repository = false;
  std::filesystem::path repo_root;
  std::string base_branch;
  std::string error;
};

struct WorktreeStatus {
  bool dirty = false;
  int changed_files = 0;
  std::vector<std::string> changes;
  std::string error;
};

struct OrphanWorktree {
  std::string repo_root;
  std::string worktree_path;
  std::string branch_name;
};

// Resolves the parent git repository for `path` using
// `git rev-parse --show-toplevel`. Never throws.
RepositoryInfo detect_repository(const std::filesystem::path& path,
                                 exec::IProcessRunner& runner);

// Creates `<repo_root>/.worktrees/<session_id>` on a unique `wt/<session_id>`
// branch, starting from the repository's current branch/HEAD. Also records
// `.worktrees/` in `.git/info/exclude` so the parent checkout stays clean.
std::optional<session::SessionWorktree> create_worktree(
    const std::string& session_id,
    const std::filesystem::path& source_path,
    exec::IProcessRunner& runner,
    std::string* error = nullptr);

// Mid-session switch standard -> worktree. When `carry_changes` is true and
// the parent checkout is dirty, its changes are stashed, popped into the new
// worktree, and the parent checkout is left clean.
std::optional<session::SessionWorktree> attach_worktree(
    const std::string& session_id,
    const std::filesystem::path& source_path,
    exec::IProcessRunner& runner,
    bool carry_changes,
    std::string* error = nullptr);

// Runs `git status --porcelain` inside the worktree.
WorktreeStatus worktree_status(const session::SessionWorktree& worktree,
                               exec::IProcessRunner& runner);

// Mid-session switch worktree -> standard (also used by explicit close).
// Strategies:
//   merge    - auto-commit dirty changes, merge branch into base_branch in the
//              parent checkout, then remove worktree and branch.
//   transfer - apply all changes since the branch point (including untracked
//              and binary files) onto the parent checkout's working tree.
//   keep     - auto-commit dirty changes if needed, remove worktree, keep
//              branch for later PR/merge.
//   discard  - remove worktree and force-delete branch.
bool detach_worktree(const session::SessionWorktree& worktree,
                     exec::IProcessRunner& runner,
                     const std::string& strategy,
                     const std::string& message,
                     bool* branch_deleted,
                     bool* auto_committed,
                     std::string* error = nullptr);

// Handles uncommitted changes (`commit`, `stash`, `discard`, or empty when
// clean), removes the worktree, and deletes the branch when it is merged.
bool close_worktree(const session::SessionWorktree& worktree,
                    exec::IProcessRunner& runner,
                    const std::string& action,
                    const std::string& commit_message,
                    bool* branch_deleted,
                    std::string* error = nullptr);

// Reconciles `git worktree list --porcelain` for repositories referenced by
// session data with the active session worktrees. Returns worktrees under a
// repository's `.worktrees/` directory that no active session owns.
std::vector<OrphanWorktree> find_orphan_worktrees(
    const std::filesystem::path& data_dir,
    const std::filesystem::path& workspace,
    exec::IProcessRunner& runner);

// Removes the supplied orphan worktrees from git's worktree list (and their
// `wt/` branches when possible), then prunes stale git worktree metadata.
bool prune_worktrees(const std::vector<OrphanWorktree>& orphans,
                     exec::IProcessRunner& runner,
                     std::string* error = nullptr);

}  // namespace kantoku::git
