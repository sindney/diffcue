// git/git_adapter.h — git CLI wrapper (tasks 5.2-5.4). No libgit2.
#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "git/git_status.h"

namespace diffcue::git {

// List changed files (tracked + untracked) under the open folder. Paths are
// relative to `root`. Returns an empty list on error.
//
// If `cancel` is non-null and becomes true, the git subprocess is killed
// and the function returns early (possibly with partial/empty results).
std::vector<GitEntry> list_changes(const std::filesystem::path& root,
                                   const std::atomic<bool>* cancel = nullptr);

struct Commit {
    std::string id;
    std::string first_parent;
    std::string date;
    std::string author;
    std::string subject;
};

// Read up to `limit` commits reachable from `tip` (HEAD or a previously
// returned commit ID). An unborn HEAD returns an empty list.
std::vector<Commit> list_history(const std::filesystem::path& root,
                                 std::string_view tip, size_t offset, size_t limit,
                                 const std::atomic<bool>* cancel = nullptr);

// Compare a commit to its first parent, or to the empty tree for a root
// commit. A successful empty diff is distinct from a Git error.
std::optional<std::vector<GitEntry>> list_commit_changes(
    const std::filesystem::path& root, const Commit& commit,
    const std::atomic<bool>* cancel = nullptr);

// Read a blob from an immutable commit (not the index or working tree).
std::string read_commit_blob(const std::filesystem::path& root,
                             std::string_view commit_id,
                             const std::filesystem::path& relpath);

// Read the HEAD version of `relpath`.
// Returns empty string if the file is untracked (no HEAD version) or on
// error. Cached per session so repeated opens of the same file are cheap.
std::string read_blob_old(const std::filesystem::path& root,
                          const std::filesystem::path& relpath);

// Read the working-tree version of `relpath` directly via std::ifstream.
// Returns empty string on read failure.
std::string read_blob_new(const std::filesystem::path& root,
                          const std::filesystem::path& relpath);

// Probe whether `git` is on PATH and runnable. Used by the startup check
// (task 5.5). Returns true if `git --version` exits 0.
bool git_available();

// Check if `root` is inside a git work tree.
bool is_repo(const std::filesystem::path& root);

// Clear the per-session HEAD-blob cache. Called when the folder changes.
void clear_blob_cache();

}  // namespace diffcue::git
