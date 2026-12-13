#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/pacman_config.h"
#include "pacmkr/core/root_config.h"
#include "pacmkr/app/terminal.h"

#include <alpm.h>
#include <alpm_list.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fnmatch.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <optional>
#include <string_view>
#include <sys/utsname.h>
#include <utility>

namespace pacmkr::alpm {

static alpm_handle_t* g_handle{nullptr};
static std::function<void(int, const char*)> g_log_cb;
static bool g_no_confirm{false};
static std::vector<std::string> g_hold_packages;
static std::mutex g_warning_mutex;
static std::unordered_set<std::string> g_emitted_warnings;

// Repository configuration captured at init() time, kept around so a
// root-free upgrade check (see check_pending_repo_upgrades) can stand up its
// own throwaway handle with the same repositories/servers without having to
// re-run root-only setup.
static std::string g_config_path;
static std::vector<pacman_config::Repository> g_repositories;
static std::string g_registration_architecture;

static void clear_emitted_warnings() {
    std::lock_guard<std::mutex> lock(g_warning_mutex);
    g_emitted_warnings.clear();
}

static void emit_warning_once(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_warning_mutex);
    if (g_emitted_warnings.insert(message).second) terminal::warning(message);
}

static void require_root() {
    const char* configured_root = g_handle ? alpm_option_get_root(g_handle) : nullptr;
    const bool isolated_root = configured_root && std::string(configured_root) != "/";
    if (geteuid() != 0 && !isolated_root) {
        throw alpm_error("this operation modifies the system; run pacmkr as root");
    }
}

static std::string last_error(const std::string& action) {
    const auto error = alpm_errno(g_handle);
    std::string message = action + ": " + alpm_strerror(error);
    if (error == ALPM_ERR_HANDLE_LOCK) {
        const char* lockfile = alpm_option_get_lockfile(g_handle);
        message += ". Another package transaction may be running";
        if (lockfile) message += "; lock file: " + std::string(lockfile);
        message += ". If no package manager is running, remove the stale lock file manually";
    }
    return message;
}

struct Prompt {
    std::string text;
    bool default_yes{false};
};

// Defaults are pacman's: anything that removes a conflicting package or silently
// leaves out a requested one must be accepted explicitly.
static Prompt describe(const alpm_question_t& question) {
    const auto name = [](alpm_pkg_t* package) { return std::string(alpm_pkg_get_name(package)); };
    switch (question.type) {
        case ALPM_QUESTION_INSTALL_IGNOREPKG:
            return {name(question.install_ignorepkg.pkg) +
                    " is in IgnorePkg/IgnoreGroup. Install anyway?", true};
        case ALPM_QUESTION_REPLACE_PKG:
            return {"Replace " + name(question.replace.oldpkg) + " with " +
                    name(question.replace.newpkg) + "?", true};
        case ALPM_QUESTION_CONFLICT_PKG: {
            const auto* conflict = question.conflict.conflict;
            return {name(conflict->package1) + " and " + name(conflict->package2) +
                    " are in conflict. Remove " + name(conflict->package2) + "?", false};
        }
        case ALPM_QUESTION_REMOVE_PKGS: {
            std::string packages;
            for (auto* item = question.remove_pkgs.packages; item; item = item->next)
                packages += " " + name(static_cast<alpm_pkg_t*>(item->data));
            return {"Skip packages with unresolved dependencies:" + packages + "?", false};
        }
        case ALPM_QUESTION_CORRUPTED_PKG:
            return {std::string(question.corrupted.filepath) + " is corrupted. Delete it?", true};
        case ALPM_QUESTION_IMPORT_KEY: {
            const auto* key = question.import_key.fingerprint;
            const auto* owner = question.import_key.uid;
            return {"Import signing key " + std::string(key ? key : "(unknown)") +
                    (owner ? " (" + std::string(owner) + ")" : "") + "?", true};
        }
        default: return {"Accept the requested transaction change?", false};
    }
}

static void question_callback(void*, alpm_question_t* question) {
    if (!question) return;
    if (question->type == ALPM_QUESTION_SELECT_PROVIDER) {
        question->select_provider.use_index = 0;
        return;
    }
    const auto prompt = describe(*question);
    if (g_no_confirm) { question->any.answer = prompt.default_yes; return; }
    if (!isatty(STDIN_FILENO)) { question->any.answer = 0; return; }
    std::cout << prompt.text << (prompt.default_yes ? " [Y/n] " : " [y/N] ") << std::flush;
    std::string answer;
    // A closed input declines, whatever the default.
    if (!std::getline(std::cin, answer)) { question->any.answer = 0; return; }
    question->any.answer = answer.empty() ? prompt.default_yes
                                          : answer.front() == 'y' || answer.front() == 'Y';
}

static void progress_callback(void*, alpm_progress_t event, const char* pkg,
                              int percent, size_t total, size_t current) {
    // libalpm drives each transaction phase (keyring/integrity/load/conflict/
    // diskspace checks, then the per-package add/upgrade) from 0 to 100 and calls
    // this callback on every tick — including several times at 100%.  Treating
    // "percent == 100" as the line terminator therefore stacks a fresh progress
    // bar on every trailing tick.  Instead, key the bar on (phase, package):
    // redraw it in place while that identity holds, emit the closing newline the
    // first time it reaches 100%, and drop the redundant 100% ticks that follow.
    static alpm_progress_t current_event{};
    static std::string current_label;
    static bool current_done{false};

    const char* phase = nullptr;
    switch (event) {
        case ALPM_PROGRESS_KEYRING_START:   phase = "Checking keyring"; break;
        case ALPM_PROGRESS_INTEGRITY_START: phase = "Checking integrity"; break;
        case ALPM_PROGRESS_LOAD_START:      phase = "Loading packages"; break;
        case ALPM_PROGRESS_CONFLICTS_START: phase = "Checking conflicts"; break;
        case ALPM_PROGRESS_DISKSPACE_START: phase = "Checking disk space"; break;
        case ALPM_PROGRESS_ADD_START:       phase = "Installing"; break;
        case ALPM_PROGRESS_UPGRADE_START:   phase = "Upgrading"; break;
        case ALPM_PROGRESS_DOWNGRADE_START: phase = "Downgrading"; break;
        case ALPM_PROGRESS_REINSTALL_START: phase = "Reinstalling"; break;
        case ALPM_PROGRESS_REMOVE_START:    phase = "Removing"; break;
        default: break;
    }
    std::string label = phase ? phase : (pkg && *pkg ? pkg : "Transaction");
    if (pkg && *pkg && event <= ALPM_PROGRESS_REMOVE_START)
        label += " " + std::string(pkg);

    const bool same_bar = (event == current_event && label == current_label);
    if (same_bar && current_done && percent >= 100) return;
    if (!same_bar) {
        current_event = event;
        current_label = label;
        current_done = false;
    }

    const bool done = percent >= 100;
    current_done = done;
    terminal::progress(label, percent, current, total, done);
}

static void event_callback(void*, alpm_event_t* event) {
    if (!event) return;
    // libalpm also passes pointers to concrete event structs, including its
    // small, four-byte-aligned "any" event. Do not dereference the union
    // pointer: it has stronger alignment and may exceed the payload's size.
    const auto read = [event]<typename T>() {
        T payload{};
        std::memcpy(&payload, static_cast<const void*>(event), sizeof(payload));
        return payload;
    };
    switch (read.template operator()<alpm_event_type_t>()) {
        case ALPM_EVENT_PKG_RETRIEVE_START: {
            const auto payload = read.template operator()<alpm_event_pkg_retrieve_t>();
            terminal::section("Downloading " + std::to_string(payload.num) +
                              " package(s) (" + terminal::format_bytes(
                                  static_cast<std::uint64_t>(std::max<off_t>(0, payload.total_size))) + ")");
            break;
        }
        case ALPM_EVENT_HOOK_RUN_START: {
            const auto payload = read.template operator()<alpm_event_hook_run_t>();
            terminal::step(payload.position, payload.total,
                           payload.desc ? payload.desc :
                           payload.name ? payload.name : "Running transaction hook");
            break;
        }
        case ALPM_EVENT_SCRIPTLET_INFO: {
            const auto payload = read.template operator()<alpm_event_scriptlet_info_t>();
            if (payload.line) terminal::output(payload.line);
            break;
        }
        default: break;
    }
}

/// Base name for grouping: strip .sig suffix so "foo.db.sig" → "foo.db".
static std::string group_key(const std::string& filename) {
    auto key = filename;
    if (key.size() >= 4 && key.compare(key.size() - 4, 4, ".sig") == 0)
        key.resize(key.size() - 4);
    return key;
}

/// Track a group of downloads that should share one progress bar
/// (a file and its detached signature, for instance).
struct DownloadGroup {
    std::string display_name;       // e.g. "core" or "cachyos-extra-v3"
    struct Bytes { unsigned long long downloaded = 0, total = 0; };
    std::unordered_map<std::string, Bytes> files;  // raw filename -> bytes so far
    int completed_files = 0;        // how many files have finished
    int started_files = 0;          // how many files have been seen (ALPM_DOWNLOAD_INIT)
    bool failed = false;            // a non-signature file failed
    bool fresh = false;             // at least one file was actually fetched
    bool unsigned_repo = false;     // a detached signature was unavailable

    Bytes sum() const {
        Bytes s;
        for (const auto& [_, f] : files) { s.downloaded += f.downloaded; s.total += f.total; }
        return s;
    }
};

/// Groups keyed by base filename. Lives across callback invocations.
static std::unordered_map<std::string, DownloadGroup> download_groups;

