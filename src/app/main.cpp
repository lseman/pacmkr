#include "pacmkr/app/cli.h"
#include "pacmkr/core/config.h"
#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/devel.h"
#include "pacmkr/backend/aur_review.h"
#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/deps.h"
#include "pacmkr/backend/dep_graph.h"
#include "pacmkr/backend/hybrid_search.h"
#include "pacmkr/core/optimize.h"
#include "pacmkr/app/operations.h"
#include "pacmkr/build/pkgbuild.h"
#include "pacmkr/build/build.h"
#include "pacmkr/build/scheduler.h"
#include "pacmkr/build/checkpoint.h"
#include "pacmkr/build/privileges.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"
#include "pacmkr/build/pgp.h"
#include "pacmkr/backend/remove.h"
#include "pacmkr/app/terminal.h"
#include "pacmkr/app/json_output.h"

#include <iostream>
#include <iomanip>
#include <filesystem>
#include <algorithm>
#include <map>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <sstream>
#include <fstream>
#include <thread>
#include <limits.h>
#include <unistd.h>

// JSON support — must come after forward-declaring headers.
#include "json.hpp"
using json = nlohmann::json;

using namespace pacmkr;

namespace {

int failure_status(const std::exception& exception) {
    const auto* problem = dynamic_cast<const error*>(&exception);
    const auto status = problem ? problem->exit_code() : 1;
    return status > 0 && status <= 255 ? status : 1;
}

/// Where recipes are cloned and reviewed. The default does not depend on the
/// working directory, so checkouts and review history are found again.
std::filesystem::path aur_checkout_dir(const cli::Cli& cli) {
    return std::filesystem::absolute(cli.aur_dir.empty()
        ? aur_cache::cache_path().parent_path() / "aur" : cli.aur_dir);
}

std::filesystem::path prepare_aur_package(const std::string& package,
                                          const std::filesystem::path& destination,
                                          const cli::Cli& cli) {
    const auto pkgbuild = aur::download_pkgbuild(package, destination);
    auto review = aur_review::inspect(pkgbuild.parent_path());
    if (!aur_review::confirm(review, cli.no_review)) {
        throw source_error("AUR commit was not approved: " + package);
    }
    if (!cli.no_review && !review.already_reviewed()) aur_review::mark_reviewed(review);
    return pkgbuild;
}

std::vector<std::string> prepare_aur_packages(const std::vector<std::string>& names,
                                             const std::filesystem::path& destination,
                                             const cli::Cli& cli) {
    const auto paths = aur::download_pkgbuilds(names, destination, static_cast<int>(cli.fetch_jobs));
    std::vector<std::string> directories;
    for (const auto& path : paths) {
        auto review = aur_review::inspect(path.parent_path());
        if (!aur_review::confirm(review, cli.no_review))
            throw source_error("AUR commit was not approved: " + path.parent_path().filename().string());
        if (!cli.no_review && !review.already_reviewed()) aur_review::mark_reviewed(review);
        directories.push_back(path.parent_path().string());
    }
    return directories;
}

bool is_ignored(const std::string& name, const cli::Cli& cli) {
    return alpm::upgrade_ignored(name, cli.ignore, cli.ignoregroup);
}

/// Drop held-back packages from a list of pending upgrades, saying so.
template <class Update>
void skip_ignored(std::vector<Update>& updates, std::string Update::*available, const cli::Cli& cli) {
    std::erase_if(updates, [&](const Update& update) {
        if (!is_ignored(update.name, cli)) return false;
        terminal::warning(update.name + ": ignoring package upgrade (" +
                          update.installed_version + " => " + update.*available + ")");
        return true;
    });
}

/// An upgrade must not rebuild a held-back package as another one's dependency.
void require_no_ignored_builds(const deps::DepGraph& graph, const cli::Cli& cli) {
    for (const auto& name : graph.build_order)
        if (is_ignored(name, cli))
            throw dependency_error("'" + name + "' is ignored, but this upgrade needs to rebuild it; "
                                   "stop ignoring it or also ignore the packages that require it");
}

/// With --devel, add installed git packages whose upstream moved since they
/// were built (checked via `git ls-remote`, no clone needed).
void append_devel_updates(std::vector<deps::OutOfDatePkg>& ootd, const cli::Cli& cli) {
    if (!cli.devel || cli.nodevel) return;
    std::vector<std::string> candidates;
    std::map<std::string, std::string> versions;
    const auto tracked = devel::tracked_packages();
    try {
        for (const auto& pkg : alpm::get_foreign_packages()) {
            if (!devel::is_git_package(pkg.name) && !tracked.contains(pkg.name)) continue;
            const bool pending = std::any_of(ootd.begin(), ootd.end(),
                [&](const deps::OutOfDatePkg& p) { return p.name == pkg.name; });
            if (pending) continue;
            candidates.push_back(pkg.name);
            versions[pkg.name] = pkg.version;
        }
    } catch (const std::exception&) {
        return;
    }
    if (candidates.empty()) return;
    terminal::info("Checking " + std::to_string(candidates.size()) + " git package(s) upstream");
    for (const auto& name : devel::find_updates(candidates)) {
        ootd.push_back({name, versions[name], "latest upstream", ""});
    }
}

// Forward declarations — functions defined later in this file
int run_upgrade(const cli::Cli& cli);
int run_upgrade_dry_run(const cli::Cli& cli);
int run_local_build(const cli::Cli& cli, const config::Config& config);
int run_aur_build(cli::Cli cli);

deps::ProviderPolicy provider_policy(const cli::Cli& cli) {
    deps::ProviderPolicy policy;
    policy.choices = cli.provider_choices;
    if (!cli.chroot.empty()) {
        const auto database = std::make_shared<alpm::ReadOnlyDatabase>((cli.chroot / "root").string(), cli.chroot_packages);
        policy.installed = [database](const auto& expression) { return database->local_satisfier(expression); };
        policy.official = [database](const auto& expression) { return database->sync_satisfier(expression); };
    }
    if (!cli.noconfirm && !cli.dry_run && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        policy.select = [](const std::string& requirement, const std::vector<aur::AurPackageInfo>& packages) {
            std::cout << "Providers for " << requirement << ":\n";
            for (std::size_t i = 0; i < packages.size(); ++i)
                std::cout << "  " << i + 1 << ") " << packages[i].name << " " << packages[i].version << "\n";
            std::cout << "Select provider [1-" << packages.size() << "]: " << std::flush;
            std::string answer;
            if (!std::getline(std::cin, answer)) throw dependency_error("provider selection cancelled");
            std::size_t consumed{};
            unsigned long selected{};
            try { selected = std::stoul(answer, &consumed); }
            catch (const std::exception&) { throw dependency_error("invalid provider selection"); }
            if (consumed != answer.size() || selected == 0 || selected > packages.size())
                throw dependency_error("invalid provider selection");
            return packages[selected - 1].name;
        };
    }
    return policy;
}
int run_sync_install(const cli::Cli& cli);
int run_search_menu(cli::Cli cli);
cli::Cli apply_user_config(cli::Cli cli, const config::UserConfig& cfg);

int reexec_with_sudo(int argc, char* argv[]) {
    char executable[PATH_MAX + 1]{};
    const auto length = readlink("/proc/self/exe", executable, PATH_MAX);
    const std::string program = length > 0
        ? std::string(executable, static_cast<std::size_t>(length))
        : std::string(argv[0]);

    std::vector<std::string> storage{"sudo", "--", program};
    for (int i = 1; i < argc; ++i) storage.emplace_back(argv[i]);
    std::vector<char*> arguments;
    arguments.reserve(storage.size() + 1);
    for (auto& value : storage) arguments.push_back(value.data());
    arguments.push_back(nullptr);

    terminal::info("Administrator privileges required; requesting authorization");
    execvp("sudo", arguments.data());
    std::cerr << "error: unable to start sudo: " << std::strerror(errno) << "\n";
    return 1;
}

class WorkingDirectoryGuard {
public:
    WorkingDirectoryGuard() : original_(std::filesystem::current_path()) {}
    ~WorkingDirectoryGuard() {
        std::error_code error;
        std::filesystem::current_path(original_, error);
    }
    WorkingDirectoryGuard(const WorkingDirectoryGuard&) = delete;
    WorkingDirectoryGuard& operator=(const WorkingDirectoryGuard&) = delete;
private:
    std::filesystem::path original_;
};

/// Human-readable byte count for package info output.
std::string human_size(unsigned long long bytes) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) { value /= 1024.0; ++unit; }
    std::ostringstream out;
    out << std::fixed << std::setprecision(unit == 0 ? 0 : 2) << value << " " << units[unit];
    return out.str();
}

/// Format a Unix timestamp the way pacman renders package dates.
std::string format_time(unsigned long long epoch) {
    if (!epoch) return "Unknown";
    const std::time_t when = static_cast<std::time_t>(epoch);
    char buffer[64];
    if (std::strftime(buffer, sizeof(buffer), "%a %d %b %Y %H:%M:%S %Z", std::localtime(&when)))
        return buffer;
    return std::to_string(epoch);
}

/// Print one "Label : value" info line with pacman-style column alignment.
void info_line(const char* label, const std::string& value) {
    std::cout << std::left << std::setw(17) << label << ": " << value << "\n";
}

