// tests/test_git_adapter.cpp — integration test for git_adapter (task 5.6).
//
// Creates a temp git repo fixture: init → commit → modify → add → delete →
// rename → untracked. Verifies list_changes() reports each status correctly.
#include "catch_amalgamated.hpp"
#include "git/git_adapter.h"
#include "platform/subprocess.h"

#include "temp_dir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

// Force-remove a directory tree, clearing read-only attributes on Windows
// (git's .git/ pack files are read-only and block std::filesystem::remove_all).
void remove_all_force(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return;
    for (auto& entry : std::filesystem::recursive_directory_iterator(p, ec)) {
        std::filesystem::permissions(entry.path(),
            std::filesystem::perms::owner_all | std::filesystem::perms::group_all,
            std::filesystem::perm_options::replace, ec);
    }
    std::filesystem::remove_all(p, ec);
}

void run_git(const std::filesystem::path& repo, const std::vector<std::string>& args) {
    std::vector<std::string> full = {"-C", repo.generic_u8string()};
    full.insert(full.end(), args.begin(), args.end());
    diffcue::platform::subprocess::run_capture("git", full);
}

void write_file(const std::filesystem::path& p, const std::string& content) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << content;
}

}  // namespace

TEST_CASE("git_adapter: list_changes on a temp repo fixture", "[git_adapter][integration]") {
    auto repo = std::filesystem::temp_directory_path() / "diffcue_git_test_repo";
    remove_all_force(repo);
    std::filesystem::create_directories(repo);
    // init + identity + initial commit.
    run_git(repo, {"init", "-q"});
    run_git(repo, {"config", "user.email", "test@diffcue.test"});
    run_git(repo, {"config", "user.name", "diffcue test"});
    write_file(repo / "keep.cpp", "int a = 0;\n");
    run_git(repo, {"add", "keep.cpp"});
    run_git(repo, {"commit", "-q", "-m", "initial"});

    // modify (worktree change to a committed file)
    write_file(repo / "keep.cpp", "int a = 1;\n");

    // delete: commit a file, then remove it from the worktree.
    write_file(repo / "del.txt", "to be deleted\n");
    run_git(repo, {"add", "del.txt"});
    run_git(repo, {"commit", "-q", "-m", "stage del"});
    std::filesystem::remove(repo / "del.txt");

    // rename: commit a file, then `git mv` it (staged rename).
    write_file(repo / "old_name.h", "#pragma once\n");
    run_git(repo, {"add", "old_name.h"});
    run_git(repo, {"commit", "-q", "-m", "stage rename src"});
    run_git(repo, {"mv", "old_name.h", "new_name.h"});

    // add (staged, NOT committed — must come after all commits so it stays Added)
    write_file(repo / "new.cpp", "int b = 2;\n");
    run_git(repo, {"add", "new.cpp"});

    // untracked (never staged)
    write_file(repo / "untracked.md", "# hi\n");

    // staged-add-then-delete: stage a new file, then remove it from the
    // working tree without updating the index. Git reports this as "AD"
    // (index: Added, worktree: Deleted). diffcue should classify it as
    // Deleted — the file is gone from disk.
    write_file(repo / "ghost.cpp", "int g = 0;\n");
    run_git(repo, {"add", "ghost.cpp"});
    std::filesystem::remove(repo / "ghost.cpp");

    // list_changes should report all of the above.
    auto entries = diffcue::git::list_changes(repo);
    REQUIRE_FALSE(entries.empty());

    // Verify each expected file appears.
    auto find = [&](const std::string& path) -> const diffcue::git::GitEntry* {
        for (const auto& e : entries) {
            if (e.relpath.generic_string() == path) return &e;
        }
        return nullptr;
    };

    const auto* modified = find("keep.cpp");
    REQUIRE(modified != nullptr);
    REQUIRE(modified->status == diffcue::git::FileStatus::Modified);

    const auto* added = find("new.cpp");
    REQUIRE(added != nullptr);

    const auto* deleted = find("del.txt");
    REQUIRE(deleted != nullptr);
    REQUIRE(deleted->status == diffcue::git::FileStatus::Deleted);

    const auto* renamed = find("new_name.h");
    REQUIRE(renamed != nullptr);
    REQUIRE(renamed->status == diffcue::git::FileStatus::Renamed);
    REQUIRE(renamed->renamed_from.has_value());

    const auto* untracked = find("untracked.md");
    REQUIRE(untracked != nullptr);
    REQUIRE(untracked->status == diffcue::git::FileStatus::Untracked);

    // The staged-add-then-delete file must be classified as Deleted
    // (not Added), since it no longer exists on disk.
    const auto* ghost = find("ghost.cpp");
    REQUIRE(ghost != nullptr);
    REQUIRE(ghost->status == diffcue::git::FileStatus::Deleted);

    diffcue::git::clear_blob_cache();
    remove_all_force(repo);
}

