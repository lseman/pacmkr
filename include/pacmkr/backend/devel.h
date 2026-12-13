#pragma once

#include <optional>
#include <string>
#include <vector>
#include <set>

namespace pacmkr::devel {

/// A git source of a VCS package that follows upstream (not pinned to a commit).
struct GitSource {
    std::string url;  // plain URL, without the "git+" prefix, query or fragment
    std::string ref;  // "HEAD", "refs/heads/<branch>" or "refs/tags/<tag>"
    bool operator==(const GitSource&) const = default;
};

/// True for names that conventionally track a git branch ("foo-git").
bool is_git_package(const std::string& name);

/// Extract trackable git sources from .SRCINFO text. Sources pinned with
/// #commit= or using an unsafe URL or invalid concrete Git ref are skipped.
std::vector<GitSource> parse_git_sources(const std::string& srcinfo);

/// Resolve an exact ref from `git ls-remote` output, preferring the peeled
/// commit for tags. With no ref filter, return the first valid object id.
std::optional<std::string> parse_ls_remote_head(const std::string& output, const std::string& ref = {});

struct Revision {
    GitSource source;
    std::string commit;
    bool operator==(const Revision&) const = default;
};
struct BuiltPackage {
    std::string name;
    std::vector<Revision> revisions;
};
bool valid_revision(const Revision& revision);

bool has_tracking(const std::string& name);
std::set<std::string> tracked_packages();

/// Check upstream against verified installed build revisions. An unknown
/// revision is due for rebuilding; merely observing upstream never writes state.
/// Call on the main thread with no active build scheduler or concurrent check.
/// During Git checks, SIGINT/SIGTERM stops queued work, terminates process
/// groups and throws cancelled_error after reaping children.
std::vector<std::string> find_updates(const std::vector<std::string>& candidates);

/// Commit only revisions captured from worktrees of successfully installed
/// archives. Performs no network access; build-only and failed installs must
/// not call this function. An empty revision list invalidates prior tracking
/// when an installed archive has no verifiable source receipt.
void record(const std::vector<BuiltPackage>& packages);

}  // namespace pacmkr::devel
