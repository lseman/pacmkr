#include "pacmkr/build/build.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/build/provenance.h"
#include "pacmkr/backend/devel.h"
#include "pacmkr/core/process.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include <set>
#include <cassert>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <unistd.h>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <json.hpp>

namespace fs = std::filesystem;
namespace {
const auto parent = getpid();
enum class PrivateWriteFault { None, Interrupted, PartialSuccess, PartialError, ErrorNext, Zero, CloseError };
pid_t private_write_owner{};
PrivateWriteFault private_write_fault{};
int private_output = -1;
bool private_fault_seen{}, private_cloexec{};
unsigned private_close_calls{};
struct PrivateWriteFailure {
    explicit PrivateWriteFailure(PrivateWriteFault fault) {
        assert(private_write_owner == 0);
        private_write_owner = getpid();
        private_write_fault = fault;
        private_output = -1;
        private_fault_seen = private_cloexec = false;
        private_close_calls = 0;
    }
    ~PrivateWriteFailure() { private_write_owner = 0; }
};

int installs{}, dependency_checks{};
std::vector<std::string> installed;
std::string dependency_snapshot = "fixture dependencies v1";
fs::path plan_ready;
std::string read(const fs::path& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), {}};
}
}

extern "C" ssize_t __real_write(int descriptor, const void* data, std::size_t size);
extern "C" int __real_close(int descriptor);
extern "C" ssize_t __wrap_write(int descriptor, const void* data, std::size_t size) {
    if (getpid() == private_write_owner) {
        struct stat status{};
        if (private_output < 0 && fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode)) {
            private_output = descriptor;
            const auto flags = fcntl(descriptor, F_GETFD);
            private_cloexec = flags >= 0 && (flags & FD_CLOEXEC) != 0;
        }
        if (descriptor == private_output) {
            const auto fault = private_write_fault;
            if (fault == PrivateWriteFault::Interrupted || fault == PrivateWriteFault::ErrorNext) {
                private_write_fault = PrivateWriteFault::None;
                private_fault_seen = true;
                errno = fault == PrivateWriteFault::Interrupted ? EINTR : EIO;
                return -1;
            }
            if (fault == PrivateWriteFault::Zero) {
                private_write_fault = PrivateWriteFault::None;
                private_fault_seen = true;
                return 0;
            }
            if (fault == PrivateWriteFault::PartialSuccess || fault == PrivateWriteFault::PartialError) {
                private_write_fault = fault == PrivateWriteFault::PartialError ?
                    PrivateWriteFault::ErrorNext : PrivateWriteFault::None;
                private_fault_seen = fault == PrivateWriteFault::PartialSuccess;
                return __real_write(descriptor, data, std::min(size, std::size_t{17}));
            }
        }
    }
    return __real_write(descriptor, data, size);
}
extern "C" int __wrap_close(int descriptor) {
    if (getpid() == private_write_owner && descriptor == private_output) {
        ++private_close_calls;
        if (private_write_fault == PrivateWriteFault::CloseError) {
            const auto result = __real_close(descriptor);
            private_write_fault = PrivateWriteFault::None;
            private_fault_seen = true;
            if (result != 0) return result;
            errno = EIO;
            return -1;
        }
    }
    return __real_close(descriptor);
}

// The real pipeline runs against a fake build tool and a recording installer.
// Any libalpm operation from a build worker is a test failure.
namespace pacmkr::alpm {
Package load_package_file(const std::string&) { throw pacmkr::package_error("checkpoint is not enabled in this fixture"); }
bool uses_system_root() { return false; }
void reload() { assert(false && "isolated transactions must not elevate"); }
std::string build_environment_snapshot() { assert(getpid() == parent); return dependency_snapshot; }
int install_sync_packages(const std::vector<std::string>&, const std::vector<std::string>&, bool) {
    assert(getpid() == parent);
    ++dependency_checks;
    return 0;
}
int install_files(const std::vector<std::string>& files, bool, const std::set<std::string>&) {
    assert(getpid() == parent);
    ++installs;
    installed = files;
    if (!plan_ready.empty()) std::ofstream(plan_ready) << "installed\n";
    return 0;
}
}