static void download_callback(void*, const char* filename,
                              alpm_download_event_type_t event, void* data) {
    const std::string raw = filename ? filename : "database";
    const bool is_signature = raw.size() >= 4 &&
        raw.compare(raw.size() - 4, 4, ".sig") == 0;
    const auto key = group_key(raw);

    // For database files, show a short display name (strip .db/.db.sig)
    std::string display = raw;
    if (!is_signature && raw.ends_with(".db")) {
        display = raw.substr(0, raw.size() - 3);
    } else if (is_signature && raw.ends_with(".db.sig")) {
        display = raw.substr(0, raw.size() - 7);
    } else if (is_signature) {
        display = key;
    }

    switch (event) {
        case ALPM_DOWNLOAD_INIT: {
            auto& grp = download_groups[key];
            if (grp.started_files == 0)
                grp.display_name = display;
            grp.started_files++;
            grp.files[raw];
            const auto sum = grp.sum();
            terminal::transfer(grp.display_name, sum.downloaded, sum.total);
            break;
        }
        case ALPM_DOWNLOAD_PROGRESS: {
            const auto* progress = static_cast<alpm_download_event_progress_t*>(data);
            if (progress) {
                auto& grp = download_groups[key];
                if (grp.display_name.empty()) grp.display_name = display;
                auto& file = grp.files[raw];
                file.downloaded = static_cast<unsigned long long>(progress->downloaded);
                file.total = static_cast<unsigned long long>(progress->total);
                const auto sum = grp.sum();
                terminal::transfer(grp.display_name, sum.downloaded, sum.total);
            }
            break;
        }
        case ALPM_DOWNLOAD_RETRY:
            terminal::warning(std::string("Retrying ") + display + " with another mirror");
            break;
        case ALPM_DOWNLOAD_COMPLETED: {
            const auto* completed = static_cast<alpm_download_event_completed_t*>(data);
            const bool current = completed && completed->result == 1;
            const bool failed = completed && completed->result < 0;

            auto& grp = download_groups[key];
            grp.completed_files++;
            if (completed && completed->total > 0) {
                auto& file = grp.files[raw];
                file.total = static_cast<unsigned long long>(completed->total);
                file.downloaded = file.total;
            }

            if (failed && is_signature) grp.unsigned_repo = true;  // never blocks the group
            else if (failed) grp.failed = true;
            else if (!current) grp.fresh = true;

            // When all files in the group are done, show the final line.
            if (grp.completed_files >= grp.started_files) {
                const auto sum = grp.sum();
                // Fresh data: let the bar summarize size and speed.
                const std::string status = grp.failed ? "failed"
                    : grp.fresh ? ""
                    : grp.unsigned_repo ? "no signature" : "up to date";
                terminal::transfer(grp.display_name.empty() ? display : grp.display_name,
                                   sum.downloaded, sum.total, true, status);
                download_groups.erase(key);
            }
            break;
        }
    }
}

struct Transaction {
    explicit Transaction(int flags, bool no_confirm) {
        require_root();
        g_no_confirm = no_confirm;
        if (alpm_trans_init(g_handle, flags) < 0) throw alpm_error(last_error("cannot start transaction"));
    }
    ~Transaction() { alpm_trans_release(g_handle); g_no_confirm = false; }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
};

/// Name the packages behind a failed prepare, releasing libalpm's list.
static std::string take_prepare_details(alpm_errno_t error, alpm_list_t* data) {
    std::string details;
    for (auto* item = data; item; item = item->next) {
        if (error == ALPM_ERR_CONFLICTING_DEPS) {
            auto* conflict = static_cast<alpm_conflict_t*>(item->data);
            details += "\n  " + std::string(alpm_pkg_get_name(conflict->package1)) +
                       " conflicts with " + alpm_pkg_get_name(conflict->package2);
            alpm_conflict_free(conflict);
        } else if (error == ALPM_ERR_UNSATISFIED_DEPS) {
            auto* missing = static_cast<alpm_depmissing_t*>(item->data);
            char* dependency = alpm_dep_compute_string(missing->depend);
            details += "\n  " + std::string(missing->target) + " requires " +
                       (dependency ? dependency : "an unavailable dependency");
            std::free(dependency);
            alpm_depmissing_free(missing);
        } else if (error == ALPM_ERR_PKG_INVALID_ARCH) {
            details += "\n  " + std::string(static_cast<char*>(item->data)) + " has an invalid architecture";
            std::free(item->data);
        }
    }
    alpm_list_free(data);
    return details;
}

static int commit_transaction() {
    if (!alpm_trans_get_add(g_handle) && !alpm_trans_get_remove(g_handle)) {
        terminal::success("System packages are already current");
        return 0;
    }

    alpm_list_t* data = nullptr;
    if (alpm_trans_prepare(g_handle, &data) < 0) {
        const auto message = last_error("cannot prepare transaction");
        throw alpm_error(message + take_prepare_details(alpm_errno(g_handle), data));
    }
    if (!g_no_confirm) {
        std::cout << "\nPackages to install or upgrade:\n";
        for (auto* item = alpm_trans_get_add(g_handle); item; item = item->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(item->data);
            std::cout << "  " << alpm_pkg_get_name(pkg) << " " << alpm_pkg_get_version(pkg) << "\n";
        }
        if (alpm_trans_get_remove(g_handle)) std::cout << "Packages to remove:\n";
        for (auto* item = alpm_trans_get_remove(g_handle); item; item = item->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(item->data);
            std::cout << "  " << alpm_pkg_get_name(pkg) << " " << alpm_pkg_get_version(pkg) << "\n";
        }
        if (!isatty(STDIN_FILENO)) {
            alpm_list_free(data);
            throw alpm_error("confirmation requires a terminal; use --noconfirm for unattended operation");
        }
        std::cout << "\nProceed with transaction? [Y/n] " << std::flush;
        std::string answer;
        // A closed input declines, whatever the default.
        if (!std::getline(std::cin, answer) ||
            (!answer.empty() && (answer[0] == 'n' || answer[0] == 'N'))) {
            alpm_list_free(data);
            throw alpm_error("transaction cancelled");
        }
    }
    if (alpm_trans_commit(g_handle, &data) < 0) {
        alpm_list_free(data);
        throw alpm_error(last_error("cannot commit transaction"));
    }
    alpm_list_free(data);
    terminal::success("Transaction complete");
    return 0;
}

// ─── Internal helpers ────────────────────────────────────────────────

static std::vector<std::string> list_to_strings(alpm_list_t* list) {
    std::vector<std::string> result;
    for (alpm_list_t* it = list; it; it = it->next) {
        if (it->data) {
            result.emplace_back(static_cast<char*>(it->data));
        }
    }
    return result;
}

static std::vector<std::string> owned_list_to_strings(alpm_list_t* list) {
    auto result = list_to_strings(list);
    alpm_list_free_inner(list, free);
    alpm_list_free(list);
    return result;
}

/// Convert alpm_depend_t* list to display strings.
static std::vector<std::string> deps_to_strings(alpm_list_t* list) {
    std::vector<std::string> result;
    for (alpm_list_t* it = list; it; it = it->next) {
        auto* dep = static_cast<alpm_depend_t*>(it->data);
        if (dep) {
            char* str = alpm_dep_compute_string(dep);
            if (str) {
                result.emplace_back(str);
                free(str);  // alpm_dep_compute_string returns malloc'd memory
            }
        }
    }
    return result;
}