void info_line(const char* label, const std::vector<std::string>& values, const char* empty = "None") {
    std::string joined;
    for (size_t i = 0; i < values.size(); ++i) { if (i) joined += "  "; joined += values[i]; }
    info_line(label, values.empty() ? empty : joined);
}

/// Render package details for -Qi/-Qii/-Qp and -Si/-Sii.
/// repository selects sync-database framing; extended adds the second-level (-ii) fields.
void print_pkg_info(const alpm::Package& pkg, bool repository, bool extended) {
    if (repository) info_line("Repository", pkg.origin_db.empty() ? "unknown" : pkg.origin_db);
    info_line("Name", pkg.name);
    info_line("Version", pkg.version);
    if (!pkg.desc.empty()) info_line("Description", pkg.desc);
    if (!pkg.arch.empty()) info_line("Architecture", pkg.arch);
    if (!pkg.url.empty())  info_line("URL", pkg.url);
    info_line("Licenses", pkg.licenses);
    info_line("Groups", pkg.groups);
    info_line("Provides", pkg.provides);
    info_line("Depends On", pkg.depends);
    info_line("Optional Deps", pkg.optdepends);
    if (!repository) {
        info_line("Required By", pkg.required_by);
        info_line("Optional For", pkg.optional_for);
    }
    info_line("Conflicts With", pkg.conflicts);
    info_line("Replaces", pkg.replaces);
    if (repository || pkg.origin_db == "file")
        info_line("Download Size", human_size(pkg.size));
    info_line("Installed Size", human_size(static_cast<unsigned long long>(pkg.isize)));
    if (!pkg.packager.empty()) info_line("Packager", pkg.packager);
    if (pkg.build_date) info_line("Build Date", format_time(pkg.build_date));
    if (!repository) {
        info_line("Install Date", format_time(pkg.install_date));
        const char* reason =
            pkg.reason == alpm::Package::Reason::Explicit   ? "Explicitly installed" :
            pkg.reason == alpm::Package::Reason::Dependency  ? "Installed as a dependency for another package" :
                                                              "Unknown";
        info_line("Install Reason", reason);
    }
    if (extended) {
        info_line("Make Deps", pkg.makedepends);
        info_line("Check Deps", pkg.checkdepends);
        if (!repository) info_line("Backup Files", pkg.backup);
    }
    std::cout << "\n";
}

/// Check whether arguments select pacmkr's AUR-specific workflow.
bool has_aur_flags(const std::vector<std::string>& args) {
    for (auto& a : args) {
        if (a == "--aur" || a == "--search" || a == "--refresh" ||
            a == "-u" || a == "--aur-deps" || a == "--no-deps-resolve") {
            return true;
        }
    }
    return false;
}

/// Check if args represent a read-only sync operation (handled by alpm).
bool is_sync_read(const std::vector<std::string>& args) {
    for (auto& arg : args) {
        if (arg == "--sync" || arg == "-S") continue; // skip primary op marker
        if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
            char primary = arg[1];
            if (primary == 'S') {
                // -Ss, -Si, -Sl, -Sg are read-only
                for (size_t i = 2; i < arg.size(); ++i) {
                    if (arg[i] == 's' || arg[i] == 'i' || arg[i] == 'l' || arg[i] == 'g') {
                        return true;
                    }
                }
            }
        }
        // Long form: --sync --search, --sync --info, etc.
        if (arg == "--search" || arg == "--info" || arg == "--list" || arg == "--groups") {
            return true;
        }
    }
    return false;
}