TEST_CASE("git_adapter: history pages and immutable commit diffs", "[git_adapter][integration]") {
    using namespace diffcue::git;
    namespace fs = std::filesystem;
    TestTempDir fixture(u8"diffcue 历史 fixture");
    const auto& repo = fixture.path;
    fs::create_directory(repo / "nested");
    run_git(repo, {"init", "-q"});
    run_git(repo, {"config", "user.email", "test@diffcue.test"});
    run_git(repo, {"config", "user.name", u8"审阅者"});
    run_git(repo, {"config", "commit.gpgSign", "false"});
    run_git(repo, {"config", "core.autocrlf", "false"});
    REQUIRE(list_history(repo, "HEAD", 0, 10).empty());

    auto old_name = fs::u8path(u8"nested/旧 名.txt");
    auto new_name = fs::u8path(u8"nested/新 名.txt");
    const std::string content = u8"中文字符，测试𠮷。\n";
    write_file(repo / old_name, content);
    write_file(repo / "deleted.txt", "delete me\n");
    write_file(repo / "modified.txt", "before\n");
    run_git(repo, {"add", "."});
    run_git(repo, {"commit", "-qm", u8"初始提交"});
    auto initial = list_history(repo, "HEAD", 0, 10);
    REQUIRE(initial.size() == 1);
    CHECK(initial[0].first_parent.empty());
    CHECK(initial[0].subject == u8"初始提交");
    CHECK(initial[0].author == u8"审阅者");
    auto root_changes = list_commit_changes(repo, initial[0]);
    REQUIRE(root_changes);
    REQUIRE(root_changes->size() == 3);
    for (const auto& e : *root_changes) CHECK(e.status == FileStatus::Added);

    fs::rename(repo / old_name, repo / new_name);
    fs::remove(repo / "deleted.txt");
    write_file(repo / "added.txt", "added\n");
    write_file(repo / "modified.txt", "committed\n");
    run_git(repo, {"add", "-A"});
    run_git(repo, {"commit", "-qm", u8"更新文件"});
    auto head = list_history(repo, "HEAD", 0, 1);
    REQUIRE(head.size() == 1);
    CHECK(head[0].first_parent == initial[0].id);
    auto older = list_history(repo, head[0].id, 1, 1);
    REQUIRE(older.size() == 1);
    CHECK(older[0].id == initial[0].id);

    // Neither staged nor unstaged work may leak into a commit review.
    write_file(repo / "modified.txt", "staged\n");
    run_git(repo, {"add", "modified.txt"});
    write_file(repo / "modified.txt", "working tree\n");
    auto changes = list_commit_changes(repo, head[0]);
    REQUIRE(changes);
    REQUIRE(changes->size() == 4);
    auto has = [&](const fs::path& path, FileStatus status) {
        return std::any_of(changes->begin(), changes->end(), [&](const GitEntry& e) {
            return e.relpath == path && e.status == status;
        });
    };
    CHECK(has("added.txt", FileStatus::Added));
    CHECK(has("deleted.txt", FileStatus::Deleted));
    CHECK(has("modified.txt", FileStatus::Modified));
    CHECK(has(new_name, FileStatus::Renamed));
    for (const auto& e : *changes) if (e.relpath == new_name) CHECK(e.renamed_from == old_name);
    CHECK(read_commit_blob(repo, initial[0].id, old_name) == content);
    CHECK(read_commit_blob(repo, head[0].id, new_name) == content);
    CHECK(read_commit_blob(repo, head[0].id, "modified.txt") == "committed\n");
    CHECK(read_commit_blob(repo, head[0].id, "deleted.txt").empty());
    CHECK(read_blob_new(repo, "modified.txt") == "working tree\n");
    auto nested = list_commit_changes(repo / "nested", head[0]);
    REQUIRE(nested);
    REQUIRE(nested->size() == 1);
    CHECK(nested->front().relpath == new_name.filename());
    CHECK(read_commit_blob(repo / "nested", head[0].id, new_name.filename()) == content);
}