static std::string trim(std::string value) {
    auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

static int signature_level(const std::vector<std::string>& values, int inherited = 0) {
    int level = inherited;
    constexpr int package_bits = ALPM_SIG_PACKAGE | ALPM_SIG_PACKAGE_OPTIONAL |
        ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK;
    constexpr int database_bits = ALPM_SIG_DATABASE | ALPM_SIG_DATABASE_OPTIONAL |
        ALPM_SIG_DATABASE_MARGINAL_OK | ALPM_SIG_DATABASE_UNKNOWN_OK;
    for (const auto& value : values) {
        if (value == "Never") level &= ~(package_bits | database_bits);
        else if (value == "Optional") level |= ALPM_SIG_PACKAGE | ALPM_SIG_PACKAGE_OPTIONAL |
                                                  ALPM_SIG_DATABASE | ALPM_SIG_DATABASE_OPTIONAL;
        else if (value == "Required") {
            level |= ALPM_SIG_PACKAGE | ALPM_SIG_DATABASE;
            level &= ~(ALPM_SIG_PACKAGE_OPTIONAL | ALPM_SIG_DATABASE_OPTIONAL);
        }
        else if (value == "TrustedOnly") level &= ~(ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK |
                                                       ALPM_SIG_DATABASE_MARGINAL_OK | ALPM_SIG_DATABASE_UNKNOWN_OK);
        else if (value == "TrustAll") level |= ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK |
                                                   ALPM_SIG_DATABASE_MARGINAL_OK | ALPM_SIG_DATABASE_UNKNOWN_OK;
        else if (value == "PackageNever") level &= ~package_bits;
        else if (value == "PackageOptional") level |= ALPM_SIG_PACKAGE | ALPM_SIG_PACKAGE_OPTIONAL;
        else if (value == "PackageRequired") { level |= ALPM_SIG_PACKAGE; level &= ~ALPM_SIG_PACKAGE_OPTIONAL; }
        else if (value == "PackageTrustedOnly") level &= ~(ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK);
        else if (value == "PackageTrustAll") level |= ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK;
        else if (value == "DatabaseNever") level &= ~database_bits;
        else if (value == "DatabaseOptional") level |= ALPM_SIG_DATABASE | ALPM_SIG_DATABASE_OPTIONAL;
        else if (value == "DatabaseRequired") { level |= ALPM_SIG_DATABASE; level &= ~ALPM_SIG_DATABASE_OPTIONAL; }
        else if (value == "DatabaseTrustedOnly") level &= ~(ALPM_SIG_DATABASE_MARGINAL_OK | ALPM_SIG_DATABASE_UNKNOWN_OK);
        else if (value == "DatabaseTrustAll") level |= ALPM_SIG_DATABASE_MARGINAL_OK | ALPM_SIG_DATABASE_UNKNOWN_OK;
    }
    return level;
}

static int repository_usage(const std::vector<std::string>& values) {
    int usage = 0;
    for (const auto& value : values) {
        if (value == "All") usage |= ALPM_DB_USAGE_ALL;
        else if (value == "Sync") usage |= ALPM_DB_USAGE_SYNC;
        else if (value == "Search") usage |= ALPM_DB_USAGE_SEARCH;
        else if (value == "Install") usage |= ALPM_DB_USAGE_INSTALL;
        else if (value == "Upgrade") usage |= ALPM_DB_USAGE_UPGRADE;
    }
    return usage;
}

static void add_servers_from_file(alpm_db_t* db, const std::string& path,
                                  const std::string& repository,
                                  const std::string& architecture,
                                  bool sectioned) {
    std::ifstream input(path);
    std::string line, section;
    while (std::getline(input, line)) {
        auto comment = line.find('#');
        if (comment != std::string::npos) line.erase(comment);
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        if (sectioned && section != repository) continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto key = trim(line.substr(0, eq));
        auto value = trim(line.substr(eq + 1));
        if (key == "Include") {
            add_servers_from_file(db, value, repository, architecture, false);
        } else if (key == "Server") {
            for (auto at = value.find("$repo"); at != std::string::npos; at = value.find("$repo"))
                value.replace(at, 5, repository);
            for (auto at = value.find("$arch"); at != std::string::npos; at = value.find("$arch"))
                value.replace(at, 5, architecture);
            if (alpm_db_add_server(db, value.c_str()) < 0)
                throw alpm_error(last_error("cannot add repository server"));
        }
    }
}

// Listings omit what is costly per package: reverse dependencies need a database
// scan, and backup entries come from the installed file list.
static Package pkg_from_alpm(alpm_pkg_t* p, const std::string& origin_db = {},
                             bool full = true) {
    Package pkg{};
    pkg.name       = alpm_pkg_get_name(p)      ? alpm_pkg_get_name(p)      : "";
    pkg.version    = alpm_pkg_get_version(p)   ? alpm_pkg_get_version(p)   : "";
    pkg.desc       = alpm_pkg_get_desc(p)      ? alpm_pkg_get_desc(p)      : "";
    pkg.url        = alpm_pkg_get_url(p)       ? alpm_pkg_get_url(p)       : "";
    pkg.arch       = alpm_pkg_get_arch(p)      ? alpm_pkg_get_arch(p)      : "";
    pkg.packager   = alpm_pkg_get_packager(p)  ? alpm_pkg_get_packager(p)  : "";
    pkg.build_date = static_cast<unsigned long long>(alpm_pkg_get_builddate(p));
    pkg.install_date = static_cast<unsigned long long>(alpm_pkg_get_installdate(p));
    pkg.size       = alpm_pkg_get_size(p);
    pkg.isize      = alpm_pkg_get_isize(p);
    pkg.origin_db  = origin_db;

    auto reason = alpm_pkg_get_reason(p);
    if (reason == ALPM_PKG_REASON_DEPEND)      pkg.reason = Package::Reason::Dependency;
    else if (reason == ALPM_PKG_REASON_EXPLICIT) pkg.reason = Package::Reason::Explicit;
    else                                    pkg.reason = Package::Reason::Unknown;

    pkg.licenses       = list_to_strings(alpm_pkg_get_licenses(p));
    pkg.groups         = list_to_strings(alpm_pkg_get_groups(p));
    pkg.depends        = deps_to_strings(alpm_pkg_get_depends(p));
    pkg.makedepends    = deps_to_strings(alpm_pkg_get_makedepends(p));
    pkg.checkdepends   = deps_to_strings(alpm_pkg_get_checkdepends(p));
    pkg.optdepends     = deps_to_strings(alpm_pkg_get_optdepends(p));
    pkg.conflicts      = deps_to_strings(alpm_pkg_get_conflicts(p));
    pkg.provides       = deps_to_strings(alpm_pkg_get_provides(p));
    pkg.replaces       = deps_to_strings(alpm_pkg_get_replaces(p));
    if (!full) return pkg;
    pkg.required_by    = owned_list_to_strings(alpm_pkg_compute_requiredby(p));
    pkg.optional_for   = owned_list_to_strings(alpm_pkg_compute_optionalfor(p));

    for (alpm_list_t* it = alpm_pkg_get_backup(p); it; it = it->next) {
        auto* entry = static_cast<alpm_backup_t*>(it->data);
        if (entry && entry->name) pkg.backup.emplace_back(entry->name);
    }

    return pkg;
}

/// Ask a yes/no question on the terminal unless confirmations are suppressed.
static bool confirm(const std::string& question, bool no_confirm) {
    if (no_confirm) return true;
    if (!isatty(STDIN_FILENO))
        throw alpm_error(question + " (requires a terminal; pass --noconfirm)");
    std::cout << question << " [Y/n] " << std::flush;
    std::string answer;
    if (!std::getline(std::cin, answer)) return false;
    return answer.empty() || (answer[0] != 'n' && answer[0] != 'N');
}

static void log_callback(void* ctx, alpm_loglevel_t level, const char* fmt, va_list args) {
    (void)ctx;
    if (!fmt) return;

    va_list length_args;
    va_copy(length_args, args);
    const int length = std::vsnprintf(nullptr, 0, fmt, length_args);
    va_end(length_args);
    if (length < 0) return;

    std::vector<char> buffer(static_cast<std::size_t>(length) + 1);
    va_list format_args;
    va_copy(format_args, args);
    std::vsnprintf(buffer.data(), buffer.size(), fmt, format_args);
    va_end(format_args);

    std::string message(buffer.data(), static_cast<std::size_t>(length));
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r'))
        message.pop_back();

    if (g_log_cb) {
        g_log_cb(static_cast<int>(level), message.c_str());
    } else if ((level & ALPM_LOG_ERROR) && !message.empty()) {
        terminal::error(message);
    } else if ((level & ALPM_LOG_WARNING) && !message.empty()) {
        emit_warning_once(message);
    }
}

// ─── Core lookup functions (defined first so others can call them) ──

std::optional<Package> get_local_package(const std::string& name) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    alpm_db_t* localdb = alpm_get_localdb(g_handle);
    if (!localdb) return std::nullopt;
    auto* pkg = alpm_db_get_pkg(localdb, name.c_str());
    if (!pkg) return std::nullopt;
    return pkg_from_alpm(pkg, "local");
}

/// Find "name", or pacman's "repository/name", in repository priority order.
static alpm_pkg_t* find_sync_target(const std::string& target) {
    const auto slash = target.find('/');
    const auto repository = slash == std::string::npos ? std::string{} : target.substr(0, slash);
    const auto name = slash == std::string::npos ? target : target.substr(slash + 1);
    for (alpm_list_t* it = alpm_get_syncdbs(g_handle); it; it = it->next) {
        auto* db = static_cast<alpm_db_t*>(it->data);
        if (!db || (!repository.empty() && repository != alpm_db_get_name(db))) continue;
        if (auto* package = alpm_db_get_pkg(db, name.c_str())) return package;
    }
    return nullptr;
}

std::optional<Package> get_sync_package(const std::string& name) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    auto* pkg = find_sync_target(name);
    if (!pkg) return std::nullopt;
    return pkg_from_alpm(pkg, alpm_db_get_name(alpm_pkg_get_db(pkg)));
}

// ─── Public API ──────────────────────────────────────────────────────

bool uses_system_root() {
    const char* root = g_handle ? alpm_option_get_root(g_handle) : nullptr;
    return root && std::string(root) == "/";
}

void init(const std::string& root, const std::string& db_path, const std::string& requested_config) {
    if (g_handle) return;
    const std::string config_path = requested_config.empty()
        ? (root == "/" ? "/etc/pacman.conf" : root + "/etc/pacman.conf")
        : requested_config;
    std::ifstream config_input(config_path);
    const auto config = pacman_config::parse(config_input);
    const auto& options = config.options;
    g_hold_packages = options.hold_packages;
    const std::string effective_root = root == "/" ? options.root_dir : root;
    const std::string effective_db_path = db_path == "/var/lib/pacman/" ? options.db_path : db_path;
    g_handle = alpm_initialize(effective_root.c_str(), effective_db_path.c_str(), nullptr);
    if (!g_handle) throw alpm_error("Failed to initialize libalpm");
    alpm_option_set_logcb(g_handle, log_callback, nullptr);
    alpm_option_set_questioncb(g_handle, question_callback, nullptr);
    alpm_option_set_progresscb(g_handle, progress_callback, nullptr);
    alpm_option_set_eventcb(g_handle, event_callback, nullptr);
    alpm_option_set_dlcb(g_handle, download_callback, nullptr);
    for (const auto& path : options.cache_dirs) alpm_option_add_cachedir(g_handle, path.c_str());
    alpm_option_set_hookdirs(g_handle, nullptr);
    for (const auto& path : options.hook_dirs) alpm_option_add_hookdir(g_handle, path.c_str());
    alpm_option_set_gpgdir(g_handle, options.gpg_dir.c_str());
    alpm_option_set_logfile(g_handle, options.log_file.c_str());
    if (!options.download_user.empty()) alpm_option_set_sandboxuser(g_handle, options.download_user.c_str());
    alpm_option_set_parallel_downloads(g_handle, options.parallel_downloads);
    alpm_option_set_checkspace(g_handle, options.check_space ? 1 : 0);
    for (const auto& value : options.ignore_packages) alpm_option_add_ignorepkg(g_handle, value.c_str());
    for (const auto& value : options.ignore_groups) alpm_option_add_ignoregroup(g_handle, value.c_str());
    for (const auto& value : options.no_upgrade) alpm_option_add_noupgrade(g_handle, value.c_str());
    for (const auto& value : options.no_extract) alpm_option_add_noextract(g_handle, value.c_str());
    struct utsname system_info{};
    const std::string detected_arch = uname(&system_info) == 0 ? system_info.machine : "x86_64";

    // Parse Architecture and keep all supported targets (for example, x86_64
    // plus x86_64_v2/x86_64_v3 on a capable host).
    std::string arch_value = options.architecture;
    // Strip leading/trailing whitespace (already done in parser, but be safe)
    auto first = arch_value.find_first_not_of(" \t");
    if (first != std::string::npos) arch_value = arch_value.substr(first);
    auto last = arch_value.find_last_not_of(" \t");
    if (last != std::string::npos) arch_value = arch_value.substr(0, last + 1);

    // Strip brackets: [x86_64] -> x86_64 or [auto, x86_64] -> auto, x86_64
    if (arch_value.size() >= 2 && arch_value.front() == '[' && arch_value.back() == ']') {
        arch_value = arch_value.substr(1, arch_value.size() - 2);
    }

    auto trim_check = [](std::string s) -> std::string {
        auto f = s.find_first_not_of(" \t,");
        if (f != std::string::npos) s = s.substr(f);
        auto l = s.find_last_not_of(" \t,");
        if (l != std::string::npos) s = s.substr(0, l + 1);
        return s;
    };

    std::vector<std::string> architectures;
    const auto normalized_arch = trim_check(arch_value);
    if (normalized_arch.empty() || normalized_arch == "auto" ||
        normalized_arch.find("auto") != std::string::npos) {
        // A new handle has no configured package architectures yet. Ask
        // libalpm for the architectures supported by this machine, including
        // x86-64 microarchitecture levels, just as pacman does for "auto".
        // alpm_option_get_physical_architectures() returns a caller-owned list.
        auto* physical_architectures = alpm_option_get_physical_architectures(g_handle);
        for (auto* item = physical_architectures;
             item; item = item->next) {
            if (item->data) architectures.emplace_back(static_cast<char*>(item->data));
        }
        alpm_list_free_inner(physical_architectures, std::free);
        alpm_list_free(physical_architectures);
        if (architectures.empty()) architectures.push_back(detected_arch);
    } else {
        std::istringstream values(normalized_arch);
        for (std::string architecture; values >> architecture;) {
            if (!architecture.empty() && architecture.back() == ',') architecture.pop_back();
            if (!architecture.empty()) architectures.push_back(std::move(architecture));
        }
    }

    // The $arch variable in mirror URLs is the base machine architecture, never
    // a microarchitecture level. libalpm returns that base architecture first
    // for Architecture=auto; CachyOS mirrorlists append the level as literal
    // text ("$arch_v3") and Arch mirrors use "$repo/os/$arch".
    const std::string url_architecture =
        architectures.empty() ? detected_arch : architectures.front();

    for (const auto& architecture : architectures) {
        if (alpm_option_add_architecture(g_handle, architecture.c_str()) < 0)
            throw alpm_error(last_error("cannot set package architecture"));
    }
    const std::string& architecture = url_architecture;
    const int default_siglevel = signature_level(options.sig_level);
    alpm_option_set_default_siglevel(g_handle, default_siglevel);
    alpm_option_set_local_file_siglevel(g_handle, options.local_file_sig_level.empty()
        ? default_siglevel : signature_level(options.local_file_sig_level));
    alpm_option_set_remote_file_siglevel(g_handle, options.remote_file_sig_level.empty()
        ? default_siglevel : signature_level(options.remote_file_sig_level));
    auto repositories = config.repositories;
    if (repositories.empty()) {
        repositories = {
            {"core", {}, {"All"}},
            {"extra", {}, {"All"}},
            {"multilib", {}, {"All"}},
        };
    }
    for (const auto& repository : repositories) {
        const int siglevel = repository.sig_level.empty()
            ? ALPM_SIG_USE_DEFAULT : signature_level(repository.sig_level, default_siglevel);
        auto* db = alpm_register_syncdb(g_handle, repository.name.c_str(), siglevel);
        if (!db) throw alpm_error(last_error("cannot register repository " + repository.name));
        if (alpm_db_set_usage(db, repository_usage(repository.usage)) < 0)
            throw alpm_error(last_error("cannot set repository usage for " + repository.name));
        add_servers_from_file(db, config_path, repository.name, architecture, true);
    }

    g_config_path = config_path;
    g_repositories = repositories;
    g_registration_architecture = architecture;
}

