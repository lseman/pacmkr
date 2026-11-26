#include "pacmkr/build/build.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include <set>
#include <cassert>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <unistd.h>
#include <json.hpp>

namespace fs = std::filesystem;
namespace {
const auto parent = getpid();
int installs{}, dependency_checks{};
std::vector<std::string> installed;
std::string dependency_snapshot = "fixture dependencies v1";
fs::path plan_ready;
std::string read(const fs::path& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), {}};
}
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
for arg in "$@"; do
    [ "$arg" != '-i' ] || exit 99
    [ "$arg" != '--mflags' ] || exit 98
    if [ "$arg" = '--packagelist' ]; then
        printf '%s\n' "$PWD/first.pkg.tar.xz" "$PWD/second.pkg.tar.gz"
        exit 0
    fi
done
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
    fs::current_path(initial_directory);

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
