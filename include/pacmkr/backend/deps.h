#pragma once

#include <string>
#include <vector>
#include <map>
#include <optional>
#include <future>
#include <filesystem>
#include <functional>

#include "pacmkr/backend/aur.h"

namespace pacmkr::deps {

/// What kind of dependency this is.
enum class DepKind { Runtime, Make, Check, Opt };

/// Where a dependency is satisfied from.
enum class DepSource { Installed, Official, Aur };

/// A single resolved dependency edge.
struct ResolvedDep {
    std::string name;
    DepKind kind;
    DepSource source;
    std::optional<std::vector<std::string>> satisfied_by_provides;
};

/// Metadata for a package node in the build graph.
struct BuildNode {
    std::string name;
    std::vector<std::string> aur_deps;          // AUR deps to build
    std::vector<ResolvedDep> non_aur_deps;      // Official/installed deps
    aur::AurPackageInfo info;                   // Full AUR metadata
};

/// Parallel build groups: packages that can be built simultaneously.
struct BuildGroup {
    std::vector<std::string> packages;  // Packages in this group
    int level;                          // Depth in dependency graph (0 = no deps)
};

/// The complete resolved dependency graph.
struct DepGraph {
    std::map<std::string, BuildNode> nodes;     // All nodes by name
    std::vector<std::string> build_order;       // Topologically sorted
    std::vector<ResolvedDep> satisfied_deps;    // Non-AUR deps (satisfied)
    struct Conflict { std::string conflicting, by, reason; };
    std::vector<Conflict> conflicts;

    // Parallel build support
    std::vector<BuildGroup> parallel_groups;    // Groups of packages that can build in parallel
    std::map<std::string, std::string> targets; // requested root expression -> actual package name
    // Raw dependency expression -> selected AUR package name; a bare-name
    // alias is also present when all constraints use the same provider.
    std::map<std::string, std::string> providers;

    int aur_count() const { return static_cast<int>(build_order.size()); }
    void print_plan(const std::vector<std::string>& roots) const;
};

/// Compare two Arch Linux package versions.
/// Returns: -1 if a < b, 0 if a == b, 1 if a > b
int compare_versions(const std::string& a, const std::string& b);

bool satisfies(const aur::AurPackageInfo& package, const std::string& requirement);

struct ProviderPolicy {
    std::map<std::string, std::string> choices;
    std::function<std::string(const std::string&, const std::vector<aur::AurPackageInfo>&)> select;
    std::function<std::optional<std::string>(const std::string&)> installed;
    std::function<std::optional<std::string>(const std::string&)> official;
};

/// Resolve all dependencies for root packages.
DepGraph resolve(const std::vector<std::string>& roots,
                 bool include_makedeps = true,
                 bool include_checkdeps = true,
                 bool include_optdeps = false,
                 const ProviderPolicy& policy = {});

/// Detect installed AUR packages that have updates available.
struct OutOfDatePkg {
    std::string name;
    std::string installed_version;
    std::string aur_version;
    std::string desc;
    std::string maintainer{};                         // current AUR maintainer ("" if unknown)
    std::optional<std::string> previous_maintainer{}; // set when it differs from the trusted one
};

std::vector<OutOfDatePkg> detect_out_of_date();

/// Remember the current maintainers of the given packages as trusted.
/// Call after an upgrade succeeded so a warning is not lost if the user aborts.
void commit_maintainers(const std::vector<OutOfDatePkg>& packages);

/// Begin an out-of-date detection: the libalpm reads run synchronously (so the
/// caller may safely start a transaction afterwards), while the AUR network
/// query and version comparison run on the returned future. This lets an
/// upgrade overlap the AUR check with the repository transaction.
std::future<std::vector<OutOfDatePkg>> detect_out_of_date_async(bool refresh = false);

/// Extract the package name from a dependency spec (strips version constraints).
std::string parse_dep_spec(const std::string& spec);

/// Check if a package name looks like a dev/VCS package (-git, -dev, etc.)
bool is_dev_package(const std::string& pkgname);

/// Print the upgrade plan.
void print_upgrade_plan(const std::vector<OutOfDatePkg>& ootd);

} // namespace pacmkr::deps