void reload() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    const std::string root = alpm_option_get_root(g_handle);
    const std::string database = alpm_option_get_dbpath(g_handle);
    const auto configuration = g_config_path;
    shutdown();
    init(root, database, configuration);
}

void shutdown() {
    if (g_handle) { alpm_release(g_handle); g_handle = nullptr; }
    g_hold_packages.clear();
    g_config_path.clear();
    g_repositories.clear();
    g_registration_architecture.clear();
}

void set_log_callback(std::function<void(int, const char*)> cb) {
    g_log_cb = std::move(cb);
}

int refresh_databases(bool force) {
    require_root();
    auto* databases = alpm_get_syncdbs(g_handle);
    if (!databases) return 0;

    terminal::info("Refreshing repository databases");

    // Submit every sync database in one operation. libalpm schedules their
    // transfers concurrently up to the pacman.conf ParallelDownloads limit.
    // Calling alpm_db_update once per database serializes those transfers.
    if (alpm_db_update(g_handle, databases, force ? 1 : 0) < 0) {
        throw alpm_error(last_error("failed to synchronize package databases"));
    }
    return 0;
}

static void apply_transaction_options(const std::vector<std::string>& ignore,
                                      const std::vector<std::string>& ignore_groups,
                                      const std::vector<std::string>& overwrite) {
    for (const auto& value : ignore) alpm_option_add_ignorepkg(g_handle, value.c_str());
    for (const auto& value : ignore_groups) alpm_option_add_ignoregroup(g_handle, value.c_str());
    for (const auto& value : overwrite) alpm_option_add_overwrite_file(g_handle, value.c_str());
}

static void warn_about_newer_local_packages() {
    auto* localdb = alpm_get_localdb(g_handle);
    if (!localdb) return;

    for (auto* local_item = alpm_db_get_pkgcache(localdb);
         local_item; local_item = local_item->next) {
        auto* local_pkg = static_cast<alpm_pkg_t*>(local_item->data);
        const char* name = local_pkg ? alpm_pkg_get_name(local_pkg) : nullptr;
        const char* local_version = local_pkg ? alpm_pkg_get_version(local_pkg) : nullptr;
        if (!name || !local_version) continue;

        for (auto* db_item = alpm_get_syncdbs(g_handle); db_item; db_item = db_item->next) {
            auto* db = static_cast<alpm_db_t*>(db_item->data);
            int usage = 0;
            if (!db || alpm_db_get_usage(db, &usage) < 0 ||
                !(usage & ALPM_DB_USAGE_UPGRADE)) continue;

            auto* sync_pkg = alpm_db_get_pkg(db, name);
            if (!sync_pkg) continue;
            const char* sync_version = alpm_pkg_get_version(sync_pkg);
            const char* repository = alpm_db_get_name(db);
            if (sync_version && repository &&
                alpm_pkg_vercmp(local_version, sync_version) > 0) {
                emit_warning_once(std::string(name) + ": local (" + local_version +
                    ") is newer than " + repository + " (" + sync_version + ")");
            }
            break; // Repository priority selects the first upgrade-enabled match.
        }
    }
}

/// Commit, recording newly installed members of `dependencies` as installed
/// for another package. Packages that were already installed keep their reason.
static int commit_as_dependencies(const std::set<std::string>& dependencies) {
    auto* local = alpm_get_localdb(g_handle);
    std::vector<std::string> added;
    for (const auto& name : dependencies)
        if (!alpm_db_get_pkg(local, name.c_str())) added.push_back(name);
    const int result = commit_transaction();
    if (result != 0) return result;
    for (const auto& name : added) {
        auto* package = alpm_db_get_pkg(local, name.c_str());
        // The files are installed either way, so report rather than fail.
        if (package && alpm_pkg_set_reason(package, ALPM_PKG_REASON_DEPEND) < 0)
            terminal::warning(last_error("cannot record " + name + " as a dependency"));
    }
    return 0;
}

int install(const std::vector<std::string>& packages, bool needed, bool no_confirm,
            const std::vector<std::string>& ignore,
            const std::vector<std::string>& ignore_groups,
            const std::vector<std::string>& overwrite,
            const std::set<std::string>& as_dependencies) {
    apply_transaction_options(ignore, ignore_groups, overwrite);
    Transaction tx(needed ? ALPM_TRANS_FLAG_NEEDED : 0, no_confirm);
    for (const auto& name : packages) {
        auto* found = find_sync_target(name);
        if (!found) throw alpm_error("repository package not found: " + name);
        if (alpm_add_pkg(g_handle, found) < 0) throw alpm_error(last_error("cannot add " + name));
    }
    return commit_as_dependencies(as_dependencies);
}

int system_upgrade(bool allow_downgrade, bool no_confirm,
                   const std::vector<std::string>& ignore,
                   const std::vector<std::string>& ignore_groups,
                   const std::vector<std::string>& overwrite) {
    apply_transaction_options(ignore, ignore_groups, overwrite);
    Transaction tx(0, no_confirm);
    clear_emitted_warnings();
    warn_about_newer_local_packages();
    if (alpm_sync_sysupgrade(g_handle, allow_downgrade ? 1 : 0) < 0)
        throw alpm_error(last_error("cannot calculate system upgrade"));
    return commit_transaction();
}

int remove(const std::vector<std::string>& packages, bool recurse, bool cascade,
           bool no_save, bool no_confirm, bool recurse_all, bool nodeps) {
    int flags = (recurse ? ALPM_TRANS_FLAG_RECURSE : 0) |
                (cascade ? ALPM_TRANS_FLAG_CASCADE : 0) |
                (no_save ? ALPM_TRANS_FLAG_NOSAVE : 0) |
                (recurse_all ? ALPM_TRANS_FLAG_RECURSEALL : 0) |
                (nodeps ? ALPM_TRANS_FLAG_NODEPS : 0);
    Transaction tx(flags, no_confirm);
    auto* local = alpm_get_localdb(g_handle);
    for (const auto& name : packages) {
        if (std::find(g_hold_packages.begin(), g_hold_packages.end(), name) != g_hold_packages.end())
            throw alpm_error("refusing to remove HoldPkg package: " + name);
        auto* pkg = alpm_db_get_pkg(local, name.c_str());
        if (!pkg) throw alpm_error("installed package not found: " + name);
        if (alpm_remove_pkg(g_handle, pkg) < 0) throw alpm_error(last_error("cannot remove " + name));
    }
    return commit_transaction();
}

int download(const std::vector<std::string>& packages, bool sysupgrade, bool no_confirm,
             const std::vector<std::string>& ignore,
             const std::vector<std::string>& ignore_groups) {
    apply_transaction_options(ignore, ignore_groups, {});
    Transaction tx(ALPM_TRANS_FLAG_DOWNLOADONLY, no_confirm);
    if (sysupgrade && alpm_sync_sysupgrade(g_handle, 0) < 0)
        throw alpm_error(last_error("cannot calculate system upgrade"));
    for (const auto& name : packages) {
        auto* found = find_sync_target(name);
        if (!found) throw alpm_error("repository package not found: " + name);
        if (alpm_add_pkg(g_handle, found) < 0) throw alpm_error(last_error("cannot add " + name));
    }
    return commit_transaction();
}

