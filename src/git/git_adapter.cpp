// git/git_adapter.cpp — read Git status, history and blobs through the Git CLI.
#include "git/git_adapter.h"

#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

#include "platform/subprocess.h"

namespace diffcue::git {

namespace {

// Cache HEAD-blob contents per (root, relpath) for the session.
// Key is "<root>/<relpath>" in generic string form.
std::mutex g_blob_mutex;
std::unordered_map<std::string, std::string> g_blob_cache;

FileStatus parse_status_code(char x, char y) {
    // porcelain v1: XY where X=index, Y=worktree.
    // We collapse to a single display status.
    if (x == '?' && y == '?') return FileStatus::Untracked;
    // Worktree deletion takes precedence — if the file is gone from disk
    // (Y='D'), show it as Deleted regardless of what the index claims
    // (e.g. staged-as-added then deleted from disk → "AD" → Deleted).
    if (y == 'D') return FileStatus::Deleted;
    if (x == 'D') return FileStatus::Deleted;
    if (x == 'A' || y == 'A') return FileStatus::Added;
    if (x == 'R' || y == 'R') return FileStatus::Renamed;
    if (x == 'C' || y == 'C') return FileStatus::Renamed;  // copy → treat as rename-ish
    if (x == 'M' || y == 'M') return FileStatus::Modified;
    return FileStatus::Modified;  // any other change → modified
}

std::optional<std::string_view> take_field(std::string_view& out) {
    auto end = out.find('\0');
    if (end == std::string_view::npos) return std::nullopt;
    auto field = out.substr(0, end);
    out.remove_prefix(end + 1);
    return field;
}

bool is_object_id(std::string_view id) {
    return (id.size() == 40 || id.size() == 64) &&
        id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

}  // namespace

std::vector<GitEntry> list_changes(const std::filesystem::path& root,
                                   const std::atomic<bool>* cancel) {
    std::vector<GitEntry> entries;
    const auto raw = platform::subprocess::capture_stdout(
        "git", {"-C", root.generic_u8string(), "status", "--porcelain=v1", "-z", "-uall",
                "--", ".", ":(exclude).diffcue"}, cancel);
    if (!raw) return entries;

    if (raw->empty()) return entries;

    // Porcelain paths are repo-root relative even with a pathspec. Trim the
    // prefix so local and historical paths are both relative to the open folder.
    auto prefix = platform::subprocess::capture_stdout(
        "git", {"-C", root.generic_u8string(), "rev-parse", "--show-prefix"}, cancel);
    if (!prefix) return entries;
    if (!prefix->empty() && prefix->back() == '\n') prefix->pop_back();
    if (!prefix->empty() && prefix->back() == '\r') prefix->pop_back();

    // Porcelain -z gives the destination first, then the original name.
    std::string_view out = *raw;
    while (auto record = take_field(out)) {
        if (record->size() < 4 || (*record)[2] != ' ') break;
        char x = (*record)[0], y = (*record)[1];
        GitEntry e;
        e.status = parse_status_code(x, y);
        auto path = record->substr(3);
        if (x == 'R' || x == 'C' || y == 'R' || y == 'C') {
            auto old_path = take_field(out);
            if (!old_path) break;
            if (old_path->substr(0, prefix->size()) == *prefix) {
                e.renamed_from = std::filesystem::u8path(old_path->substr(prefix->size()));
            } else if (e.status == FileStatus::Renamed) {
                e.status = FileStatus::Added;
            }
        }
        if (path.substr(0, prefix->size()) != *prefix) continue;
        e.relpath = std::filesystem::u8path(path.substr(prefix->size()));
        entries.push_back(std::move(e));
    }
    return entries;
}

std::vector<Commit> list_history(const std::filesystem::path& root,
                                 std::string_view tip, size_t offset, size_t limit,
                                 const std::atomic<bool>* cancel) {
    std::vector<Commit> commits;
    if (tip != "HEAD" && !is_object_id(tip)) return commits;
    const auto raw = platform::subprocess::capture_stdout(
        "git", {"-C", root.generic_u8string(), "log", "-z", "--no-show-signature",
                "--no-notes", "--encoding=UTF-8", "--date=short",
                "--format=%H%x00%P%x00%ad%x00%an%x00%s",
                "--skip=" + std::to_string(offset), "--max-count=" + std::to_string(limit),
                std::string(tip), "--"}, cancel);
    if (!raw) return commits;

    std::string_view out = *raw;
    while (!out.empty()) {
        auto id = take_field(out);
        auto parents = take_field(out);
        auto date = take_field(out);
        auto author = take_field(out);
        auto subject = take_field(out);
        if (!id || !parents || !date || !author || !subject || !is_object_id(*id)) break;
        commits.push_back({std::string(*id), std::string(parents->substr(0, parents->find(' '))),
                           std::string(*date), std::string(*author), std::string(*subject)});
    }
    return commits;
}

std::optional<std::vector<GitEntry>> list_commit_changes(
    const std::filesystem::path& root, const Commit& commit, const std::atomic<bool>* cancel) {
    if (!is_object_id(commit.id) ||
        (!commit.first_parent.empty() && !is_object_id(commit.first_parent))) return std::nullopt;
    std::vector<std::string> args = {"-C", root.generic_u8string(), "diff-tree", "--relative",
        "-r", "--no-commit-id", "--name-status", "-z", "-M", "--ignore-submodules=none"};
    args.push_back(commit.first_parent.empty() ? "--root" : commit.first_parent);
    args.push_back(commit.id);
    args.push_back("--");
    const auto raw = platform::subprocess::capture_stdout("git", args, cancel);
    if (!raw) return std::nullopt;

    // diff-tree -z gives the original name first for renames/copies.
    std::vector<GitEntry> entries;
    std::string_view out = *raw;
    while (!out.empty()) {
        auto status = take_field(out);
        auto path = take_field(out);
        if (!status || status->empty() || !path || path->empty()) return std::nullopt;
        GitEntry e;
        e.status = parse_status_code(status->front(), ' ');
        if (e.status == FileStatus::Renamed) {
            e.renamed_from = std::filesystem::u8path(*path);
            path = take_field(out);
            if (!path || path->empty()) return std::nullopt;
        }
        e.relpath = std::filesystem::u8path(*path);
        entries.push_back(std::move(e));
    }
    return entries;
}

std::string read_commit_blob(const std::filesystem::path& root,
                             std::string_view commit_id,
                             const std::filesystem::path& relpath) {
    if (commit_id != "HEAD" && !is_object_id(commit_id)) return {};
    // `./` tells Git to resolve the path relative to -C, not the repo root.
    auto output = platform::subprocess::capture_stdout(
        "git", {"-C", root.generic_u8string(), "cat-file", "blob",
                std::string(commit_id) + ":./" + relpath.generic_u8string()});
    return std::move(output).value_or(std::string{});
}

std::string read_blob_old(const std::filesystem::path& root,
                          const std::filesystem::path& relpath) {
    const std::string key = (root / relpath).generic_u8string();
    {
        std::lock_guard<std::mutex> lk(g_blob_mutex);
        auto it = g_blob_cache.find(key);
        if (it != g_blob_cache.end()) return it->second;
    }

    std::string out = read_commit_blob(root, "HEAD", relpath);

    // Empty result is ambiguous (could be an empty file or a missing one);
    // we cache whatever git returned so we don't re-spawn.
    std::lock_guard<std::mutex> lk(g_blob_mutex);
    g_blob_cache[key] = out;
    return out;
}

std::string read_blob_new(const std::filesystem::path& root,
                          const std::filesystem::path& relpath) {
    const auto full = root / relpath;
    std::ifstream f(full, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool git_available() {
    return platform::subprocess::run_succeeds("git", {"--version"});
}

bool is_repo(const std::filesystem::path& root) {
    const auto out = platform::subprocess::capture_stdout(
        "git", {"-C", root.generic_u8string(), "rev-parse", "--is-inside-work-tree"});
    return out && (*out == "true\n" || *out == "true\r\n");
}

void clear_blob_cache() {
    std::lock_guard<std::mutex> lk(g_blob_mutex);
    g_blob_cache.clear();
}

}  // namespace diffcue::git
