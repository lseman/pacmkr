#include "pacmkr/backend/deps.h"
#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/dep_graph.h"
#include "pacmkr/core/error.h"
#include "pacmkr/app/terminal.h"

#include <chrono>
#include <cctype>
#include <cstdlib>
#include <future>
#include <iostream>
#include <queue>
#include <set>
#include <sstream>
#include <fstream>

#include "pacmkr/core/maintainer_watch.h"

namespace pacmkr::deps {

// ─── Public API ──────────────────────────────────────────────────────

bool is_dev_package(const std::string& pkgname) {
    static const char* suffixes[] = {"-git", "-svn", "-hg", "-bzr", "-cvs", "-darcs"};
    for (auto* suffix : suffixes) {
        if (pkgname.size() > strlen(suffix) &&
            pkgname.substr(pkgname.size() - strlen(suffix)) == suffix) {
            return true;
        }
    }
    return false;
}

int compare_versions(const std::string& a, const std::string& b) {
    // Delegate to libalpm's canonical comparison — the same routine pacman
    // uses to decide upgrades — so pacmkr never disagrees with pacman about
    // which version is newer.
    return alpm::vercmp(a, b);
}


namespace {

// Collect installed foreign packages (name + version). Must run on the thread
// that owns the libalpm handle, and before any transaction is started.
bool collect_foreign(std::vector<std::string>& names,
                     std::map<std::string, std::string>& versions) {
    std::vector<alpm::Package> foreign_packages;
    try {
        foreign_packages = alpm::get_foreign_packages();
    } catch (...) {
        return false; // alpm not available
    }
    for (const auto& pkg : foreign_packages) {
        names.push_back(pkg.name);
        versions[pkg.name] = pkg.version;
    }
    return true;
}

// Compare each pending update's maintainer with the trusted one and record any
// package seen for the first time. A changed maintainer is flagged on the
// update but NOT trusted until commit_maintainers() runs after a good upgrade.
void annotate_maintainers(const std::map<std::string, std::string>& current,
                          std::vector<OutOfDatePkg>& updates) {
    if (current.empty()) return;
    const auto path = maintainer::default_path();
    auto store = maintainer::load(path);
    bool dirty = false;
    for (const auto& [name, who] : current) {
        if (store.try_emplace(name, who).second) dirty = true;
    }
    for (auto& pkg : updates) {
        const auto it = current.find(pkg.name);
        if (it == current.end()) continue;
        pkg.maintainer = it->second;
        pkg.previous_maintainer = maintainer::changed_from(store, pkg.name, it->second);
    }
    if (dirty) maintainer::save(path, store);
}

// Given the pre-collected foreign set, work out which packages have an AUR
// update. Uses the on-disk cache when every name was checked recently and the
// caller did not ask for a refresh; otherwise query only uncertain names.
// Explicit refresh queries every name; successful outcomes are recorded for next time.
// This function touches no libalpm state, so it is safe to run on a worker
// thread while a transaction is in progress.
std::vector<OutOfDatePkg> resolve_out_of_date(
    const std::vector<std::string>& foreign_names,
    const std::map<std::string, std::string>& installed_versions,
    bool quiet, bool refresh) {
    std::vector<OutOfDatePkg> result;
    if (foreign_names.empty()) return result;

    auto maintainer_of = [](const nlohmann::json& obj) -> std::string {
        return obj.contains("Maintainer") && obj.at("Maintainer").is_string()
                   ? obj.at("Maintainer").get<std::string>()
                   : std::string{maintainer::kOrphan};
    };

    const auto version_of = [](const nlohmann::json& obj) -> std::string {
        const auto version = obj.find("Version");
        return version != obj.end() && version->is_string() ? version->get<std::string>() : std::string{};
    };

    auto description_of = [](const nlohmann::json& obj) -> std::string {
        return obj.contains("Description") && obj.at("Description").is_string()
                   ? obj.at("Description").get<std::string>() : std::string{};
    };

    // Fast path: every foreign package was checked against the AUR recently, so
    // trust the cache. A name checked recently but absent from the cache is
    // known to not be an AUR package (so, no update) rather than a cache miss.
    std::vector<std::string> pending;
    std::vector<OutOfDatePkg> cached;
    std::map<std::string, std::string> cached_maintainers;
    if (refresh) {
        pending = foreign_names;
    } else {
        for (const auto& name : foreign_names) {
            if (!aur_cache::checked_recently(name)) { pending.push_back(name); continue; }
            const auto entry = aur_cache::get(name);
            if (!entry) continue; // confirmed recent negative answer
            const auto version = version_of(*entry);
            if (version.empty()) { pending.push_back(name); continue; }
            cached_maintainers[name] = maintainer_of(*entry);
            if (compare_versions(version, installed_versions.at(name)) > 0) {
                cached.push_back({name, installed_versions.at(name), version,
                                  description_of(*entry), maintainer_of(*entry)});
            }
        }
    }
    if (pending.empty()) {
        if (!quiet) {
            std::cout << "==> Checked " << foreign_names.size()
                      << " foreign package(s) using cached AUR metadata\n";
        }
        annotate_maintainers(cached_maintainers, cached);
        return cached;
    }

    if (!quiet) {
        std::cout << "==> Checking " << pending.size() << " foreign package(s) against the AUR";
        if (pending.size() != foreign_names.size()) std::cout << " (" << foreign_names.size() - pending.size() << " cached)";
        std::cout << "..." << std::flush;
    }

    std::map<std::string, std::size_t> cached_positions;
    for (std::size_t i = 0; i < cached.size(); ++i) cached_positions.emplace(cached[i].name, i);
    std::map<std::string, std::string> aur_versions;
    std::map<std::string, std::string> aur_descs;
    auto aur_maintainers = std::move(cached_maintainers);
    const auto response = aur_rpc::info(pending);
    aur_cache::apply_info(response);
    std::set<std::string> failed_names;
    for (const auto& failure : response.failures)
        failed_names.insert(failure.names.begin(), failure.names.end());
    for (const auto& item : response.packages) {
        const auto name = item.at("Name").get<std::string>();
        aur_versions[name] = item.at("Version").get<std::string>();
        aur_maintainers[name] = maintainer_of(item);
        aur_descs[name] = description_of(item);
    }
    if (!quiet) std::cout << " done\n";

    if (!failed_names.empty()) {
        std::cerr << "warning: one or more AUR queries failed; "
                     "results for the affected packages fall back to cached metadata\n";
    }

    for (const auto& name : foreign_names) {
        const auto& installed_ver = installed_versions.at(name);
        if (installed_ver.empty()) continue;

        auto it = aur_versions.find(name);
        if (it != aur_versions.end() && !it->second.empty()) {
            if (compare_versions(it->second, installed_ver) > 0) {
                std::string desc;
                if (auto dit = aur_descs.find(name); dit != aur_descs.end()) desc = dit->second;
                result.push_back({name, installed_ver, it->second, desc});
            }
            continue;
        }

        // Reuse the completed cached decision without copying JSON or comparing
        // versions a second time. The cache snapshot owns its strings.
        if (const auto hit = cached_positions.find(name); hit != cached_positions.end()) {
            result.push_back(cached[hit->second]);
            continue;
        }
        // Only failed requests need a deferred cached fallback. Forced refresh
        // never prepares cached candidates on its successful path.
        if (failed_names.contains(name)) {
            if (const auto entry = aur_cache::get(name)) {
                const auto version = version_of(*entry);
                if (!version.empty() && compare_versions(version, installed_ver) > 0) {
                    const std::string desc = description_of(*entry);
                    result.push_back({name, installed_ver, version, desc});
                    aur_maintainers[name] = maintainer_of(*entry);
                }
            }
        }
    }

    annotate_maintainers(aur_maintainers, result);
    return result;
}

} // namespace

void commit_maintainers(const std::vector<OutOfDatePkg>& packages) {
    const auto path = maintainer::default_path();
    auto store = maintainer::load(path);
    bool dirty = false;
    for (const auto& pkg : packages) {
        if (pkg.maintainer.empty()) continue;
        auto& slot = store[pkg.name];
        if (slot != pkg.maintainer) { slot = pkg.maintainer; dirty = true; }
    }
    if (dirty) maintainer::save(path, store);
}

std::future<std::vector<OutOfDatePkg>> detect_out_of_date_async(bool refresh) {
    std::vector<std::string> foreign_names;
    std::map<std::string, std::string> installed_versions;
    const bool ok = collect_foreign(foreign_names, installed_versions);

    if (!ok || foreign_names.empty()) {
        std::promise<std::vector<OutOfDatePkg>> done;
        done.set_value({});
        return done.get_future();
    }

    return std::async(std::launch::async,
        [names = std::move(foreign_names),
         versions = std::move(installed_versions), refresh]() {
            return resolve_out_of_date(names, versions, /*quiet=*/true, refresh);
        });
}

std::vector<OutOfDatePkg> detect_out_of_date() {
    std::vector<std::string> foreign_names;
    std::map<std::string, std::string> installed_versions;
    if (!collect_foreign(foreign_names, installed_versions)) return {};
    return resolve_out_of_date(foreign_names, installed_versions, /*quiet=*/false, /*refresh=*/false);
}

void print_upgrade_plan(const std::vector<OutOfDatePkg>& ootd) {
    if (ootd.empty()) {
        return;
    }

    terminal::info(std::to_string(ootd.size()) + " package update(s) available");
    for (auto& pkg : ootd) {
        std::cout << "  " << pkg.name << " " << pkg.installed_version
                  << " → " << pkg.aur_version << "\n";
        if (pkg.previous_maintainer) {
            std::cout << "      warning: maintainer changed: " << *pkg.previous_maintainer
                      << " → " << pkg.maintainer << " — review the build files carefully\n";
        }
        if (!pkg.desc.empty()) {
            auto desc = pkg.desc;
            if (desc.size() > 60) desc = desc.substr(0, 57) + "...";
            std::cout << "      " << desc << "\n";
        }
    }
    std::cout << "\n";
}

void DepGraph::print_plan(const std::vector<std::string>& roots) const {
    std::set<std::string> root_packages;
    for (const auto& root : roots) {
        const auto selected = targets.find(root);
        root_packages.insert(selected == targets.end() ? root : selected->second);
    }
    terminal::success("Dependencies resolved");
    std::cout << "\n";

    if (!build_order.empty()) {
        // Show parallel build groups
        if (!parallel_groups.empty()) {
            std::cout << "Build plan (" << build_order.size() << " package(s), "
                      << parallel_groups.size() << " stage(s)):\n";
            for (size_t i = 0; i < parallel_groups.size(); ++i) {
                auto& group = parallel_groups[i];
                std::cout << "  Stage " << (i + 1) << ": ";
                for (size_t j = 0; j < group.packages.size(); ++j) {
                    if (j > 0) std::cout << ", ";
                    auto& name = group.packages[j];
                    bool is_root = root_packages.contains(name);
                    std::cout << name;
                    if (is_root) std::cout << " ★";
                }
                std::cout << "\n";
            }
        } else {
            std::cout << "Packages to build (" << build_order.size() << " total):\n";
            for (size_t i = 0; i < build_order.size(); ++i) {
                auto& name = build_order[i];
                bool is_root = root_packages.contains(name);
                std::cout << "  " << (i + 1) << ". " << name;
                if (is_root) std::cout << " ★";
                if (auto it = nodes.find(name); it != nodes.end()) {
                    auto desc = it->second.info.desc.value_or("");
                    if (!desc.empty()) {
                        if (desc.size() > 60) std::cout << " — " << desc.substr(0, 57) + "...";
                        else std::cout << " — " << desc;
                    }
                }
                std::cout << "\n";
            }
        }
    } else {
        terminal::success("No AUR packages to build");
    }

    if (!satisfied_deps.empty()) {
        std::cout << "\nSatisfied dependencies:\n";
        for (auto& dep : satisfied_deps) {
            std::string src;
            switch (dep.source) {
                case DepSource::Installed: src = "installed"; break;
                case DepSource::Official:  src = "official repo"; break;
                case DepSource::Aur:       src = "aur"; break;
            }
            std::cout << "  " << dep.name << " → " << src << "\n";
        }
    }

    std::cout << "\n";
}

} // namespace pacmkr::deps