int install_files(const std::vector<std::string>& paths, bool no_confirm,
                  const std::set<std::string>& as_dependencies) {
    Transaction tx(0, no_confirm);

    // Split remote URLs from local paths and download the former into the cache.
    std::vector<std::string> local_paths;
    alpm_list_t* urls = nullptr;
    for (const auto& path : paths) {
        if (path.find("://") != std::string::npos)
            urls = alpm_list_add(urls, strdup(path.c_str()));
        else
            local_paths.push_back(path);
    }
    if (urls) {
        alpm_list_t* fetched = nullptr;
        const int rc = alpm_fetch_pkgurl(g_handle, urls, &fetched);
        alpm_list_free_inner(urls, free);
        alpm_list_free(urls);
        if (rc != 0) {
            alpm_list_free(fetched);
            throw alpm_error(last_error("cannot download package URL"));
        }
        for (alpm_list_t* it = fetched; it; it = it->next)
            if (it->data) local_paths.emplace_back(static_cast<char*>(it->data));
        alpm_list_free_inner(fetched, free);
        alpm_list_free(fetched);
    }

    for (const auto& path : local_paths) {
        alpm_pkg_t* pkg = nullptr;
        if (alpm_pkg_load(g_handle, path.c_str(), 1, alpm_option_get_local_file_siglevel(g_handle), &pkg) < 0)
            throw alpm_error(last_error("cannot load package " + path));
        if (alpm_add_pkg(g_handle, pkg) < 0) throw alpm_error(last_error("cannot add package " + path));
    }
    return commit_as_dependencies(as_dependencies);
}

Package load_package_file(const std::string& path) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    alpm_pkg_t* pkg = nullptr;
    if (alpm_pkg_load(g_handle, path.c_str(), 1,
                      alpm_option_get_local_file_siglevel(g_handle), &pkg) < 0 || !pkg)
        throw alpm_error(last_error("cannot load package file " + path));
    Package result = pkg_from_alpm(pkg, "file");
    if (auto* files = alpm_pkg_get_files(pkg)) {
        result.files.reserve(files->count);
        for (std::size_t i = 0; i < files->count; ++i)
            if (files->files[i].name) result.files.emplace_back(files->files[i].name);
    }
    alpm_pkg_free(pkg);
    return result;
}

std::string get_changelog(const std::string& name) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    auto* pkg = alpm_db_get_pkg(alpm_get_localdb(g_handle), name.c_str());
    if (!pkg) throw alpm_error("installed package not found: " + name);
    void* stream = alpm_pkg_changelog_open(pkg);
    if (!stream) return {};
    std::string out;
    char buffer[4096];
    for (size_t read; (read = alpm_pkg_changelog_read(buffer, sizeof(buffer), pkg, stream)) != 0;)
        out.append(buffer, read);
    alpm_pkg_changelog_close(pkg, stream);
    return out;
}

CacheCleanResult clean_cache(bool all, bool no_confirm) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    require_root();
    namespace fs = std::filesystem;
    auto* localdb = alpm_get_localdb(g_handle);
    CacheCleanResult result{};

    for (auto* it = alpm_option_get_cachedirs(g_handle); it; it = it->next) {
        const auto* raw = static_cast<const char*>(it->data);
        if (!raw) continue;
        const fs::path dir(raw);
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        if (!confirm((all ? "Remove all files from " : "Remove unused packages from ")
                     + dir.string() + "?", no_confirm))
            continue;

        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const fs::path file = entry.path();

            bool drop = all;
            if (!all) {
                if (file.filename().string().find(".pkg.tar") == std::string::npos) continue;
                alpm_pkg_t* pkg = nullptr;
                if (alpm_pkg_load(g_handle, file.c_str(), 0, 0, &pkg) == 0 && pkg) {
                    auto* held = alpm_db_get_pkg(localdb, alpm_pkg_get_name(pkg));
                    drop = !held || alpm_pkg_vercmp(alpm_pkg_get_version(pkg),
                                                   alpm_pkg_get_version(held)) != 0;
                    alpm_pkg_free(pkg);
                } else {
                    drop = false;  // unreadable archive — leave it in place
                }
            }
            if (!drop) continue;

            const auto size = fs::file_size(file, ec);
            if (fs::remove(file, ec)) {
                ++result.files_removed;
                if (!ec) result.bytes_freed += static_cast<unsigned long long>(size);
            }
            std::error_code sig_ec;
            fs::remove(fs::path(file) += ".sig", sig_ec);
        }
    }

    if (all) {
        if (const char* dbpath = alpm_option_get_dbpath(g_handle)) {
            const fs::path sync = fs::path(dbpath) / "sync";
            std::error_code ec;
            if (fs::is_directory(sync, ec) &&
                confirm("Remove downloaded sync databases from " + sync.string() + "?", no_confirm)) {
                for (const auto& entry : fs::directory_iterator(sync, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    const auto size = fs::file_size(entry.path(), ec);
                    if (fs::remove(entry.path(), ec)) {
                        ++result.files_removed;
                        if (!ec) result.bytes_freed += static_cast<unsigned long long>(size);
                    }
                }
            }
        }
    }

    return result;
}

std::vector<Package> get_local_packages() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    alpm_db_t* localdb = alpm_get_localdb(g_handle);
    if (!localdb) throw alpm_error("Failed to get local database");
    std::vector<Package> result;
    for (alpm_list_t* it = alpm_db_get_pkgcache(localdb); it; it = it->next) {
        auto* pkg = static_cast<alpm_pkg_t*>(it->data);
        if (pkg) result.push_back(pkg_from_alpm(pkg, "local", false));
    }
    return result;
}

std::vector<std::pair<std::string, std::string>> list_local_versions() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    alpm_db_t* localdb = alpm_get_localdb(g_handle);
    if (!localdb) throw alpm_error("Failed to get local database");
    std::vector<std::pair<std::string, std::string>> result;
    // Name and version come from the database index; no package files are read.
    for (alpm_list_t* it = alpm_db_get_pkgcache(localdb); it; it = it->next) {
        auto* pkg = static_cast<alpm_pkg_t*>(it->data);
        if (pkg) result.emplace_back(alpm_pkg_get_name(pkg), alpm_pkg_get_version(pkg));
    }
    return result;
}

std::vector<std::pair<std::string, std::string>> list_local_versions_fast() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    // Local entries are directories named "<name>-<pkgver>-<pkgrel>"; reading
    // the names avoids parsing every desc file as alpm_db_get_pkgcache does.
    const char* dbpath = alpm_option_get_dbpath(g_handle);
    std::vector<std::pair<std::string, std::string>> result;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(std::filesystem::path(dbpath ? dbpath : "") / "local", ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const auto entry = it->path().filename().string();
        const auto release = entry.rfind('-');
        if (release == std::string::npos || release == 0) continue;
        const auto version = entry.rfind('-', release - 1);
        if (version == std::string::npos || version == 0) continue;
        result.emplace_back(entry.substr(0, version), entry.substr(version + 1));
    }
    if (ec) return list_local_versions();
    return result;
}

bool is_unrequired(const std::string& name, bool check_optional) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    auto* pkg = alpm_db_get_pkg(alpm_get_localdb(g_handle), name.c_str());
    if (!pkg) throw alpm_error("installed package not found: " + name);
    const auto none = [](alpm_list_t* owned) { return owned_list_to_strings(owned).empty(); };
    return none(alpm_pkg_compute_requiredby(pkg)) &&
           (!check_optional || none(alpm_pkg_compute_optionalfor(pkg)));
}

std::vector<Package> get_foreign_packages() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    alpm_db_t* localdb = alpm_get_localdb(g_handle);
    if (!localdb) throw alpm_error("Failed to get local database");

    std::vector<Package> result;
    for (alpm_list_t* item = alpm_db_get_pkgcache(localdb); item; item = item->next) {
        auto* pkg = static_cast<alpm_pkg_t*>(item->data);
        const char* name = pkg ? alpm_pkg_get_name(pkg) : nullptr;
        if (!name) continue;

        bool found_in_sync = false;
        for (alpm_list_t* db_item = alpm_get_syncdbs(g_handle);
             db_item; db_item = db_item->next) {
            auto* db = static_cast<alpm_db_t*>(db_item->data);
            if (db && alpm_db_get_pkg(db, name)) {
                found_in_sync = true;
                break;
            }
        }
        if (!found_in_sync) result.push_back(pkg_from_alpm(pkg, "local", false));
    }

    std::sort(result.begin(), result.end(),
              [](const Package& lhs, const Package& rhs) {
                  return lhs.name < rhs.name;
              });
    return result;
}

std::vector<std::string> get_sync_db_names() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<std::string> result;
    for (alpm_list_t* it = alpm_get_syncdbs(g_handle); it; it = it->next) {
        auto* db = static_cast<alpm_db_t*>(it->data);
        if (db && alpm_db_get_name(db)) result.emplace_back(alpm_db_get_name(db));
    }
    return result;
}

namespace {

// Loading libalpm's package caches decompresses and parses every sync
// database, which dominates search latency. Search needs only four strings per
// package, so persist them keyed by the identity of each database file.
// Refreshes replace the files, changing their inode, size or mtime.
constexpr std::string_view kSearchCorpusMagic = "PACMKR-REPO-CORPUS-2\n";

std::uint64_t fnv(std::uint64_t hash, std::string_view bytes) {
    for (unsigned char byte : bytes) { hash ^= byte; hash *= 1099511628211ULL; }
    return hash;
}

std::filesystem::path search_corpus_path() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
        return std::filesystem::path(xdg) / "pacmkr/repo-search.corpus";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".cache/pacmkr/repo-search.corpus";
    return std::filesystem::temp_directory_path() / ("pacmkr-" + std::to_string(getuid())) / "repo-search.corpus";
}