int main() {
    char pattern[] = "/tmp/pacmkr-build-stage-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary, tools = root / "tools";
    fs::create_directories(tools);
    if (getuid() == 0 || geteuid() == 0) {
        // Run this branch as root in CI: no shell evaluation or build tool may
        // happen, even when a recipe tries to execute code during metadata reads.
        const auto recipe = root / "PKGBUILD";
        std::ofstream(recipe) << "touch '" << (root / "executed").string()
            << "'\npkgname=fixture\npkgver=1\npkgrel=1\n";
        const auto refused = [](const auto& action) {
            bool rejected = false;
            try { action(); }
            catch (const pacmkr::package_error& e) {
                rejected = std::string(e.what()).find("without sudo") != std::string::npos;
            }
            assert(rejected);
        };
        refused([&] { (void)pacmkr::pkgbuild::Pkgbuild::parse(recipe); });
        pacmkr::cli::Cli cli;
        pacmkr::config::Config config;
        auto metadata = pacmkr::pkgbuild::Pkgbuild::parse_content("pkgname=fixture\npkgver=1\npkgrel=1\n");
        pacmkr::build::BuildOrchestrator builder{cli, config, metadata};
        refused([&] { (void)builder.run(); });
        refused([&] { (void)pacmkr::build::package_archives(recipe, cli, config); });
        refused([&] { (void)pacmkr::build::run_parallel_builds({root.string()}, cli, config); });
        assert(!fs::exists(root / "executed"));
        fs::remove_all(root);
        std::cout << "Root recipe execution refused before any shell/tool launch\n";
        return 0;
    }
    std::ofstream(tools / "makepkg") << R"SH(#!/bin/sh
force=
for arg in "$@"; do
    [ "$arg" != '-f' ] || force=1
    [ "$arg" != '-i' ] || exit 99
    [ "$arg" != '--mflags' ] || exit 98
    if [ "$arg" = '--packagelist' ]; then
        if [ "$PACMKR_TEST_EMPTY_LIST" = empty ] || [ "${PWD##*/}" = "$PACMKR_TEST_EMPTY_LIST" ]; then
            exit 0
        fi
        if [ "$PACMKR_TEST_EMPTY_LIST" = blank ]; then
            printf '\n\n'
            exit 0
        fi
        if [ -n "$PACMKR_TEST_BAD_LIST" ]; then
            printf '%s\000hidden\n' "$PWD/first.pkg.tar.xz"
            exit 0
        fi
        if [ -n "$PACMKR_TEST_ALIAS_LIST" ]; then
            printf '%s\n' "$PACMKR_TEST_ALIAS_LIST/first.pkg.tar.xz" "$PWD/first.pkg.tar.xz" "$PWD/first-alias.pkg.tar.xz" "$PWD/second.pkg.tar.gz"
            exit 0
        fi
        if [ -n "$PACMKR_TEST_PARENT_LIST" ]; then
            printf '%s\n' "$PACMKR_TEST_PARENT_LIST"
            exit 0
        fi
        printf '%s\n' "$PWD/first.pkg.tar.xz" "$PWD/second.pkg.tar.gz"
        exit 0
    fi
done
[ -z "$PACMKR_TEST_EXISTING" ] || [ -n "$force" ] || exit 13
printf '%s\n' "$PWD" "$MAKEFLAGS" > worker
printf 'compiler output\ncompiler diagnostic\n'
[ -z "$PACMKR_TEST_FAIL" ] || exit "$PACMKR_TEST_FAIL"
if [ -n "$PACMKR_TEST_MISSING" ]; then
    rm -f first.pkg.tar.xz second.pkg.tar.gz
else
    : > first.pkg.tar.xz
    : > second.pkg.tar.gz
fi
)SH";
    fs::permissions(tools / "makepkg", fs::perms::owner_all);
    const std::string original_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    const std::string original_flags = std::getenv("CFLAGS") ? std::getenv("CFLAGS") : "";
    const bool had_flags = std::getenv("CFLAGS");
    setenv("PATH", (tools.string() + ":" + original_path).c_str(), 1);
    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
    setenv("XDG_STATE_HOME", (root / "state").c_str(), 1);
    setenv("CFLAGS", "-DPARENT=1", 1);
    std::vector<std::string> directories;
    for (const auto* name : {"one \"quoted\"", "two"}) {
        const auto directory = root / name;
        fs::create_directories(directory);
        std::ofstream(directory / "PKGBUILD") <<
            "pkgname=fixture\npkgver=1\npkgrel=1\narch=('any')\npackage() { :; }\n";
        directories.push_back(directory.string());
    }
    directories.push_back(directories.front()); // split bases are built once
    pacmkr::cli::Cli cli;
    cli.install = true;
    cli.syncdeps = true;
    cli.mflags = {"-j999", "-l999", "VERBOSE=1"};
    const auto initial_directory = fs::current_path();
    assert(pacmkr::build::run_parallel_builds(directories, cli, {}, 2) == 0);
    assert(installs == 1 && installed.size() == 4 && dependency_checks == 2);
    assert(setenv("PACMKR_TEST_BAD_LIST", "1", 1) == 0);
    bool invalid_list = false;
    try { (void)pacmkr::build::package_archives(fs::path(directories.front()) / "PKGBUILD", cli, {}); }
    catch (const pacmkr::package_error& error) { invalid_list = std::string(error.what()).find("invalid NUL byte") != std::string::npos; }
    assert(unsetenv("PACMKR_TEST_BAD_LIST") == 0);
    assert(invalid_list);
    assert(pacmkr::build::package_archives(fs::path(directories.front()) / "PKGBUILD", cli, {}).size() == 2);
    const auto archive_parent_alias = root / "archive-parent-alias";
    const auto first_archive = fs::path(directories.front()) / "first.pkg.tar.xz";
    const auto archive_file_alias = first_archive.parent_path() / "first-alias.pkg.tar.xz";
    fs::create_directory_symlink(directories.front(), archive_parent_alias);
    fs::create_symlink(first_archive, archive_file_alias);
    assert(setenv("PACMKR_TEST_ALIAS_LIST", archive_parent_alias.c_str(), 1) == 0);
    const auto unique_archives = pacmkr::build::package_archives(fs::path(directories.front()) / "PKGBUILD", cli, {});
    assert(unsetenv("PACMKR_TEST_ALIAS_LIST") == 0);
    assert((unique_archives == std::vector<std::string>{(archive_parent_alias / first_archive.filename()).string(),
        (first_archive.parent_path() / "second.pkg.tar.gz").string()}));
    fs::remove(archive_file_alias);
    fs::remove(archive_parent_alias);
    const auto navigation_target = root / "navigation-target";
    fs::create_directories(navigation_target / "nested");
    const auto navigation_link = first_archive.parent_path() / "navigation";
    fs::create_directory_symlink(navigation_target / "nested", navigation_link);
    const auto intended_archive = navigation_target / "redirected.pkg.tar.xz";
    const auto decoy_archive = first_archive.parent_path() / intended_archive.filename();
    std::ofstream(intended_archive) << "intended archive";
    std::ofstream(decoy_archive) << "decoy archive";
    const auto reported_archive = navigation_link / ".." / intended_archive.filename();
    assert(setenv("PACMKR_TEST_PARENT_LIST", reported_archive.c_str(), 1) == 0);
    const auto resolved_archives = pacmkr::build::package_archives(fs::path(directories.front()) / "PKGBUILD", cli, {});
    assert(unsetenv("PACMKR_TEST_PARENT_LIST") == 0);
    assert(resolved_archives == std::vector<std::string>{intended_archive.string()});
    assert(read(resolved_archives.front()) == "intended archive" && read(decoy_archive) == "decoy archive");
    fs::remove(navigation_link);
    fs::remove(decoy_archive);
    fs::remove_all(navigation_target);
    for (const auto* mode : {"empty", "blank"}) {
        assert(setenv("PACMKR_TEST_EMPTY_LIST", mode, 1) == 0);
        bool empty_list = false;
        try { (void)pacmkr::build::package_archives(fs::path(directories.front()) / "PKGBUILD", cli, {}); }
        catch (const pacmkr::package_error& error) { empty_list = std::string(error.what()).find("produced no package archives") != std::string::npos; }
        assert(unsetenv("PACMKR_TEST_EMPTY_LIST") == 0);
        assert(empty_list);
    }
    assert(setenv("PACMKR_TEST_EMPTY_LIST", "two", 1) == 0);
    bool partial_list = false;
    try { (void)pacmkr::build::run_parallel_builds(directories, cli, {}, 2); }
    catch (const pacmkr::package_error& error) { partial_list = std::string(error.what()).find("produced no package archives") != std::string::npos; }
    assert(unsetenv("PACMKR_TEST_EMPTY_LIST") == 0);
    assert(partial_list && installs == 1);
    assert(fs::current_path() == initial_directory);
    assert(std::string(std::getenv("CFLAGS")) == "-DPARENT=1");
    for (const auto& path : installed) assert(fs::is_regular_file(path));
    for (const auto& directory : {directories[0], directories[1]}) {
        const auto worker = read(fs::path(directory) / "worker");
        assert(worker.starts_with(directory + "\n"));
        assert(worker.find("999") == std::string::npos);
        assert(worker.find("VERBOSE=1") != std::string::npos);
    }
    cli.mflags = {"--jobs", "1", "--load-average=1", "VERBOSE=1"};
    assert(pacmkr::build::run_parallel_builds(directories, cli, {}, 4) == 0);
    assert(installs == 2);
    assert(read(fs::path(directories.front()) / "worker").ends_with("VERBOSE=1 -j1\n"));
    cli.extra_env = {"PACMKR_TEST_FAIL=7"};
    assert(pacmkr::build::run_parallel_builds(directories, cli, {}, 2) == 7);
    assert(installs == 2); // a failed stage installs nothing
    cli.extra_env = {"PACMKR_TEST_MISSING=1"};
    bool failed = false;
    try { (void)pacmkr::build::run_parallel_builds(directories, cli, {}, 2); }
    catch (const pacmkr::package_error&) { failed = true; }
    assert(failed && installs == 2);
    unsigned int event_logs = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root / "cache/pacmkr/logs")) {
        if (entry.path().filename() != "events.jsonl") continue;
        ++event_logs;
        std::ifstream input(entry.path());
        std::uint64_t sequence = 0;
        std::string last_type;
        std::string output;
        for (std::string line; std::getline(input, line);) {
            const auto event = nlohmann::json::parse(line);
            assert(event["sequence"] == sequence++);
            assert(event["build_id"] == entry.path().parent_path().filename().string());
            assert(event["pid"].get<pid_t>() != parent);
            assert(event["uid"].get<uid_t>() != 0);
            if (sequence == 1) assert(event["event"] == "started");
            if (event["event"] == "output") output += event["text"].get<std::string>();
            last_type = event["event"].get<std::string>();
        }
        assert(sequence >= 2 && last_type == "finished");
        assert(output == read(entry.path().parent_path() / "makepkg.log"));
        assert(output == "compiler output\ncompiler diagnostic\n");
        const auto manifest = nlohmann::json::parse(read(entry.path().parent_path() / "manifest.json"));
        assert(manifest["uid"].get<uid_t>() != 0);
    }
    assert(event_logs >= 7);

    // Leftover archives must not block a sync upgrade. Direct recipe builds
    // retain makepkg's refusal to overwrite without an explicit force flag.
    cli.extra_env.clear();
    for (const auto& directory : {directories[0], directories[1]}) {
        std::ofstream(fs::path(directory) / "first.pkg.tar.xz") << "leftover archive\n";
        std::ofstream(fs::path(directory) / "second.pkg.tar.gz") << "leftover archive\n";
    }
    assert(setenv("PACMKR_TEST_EXISTING", "1", 1) == 0);
    const auto installs_before_sync = installs;
    assert(pacmkr::build::run_parallel_builds(directories, cli, {}, 2) == 13);
    assert(installs == installs_before_sync);
    cli.operation = pacmkr::cli::Cli::Op::Sync;
    assert(pacmkr::build::run_parallel_builds(directories, cli, {}, 2) == 0);
    assert(installs == installs_before_sync + 1 && installed.size() == 4);
    cli.operation = pacmkr::cli::Cli::Op::None;
    assert(unsetenv("PACMKR_TEST_EXISTING") == 0);

    // The cache fake tool writes its counter outside the recipe inputs. A
    // cache hit may evaluate --packagelist but must never invoke a build.
    std::ofstream(tools / "makepkg") << R"SH(#!/bin/sh