/// Check if args select download-only sync (-Sw / -Swy / -Suw / --downloadonly).
bool is_sync_download(const std::vector<std::string>& args) {
    for (auto& arg : args) {
        if (arg == "--downloadonly") return true;
        if (arg.size() >= 3 && arg[0] == '-' && arg[1] != '-' && arg[1] == 'S' &&
            arg.find('w', 2) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// Check if args represent a sync install operation: -S pkgname with no y/u/f/c flags.
/// This is the aur-aware install path: check repos first, fall back to AUR.
bool is_sync_install(const std::vector<std::string>& args) {
    bool has_s = false;
    bool has_y = false, has_u = false, has_f = false, has_c = false;
    for (auto& arg : args) {
        if (arg == "--sync" || arg == "-S") { has_s = true; continue; }
        if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
            char primary = arg[1];
            if (primary == 'S') {
                for (size_t i = 2; i < arg.size(); ++i) {
                    if (arg[i] == 'y') has_y = true;
                    if (arg[i] == 'u') has_u = true;
                    if (arg[i] == 'f') has_f = true;
                    if (arg[i] == 'c') has_c = true;
                }
            }
        }
    }
    return has_s && !has_y && !has_u && !has_f && !has_c;
}

/// Print the compiler and flags pacmkr would use to build packages, resolved
/// the same way BuildOrchestrator::setup_environment() does: makepkg.conf
/// baselines (or the matching environment variable), plus the optimization
/// options (--lto/--mold/--graphite/--polly/--cc) and --mflags.
void print_build_flags(const cli::Cli& cli) {
    const auto config = config::Config::load(
        cli.config.empty() ? nullptr : &cli.config);
    const auto opt = optimize::OptConfig::from_cli(cli);

    const auto baseline = [](const char* name, const std::string& configured) {
        if (const char* value = std::getenv(name)) return std::string(value);
        return configured;
    };
    auto [cflags, cxxflags, ldflags] = opt.apply_flags_to(
        baseline("CFLAGS", config.cflags),
        baseline("CXXFLAGS", config.cxxflags),
        baseline("LDFLAGS", config.ldflags));

    std::string makeflags;
    if (!cli.mflags.empty()) {
        for (std::size_t i = 0; i < cli.mflags.size(); ++i) {
            if (i) makeflags += ' ';
            makeflags += cli.mflags[i];
        }
    } else if (const char* env = std::getenv("MAKEFLAGS")) {
        makeflags = env;
    } else {
        makeflags = config.makeflags;
        const auto marker = makeflags.find("$(nproc)");
        if (marker != std::string::npos) {
            makeflags.replace(marker, 8, std::to_string(
                std::max(1u, std::thread::hardware_concurrency())));
        }
    }

    const bool gcc = opt.compiler == cli::Compiler::Gcc;
    const auto show = [](const std::string& s) {
        return s.empty() ? std::string("(none)") : s;
    };
    std::cout << "CC: "            << (gcc ? "gcc" : "clang")  << "\n"
              << "CXX: "           << (gcc ? "g++" : "clang++") << "\n"
              << "Optimizations: " << opt.summary()            << "\n"
              << "CFLAGS: "        << show(cflags)              << "\n"
              << "CXXFLAGS: "      << show(cxxflags)            << "\n"
              << "LDFLAGS: "       << show(ldflags)             << "\n"
              << "MAKEFLAGS: "     << show(makeflags)           << "\n";
}

/// Check if args represent a read-only query operation (handled by alpm).
bool is_query_read(const std::vector<std::string>& args) {
    if (std::find(args.begin(), args.end(), "-Q") != args.end() ||
        std::find(args.begin(), args.end(), "--query") != args.end()) return true;
    if (operations::is_foreign_package_query(args)) return true;
    if (std::find(args.begin(), args.end(), "--orphans") != args.end()) return true;
    for (auto& arg : args) {
        if (arg == "--query" || arg == "-Q") continue;
        if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
            char primary = arg[1];
            if (primary == 'Q') {
                // -Qi, -Ql, -Qm, -Qe, -Qu, -Qs, -Qd, -Qt, -Qk, -Qx, -Qp, -Qc, -Qq are read-only
                for (size_t i = 2; i < arg.size(); ++i) {
                    char f = arg[i];
                    if (f == 'i' || f == 'l' || f == 'm' || f == 'e' || f == 'o' ||
                        f == 'u' || f == 's' || f == 'd' || f == 't' ||
                        f == 'k' || f == 'x' || f == 'p' || f == 'c' || f == 'q') {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

/// Check if args represent an aur-extended query (--aur -Qm).
bool is_aur_query(const std::vector<std::string>& args) {
    bool has_aur = false, has_q = false;
    for (auto& arg : args) {
        if (arg == "--aur") has_aur = true;
        if (arg == "--query" || arg == "-Q") has_q = true;
    }
    return has_aur && has_q;
}

/// Print search results pacman-style, colorized on a terminal. Numbered
/// entries (menus) list the best match last, nearest the prompt.
void print_search_results(const std::vector<hybrid_search::Result>& results, const std::string& query,
                          bool numbered) {
    std::map<std::string, std::string> installed;
    try {
        for (auto& [name, version] : alpm::list_local_versions_fast()) installed.emplace(name, version);
    } catch (const std::exception&) {}
    const bool color = terminal::colors();
    const int width = terminal::interactive() ? terminal::width() : 0;
    const auto number_width = std::max<std::size_t>(3, std::to_string(results.size()).size());
    std::string out;
    for (std::size_t i = 0; i < results.size(); ++i) {
        const auto position = numbered ? results.size() - 1 - i : i;
        const auto& r = results[position];
        terminal::SearchEntry entry;
        const bool aur = r.source == hybrid_search::Source::AUR;
        entry.repository = aur ? "aur" : r.origin_db;
        entry.name = r.name;
        entry.version = r.version;
        entry.description = r.desc.value_or("");
        if (aur) { entry.votes = r.numvotes; entry.popularity = r.popularity; }
        entry.out_of_date = r.out_of_date;
        if (const auto found = installed.find(r.name); found != installed.end()) entry.installed = found->second;
        if (numbered) { entry.number = position + 1; entry.number_width = number_width; }
        out += terminal::format_search_entry(entry, query, color, width);
    }
    std::cout << out << std::flush;
}

/// Parse an argument list already split from argv[0].
cli::Cli parse_args(const std::vector<std::string>& args) {
    std::vector<std::string> storage{"pacmkr"};
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> arguments;
    for (auto& argument : storage) arguments.push_back(argument.data());
    arguments.push_back(nullptr);
    return cli::parse(static_cast<int>(storage.size()), arguments.data());
}

/// -Si: print every target in order, asking the AUR once for all targets that
/// no repository provides. Returns nonzero if any target is unknown.
int print_sync_info(const std::vector<std::string>& targets, bool json_mode, bool extended) {
    std::vector<std::optional<alpm::Package>> found;
    std::vector<std::string> missing;
    for (const auto& target : targets) {
        found.push_back(alpm::get_sync_package(target));
        if (!found.back()) missing.push_back(target);
    }
    std::map<std::string, aur::AurPackageInfo> from_aur;
    if (!missing.empty()) {
        try {
            for (auto& info : aur::fetch_batch(missing)) from_aur.emplace(info.name, std::move(info));
        } catch (const source_error& e) {
            std::cerr << "warning: " << e.what() << '\n';
        }
    }
    int status = 0;
    json documents = json::array();
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto& name = targets[i];
        if (const auto& pkg = found[i]) {
            if (json_mode)
                documents.push_back({{"name", name}, {"source", "repository"},
                                     {"package", json_output::alpm_package_to_json(*pkg)}});
            else print_pkg_info(*pkg, /*repository=*/true, extended);
        } else if (const auto entry = from_aur.find(name); entry != from_aur.end()) {
            const auto& info = entry->second;
            if (json_mode)
                documents.push_back({{"name", name}, {"source", "aur"},
                                     {"package", json_output::aur_package_info_to_json(info)}});
            else
                std::cout << "     Name          : " << info.name << "\n"
                          << "     Description   : " << (info.desc.value_or("N/A")) << "\n"
                          << "     URL           : " << (info.url.value_or("N/A")) << "\n"
                          << "     Version       : " << info.version << "\n";
        } else {
            std::cerr << "error: package '" << name << "' not found in repos or AUR\n";
            status = 1;
        }
    }
    // One target stays a single object; several form one valid JSON array.
    if (json_mode && !documents.empty())
        std::cout << json_output::serialize(targets.size() == 1 ? documents.front() : documents) << "\n";
    return status;
}

/// Run a read-only sync operation via alpm.
int run_sync_read(const std::vector<std::string>& args) {
    // Check for --json flag
    bool json_mode = std::find(args.begin(), args.end(), "--json") != args.end();

    // Detect sub-operation
    bool do_search = false, do_info = false, do_list = false, do_groups = false;
    bool quiet = false;
    int info_level = 0;

    for (auto& arg : args) {
        if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
            char primary = arg[1];
            if (primary == 'S') {
                for (size_t i = 2; i < arg.size(); ++i) {
                    if (arg[i] == 's') do_search = true;
                    if (arg[i] == 'i') { do_info = true; ++info_level; }
                    if (arg[i] == 'l') do_list = true;
                    if (arg[i] == 'g') do_groups = true;
                    if (arg[i] == 'q') quiet = true;
                }
            }
        }
        if (arg == "--quiet" || arg == "-q") quiet = true;
        if (arg == "--search") do_search = true;
        if (arg == "--info") { do_info = true; ++info_level; }
        if (arg == "--list") do_list = true;
        if (arg == "--groups") do_groups = true;
    }

    try {
        if (do_search) {
            // Use the shared parser: flags between -Ss and its terms must not
            // become the query (e.g. the documented -Ss --json terminal).
            const auto parsed = parse_args(args);
            if (parsed.nocolor_flag) terminal::set_color_mode(terminal::ColorMode::Never);
            else if (parsed.color_flag) terminal::set_color_mode(terminal::ColorMode::Always);
            std::string query = parsed.search.value_or("");
            for (const auto& term : parsed.packages) {
                if (!query.empty()) query += ' ';
                query += term;
            }
            if (!query.empty()) {
                const auto limit = parsed.limit;

                // Unified hybrid search: rank repo and AUR results together by relevance
                auto results = hybrid_search::search(query, limit, parsed.sort_by);

                // JSON output
                if (json_mode) {
                    json j;
                    j["query"] = query;
                    j["results"] = json::array();
                    for (auto& r : results) {
                        json pkg;
                        pkg["name"] = r.name;
                        pkg["version"] = r.version;
                        if (r.desc) pkg["description"] = *r.desc;
                        pkg["source"] = (r.source == hybrid_search::Source::Repository) ? "repository" : "aur";
                        if (r.source == hybrid_search::Source::Repository) {
                            pkg["origin_db"] = r.origin_db;
                        } else {
                            pkg["num_votes"] = r.numvotes;
                            pkg["popularity"] = r.popularity;
                            pkg["last_modified"] = r.last_modified;
                        }
                        pkg["relevance_score"] = r.relevance_score;
                        j["results"].push_back(pkg);
                    }
                    std::cout << json_output::serialize(j) << "\n";
                } else if (quiet) {
                    for (const auto& r : results) std::cout << r.name << "\n";
                } else {
                    print_search_results(results, query, /*numbered=*/false);
                }
            } else {
                // -Ss with no query: print usage hint
                std::cerr << "error: missing search query\n";
                return 1;
            }
        }

        if (do_info) {
            if (const auto status = print_sync_info(parse_args(args).packages, json_mode, info_level >= 2))
                return status;
        }

        if (do_list) {
            auto pkgs = alpm::list_sync_packages();
            for (auto& p : pkgs) {
                if (quiet) std::cout << p.name << "\n";
                else std::cout << p.db << "/" << p.name << "  " << p.version << "\n";
            }
        }

        if (do_groups) {
            for (const auto& group : alpm::list_sync_groups()) {
                for (const auto& package : group.packages)
                    std::cout << group.repository << " " << group.name << " " << package << "\n";
            }
        }

    } catch (const alpm_error& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}

/// Run a read-only query operation via alpm.
int run_query_read(const std::vector<std::string>& args,
                   const std::vector<std::string>& parsed_targets = {}) {
    bool do_info = false, do_list_files = false, do_mirrors = false, do_orphans = false, do_owned = false,
         do_explicit = false, do_upgrades = false, do_search = false,
         do_dependents = false, do_tree = false, do_check = false,
         do_file = false, do_changelog = false,
         do_quiet = operations::is_quiet_query(args);
    int info_level = 0, unrequired_level = 0;

    for (auto& arg : args) {
        if (arg == "--list-foreign") do_mirrors = true;
        if (arg == "--orphans")        do_orphans = true;
        if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
            char primary = arg[1];
            if (primary == 'Q') {
                for (size_t i = 2; i < arg.size(); ++i) {
                    char f = arg[i];
                    if (f == 'i') { do_info = true; ++info_level; }
                    if (f == 'l') do_list_files = true;
                    if (f == 'm') do_mirrors = true;
                    if (f == 'o') do_owned = true;
                    if (f == 'e') do_explicit = true;
                    if (f == 'u') do_upgrades = true;
                    if (f == 's') do_search = true;
                    if (f == 'd') do_dependents = true;
                    if (f == 't') { do_tree = true; ++unrequired_level; }
                    if (f == 'k') do_check = true;
                    if (f == 'p') do_file = true;
                    if (f == 'c') do_changelog = true;
                    if (f == 'q') do_quiet = true;
                }
            }
        }
    }

    // Package-file and changelog queries fully replace the local-database read.
    if (do_file || do_changelog) {
        const auto& targets = parsed_targets;
        if (targets.empty()) {
            std::cerr << "error: " << (do_file ? "-Qp" : "-Qc") << " requires a target\n";
            return 1;
        }
        int status = 0;
        try {
            for (const auto& target : targets) {
                if (do_changelog) {
                    const auto pkg = alpm::get_local_package(target);
                    if (!pkg) { std::cerr << "error: package '" << target << "' was not found\n"; return 1; }
                    const auto text = alpm::get_changelog(target);
                    if (text.empty()) {
                        std::cerr << "error: no changelog available for '" << target << "'\n";
                        status = 1;
                    } else {
                        std::cout << text;
                    }
                    continue;
                }
                const auto pkg = alpm::load_package_file(target);
                if (do_list_files) {
                    for (const auto& file : pkg.files) std::cout << pkg.name << " /" << file << "\n";
                } else if (do_info) {
                    print_pkg_info(pkg, /*repository=*/false, info_level >= 2);
                } else {
                    std::cout << pkg.name << " " << pkg.version << "\n";
                }
            }
        } catch (const alpm_error& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
        return status;
    }

    try {
        const bool has_filter = do_info || do_list_files || do_mirrors || do_orphans || do_owned || do_explicit ||
                                do_upgrades || do_search || do_dependents || do_tree || do_check;
        if (!has_filter) {
            const auto& targets = parsed_targets;
            if (targets.empty()) {
                for (const auto& [name, version] : alpm::list_local_versions()) {
                    std::cout << name;
                    if (!do_quiet) std::cout << ' ' << version;
                    std::cout << '\n';
                }
            } else {
                for (const auto& target : targets) {
                    const auto pkg = alpm::get_local_package(target);
                    if (!pkg) { std::cerr << "error: package '" << target << "' was not found\n"; return 1; }
                    std::cout << pkg->name << (do_quiet ? "" : " " + pkg->version) << "\n";
                }
            }
        }
        // As in pacman, every target is processed and any failure is reported
        // through the exit status after the others have been printed.
        int status = 0;
        const auto not_installed = [&status](const std::string& name) {
            std::cerr << "error: package '" << name << "' not found in local database\n";
            status = 1;
        };
        if (do_info) {
            for (const auto& target : parsed_targets) {
                if (const auto pkg = alpm::get_local_package(target))
                    print_pkg_info(*pkg, /*repository=*/false, info_level >= 2);
                else not_installed(target);
            }
        }

        // A name set answers existence without building full package records.
        const auto installed = do_list_files || do_check ? alpm::installed_package_names()
                                                         : std::set<std::string>{};
        if (do_list_files) {
            for (const auto& target : parsed_targets) {
                if (!installed.contains(target)) { not_installed(target); continue; }
                for (const auto& f : alpm::list_package_files(target))
                    std::cout << (do_quiet ? "" : target + " ") << '/' << f << "\n";
            }
        }

        if (do_owned) {
            if (parsed_targets.empty()) { std::cerr << "error: -Qo requires a file\n"; return 1; }
            for (const auto& path : parsed_targets) {
                if (const auto owner = alpm::find_file_owner(path))
                    std::cout << path << " is owned by " << *owner << "\n";
                else { std::cerr << "error: no package owns " << path << "\n"; status = 1; }
            }
        }
        if (status != 0) return status;

        if (do_mirrors) {
            // Foreign means absent from all sync databases. Installation
            // reason is irrelevant: AUR dependencies are foreign too.
            for (const auto& pkg : alpm::get_foreign_packages()) {
                std::cout << pkg.name;
                if (!do_quiet) std::cout << " " << pkg.version;
                std::cout << "\n";
            }
        }

        if (do_orphans) {
            // Orphans: foreign packages installed as dependencies that no longer
            // satisfy any explicit package's requirements.
            auto orphans = alpm::get_orphan_packages();
            if (orphans.empty()) {
                std::cout << "No orphan packages found.\n";
            } else {
                std::cout << "Orphan packages (" << orphans.size() << "):\n";
                for (const auto& pkg : orphans) {
                    std::cout << pkg.name;
                    if (!do_quiet) std::cout << " " << pkg.version;
                    std::cout << "\n";
                }
            }
        }

        if (do_explicit && !do_tree) {
            auto pkgs = alpm::get_explicit_packages();
            for (auto& p : pkgs) {
                std::cout << p.name << (do_quiet ? "" : " " + p.version) << "\n";
            }
        }

        if (do_upgrades) {
            auto upgrades = alpm::get_upgrades();
            for (auto& u : upgrades) {
                std::cout << u.name;
                if (!do_quiet) std::cout << " " << u.installed_version << " -> " << u.repo_version;
                std::cout << "\n";
            }
        }

        if (do_search && !parsed_targets.empty()) {
            // Every term must appear in the name or description, ignoring case.
            const auto lower = [](std::string text) {
                for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return text;
            };
            std::vector<std::string> terms;
            for (const auto& term : parsed_targets) terms.push_back(lower(term));
            for (const auto& p : alpm::get_local_packages()) {
                const auto name = lower(p.name), desc = lower(p.desc);
                if (std::all_of(terms.begin(), terms.end(), [&](const std::string& term) {
                        return name.find(term) != std::string::npos || desc.find(term) != std::string::npos;
                    }))
                    std::cout << p.name << (do_quiet ? "" : " " + p.version) << "\n";
            }
        }

        if (do_check) {
            if (parsed_targets.empty()) { std::cerr << "error: -Qk requires a package name\n"; return 1; }
            for (const auto& package : parsed_targets) {
                if (!installed.contains(package)) { not_installed(package); continue; }
                std::size_t missing = 0;
                const auto files = alpm::list_package_files(package);
                for (const auto& file : files) {
                    const auto path = std::filesystem::path{"/"} / file;
                    if (!std::filesystem::exists(path)) { ++missing; std::cout << "warning: " << path << " is missing\n"; }
                }
                std::cout << package << ": " << files.size() << " total files, " << missing << " missing files\n";
                if (missing) status = 1;
            }
            if (status != 0) return status;
        }

        if (do_tree || do_dependents) {
            // -Qt: packages neither required nor optionally required by another
            // (-Qtt ignores optional dependencies). -d/-e filter by reason.
            for (const auto& p : alpm::get_local_packages()) {
                if (do_dependents && p.reason != alpm::Package::Reason::Dependency) continue;
                if (do_tree && do_explicit && p.reason != alpm::Package::Reason::Explicit) continue;
                // Last, as it scans the database for each remaining package.
                if (do_tree && !alpm::is_unrequired(p.name, unrequired_level < 2)) continue;
                std::cout << p.name << (do_quiet ? "" : " " + p.version) << "\n";
            }
        }

    } catch (const alpm_error& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}

/// Run the aur-aware upgrade flow.
// A stage contains only independent package bases. Its outputs are installed
// together before building any stage that depends on them.
int build_aur_stages(const deps::DepGraph& graph, const std::vector<std::string>& directories,
                     const cli::Cli& cli, const std::vector<std::string>& build_only_targets = {}) {
    std::map<std::string, std::string> groups;
    std::map<std::string, std::vector<std::string>> edges;
    for (std::size_t i = 0; i < graph.build_order.size(); ++i) {
        const auto& name = graph.build_order[i];
        groups[name] = std::filesystem::canonical(directories.at(i)).string();
        edges[name] = graph.nodes.at(name).aur_deps;
    }
    // Anything in the plan that nobody asked for is installed as a dependency.
    std::set<std::string> targets;
    for (const auto& [root, name] : graph.targets) targets.insert(name);
    auto options = cli;
    for (const auto& name : graph.build_order)
        if (!targets.contains(name)) options.dependency_packages.push_back(name);

    std::set<std::string> installed_before, requested;
    if (cli.rmdeps) {
        installed_before = alpm::installed_package_names();
        // Every output of a requested recipe stays, including split siblings.
        for (const auto& [root, name] : graph.targets) {
            requested.insert(name);
            const auto recipe = pkgbuild::Pkgbuild::parse(std::filesystem::path(groups.at(name)) / "PKGBUILD");
            requested.insert(recipe.pkgname.begin(), recipe.pkgname.end());
            requested.insert(recipe.pkgbase() + "-debug");
        }
    }
    const auto status = build::run_build_plan(edges, groups, options, config::Config::load(),
                                              static_cast<int>(cli.build_jobs), build_only_targets);
    if (status != 0 || !cli.rmdeps) return status;
    return alpm::remove_new_dependencies(installed_before, requested, cli.noconfirm);
}

/// AUR work that is resolved, fetched and reviewed, ready to build.
struct AurUpgrade {
    std::vector<deps::OutOfDatePkg> updates;
    deps::DepGraph graph;
    std::vector<std::string> directories;
    std::set<std::string> pgp_keys;
};

/// Prepare the AUR half of an upgrade without changing any package.
AurUpgrade plan_aur_upgrade(const cli::Cli& cli) {
    AurUpgrade plan;
    plan.updates = deps::detect_out_of_date_async(cli.refresh_db).get();

    // Filter dev packages if --nodevel is set
    if (cli.nodevel)
        std::erase_if(plan.updates, [](const auto& p) { return deps::is_dev_package(p.name); });

    append_devel_updates(plan.updates, cli);
    skip_ignored(plan.updates, &deps::OutOfDatePkg::aur_version, cli);
    if (plan.updates.empty()) {
        terminal::success("AUR packages are already current");
        return plan;
    }

    terminal::section("AUR updates");
    deps::print_upgrade_plan(plan.updates);

    // Resolve dependencies for all out-of-date AUR packages
    std::vector<std::string> names;
    for (const auto& p : plan.updates) names.push_back(p.name);

    plan.graph = deps::resolve(names, true, !cli.nocheck, false, provider_policy(cli));
    plan.graph.print_plan(names);
    require_no_ignored_builds(plan.graph, cli);
    if (plan.graph.aur_count() == 0) return plan;

    const auto aur_dir = aur_checkout_dir(cli);
    std::filesystem::create_directories(aur_dir);

    std::cout << "==> Building " << plan.graph.aur_count()
              << " AUR package(s) in dependency order\n";

    // Collect package directories (download PKGBUILDs on-demand)
    plan.directories = prepare_aur_packages(plan.graph.build_order, aur_dir, cli);
    for (const auto& directory : plan.directories) {
        const auto recipe = pkgbuild::Pkgbuild::parse(std::filesystem::path(directory) / "PKGBUILD");
        plan.pgp_keys.insert(recipe.validpgpkeys.begin(), recipe.validpgpkeys.end());
    }
    return plan;
}

int run_upgrade(const cli::Cli& cli) {
    WorkingDirectoryGuard cwd_guard;
    terminal::title("System upgrade");
    terminal::LiveStatus upgrade_status("System upgrade");

    // Refresh once before planning so both AUR resolution and the repository
    // transaction use current metadata. Package changes still wait for review.
    if (cli.refresh_db) {
        terminal::section("Repository databases");
        if (geteuid() != 0 && alpm::uses_system_root()) {
            std::vector<std::string> arguments{"-Sy"};
            if (!cli.config.empty()) {
                arguments.push_back("--config");
                arguments.push_back(std::filesystem::absolute(cli.config).string());
            }
            if (const int rc = process::privileged_self(std::move(arguments)); rc != 0) return rc;
            alpm::reload();
        } else {
            alpm::refresh_databases();
        }
    }
    auto upgrade_repositories = [&]() -> int {
        terminal::section("Repository packages");
        if (geteuid() != 0 && alpm::uses_system_root()) {
            auto arguments = operations::repo_upgrade_args(false, cli.noconfirm);
            arguments.insert(arguments.begin(), "--native-repo-upgrade");
            if (!cli.config.empty()) {
                arguments.push_back("--config");
                arguments.push_back(std::filesystem::absolute(cli.config).string());
            }
            for (const auto& name : cli.ignore) { arguments.push_back("--ignore"); arguments.push_back(name); }
            for (const auto& name : cli.ignoregroup) { arguments.push_back("--ignoregroup"); arguments.push_back(name); }
            for (const auto& path : cli.overwrite) { arguments.push_back("--overwrite"); arguments.push_back(path); }
            const int result = process::privileged_self(std::move(arguments));
            if (result == 0) alpm::reload();
            return result;
        }
        const int rc = alpm::system_upgrade(false, cli.noconfirm,
                                            cli.ignore, cli.ignoregroup, cli.overwrite);
        if (rc != 0)
            std::cerr << "error: repository upgrade failed with exit code " << rc << "\n";
        return rc;
    };

    // All AUR trust decisions are complete before the first package changes.
    // A problem there skips the AUR updates, never the repository upgrade.
    terminal::section("AUR packages");
    std::optional<AurUpgrade> aur_upgrade;
    int aur_failure = 0;
    try {
        aur_upgrade = plan_aur_upgrade(cli);
    } catch (const cancelled_error& e) {
        std::cerr << "error: " << e.what() << "\n";
        return failure_status(e);
    } catch (const std::exception& e) {
        aur_failure = failure_status(e);
        std::cerr << "error: cannot upgrade AUR packages: " << e.what() << "\n";
        terminal::warning("Skipping AUR updates; continuing with repository packages");
    }

    if (const int rc = upgrade_repositories(); rc != 0) return rc;
    if (!aur_upgrade) {
        upgrade_status.finish(false, "AUR updates were skipped; see the error above");
        return aur_failure;
    }

    auto& plan = *aur_upgrade;
    if (plan.graph.aur_count() != 0) {
        try {
            // Auto-fetch PGP keys if --pgpfetch is set
            if (cli.pgp_fetch && !plan.pgp_keys.empty()) {
                std::cout << "==> Checking for missing PGP keys...\n";
                std::vector<std::string> keys(plan.pgp_keys.begin(), plan.pgp_keys.end());
                int rc = pgp::fetch_keys(keys);
                if (rc != 0) {
                    std::cerr << "warning: some PGP keys could not be fetched (continuing build)\n";
                }
            }

            if (const int rc = build_aur_stages(plan.graph, plan.directories, cli); rc != 0) return rc;
            if (!cli.keep_src && cli.clean_after) {
                for (const auto& directory : plan.directories) std::filesystem::remove_all(directory);
            }
        } catch (const std::exception& e) {
            std::cerr << "error: AUR build failed: " << e.what() << "\n";
            return failure_status(e);
        }
    }

    deps::commit_maintainers(plan.updates);
    std::cout << "\n";
    upgrade_status.finish(true, plan.graph.aur_count() == 0 ? std::string{"System upgrade complete"}
        : "System upgrade complete · " + std::to_string(plan.updates.size()) + " AUR package(s) updated");
    return 0;
}

/// Preview what a system upgrade would do without executing anything.
int run_upgrade_dry_run(const cli::Cli& cli) {
    terminal::title("Upgrade preview");

    // Repository upgrades
    auto repo_upgrades = alpm::get_upgrades();
    skip_ignored(repo_upgrades, &alpm::OutOfDatePkg::repo_version, cli);
    if (!repo_upgrades.empty()) {
        terminal::section("Repository upgrades (" + std::to_string(repo_upgrades.size()) + ")");
        for (auto& u : repo_upgrades) {
            std::cout << "  " << u.name << ": " << u.installed_version << " -> " << u.repo_version << "\n";
        }
    } else {
        terminal::success("Repository packages are already current");
    }

    // AUR out-of-date check
    auto ootd_future = deps::detect_out_of_date_async(cli.refresh_db);
    
    // Wait for AUR check to complete (it runs on a background thread)
    std::vector<deps::OutOfDatePkg> ootd;
    try {
        ootd = ootd_future.get();
    } catch (const std::exception& e) {
        std::cerr << "warning: AUR update check failed: " << e.what() << "\n";
    }

    // Filter dev packages if --nodevel is set
    if (cli.nodevel) {
        ootd.erase(std::remove_if(ootd.begin(), ootd.end(),
            [](const deps::OutOfDatePkg& p) { return deps::is_dev_package(p.name); }),
            ootd.end());
    }

    append_devel_updates(ootd, cli);
    skip_ignored(ootd, &deps::OutOfDatePkg::aur_version, cli);

    if (!ootd.empty()) {
        terminal::section("AUR updates (" + std::to_string(ootd.size()) + ")");
        for (auto& p : ootd) {
            std::cout << "  aur/" << p.name << ": " << p.installed_version << " -> " << p.aur_version;
            if (!p.desc.empty()) std::cout << "  -- " << p.desc;
            std::cout << "\n";
        }

        // Show dependency resolution plan
        std::vector<std::string> names;
        for (auto& p : ootd) names.push_back(p.name);
        
        try {
            auto graph = deps::resolve(names, true, !cli.nocheck, false, provider_policy(cli));
            require_no_ignored_builds(graph, cli);
            if (!graph.conflicts.empty()) {
                terminal::warning("Dependency conflicts detected:");
                for (auto& c : graph.conflicts) {
                    std::cout << "  CONFLICT: " << c.conflicting << " (required by " << c.by << ": " << c.reason << ")\n";
                }
            }
            if (!graph.build_order.empty()) {
                std::cout << "\n==> Would build " << graph.aur_count() << " AUR package(s):\n";
                for (size_t i = 0; i < graph.build_order.size(); ++i) {
                    std::cout << "  " << (i + 1) << ". " << graph.build_order[i];
                    auto it = graph.nodes.find(graph.build_order[i]);
                    if (it != graph.nodes.end() && !it->second.aur_deps.empty()) {
                        std::cout << " [deps: ";
                        for (size_t j = 0; j < it->second.aur_deps.size(); ++j) {
                            if (j > 0) std::cout << ", ";
                            std::cout << it->second.aur_deps[j];
                        }
                        std::cout << "]";
                    }
                    std::cout << "\n";
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "warning: dependency resolution failed: " << e.what() << "\n";
        }
    } else {
        terminal::success("AUR packages are already current");
    }

    // Summary
    std::cout << "\n==> Summary: Repos: " << repo_upgrades.size()
              << ", AUR: " << ootd.size() << "\n";
    std::cout << "==> No changes were made.\n";
    return 0;
}

int run_local_build(const cli::Cli& cli, const config::Config& config) {
    WorkingDirectoryGuard cwd_guard;
    auto build_cli = cli;
    if (!build_cli.config.empty()) build_cli.config = std::filesystem::absolute(build_cli.config);
    const auto directory = cli.dir.empty()
        ? std::filesystem::current_path()
        : std::filesystem::absolute(cli.dir);
    std::filesystem::current_path(directory);
    auto pkgbuild_path = cli.packagefile.empty() ? std::filesystem::path{"PKGBUILD"} : cli.packagefile;

    if (!std::filesystem::exists(pkgbuild_path)) {
        std::cerr << "error: " << pkgbuild_path.string() << " does not exist\n";
        return 1;
    }

    auto pkgbuild = pkgbuild::Pkgbuild::parse(pkgbuild_path);
    const auto installed_before = build_cli.rmdeps ? alpm::installed_package_names()
                                                   : std::set<std::string>{};
    const auto finish = [&](int status) {
        if (status != 0 || !build_cli.rmdeps) return status;
        std::set<std::string> requested(pkgbuild.pkgname.begin(), pkgbuild.pkgname.end());
        requested.insert(pkgbuild.pkgbase() + "-debug");
        return alpm::remove_new_dependencies(installed_before, requested, build_cli.noconfirm);
    };
    if (!build_cli.checkpoint.empty() || !build_cli.chroot.empty()) {
        build_cli.packagefile = std::filesystem::absolute(pkgbuild_path);
        const auto name = pkgbuild.pkgbase();
        return finish(build::run_build_plan({{name, {}}}, {{name, directory.string()}}, build_cli, config, 1,
            build_cli.install ? std::vector<std::string>{} : std::vector<std::string>{name}));
    }
    // Keep native transactions in the parent while the build and its entire
    // compiler/source-download process tree belong to a cancellable worker.
    if (build_cli.syncdeps) {
        auto dependencies = pkgbuild.depends;
        dependencies.insert(dependencies.end(), pkgbuild.makedepends.begin(), pkgbuild.makedepends.end());
        const auto result = alpm::install_sync_packages(dependencies,
            build_cli.nocheck ? std::vector<std::string>{} : pkgbuild.checkdepends, build_cli.noconfirm);
        if (result != 0) return result;
    }
    const auto snapshot = build_cli.reuse ? alpm::build_environment_snapshot() : std::string{};
    auto worker = build_cli;
    worker.install = false;
    worker.syncdeps = false;
    const auto result = build::run_jobs({directory}, 1, [&](const auto&, unsigned int) {
        build::BuildOrchestrator orchestrator{worker, config, pkgbuild, snapshot};
        return orchestrator.run();
    });
    if (result != 0 || !build_cli.install || build_cli.nobuild || build_cli.noarchive || build_cli.verifysource)
        return finish(result);
    const auto archives = build::package_archives(pkgbuild.source_path, build_cli, config);
    if (archives.empty()) throw package_error("makepkg produced no package archives");
    return finish(build::install_archives(archives, build_cli));
}

int run_aur_build(cli::Cli cli) {
    build::require_unprivileged();
    WorkingDirectoryGuard cwd_guard;
    terminal::title("AUR build");
    std::string pkgname;
    if (!cli.packages.empty()) {
        pkgname = cli.packages[0];
    } else if (!cli.extra_env.empty()) {
        for (auto& arg : cli.extra_env) {
            if (arg.find('=') == std::string::npos) {
                pkgname = arg;
                break;
            }
        }
    }

    if (pkgname.empty()) {
        std::cerr << "error: No package name specified. Usage: pacmkr --aur <package-name>\n";
        return 1;
    }

    const auto aur_dir = aur_checkout_dir(cli);
    std::filesystem::create_directories(aur_dir);

    if (cli.aur_deps || !cli.provider_choices.empty()) {
        try {
            auto graph = deps::resolve({pkgname}, true, !cli.nocheck, false, provider_policy(cli));
            graph.print_plan({pkgname});
            const auto directories = prepare_aur_packages(graph.build_order, aur_dir, cli);
            return build_aur_stages(graph, directories, cli,
                cli.install ? std::vector<std::string>{} : std::vector<std::string>{graph.targets.at(pkgname)});
        } catch (const std::exception& e) {
            std::cerr << "error: AUR build failed: " << e.what() << "\n";
            return failure_status(e);
        }
    }

    const auto pkgbuild_path = prepare_aur_package(pkgname, aur_dir, cli);
    const auto pkgdir = pkgbuild_path.parent_path();

    cli.dir = pkgdir;
    return run_local_build(cli, config::Config::load());
}

/// Aur-aware sync install: check repos first, fall back to AUR for missing packages.
int run_sync_install(const cli::Cli& cli) {
    WorkingDirectoryGuard cwd_guard;
    terminal::title("Package installation");
    const auto& packages = cli.packages;
    if (packages.empty()) {
        std::cerr << "error: no package names specified\n";
        return 1;
    }

    // Separate packages into repo vs AUR
    std::vector<std::string> repo_pkgs, aur_pkgs;
    for (auto& target : packages) {
        // "aur/name" forces the AUR; "repository/name" selects a repository.
        const bool from_aur = target.starts_with("aur/");
        const auto pkg = from_aur ? target.substr(4) : target;
        auto sync_pkg = from_aur || cli.provider_choices.contains(pkg)
            ? std::optional<alpm::Package>{} : alpm::get_sync_package(pkg);
        if (sync_pkg) {
            repo_pkgs.push_back(pkg);
        } else if (!from_aur && pkg.find('/') != std::string::npos) {
            std::cerr << "error: repository package not found: " << pkg << "\n";
            return 1;
        } else {
            auto local_pkg = alpm::get_local_package(pkg);
            // Asking for the AUR build of a repository package is a switch, so
            // matching versions do not make it current.
            if (local_pkg && !cli.force && !cli.provider_choices.contains(pkg) &&
                !(from_aur && alpm::get_sync_package(pkg))) {
                const auto aur_info = aur::fetch(pkg);
                if (aur_info.version.empty() ||
                    deps::compare_versions(aur_info.version, local_pkg->version) <= 0) {
                    terminal::success(pkg + " is already current (" + local_pkg->version + ")");
                    continue;
                }
                terminal::info("Upgrade " + pkg + " " + local_pkg->version
                               + " -> " + aur_info.version + " (AUR)");
            }
            aur_pkgs.push_back(pkg);
        }
    }

    // Fetch and review all AUR files before the first system mutation.
    std::vector<std::string> aur_package_dirs;
    std::optional<deps::DepGraph> aur_graph;
    const auto aur_dir = aur_checkout_dir(cli);
    if (!aur_pkgs.empty()) {
        build::require_unprivileged();
        std::filesystem::create_directories(aur_dir);
        aur_graph = deps::resolve(aur_pkgs, true, !cli.nocheck, false, provider_policy(cli));
        aur_graph->print_plan(aur_pkgs);
        aur_package_dirs = prepare_aur_packages(aur_graph->build_order, aur_dir, cli);
    }

    // Install repository packages through libalpm after review succeeds.
    if (!repo_pkgs.empty()) {
        terminal::section("Repository packages");
        terminal::info("Installing " + std::to_string(repo_pkgs.size()) + " package(s)");
        int rc;
        if (geteuid() != 0 && alpm::uses_system_root()) {
            std::vector<std::string> arguments{"--native-repo-install", "-S"};
            if (cli.needed) arguments.push_back("--needed");
            if (cli.noconfirm) arguments.push_back("--noconfirm");
            if (!cli.config.empty()) {
                arguments.push_back("--config");
                arguments.push_back(std::filesystem::absolute(cli.config).string());
            }
            for (const auto& name : cli.ignore) { arguments.push_back("--ignore"); arguments.push_back(name); }
            for (const auto& name : cli.ignoregroup) { arguments.push_back("--ignoregroup"); arguments.push_back(name); }
            for (const auto& path : cli.overwrite) { arguments.push_back("--overwrite"); arguments.push_back(path); }
            arguments.push_back("--");
            arguments.insert(arguments.end(), repo_pkgs.begin(), repo_pkgs.end());
            rc = process::privileged_self(std::move(arguments));
            if (rc == 0) alpm::reload();
        } else rc = alpm::install(repo_pkgs, cli.needed, cli.noconfirm,
                                  cli.ignore, cli.ignoregroup, cli.overwrite);
        if (rc != 0) {
            std::cerr << "error: failed to install repository packages\n";
            return rc;
        }
    }

    // Build AUR packages
    if (!aur_pkgs.empty()) {
        terminal::section("AUR packages");
        terminal::info("Building " + std::to_string(aur_pkgs.size()) + " package(s)");

        if (const int rc = build_aur_stages(*aur_graph, aur_package_dirs, cli); rc != 0) return rc;
    }

    terminal::success("Install complete (repositories: " + std::to_string(repo_pkgs.size())
                      + ", AUR: " + std::to_string(aur_pkgs.size()) + ")");
    return 0;
}

/// `pacmkr TERM...`: list matches with the best one nearest the prompt, then
/// install the chosen ones through the normal sync flow.
int run_search_menu(cli::Cli cli) {
    std::string query;
    for (const auto& term : cli.packages) {
        if (!query.empty()) query += ' ';
        query += term;
    }
    const auto results = hybrid_search::search(query, cli.limit, cli.sort_by);
    if (results.empty()) {
        std::cerr << "error: no packages match '" << query << "'\n";
        return 1;
    }
    if (cli.nocolor_flag) terminal::set_color_mode(terminal::ColorMode::Never);
    else if (cli.color_flag) terminal::set_color_mode(terminal::ColorMode::Always);
    const auto source = [](const hybrid_search::Result& result) {
        return result.source == hybrid_search::Source::AUR ? std::string{"aur"} : result.origin_db;
    };
    print_search_results(results, query, /*numbered=*/true);
    // Without a terminal there is nobody to choose, so the list is the result.
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return 0;

    std::vector<std::size_t> chosen;
    for (;;) {
        const bool color = terminal::colors();
        std::cout << '\n' << (color ? "\033[1;32m==>\033[0m \033[1m" : "==> ")
                  << "Packages to install (e.g. 1 3 5-7), or Enter to cancel: " << (color ? "\033[0m" : "")
                  << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer)) { std::cout << '\n'; return 0; }
        if (auto selection = operations::parse_selection(answer, results.size())) {
            chosen = std::move(*selection);
            break;
        }
        std::cout << "Enter numbers from 1 to " << results.size() << '.';
    }
    if (chosen.empty()) return 0;

    cli.packages.clear();
    std::set<std::string> names;
    for (const auto number : chosen) {
        const auto& result = results[number - 1];
        if (!names.insert(result.name).second) {
            std::cerr << "error: choose only one source for " << result.name << '\n';
            return 1;
        }
        cli.packages.push_back(source(result) + '/' + result.name);
    }
    cli.operation = cli::Cli::Op::Sync;
    aur_cache::init(); // normally already done by the search; idempotent
    return run_sync_install(cli);
}

/// Apply user config defaults to CLI args.
cli::Cli apply_user_config(cli::Cli cli, const config::UserConfig& cfg) {
    if (cli.aur_dir.empty() && cfg.aur_dir.has_value()) {
        cli.aur_dir = *cfg.aur_dir;
    }

    if (cli.limit == 10 && cfg.search_limit != 10) {
        cli.limit = cfg.search_limit;
    }

    if (!cli.syncdeps && cfg.sync_deps)   cli.syncdeps = true;
    if (!cli.install && cfg.install)      cli.install = true;
    if (!cli.cleanbuild && cfg.clean_build) cli.cleanbuild = true;
    if (!cli.clean && cfg.clean)          cli.clean = true;

    // Clean roots decide auto availability from their own tools. Explicit CLI
    // choices still take precedence over those detections.
    if (cli.chroot.empty()) {
        if (cli.lto == cli::OptMode::Auto && cfg.lto)       cli.lto = cli::OptMode::Enabled;
        if (cli.mold == cli::OptMode::Auto && cfg.mold)     cli.mold = cli::OptMode::Enabled;
        if (cli.graphite == cli::OptMode::Auto && cfg.graphite) cli.graphite = cli::OptMode::Enabled;
        if (cli.polly == cli::OptMode::Auto && cfg.polly)   cli.polly = cli::OptMode::Enabled;
    }

    if (!cli.cc.has_value() && cfg.cc.has_value()) {
        cli.cc = (*cfg.cc == "clang" || *cfg.cc == "llvm") ? cli::Compiler::Clang : cli::Compiler::Gcc;
    }

    return cli;
}

} // anonymous

int main(int argc, char* argv[]) {
    // Help and version need neither libalpm nor the AUR cache. The parser
    // prints either one and exits.
    if (argc == 2) {
        const std::string_view only = argv[1];
        if (only == "--help" || only == "-h" || only == "--version" || only == "-V")
            cli::parse(argc, argv);
    }

    // A bare `pacmkr` is a system upgrade; expand it so every later check,
    // including privilege handling, sees an ordinary -Syu.
    const auto shorthand = operations::classify_shorthand(
        std::vector<std::string>(argv + std::min(argc, 1), argv + argc));
    std::vector<std::string> expanded;
    std::vector<char*> expanded_argv;
    if (shorthand == operations::Shorthand::Upgrade && argc > 0) {
        expanded.assign(argv, argv + argc);
        expanded.insert(expanded.begin() + 1, "-Syu");
        for (auto& argument : expanded) expanded_argv.push_back(argument.data());
        expanded_argv.push_back(nullptr);
        argc = static_cast<int>(expanded.size());
        argv = expanded_argv.data();
    }

    // Native transaction children never resolve AUR packages or source recipes.
    const bool native_install = argc > 1 && std::string_view(argv[1]) == "--native-repo-install";
    const bool native_upgrade = argc > 1 && std::string_view(argv[1]) == "--native-repo-upgrade";
    if (native_install || native_upgrade) {
        for (int i = 1; i < argc; ++i) argv[i] = argv[i + 1];
        --argc;
    }
    // Initialize the native libalpm backend used by all package operations.
    try {
        std::string pacman_config_path;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--config" && i + 1 < argc) pacman_config_path = argv[++i];
            else if (arg.rfind("--config=", 0) == 0) pacman_config_path = arg.substr(9);
        }
        alpm::init("/", "/var/lib/pacman/", pacman_config_path);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    // Preserve pacman-compatible argument forms before CLI parsing.
    std::vector<std::string> raw_args;
    for (int i = 1; i < argc; ++i) {
        raw_args.push_back(argv[i]);
    }

    // Restore the saved graph before any remote resolution or repository
    // transaction. Installed earlier stages must not disappear from the plan.
    if (std::any_of(raw_args.begin(), raw_args.end(), [](const auto& argument) {
        return argument == "--resume" || argument.starts_with("--resume=");
    })) {
        try {
            if (!((raw_args.size() == 2 && raw_args.front() == "--resume") ||
                  (raw_args.size() == 1 && raw_args.front().starts_with("--resume="))))
                throw opt_error("use --resume FILE alone; the checkpoint restores the original options and package database");
            const auto requested = cli::parse(argc, argv);
            const auto saved = build::checkpoint::read(requested.resume);
            alpm::shutdown();
            alpm::init("/", "/var/lib/pacman/", saved.options.config.string());
            const auto status = build::run_build_plan(saved.plan.dependencies, saved.plan.directories,
                saved.options, saved.config, static_cast<int>(saved.options.build_jobs), saved.plan.build_only);
            alpm::shutdown();
            return status;
        } catch (const std::exception& e) {
            std::cerr << "error: cannot resume: " << e.what() << '\n';
            alpm::shutdown();
            return 1;
        }
    }

    // --flags: report the compiler and flags used to build packages, then exit.
    // Handled here so it works regardless of the operation and never needs root.
    if (std::find(raw_args.begin(), raw_args.end(), "--flags") != raw_args.end()) {
        try {
            cli::Cli flags_cli = cli::parse(argc, argv);
            config::UserConfig user_cfg;
            try { user_cfg = config::UserConfig::load(); } catch (...) {}
            print_build_flags(apply_user_config(std::move(flags_cli), user_cfg));
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
        alpm::shutdown();
        return 0;
    }

    if (native_install || native_upgrade) {
        try {
            const auto cli = cli::parse(argc, argv);
            if (geteuid() != 0 && alpm::uses_system_root())
                throw package_error("Native repository transactions require root privileges");
            // The parent passes install targets after "--".
            auto targets = cli.packages;
            targets.insert(targets.end(), cli.extra_env.begin(), cli.extra_env.end());
            if (native_install && targets.empty()) throw package_error("no installation targets received");
            if (cli.refresh_db) alpm::refresh_databases();
            const int result = native_upgrade
                ? alpm::system_upgrade(false, cli.noconfirm, cli.ignore, cli.ignoregroup, cli.overwrite)
                : alpm::install(targets, cli.needed, cli.noconfirm, cli.ignore, cli.ignoregroup, cli.overwrite,
                    cli.database_remove ? std::set<std::string>(targets.begin(), targets.end())
                                        : std::set<std::string>{});
            alpm::shutdown();
            return result;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << '\n';
            alpm::shutdown();
            return 1;
        }
    }

    // Keep recipe review, metadata evaluation, fetching and builds in the
    // invoking user's process. Only native transaction children elevate.
    const bool user_build_workflow = (!is_sync_download(raw_args) &&
        (operations::is_sync_upgrade(raw_args) || is_sync_install(raw_args))) ||
        std::any_of(raw_args.begin(), raw_args.end(), [](const auto& argument) {
            return argument == "--aur" || argument == "--build" || argument == "-B" || argument == "-u";
        });
    const bool user_archive_workflow = std::any_of(raw_args.begin(), raw_args.end(), [](const auto& argument) {
        return argument == "--upgrade" || argument.starts_with("-U");
    });
    const bool search_menu = shorthand == operations::Shorthand::Search;
    if (!search_menu && !user_build_workflow && !user_archive_workflow && geteuid() != 0 && alpm::uses_system_root() &&
        operations::requires_root(raw_args)) {
        alpm::shutdown();
        return reexec_with_sudo(argc, argv);
    }

    // Initialize AUR cache only after any required privilege re-exec, so the
    // authorization prompt is immediate and initialization is not duplicated.
    // Local queries skip it: they need no AUR metadata and no network.
    // Searches load it lazily on their AUR worker, overlapping repository work.
    // System upgrades select their own stale/forced info requests, so startup
    // loads disk state without first refreshing every cached package.
    const bool reaches_sync_read = !has_aur_flags(raw_args) && !is_sync_download(raw_args) &&
        !operations::is_sync_upgrade(raw_args) && is_sync_read(raw_args); // mirrors dispatch below
    if ((!is_query_read(raw_args) || has_aur_flags(raw_args)) && !search_menu && !reaches_sync_read)
        aur_cache::init(false, operations::is_sync_upgrade(raw_args)
            ? aur_cache::InitMode::LoadOnly : aur_cache::InitMode::RefreshStale);

    if (raw_args == std::vector<std::string>{"--native-system-upgrade"}) {
        try {
            alpm::refresh_databases();
            int rc = alpm::system_upgrade(false, true);
            alpm::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
    }

    // Search terms are never reinterpreted as operations or privilege requests.
    if (search_menu) {
        try {
            const auto menu_cli = apply_user_config(cli::parse(argc, argv), config::UserConfig::load());
            const int rc = run_search_menu(menu_cli);
            alpm::shutdown();
            aur_cache::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            aur_cache::shutdown();
            return failure_status(e);
        }
    }

    // AUR-specific flags use pacmkr's extended CLI workflow.
    if (has_aur_flags(raw_args)) {
        // fall through to CLI parsing
    } else if (is_sync_download(raw_args)) {
        // Download-only sync (-Sw / -Swy / -Suw): fetch to the cache, install nothing.
        try {
            auto cli = cli::parse(argc, argv);
            if (cli.packages.empty() && !cli.sysupgrade)
                throw std::runtime_error("no targets specified (use -Suw to fetch all pending upgrades)");
            if (cli.refresh_db) alpm::refresh_databases();
            int rc = alpm::download(cli.packages, cli.sysupgrade, cli.noconfirm,
                                    cli.ignore, cli.ignoregroup);
            alpm::shutdown();
            aur_cache::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            aur_cache::shutdown();
            return 1;
        }
    } else if (operations::is_sync_upgrade(raw_args)) {
        // Sync+refresh (-Syu etc.): aur-extended upgrade flow
        cli::Cli cli;
        try {
            cli = cli::parse(argc, argv);
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }

        config::UserConfig user_cfg;
        try {
            user_cfg = config::UserConfig::load();
        } catch (...) {}

        cli = apply_user_config(cli, user_cfg);

        if (!cli.chdir.empty()) {
            try {
                std::filesystem::current_path(cli.chdir);
            } catch (const std::exception& e) {
                std::cerr << "error: cannot change to directory '"
                          << cli.chdir.string() << "': " << e.what() << "\n";
                return 1;
            }
        }

        try {
            if (cli.dry_run) {
                int rc = run_upgrade_dry_run(cli);
                alpm::shutdown();
                aur_cache::shutdown();
                return rc;
            }
            int rc = run_upgrade(cli);
            alpm::shutdown();
            aur_cache::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            aur_cache::shutdown();
            return 1;
        }
    } else if (is_sync_read(raw_args)) {
        // Read-only sync: -Ss, -Si, -Sl, -Sg — use alpm directly
        try {
            int rc = run_sync_read(raw_args);
            // Nothing is left to persist: every cache write is synchronous and
            // a read holds no database lock. Skip freeing the large search
            // structures one node at a time, which is measurable on exit.
            std::cout.flush();
            std::cerr.flush();
            std::_Exit(rc);
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
    } else if (is_query_read(raw_args)) {
        // Read-only query: -Qi, -Ql, -Qm, etc. — use alpm directly
        try {
            int rc = run_query_read(raw_args, cli::parse(argc, argv).packages);
            alpm::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
    } else if (is_aur_query(raw_args)) {
        // Aur-extended query (--aur -Qm): local + AUR out-of-date
        try {
            auto upgrades = alpm::get_upgrades();

            // Show local out-of-date non-repo packages
            for (auto& u : upgrades) {
                if (!aur::is_official_package(u.name)) {
                    std::cout << u.name << " " << u.installed_version << " -> "
                              << u.repo_version << "\n";
                }
            }

            alpm::shutdown();
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
    } else if (is_sync_install(raw_args)) {
        // Sync install: -S pkgname — check repos first, fall back to AUR
        try {
            auto sync_cli = apply_user_config(cli::parse(argc, argv), config::UserConfig::load());
            int rc = run_sync_install(sync_cli);
            alpm::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return failure_status(e);
        }
    } else if (!raw_args.empty() && (raw_args.front() == "-Sy" || raw_args.front() == "--refresh")) {
        try {
            int rc = alpm::refresh_databases();
            alpm::shutdown();
            return rc;
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
    }

    // Parse CLI args for pacmkr-specific operations
    cli::Cli cli;
    try {
        cli = cli::parse(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        alpm::shutdown();
        return 1;
    }

    config::UserConfig user_cfg;
    try {
        user_cfg = config::UserConfig::load();
    } catch (...) {}

    cli = apply_user_config(cli, user_cfg);

    if (!cli.chdir.empty()) {
        try {
            std::filesystem::current_path(cli.chdir);
        } catch (const std::exception& e) {
            std::cerr << "error: cannot change to directory '"
                      << cli.chdir.string() << "': " << e.what() << "\n";
            alpm::shutdown();
            return 1;
        }
    }

    // Dispatch
    try {
        if (cli.operation == cli::Cli::Op::Remove) {
            if (cli.packages.empty()) throw std::runtime_error("no packages specified for removal");
            return alpm::remove(cli.packages, cli.remove_deps || cli.recursive_remove,
                                cli.remove_configs, cli.nosave, cli.noconfirm,
                                cli.recursive_remove, false);
        } else if (cli.operation == cli::Cli::Op::Database) {
            if (cli.packages.empty()) throw std::runtime_error("no packages specified for database operation");
            if (cli.database_add == cli.database_remove)
                throw std::runtime_error("use exactly one of --asexplicit (-Da) or --asdeps (-Dr)");
            return alpm::set_install_reason(cli.packages, cli.database_add);
        } else if (cli.operation == cli::Cli::Op::Deptest) {
            const auto missing = alpm::missing_dependencies(cli.packages);
            for (const auto& dependency : missing) std::cout << dependency << "\n";
            return missing.empty() ? 0 : 127;
        } else if (cli.operation == cli::Cli::Op::Files) {
            if (!cli.files_search && !cli.files_list && !cli.files_info)
                throw std::runtime_error("a file operation such as -Fs is required");
            if (cli.packages.empty()) throw std::runtime_error("no file search term specified");
            bool found = false;
            for (const auto& query : cli.packages) {
                for (const auto& match : alpm::search_sync_files(query)) {
                    found = true;
                    std::cout << match.repository << "/" << match.package << " " << match.path << "\n";
                }
            }
            return found ? 0 : 1;
        } else if (cli.operation == cli::Cli::Op::Upgrade) {
            auto files = cli.packages;
            files.insert(files.end(), cli.extra_env.begin(), cli.extra_env.end());
            return build::install_archives(files, cli);
        } else if (cli.operation == cli::Cli::Op::Sync && cli.sync_clean) {
            // -Sc drops cached versions that are no longer installed; -Scc wipes
            // every cache file and the downloaded sync databases.
            int clean_count = 0;
            for (const auto& arg : raw_args) {
                if (arg == "--clean") ++clean_count;
                else if (arg.size() > 2 && arg[0] == '-' && arg[1] == 'S' && arg[2] != '-')
                    clean_count += static_cast<int>(std::count(arg.begin() + 2, arg.end(), 'c'));
            }
            auto result = alpm::clean_cache(clean_count >= 2, cli.noconfirm);
            std::cout << "==> Removed " << result.files_removed << " file(s), "
                      << human_size(result.bytes_freed) << " reclaimed\n";
            return 0;
        } else if (cli.search.has_value()) {
            aur::search_aur(*cli.search, cli.limit, cli.json_output);
        } else if (cli.refresh) {
            // Refresh AUR cache before upgrade
            aur_cache::refresh();
            return run_upgrade(cli);
        } else if (cli.aur) {
            const int result = run_aur_build(cli);
            alpm::shutdown();
            return result;
        } else if (cli.getpkgbuild && !cli.packages.empty()) {
            // -G: clone recipes without evaluating or building them.
            const std::filesystem::path destination = cli.aur_dir.empty() ? "aur" : cli.aur_dir;
            for (const auto& recipe : aur::download_pkgbuilds(cli.packages, destination,
                                                              static_cast<int>(cli.fetch_jobs)))
                terminal::success("PKGBUILD downloaded to " + recipe.string());
            alpm::shutdown();
            return 0;
        } else if (cli.cleanup) {
            // Cleanup old AUR sources and build logs
            auto stats = aur_cache::cleanup_sources_and_logs(cli.cleanup_age_days);
            std::cout << "==> Cleanup complete:\n";
            std::cout << "  Sources removed: " << stats.sources_removed << "\n";
            std::cout << "  Build logs removed: " << stats.logs_removed << "\n";
            
            // Format bytes freed
            const char* units[] = {"B", "KB", "MB", "GB"};
            int unit_idx = 0;
            double size = static_cast<double>(stats.bytes_freed);
            while (size >= 1024.0 && unit_idx < 3) {
                size /= 1024.0;
                ++unit_idx;
            }
            std::cout << "  Space freed: ";
            if (unit_idx == 0) {
                std::cout << static_cast<std::uint64_t>(stats.bytes_freed);
            } else {
                std::cout.precision(1);
                std::cout << size;
            }
            std::cout << " " << units[unit_idx] << "\n";
            
            aur_cache::shutdown();
            return 0;
        } else if (cli.build_local) {
            // Explicit local PKGBUILD build: --build / -B
            auto sys_config = config::Config::load(cli.config.empty() ? nullptr : &cli.config);
            int rc = run_local_build(cli, sys_config);
            alpm::shutdown();
            return rc;
        } else {
            // No meaningful operation — show help
            cli::print_help();
            alpm::shutdown();
            aur_cache::shutdown();
            return 0;
        }
    } catch (const error& e) {
        std::cerr << "error: " << e.what() << "\n";
        alpm::shutdown();
        aur_cache::shutdown();
        return failure_status(e);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        alpm::shutdown();
        aur_cache::shutdown();
        return 1;
    }

    alpm::shutdown();
    aur_cache::shutdown();
    return 0;
}