std::uint64_t search_corpus_signature() {
    std::uint64_t hash = fnv(14695981039346656037ULL, kSearchCorpusMagic);
    const char* dbpath = alpm_option_get_dbpath(g_handle);
    const char* dbext = alpm_option_get_dbext(g_handle);
    hash = fnv(hash, dbpath ? dbpath : "");
    for (auto* it = alpm_get_syncdbs(g_handle); it; it = it->next) {
        auto* db = static_cast<alpm_db_t*>(it->data);
        if (!db) continue;
        const std::string name = alpm_db_get_name(db) ? alpm_db_get_name(db) : "";
        const auto file = std::string(dbpath ? dbpath : "") + "sync/" + name + (dbext ? dbext : ".db");
        struct stat info{};
        std::string identity = name + '\0';
        if (::stat(file.c_str(), &info) == 0) {
            identity += std::to_string(info.st_dev) + ':' + std::to_string(info.st_ino) + ':' +
                        std::to_string(info.st_size) + ':' + std::to_string(info.st_mtim.tv_sec) + '.' +
                        std::to_string(info.st_mtim.tv_nsec);
        } else identity += "missing";
        hash = fnv(hash, identity);
        hash ^= 0xff; hash *= 1099511628211ULL;
    }
    return hash;
}

std::optional<std::vector<SearchPackage>> load_search_corpus(const std::filesystem::path& path,
                                                             std::uint64_t signature) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size < kSearchCorpusMagic.size() + 24 || size > 256 * 1024 * 1024) return std::nullopt;
    std::ifstream input(path, std::ios::binary);
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) return std::nullopt;
    std::string_view view(bytes);
    if (!view.starts_with(kSearchCorpusMagic)) return std::nullopt;
    const auto integer = [](std::string_view data) {
        std::uint64_t value{};
        for (unsigned int i = 0; i < 8; ++i)
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[i])) << (8 * i);
        return value;
    };
    const auto body = view.substr(0, view.size() - 8);
    if (integer(view.substr(view.size() - 8)) != fnv(14695981039346656037ULL, body)) return std::nullopt;
    auto rest = body.substr(kSearchCorpusMagic.size());
    if (integer(rest) != signature) return std::nullopt;
    const auto count = integer(rest.substr(8));
    rest.remove_prefix(16);
    if (count > rest.size() / 4) return std::nullopt;
    std::vector<SearchPackage> packages(static_cast<std::size_t>(count));
    std::string provides;
    for (auto& package : packages) {
        for (auto* field : {&package.name, &package.version, &package.desc, &package.origin_db, &provides}) {
            const auto end = rest.find('\0');
            if (end == std::string_view::npos) return std::nullopt;
            field->assign(rest.substr(0, end));
            rest.remove_prefix(end + 1);
        }
        for (std::size_t start = 0; start < provides.size();) {
            auto end = provides.find(' ', start);
            if (end == std::string::npos) end = provides.size();
            if (end > start) package.provides.emplace_back(provides, start, end - start);
            start = end + 1;
        }
    }
    if (!rest.empty()) return std::nullopt;
    return packages;
}

void save_search_corpus(const std::filesystem::path& path, std::uint64_t signature,
                        const std::vector<SearchPackage>& packages) {
    std::string bytes(kSearchCorpusMagic);
    const auto append = [&](std::uint64_t value) {
        for (unsigned int i = 0; i < 8; ++i) bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
    };
    append(signature);
    append(packages.size());
    for (const auto& package : packages) {
        std::string provides;
        for (const auto& name : package.provides) {
            if (name.empty() || name.find(' ') != std::string::npos) return;
            if (!provides.empty()) provides += ' ';
            provides += name;
        }
        for (const std::string* field : {&package.name, &package.version, &package.desc, &package.origin_db,
                                         static_cast<const std::string*>(&provides)}) {
            if (field->find('\0') != std::string::npos) return; // not representable; skip caching
            bytes += *field;
            bytes.push_back('\0');
        }
    }
    append(fnv(14695981039346656037ULL, bytes));
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return;
    const auto temporary = path.string() + ".tmp-" + std::to_string(getpid());
    {
        std::ofstream output(temporary, std::ios::binary);
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.flush();
        if (!output) { std::filesystem::remove(temporary, ec); return; }
    }
    std::filesystem::rename(temporary, path, ec);
    if (ec) std::filesystem::remove(temporary, ec);
}

} // namespace

std::vector<SearchPackage> get_sync_search_packages() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    const auto signature = search_corpus_signature();
    const auto cache = search_corpus_path();
    if (auto cached = load_search_corpus(cache, signature)) return std::move(*cached);
    std::vector<SearchPackage> result;
    for (auto* it = alpm_get_syncdbs(g_handle); it; it = it->next) {
        auto* db = static_cast<alpm_db_t*>(it->data);
        if (!db) continue;
        const auto* repository = alpm_db_get_name(db);
        for (auto* entry = alpm_db_get_pkgcache(db); entry; entry = entry->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(entry->data);
            if (!pkg) continue;
            const auto* name = alpm_pkg_get_name(pkg);
            const auto* version = alpm_pkg_get_version(pkg);
            const auto* description = alpm_pkg_get_desc(pkg);
            SearchPackage search_entry{name ? name : "", version ? version : "",
                                description ? description : "", repository ? repository : ""};
            for (auto* provided = alpm_pkg_get_provides(pkg); provided; provided = provided->next) {
                const auto* dependency = static_cast<alpm_depend_t*>(provided->data);
                if (!dependency || !dependency->name || !*dependency->name) continue;
                std::string provided_name = dependency->name;
                // Sonames ("libfoo.so") describe ABI, not something people search for.
                if (provided_name.find(".so") != std::string::npos) continue;
                if (provided_name.find(' ') != std::string::npos || provided_name == search_entry.name) continue;
                search_entry.provides.push_back(std::move(provided_name));
            }
            result.push_back(std::move(search_entry));
        }
    }
    save_search_corpus(cache, signature, result);
    return result;
}

std::string build_environment_snapshot() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<std::string> packages;
    for (auto* it = alpm_db_get_pkgcache(alpm_get_localdb(g_handle)); it; it = it->next) {
        auto* package = static_cast<alpm_pkg_t*>(it->data);
        const auto* name = alpm_pkg_get_name(package);
        const auto* version = alpm_pkg_get_version(package);
        const auto* architecture = alpm_pkg_get_arch(package);
        packages.push_back(std::string(name ? name : "") + "\t" + (version ? version : "") + "\t" +
                           (architecture ? architecture : "") + "\n");
    }
    std::sort(packages.begin(), packages.end());
    std::string snapshot = std::string(alpm_option_get_root(g_handle)) + "\n" + alpm_option_get_dbpath(g_handle) + "\n";
    for (const auto& package : packages) snapshot += package;
    return snapshot;
}

std::vector<Package> search_sync(const std::string& query) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<Package> result;
    std::string q_lower = query;
    std::transform(q_lower.begin(), q_lower.end(), q_lower.begin(), ::tolower);

    for (alpm_list_t* it = alpm_get_syncdbs(g_handle); it; it = it->next) {
        auto* db = static_cast<alpm_db_t*>(it->data);
        if (!db) continue;
        for (alpm_list_t* pit = alpm_db_get_pkgcache(db); pit; pit = pit->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(pit->data);
            if (!pkg) continue;
            bool matched = false;
            const char* pname = alpm_pkg_get_name(pkg);
            const char* pdesc = alpm_pkg_get_desc(pkg);
            if (pname) {
                std::string n_lower = pname;
                std::transform(n_lower.begin(), n_lower.end(), n_lower.begin(), ::tolower);
                if (n_lower.find(q_lower) != std::string::npos) matched = true;
            }
            if (!matched && pdesc && !q_lower.empty()) {
                std::string d_lower = pdesc;
                std::transform(d_lower.begin(), d_lower.end(), d_lower.begin(), ::tolower);
                if (d_lower.find(q_lower) != std::string::npos) matched = true;
            }
            if (matched) result.push_back(pkg_from_alpm(pkg, alpm_db_get_name(db)));
        }
    }
    return result;
}

std::vector<RepoPkg> list_sync_packages() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<RepoPkg> result;
    for (alpm_list_t* it = alpm_get_syncdbs(g_handle); it; it = it->next) {
        auto* db = static_cast<alpm_db_t*>(it->data);
        if (!db || !alpm_db_get_name(db)) continue;
        const char* dbname = alpm_db_get_name(db);
        for (alpm_list_t* pit = alpm_db_get_pkgcache(db); pit; pit = pit->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(pit->data);
            if (!pkg) continue;
            RepoPkg rp{};
            rp.db     = dbname;
            rp.name   = alpm_pkg_get_name(pkg)  ? alpm_pkg_get_name(pkg)  : "";
            rp.version = alpm_pkg_get_version(pkg) ? alpm_pkg_get_version(pkg) : "";
            result.push_back(std::move(rp));
        }
    }
    return result;
}

std::vector<std::string> list_package_files(const std::string& name) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    auto* pkg = alpm_db_get_pkg(alpm_get_localdb(g_handle), name.c_str());
    if (!pkg) return {};
    auto* files = alpm_pkg_get_files(pkg);
    std::vector<std::string> result;
    if (!files) return result;
    result.reserve(files->count);
    for (std::size_t i = 0; i < files->count; ++i)
        if (files->files[i].name) result.emplace_back(files->files[i].name);
    return result;
}

std::optional<std::string> find_file_owner(const std::string& path) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::string relative = path;
    while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
    for (auto* item = alpm_db_get_pkgcache(alpm_get_localdb(g_handle)); item; item = item->next) {
        auto* pkg = static_cast<alpm_pkg_t*>(item->data);
        if (alpm_filelist_contains(alpm_pkg_get_files(pkg), relative.c_str()))
            return std::string(alpm_pkg_get_name(pkg));
    }
    return std::nullopt;
}

std::vector<PackageGroup> list_sync_groups() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<PackageGroup> result;
    for (auto* db_item = alpm_get_syncdbs(g_handle); db_item; db_item = db_item->next) {
        auto* db = static_cast<alpm_db_t*>(db_item->data);
        for (auto* item = alpm_db_get_groupcache(db); item; item = item->next) {
            auto* group = static_cast<alpm_group_t*>(item->data);
            PackageGroup out{alpm_db_get_name(db), group->name, {}};
            for (auto* pkg_item = group->packages; pkg_item; pkg_item = pkg_item->next)
                out.packages.emplace_back(alpm_pkg_get_name(static_cast<alpm_pkg_t*>(pkg_item->data)));
            result.push_back(std::move(out));
        }
    }
    return result;
}