for arg in "$@"; do
    if [ "$arg" = '--packagelist' ]; then
        printf '%s\n' "$PWD/first.pkg.tar.xz" "$PWD/second.pkg.tar.gz"
        exit 0
    fi
done
printf 'build\n' >> "$PACMKR_TEST_COUNTER"
[ -z "$PACMKR_TEST_FAIL" ] || exit "$PACMKR_TEST_FAIL"
if [ "${PWD##*/}" = 'target' ]; then [ -f "$PACMKR_TEST_READY" ] || exit 91; fi
printf 'first archive\n' > first.pkg.tar.xz
printf 'second archive\n' > second.pkg.tar.gz
)SH";
    const auto reuse_dir = root / "reuse";
    fs::create_directory(reuse_dir);
    const std::string recipe = "pkgname=fixture\npkgver=1\npkgrel=1\narch=('any')\npackage() { :; }\n";
    std::ofstream(reuse_dir / "PKGBUILD") << recipe;
    const auto counter = root / "counter";
    cli.extra_env = {"PACMKR_TEST_COUNTER=" + counter.string()};
    cli.reuse = true;
    cli.syncdeps = false;
    cli.mflags = {"-j1"};
    const auto run_cached = [&] { return pacmkr::build::run_parallel_builds({reuse_dir.string()}, cli, {}, 1); };
    const auto builds = [&] {
        const auto content = read(counter);
        return static_cast<unsigned int>(std::count(content.begin(), content.end(), '\n'));
    };
    assert(run_cached() == 0 && builds() == 1);
    assert(run_cached() == 0 && builds() == 1);
    std::ofstream(reuse_dir / "fix.patch") << "new recipe input\n";
    assert(run_cached() == 0 && builds() == 2);
    assert(run_cached() == 0 && builds() == 2);
    dependency_snapshot += " dependency upgrade";
    assert(run_cached() == 0 && builds() == 3);
    setenv("CFLAGS", "-DCHANGED=1", 1);
    assert(run_cached() == 0 && builds() == 4);
    std::ofstream(reuse_dir / "first.pkg.tar.xz") << "corrupted archive\n";
    assert(run_cached() == 0 && builds() == 5);
    fs::remove(reuse_dir / "second.pkg.tar.gz");
    assert(run_cached() == 0 && builds() == 6);
    cli.force = true;
    assert(run_cached() == 0 && builds() == 7);
    cli.force = false;
    assert(run_cached() == 0 && builds() == 7);
    cli.cleanbuild = true;
    assert(run_cached() == 0 && builds() == 8);
    cli.cleanbuild = false;
    cli.extra_env.push_back("PACMKR_TEST_FAIL=7");
    assert(run_cached() == 7 && builds() == 9);
    cli.extra_env.pop_back();
    assert(run_cached() == 0 && builds() == 10);
    assert(run_cached() == 0 && builds() == 10);
    pacmkr::config::Config changed_config;
    changed_config.cflags += " -DNEW_CONFIG=1";
    assert(pacmkr::build::run_parallel_builds({reuse_dir.string()}, cli, changed_config, 1) == 0 && builds() == 11);
    assert(pacmkr::build::run_parallel_builds({reuse_dir.string()}, cli, changed_config, 1) == 0 && builds() == 11);
    assert(run_cached() == 0 && builds() == 12);
    std::ofstream(tools / "makepkg", std::ios::app) << "\n# new tool version\n";
    assert(run_cached() == 0 && builds() == 13);
    std::ofstream(reuse_dir / "first.pkg.tar.xz.sig") << "new signature\n";
    assert(run_cached() == 0 && builds() == 14);

    auto metadata = pacmkr::pkgbuild::Pkgbuild::parse(reuse_dir / "PKGBUILD");
    fs::current_path(reuse_dir);
    using pacmkr::build::artifact_cache::identify;
    assert(identify(metadata, cli, {}, dependency_snapshot));
    const auto identity = *identify(metadata, cli, {}, dependency_snapshot);
    fs::current_path(initial_directory);
    std::ofstream(identity.manifest) << "{malformed";
    assert(run_cached() == 0 && builds() == 15);
    const auto before_directories = builds();
    const auto marker_directory = reuse_dir / "feature";
    fs::create_directory(marker_directory);
    fs::permissions(marker_directory, fs::perms::owner_all);
    assert(run_cached() == 0 && builds() == before_directories + 1);
    assert(run_cached() == 0 && builds() == before_directories + 1);
    fs::permissions(marker_directory, fs::perms::owner_read | fs::perms::owner_exec);
    assert(run_cached() == 0 && builds() == before_directories + 2);
    fs::last_write_time(marker_directory, fs::last_write_time(marker_directory) - std::chrono::hours(1));
    assert(run_cached() == 0 && builds() == before_directories + 3);
    assert(run_cached() == 0 && builds() == before_directories + 3);
    fs::remove(marker_directory);
    assert(run_cached() == 0 && builds() == before_directories + 4);
    // Generated-file suffixes do not make an ordinary directory an output.
    fs::create_directory(reuse_dir / "feature.log");
    assert(run_cached() == 0 && builds() == before_directories + 5);
    fs::remove(reuse_dir / "feature.log");
    assert(run_cached() == 0 && builds() == before_directories + 6);
    assert(run_cached() == 0 && builds() == before_directories + 6);
    for (const auto* declaration : {"source=('declared.log')\nsha256sums=('SKIP')\n",
                                   "install='declared.log'\n", "changelog='declared.log'\n"}) {
        const auto declared_input = reuse_dir / "declared.log";
        std::ofstream(declared_input) << "declared local input";
        fs::permissions(declared_input, fs::perms::owner_read | fs::perms::owner_write);
        std::ofstream(reuse_dir / "PKGBUILD") << recipe << declaration;
        const auto before_declared = builds();
        assert(run_cached() == 0 && builds() == before_declared + 1);
        assert(run_cached() == 0 && builds() == before_declared + 1);
        fs::permissions(declared_input, fs::perms::owner_exec, fs::perm_options::add);
        assert(run_cached() == 0 && builds() == before_declared + 2);
        fs::last_write_time(declared_input, fs::last_write_time(declared_input) - std::chrono::hours(1));
        assert(run_cached() == 0 && builds() == before_declared + 3);
        assert(run_cached() == 0 && builds() == before_declared + 3);
        const auto target_one = reuse_dir / "target-one.log", target_two = reuse_dir / "target-two.log";
        fs::rename(declared_input, target_one);
        fs::copy_file(target_one, target_two);
        fs::last_write_time(target_two, fs::last_write_time(target_one));
        fs::create_symlink(target_one.filename(), declared_input);
        assert(run_cached() == 0 && builds() == before_declared + 4);
        fs::remove(declared_input);
        fs::create_symlink(target_two.filename(), declared_input);
        assert(run_cached() == 0 && builds() == before_declared + 5);
        assert(run_cached() == 0 && builds() == before_declared + 5);
        std::ofstream(reuse_dir / "PKGBUILD") << recipe;
        fs::remove(declared_input);
        fs::remove(target_one);
        fs::remove(target_two);
        assert(run_cached() == 0 && builds() == before_declared + 6);
    }
    fs::current_path(reuse_dir);
    metadata.functions.push_back("pkgver");
    assert(!identify(metadata, cli, {}, dependency_snapshot));
    metadata.functions.clear();
    metadata.source = {"https://example.invalid/source.tar.gz"};
    metadata.sha256sums = {"SKIP"};
    assert(!identify(metadata, cli, {}, dependency_snapshot));
    metadata.sha256sums = {std::string(64, 'a')};
    assert(identify(metadata, cli, {}, dependency_snapshot));
    const auto pinned = identify(metadata, cli, {}, dependency_snapshot)->fingerprint;
    std::ofstream(reuse_dir / "source.tar.gz") << "downloaded source pinned by recipe checksum";
    assert(identify(metadata, cli, {}, dependency_snapshot)->fingerprint == pinned);
    metadata.sha256sums = {std::string(64, 'b')};
    assert(identify(metadata, cli, {}, dependency_snapshot)->fingerprint != pinned);
    metadata.source = {"git+https://example.invalid/repo.git"};
    assert(!identify(metadata, cli, {}, dependency_snapshot));
    const auto budget_file = reuse_dir / "budget.log", second_budget_file = reuse_dir / "second-budget.log";
    std::ofstream(budget_file) << "";
    fs::resize_file(budget_file, 64 * 1024 * 1024 + 1);
    for (int role = 0; role < 3; ++role) {
        auto budget_metadata = metadata;
        budget_metadata.source.clear();
        budget_metadata.install.clear();
        budget_metadata.changelog.clear();
        if (role == 0) budget_metadata.source = {"budget.log"};
        else if (role == 1) budget_metadata.install = "budget.log";
        else budget_metadata.changelog = "budget.log";
        assert(!identify(budget_metadata, cli, {}, dependency_snapshot));
    }
    fs::resize_file(budget_file, 33 * 1024 * 1024);
    std::ofstream(second_budget_file) << "";
    fs::resize_file(second_budget_file, 33 * 1024 * 1024);
    auto budget_metadata = metadata;
    budget_metadata.source = {"budget.log", "second-budget.log"};
    budget_metadata.install.clear();
    budget_metadata.changelog.clear();
    assert(!identify(budget_metadata, cli, {}, dependency_snapshot));
    // One file declared in several roles consumes the budget only once.
    budget_metadata.source = {"budget.log", "budget.log"};
    budget_metadata.install = budget_metadata.changelog = "budget.log";
    assert(identify(budget_metadata, cli, {}, dependency_snapshot));
    fs::remove(budget_file);
    fs::remove(second_budget_file);
    fs::current_path(initial_directory);

    {
        namespace provenance = pacmkr::build::provenance;
        const auto library = root / "hook-library";
        fs::create_directories(library / "buildenv");
        std::ofstream(library / "buildenv.sh") << "# fixture buildenv loader\n";
        const auto reserved = library / "buildenv/zz-pacmkr-sources.sh";
        std::ofstream(reserved) << "# retain original library hook\n";
        const auto overlay = provenance::prepare(root / "hook-overlay", library);
        assert(read(reserved) == "# retain original library hook\n");
        assert(fs::is_symlink(overlay / "buildenv.sh"));
        assert(!fs::is_symlink(overlay / "buildenv/zz-pacmkr-sources.sh"));
        const auto complete_hook = read(overlay / "buildenv/zz-pacmkr-sources.sh");
        assert(complete_hook.find("buildenv_pacmkr_sources()") != std::string::npos);
        const auto hook_path = root / "hook-writes/source-hook.sh";
        fs::create_directories(hook_path.parent_path());
        const std::string previous_hook = "# previous complete hook\n";
        std::ofstream(hook_path) << previous_hook;
        for (const auto fault : {PrivateWriteFault::PartialError, PrivateWriteFault::Zero, PrivateWriteFault::CloseError}) {
            bool rejected = false;
            {
                PrivateWriteFailure injection{fault};
                try { provenance::write_hook(hook_path); }
                catch (const pacmkr::source_error&) { rejected = true; }
                assert(private_fault_seen && private_cloexec && private_close_calls == 1);
            }
            assert(rejected && read(hook_path) == previous_hook);
            for (const auto& entry : fs::directory_iterator(hook_path.parent_path()))
                assert(entry.path() == hook_path);
        }
        for (const auto fault : {PrivateWriteFault::Interrupted, PrivateWriteFault::PartialSuccess}) {
            {
                PrivateWriteFailure injection{fault};
                provenance::write_hook(hook_path);
                assert(private_fault_seen && private_cloexec && private_close_calls == 1);
            }
            assert(read(hook_path) == complete_hook);
        }
        assert((fs::status(hook_path).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    }
    {
        namespace cache = pacmkr::build::artifact_cache;
        const auto archive = root / "manifest-fixture.pkg.tar.zst";
        std::ofstream(archive) << "manifest fixture archive";
        const cache::Identity original_manifest{root / "manifest-writes" / "cache.json", "original"};
        const cache::Identity replacement{original_manifest.manifest, "replacement"};
        assert(cache::record(original_manifest, {archive.string()}));
        const auto original_bytes = read(original_manifest.manifest);
        for (const auto& invalid : {fs::path{}, fs::path{original_manifest.manifest.string() + std::string(1, '\0') + "suffix"}}) {
            bool rejected = false;
            try { cache::invalidate({invalid, original_manifest.fingerprint}); }
            catch (const pacmkr::package_error& error) { rejected = std::string(error.what()).find("invalid archive manifest path") != std::string::npos; }
            assert(rejected && read(original_manifest.manifest) == original_bytes);
        }
        const auto predictable = original_manifest.manifest.string() + ".tmp-" + std::to_string(getpid());
        const auto victim = root / "untouched-temporary-target";
        std::ofstream(victim) << "keep this file";
        fs::create_symlink(victim, predictable);
        for (const auto fault : {PrivateWriteFault::PartialError, PrivateWriteFault::Zero,
                                 PrivateWriteFault::CloseError}) {
            bool published;
            {
                PrivateWriteFailure injection{fault};
                published = cache::record(replacement, {archive.string()});
                assert(private_fault_seen && private_cloexec && private_close_calls == 1);
            }
            assert(!published);
            assert(read(original_manifest.manifest) == original_bytes);
            assert(cache::lookup(original_manifest));
            for (const auto& entry : fs::directory_iterator(original_manifest.manifest.parent_path()))
                assert(entry.path() == original_manifest.manifest || entry.path() == predictable);
        }
        for (const auto fault : {PrivateWriteFault::Interrupted, PrivateWriteFault::PartialSuccess}) {
            bool published;
            {
                PrivateWriteFailure injection{fault};
                published = cache::record(replacement, {archive.string()});
                assert(private_fault_seen && private_cloexec && private_close_calls == 1);
            }
            assert(published && cache::lookup(replacement));
        }
        assert(fs::is_symlink(predictable) && read(victim) == "keep this file");
        assert(cache::lookup(replacement));
        // A valid pathname prefix must not hide an invalid embedded NUL.
        auto invalid_path = replacement;
        invalid_path.manifest = replacement.manifest.string() + std::string(1, '\0') + "suffix";
        assert(!cache::lookup(invalid_path));
        const auto snapshot = read(replacement.manifest);
        fs::remove(replacement.manifest);
        assert(mkfifo(replacement.manifest.c_str(), 0600) == 0);
        assert(!cache::lookup(replacement));
        fs::remove(replacement.manifest);
        fs::create_directory(replacement.manifest);
        assert(!cache::lookup(replacement));
        fs::remove(replacement.manifest);
        std::ofstream(replacement.manifest) << snapshot;
        fs::resize_file(replacement.manifest, 1024 * 1024 + 1);
        assert(!cache::lookup(replacement));
        std::ofstream(replacement.manifest, std::ios::trunc) << snapshot;
        assert(cache::lookup(replacement));
        const auto signature = archive.string() + ".sig";
        std::ofstream(signature) << "fixture signature";
        assert(cache::record(replacement, {archive.string()}));
        assert(cache::lookup(replacement));
        const auto signed_snapshot = read(replacement.manifest);
        fs::remove(signature);
        assert(mkfifo(signature.c_str(), 0600) == 0);
        assert(!cache::lookup(replacement));
        assert(!cache::record(replacement, {archive.string()}));
        assert(read(replacement.manifest) == signed_snapshot);
        fs::remove(signature);
        std::ofstream(signature) << "fixture signature";
        assert(cache::lookup(replacement));
        cache::invalidate(replacement);
        assert(!fs::exists(replacement.manifest));
        cache::invalidate(replacement); // A missing valid path remains a no-op.
    }

    const auto tracking_writer = fork();
    assert(tracking_writer >= 0);
    if (tracking_writer == 0) {
        const auto state_root = root / "private-tracking-writes";
        assert(setenv("XDG_STATE_HOME", state_root.c_str(), 1) == 0);
        const auto state_path = state_root / "pacmkr/devel";
        const pacmkr::devel::Revision previous{{"https://example.invalid/state.git", "HEAD"}, std::string(40, 'a')};
        auto replacement = previous;
        replacement.commit = std::string(40, 'b');
        pacmkr::devel::record({{"private-state-git", {previous}}});
        const auto original_state = read(state_path);
        assert((fs::status(state_path).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
        for (const auto fault : {PrivateWriteFault::PartialError, PrivateWriteFault::Zero,
                                 PrivateWriteFault::CloseError}) {
            bool rejected = false;
            {
                PrivateWriteFailure injection{fault};
                try { pacmkr::devel::record({{"private-state-git", {replacement}}}); }
                catch (const pacmkr::source_error&) { rejected = true; }
                assert(private_fault_seen && private_cloexec && private_close_calls == 1);
            }
            assert(rejected && read(state_path) == original_state);
            for (const auto& entry : fs::directory_iterator(state_path.parent_path()))
                assert(entry.path() == state_path || entry.path() == state_path.string() + ".lock");
        }
        for (const auto fault : {PrivateWriteFault::Interrupted, PrivateWriteFault::PartialSuccess}) {
            pacmkr::devel::record({{"private-state-git", {previous}}});
            {
                PrivateWriteFailure injection{fault};
                pacmkr::devel::record({{"private-state-git", {replacement}}});
                assert(private_fault_seen && private_cloexec && private_close_calls == 1);
            }
            assert(read(state_path).find(replacement.commit) != std::string::npos);
            assert(pacmkr::devel::has_tracking("private-state-git"));
        }
        _exit(0);
    }
    pacmkr::process::Child tracking_saved{tracking_writer};
    assert(tracking_saved.wait().value_or(1) == 0);

    // Dependency transactions complete before the root executes. Split
    // members collapse to a single build. A build-only root is omitted
    // from installation while its exact output list is still validated.
    const auto target = root / "target";
    fs::create_directory(target);
    std::ofstream(target / "PKGBUILD") << recipe;
    plan_ready = root / "ready";
    cli.reuse = false;
    cli.extra_env.push_back("PACMKR_TEST_READY=" + plan_ready.string());
    const std::map<std::string, std::vector<std::string>> edges{
        {"target", {"left", "right"}}, {"left", {}}, {"split-member", {"right"}}, {"right", {}}};
    const std::map<std::string, std::string> paths{
        {"target", target.string()}, {"left", directories[0]},
        {"split-member", directories[0]}, {"right", directories[1]}};
    const auto previous_installs = installs;
    const auto previous_builds = builds();
    assert(pacmkr::build::run_build_plan(edges, paths, cli, {}, 2, {"target"}) == 0);
    // right -> left (including split-member's edge) -> target.
    assert(installs == previous_installs + 2 && builds() == previous_builds + 3);
    for (const auto& path : installed) assert(!path.starts_with(target.string()));
    fs::remove(plan_ready);
    assert(pacmkr::build::run_build_plan(edges, paths, cli, {}, 2) == 0);
    assert(installs == previous_installs + 5);
    assert(installed.front().starts_with(target.string()));
    setenv("PATH", original_path.c_str(), 1);
    if (had_flags) setenv("CFLAGS", original_flags.c_str(), 1);
    else unsetenv("CFLAGS");
    fs::remove_all(root);
    std::cout << "Isolated build stages and batch installation passed\n";
}