std::vector<FileMatch> search_sync_files(const std::string& query) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<FileMatch> result;
    for (auto* db_item = alpm_get_syncdbs(g_handle); db_item; db_item = db_item->next) {
        auto* db = static_cast<alpm_db_t*>(db_item->data);
        if (!db) continue;
        for (auto* pkg_item = alpm_db_get_pkgcache(db); pkg_item; pkg_item = pkg_item->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(pkg_item->data);
            const auto* files = pkg ? alpm_pkg_get_files(pkg) : nullptr;
            if (!files) continue;
            for (size_t i = 0; i < files->count; ++i) {
                const char* name = files->files[i].name;
                if (name && std::string(name).find(query) != std::string::npos)
                    result.push_back({alpm_db_get_name(db), alpm_pkg_get_name(pkg), name});
            }
        }
    }
    return result;
}

std::vector<std::string> missing_dependencies(const std::vector<std::string>& dependencies) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<std::string> missing;
    auto* packages = alpm_db_get_pkgcache(alpm_get_localdb(g_handle));
    for (const auto& dependency : dependencies)
        if (!alpm_find_satisfier(packages, dependency.c_str())) missing.push_back(dependency);
    return missing;
}

int vercmp(const std::string& a, const std::string& b) {
    const int result = alpm_pkg_vercmp(a.c_str(), b.c_str());
    return result < 0 ? -1 : (result > 0 ? 1 : 0);
}

std::optional<std::string> local_satisfier(const std::string& dep_spec) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    auto* packages = alpm_db_get_pkgcache(alpm_get_localdb(g_handle));
    auto* satisfier = alpm_find_satisfier(packages, dep_spec.c_str());
    if (!satisfier) return std::nullopt;
    return std::string(alpm_pkg_get_name(satisfier));
}

struct ReadOnlyDatabase::Impl {
    std::unique_ptr<alpm_handle_t, decltype(&alpm_release)> handle{nullptr, &alpm_release};
    std::vector<std::unique_ptr<alpm_pkg_t, decltype(&alpm_pkg_free)>> overlays;
    std::set<std::string> overlay_names;
    std::optional<std::string> find(alpm_list_t* base, const std::string& expression, bool include_overlays) const {
        struct List { alpm_list_t* value{}; ~List() { alpm_list_free(value); } } packages;
        if (include_overlays)
            for (const auto& package : overlays) packages.value = alpm_list_add(packages.value, package.get());
        for (auto* item = base; item; item = item->next) {
            auto* package = static_cast<alpm_pkg_t*>(item->data);
            if (!overlay_names.contains(alpm_pkg_get_name(package))) packages.value = alpm_list_add(packages.value, package);
        }
        auto* package = alpm_find_satisfier(packages.value, expression.c_str());
        return package ? std::optional<std::string>(alpm_pkg_get_name(package)) : std::nullopt;
    }
};
ReadOnlyDatabase::ReadOnlyDatabase(const std::string& directory, const std::vector<std::string>& archives) : impl_(std::make_unique<Impl>()) {
    namespace fs = std::filesystem;
    const auto root = fs::canonical(directory);
    const auto configuration = root_config::pacman(root);
    std::istringstream input(configuration.text);
    const auto parsed = pacman_config::parse(input);
    const auto database = root_config::path(root, parsed.options.db_path);
    if (!fs::is_directory(database / "local")) throw alpm_error("build root has no installed-package database");
    alpm_errno_t error{};
    impl_->handle.reset(alpm_initialize(root.c_str(), database.c_str(), &error));
    if (!impl_->handle) throw alpm_error("cannot read build-root database: " + std::string(alpm_strerror(error)));
    for (const auto& repository : parsed.repositories)
        // Prepared, already-populated metadata is read here. Actual chroot
        // transactions still enforce its configured signature policy.
        if ((repository_usage(repository.usage) & ALPM_DB_USAGE_INSTALL) &&
            !alpm_register_syncdb(impl_->handle.get(), repository.name.c_str(), 0))
            throw alpm_error("cannot read build-root repository: " + repository.name);
    for (const auto& archive : archives) {
        alpm_pkg_t* package{};
        if (alpm_pkg_load(impl_->handle.get(), archive.c_str(), 1, 0, &package) < 0)
            throw alpm_error("cannot inspect supplied chroot archive: " + archive);
        impl_->overlays.emplace_back(package, &alpm_pkg_free);
        if (!impl_->overlay_names.insert(alpm_pkg_get_name(package)).second)
            throw alpm_error("multiple supplied chroot archives have the same package name");
    }
}
ReadOnlyDatabase::~ReadOnlyDatabase() = default;
std::optional<std::string> ReadOnlyDatabase::local_satisfier(const std::string& expression) const {
    return impl_->find(alpm_db_get_pkgcache(alpm_get_localdb(impl_->handle.get())), expression, true);
}
std::optional<std::string> ReadOnlyDatabase::sync_satisfier(const std::string& expression) const {
    for (auto* entry = alpm_get_syncdbs(impl_->handle.get()); entry; entry = entry->next) {
        const auto package = impl_->find(alpm_db_get_pkgcache(static_cast<alpm_db_t*>(entry->data)), expression, false);
        if (package) return package;
    }
    return std::nullopt;
}

std::optional<std::string> sync_satisfier(const std::string& dep_spec) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    for (auto* db_item = alpm_get_syncdbs(g_handle); db_item; db_item = db_item->next) {
        auto* db = static_cast<alpm_db_t*>(db_item->data);
        if (!db) continue;
        auto* satisfier = alpm_find_satisfier(alpm_db_get_pkgcache(db), dep_spec.c_str());
        if (satisfier) return std::string(alpm_pkg_get_name(satisfier));
    }
    return std::nullopt;
}

int set_install_reason(const std::vector<std::string>& packages, bool explicit_reason) {
    require_root();
    auto* local = alpm_get_localdb(g_handle);
    for (const auto& name : packages) {
        auto* pkg = alpm_db_get_pkg(local, name.c_str());
        if (!pkg) throw alpm_error("installed package not found: " + name);
        const auto reason = explicit_reason ? ALPM_PKG_REASON_EXPLICIT : ALPM_PKG_REASON_DEPEND;
        if (alpm_pkg_set_reason(pkg, reason) < 0)
            throw alpm_error(last_error("cannot update install reason for " + name));
    }
    return 0;
}

bool package_exists(const std::string& name) {
    try {
        return get_local_package(name).has_value() || get_sync_package(name).has_value();
    } catch (...) { return false; }
}

std::vector<OutOfDatePkg> get_upgrades() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::vector<OutOfDatePkg> result;
    // Upgrade detection needs names and versions, not complete package info.
    // In particular, avoid computing reverse dependency lists for every local
    // package and every matching repository package on each CLI invocation.
    auto* localdb = alpm_get_localdb(g_handle);
    if (!localdb) throw alpm_error("Failed to get local database");
    for (auto* item = alpm_db_get_pkgcache(localdb); item; item = item->next) {
        auto* local = static_cast<alpm_pkg_t*>(item->data);
        if (!local) continue;
        const auto* name = alpm_pkg_get_name(local);
        const auto* version = alpm_pkg_get_version(local);
        if (!name || !version) continue;
        for (auto* db = alpm_get_syncdbs(g_handle); db; db = db->next) {
            auto* remote = alpm_db_get_pkg(static_cast<alpm_db_t*>(db->data), name);
            if (!remote) continue;
            const auto* remote_version = alpm_pkg_get_version(remote);
            if (remote_version && alpm_pkg_vercmp(version, remote_version) < 0)
                result.push_back({name, version, remote_version});
            // Repository priority applies even when a later repository has a
            // newer version than the first one containing this package.
            break;
        }
    }
    return result;
}

PendingUpgradeCheck check_pending_repo_upgrades(bool refresh) {
    PendingUpgradeCheck result;
    if (!g_handle) return result;

    // No refresh requested: the already-synced databases are plain,
    // world-readable files, so this is just get_upgrades() with no
    // privilege of any kind involved.
    if (!refresh) {
        try {
            result.upgrades = get_upgrades();
            result.checked = true;
        } catch (...) {}
        return result;
    }

    if (geteuid() == 0) {
        // Already root: no need for the unprivileged dance.
        try {
            if (refresh_databases() == 0) {
                result.upgrades = get_upgrades();
                result.checked = true;
            }
        } catch (...) {}
        return result;
    }

    namespace fs = std::filesystem;
    try {
        const char* real_dbpath_c = alpm_option_get_dbpath(g_handle);
        if (!real_dbpath_c || g_config_path.empty()) return result;
        const fs::path real_sync_dir = fs::path(real_dbpath_c) / "sync";

        // A fixed, per-user scratch dbpath keyed to the real one: reusing it
        // across invocations means each check after the first is a cheap
        // conditional GET, the same trick pacman-contrib's checkupdates
        // uses. Keying on the real dbpath too (rather than just uid) keeps
        // an alternate root/dbpath (tests, chroots) from ever reusing a
        // stale cache seeded from a different install.
        const fs::path temp_dbpath =
            fs::temp_directory_path() /
            ("pacmkr-checkdb-" + std::to_string(getuid()) + "-" +
             std::to_string(std::hash<std::string>{}(real_dbpath_c)));
        const fs::path temp_sync_dir = temp_dbpath / "sync";
        std::error_code ec;
        fs::create_directories(temp_sync_dir, ec);
        if (ec) return result;

        alpm_handle_t* check_handle = alpm_initialize("/", temp_dbpath.c_str(), nullptr);
        if (!check_handle) return result;
        struct HandleGuard {
            alpm_handle_t* handle;
            ~HandleGuard() { if (handle) alpm_release(handle); }
        } guard{check_handle};

        // Nothing here is installed and the real sync is re-verified with
        // full signature checking later when the privileged upgrade actually
        // runs, so skip signature checking for this throwaway handle: the
        // system keyring under /etc/pacman.d/gnupg is root-only anyway.
        alpm_option_set_default_siglevel(check_handle, 0);

        auto repositories = g_repositories;
        if (repositories.empty()) {
            repositories = {
                {"core", {}, {"All"}},
                {"extra", {}, {"All"}},
                {"multilib", {}, {"All"}},
            };
        }
        for (const auto& repository : repositories) {
            auto* db = alpm_register_syncdb(check_handle, repository.name.c_str(), 0);
            if (!db) return result;
            // Set usage flags so libalpm's sysupgrade logic recognizes this
            // database — matching what the real handle does at init() time.
            alpm_db_set_usage(db, repository_usage(repository.usage));
            add_servers_from_file(db, g_config_path, repository.name,
                                  g_registration_architecture, true);

            // Seed from the real, already-downloaded database (if any) so
            // alpm_db_update performs a conditional re-download instead of
            // fetching the whole thing again — and so it only ever writes
            // into our private, user-owned temp_sync_dir, never touching
            // the real root-owned sync directory it's seeded from.
            for (const char* ext : {".db", ".db.sig"}) {
                const fs::path real_file = real_sync_dir / (repository.name + ext);
                const fs::path temp_file = temp_sync_dir / (repository.name + ext);
                if (fs::exists(temp_file, ec)) continue;
                if (fs::exists(real_file, ec)) fs::create_symlink(real_file, temp_file, ec);
            }
        }

        auto* dbs = alpm_get_syncdbs(check_handle);
        bool update_failed = alpm_db_update(check_handle, dbs, 0) < 0;

        auto* local = alpm_get_localdb(g_handle);
        for (auto* item = alpm_db_get_pkgcache(local); item; item = item->next) {
            auto* lpkg = static_cast<alpm_pkg_t*>(item->data);
            const char* name = lpkg ? alpm_pkg_get_name(lpkg) : nullptr;
            const char* lver = lpkg ? alpm_pkg_get_version(lpkg) : nullptr;
            if (!name || !lver) continue;
            if (std::find(g_hold_packages.begin(), g_hold_packages.end(), name) !=
                g_hold_packages.end())
                continue;

            for (auto* db_item = dbs; db_item; db_item = db_item->next) {
                auto* db = static_cast<alpm_db_t*>(db_item->data);
                auto* spkg = db ? alpm_db_get_pkg(db, name) : nullptr;
                if (spkg && alpm_pkg_vercmp(lver, alpm_pkg_get_version(spkg)) < 0) {
                    OutOfDatePkg ood{};
                    ood.name = name;
                    ood.installed_version = lver;
                    ood.repo_version = alpm_pkg_get_version(spkg);
                    result.upgrades.push_back(std::move(ood));
                    break;
                }
            }
        }
        // If the refresh failed (e.g. one custom repo is unreachable),
        // we still have whatever data was already seeded/cached, so
        // treat it as a best-effort check rather than a total failure.
        result.checked = !update_failed;
    } catch (...) {
        result.checked = false;
    }
    return result;
}

bool is_orphan(const std::string& name) {
    try {
        auto pkg = get_local_package(name);
        if (!pkg) return false;
        return pkg->reason == Package::Reason::Dependency && is_unrequired(name, true);
    } catch (...) { return false; }
}

std::vector<Package> get_orphan_packages() {
    try {
        auto pkgs = get_local_packages();
        std::vector<Package> orphans;
        for (auto& pkg : pkgs) {
            if (pkg.reason == Package::Reason::Dependency && is_unrequired(pkg.name, true))
                orphans.push_back(pkg);
        }
        return orphans;
    } catch (...) { return {}; }
}

std::vector<Package> get_top_level_packages() {
    try {
        auto pkgs = get_local_packages();
        std::vector<Package> top_level;
        for (auto& pkg : pkgs) {
            if (pkg.reason == Package::Reason::Explicit) {
                top_level.push_back(pkg);
            }
        }
        return top_level;
    } catch (...) { return {}; }
}

std::vector<Package> get_explicit_packages() {
    try {
        auto pkgs = get_local_packages();
        std::vector<Package> result;
        for (auto& p : pkgs) {
            if (p.reason == Package::Reason::Explicit) result.push_back(std::move(p));
        }
        return result;
    } catch (...) { return {}; }
}

/// Extract the package name from a dependency spec (strips version constraints).
static std::string parse_dep_spec_alpm(const std::string& spec) {
    for (char sep : {'>', '<', '='}) {
        auto pos = spec.find(sep);
        if (pos != std::string::npos) return spec.substr(0, pos);
    }
    return spec;
}

int install_sync_packages(const std::vector<std::string>& makedeps,
                          const std::vector<std::string>& checkdeps,
                          bool no_confirm) {
    // Collect all build dependencies.
    std::set<std::string> all_deps;
    for (const auto& dep : makedeps) all_deps.insert(dep);
    for (const auto& dep : checkdeps) all_deps.insert(dep);

    if (all_deps.empty()) return 0;  // Nothing to install.

    // Check what is already installed (honors version constraints and provides).
    std::vector<std::string> missing;
    for (const auto& dep : all_deps)
        if (!dep.empty() && !local_satisfier(dep)) missing.push_back(dep);

    if (missing.empty()) return 0;  // All deps satisfied.

    // Resolve like pacman: a literal package name wins over providers, version
    // constraints apply, and one chosen package may cover several entries.
    auto* databases = alpm_get_syncdbs(g_handle);
    std::stable_partition(missing.begin(), missing.end(), [databases](const auto& dep) {
        const auto name = parse_dep_spec_alpm(dep);
        for (auto* item = databases; item; item = item->next)
            if (alpm_db_get_pkg(static_cast<alpm_db_t*>(item->data), name.c_str())) return true;
        return false;
    });
    struct Chosen { alpm_list_t* packages{}; ~Chosen() { alpm_list_free(packages); } } chosen;
    std::vector<std::string> to_install, descriptions;
    for (const auto& dep : missing) {
        if (alpm_find_satisfier(chosen.packages, dep.c_str())) continue;
        g_no_confirm = no_confirm;  // For an ignored-package question.
        auto* package = alpm_find_dbs_satisfier(g_handle, databases, dep.c_str());
        g_no_confirm = false;
        if (!package) throw alpm_error("no repository package satisfies dependency '" + dep + "'");
        chosen.packages = alpm_list_add(chosen.packages, package);
        const std::string name = alpm_pkg_get_name(package);
        to_install.push_back(name);
        descriptions.push_back(name == parse_dep_spec_alpm(dep) ? name : name + " (for " + dep + ")");
    }

    terminal::info("Installing " + std::to_string(to_install.size()) +
                   " build dependency(ies)...");
    for (const auto& description : descriptions) {
        std::cout << "  - " << description << "\n";
    }

    if (geteuid() != 0 && uses_system_root()) {
        std::vector<std::string> arguments{"--native-repo-install", "-S", "--asdeps", "--config",
                                            std::filesystem::absolute(g_config_path).string()};
        if (no_confirm) arguments.push_back("--noconfirm");
        arguments.push_back("--");
        arguments.insert(arguments.end(), to_install.begin(), to_install.end());
        const int result = process::privileged_self(std::move(arguments));
        if (result == 0) reload();
        return result;
    }
    return install(to_install, /*needed=*/false, no_confirm, {}, {}, {},
                   {to_install.begin(), to_install.end()});
}

bool upgrade_ignored(const std::string& name, const std::vector<std::string>& ignore,
                     const std::vector<std::string>& ignore_groups) {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    auto* package = alpm_db_get_pkg(alpm_get_localdb(g_handle), name.c_str());
    if (!package) return false;
    // pacman.conf IgnorePkg and IgnoreGroup are registered on the handle.
    if (alpm_pkg_should_ignore(g_handle, package)) return true;
    const auto matches = [](const std::vector<std::string>& patterns, const char* value) {
        return std::any_of(patterns.begin(), patterns.end(), [value](const auto& pattern) {
            return fnmatch(pattern.c_str(), value, 0) == 0;
        });
    };
    if (matches(ignore, name.c_str())) return true;
    for (auto* group = alpm_pkg_get_groups(package); group; group = group->next)
        if (matches(ignore_groups, static_cast<const char*>(group->data))) return true;
    return false;
}

std::set<std::string> installed_package_names() {
    if (!g_handle) throw alpm_error("libalpm not initialized");
    std::set<std::string> names;
    for (auto* item = alpm_db_get_pkgcache(alpm_get_localdb(g_handle)); item; item = item->next)
        names.insert(alpm_pkg_get_name(static_cast<alpm_pkg_t*>(item->data)));
    return names;
}

int remove_new_dependencies(const std::set<std::string>& before,
                            const std::set<std::string>& keep, bool no_confirm) {
    // Earlier transactions may have run in a privileged child.
    reload();
    std::set<std::string> candidates;
    for (const auto& name : installed_package_names()) {
        if (before.contains(name) || keep.contains(name) ||
            std::find(g_hold_packages.begin(), g_hold_packages.end(), name) != g_hold_packages.end())
            continue;
        candidates.insert(name);
    }
    // Keeping one candidate can in turn make its own dependencies necessary.
    auto* local = alpm_get_localdb(g_handle);
    for (bool changed = true; changed;) {
        changed = false;
        for (auto candidate = candidates.begin(); candidate != candidates.end();) {
            auto* package = alpm_db_get_pkg(local, candidate->c_str());
            const auto needed_elsewhere = [&](alpm_list_t* owned) {
                const auto dependents = owned_list_to_strings(owned);
                return std::any_of(dependents.begin(), dependents.end(),
                    [&](const auto& dependent) { return !candidates.contains(dependent); });
            };
            if (needed_elsewhere(alpm_pkg_compute_requiredby(package)) ||
                needed_elsewhere(alpm_pkg_compute_optionalfor(package))) {
                candidate = candidates.erase(candidate);
                changed = true;
            } else ++candidate;
        }
    }
    if (candidates.empty()) return 0;

    const std::vector<std::string> names(candidates.begin(), candidates.end());
    terminal::info("Removing " + std::to_string(names.size()) +
                   " dependency package(s) installed for this build");
    for (const auto& name : names) std::cout << "  - " << name << "\n";
    if (geteuid() != 0 && uses_system_root()) {
        std::vector<std::string> arguments{"-R", "--config",
                                           std::filesystem::absolute(g_config_path).string()};
        if (no_confirm) arguments.push_back("--noconfirm");
        arguments.insert(arguments.end(), names.begin(), names.end());
        const int result = process::privileged_self(std::move(arguments));
        if (result == 0) reload();
        return result;
    }
    return remove(names, false, false, false, no_confirm);
}

} // namespace pacmkr::alpm
