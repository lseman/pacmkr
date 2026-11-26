#include "pacmkr/build/build.h"
#include "pacmkr/build/checkpoint.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include <set>
#include <json.hpp>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace pacmkr;
namespace {
const auto parent = getpid();
std::map<std::string, std::string> packages;
std::map<std::string, unsigned int> installations;
bool interrupt_install{};
std::string read(const fs::path& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), {}};
}
void write(const fs::path& path, const std::string& text) { std::ofstream(path) << text; }
json checkpoint_data(const fs::path& path) { return json::parse(read(path)); }
template<class F> void fails(F action, const std::string& message) {
    try { action(); }
    catch (const std::exception& e) {
        if (std::string(e.what()).find(message) == std::string::npos) std::cerr << e.what() << '\n';
        assert(std::string(e.what()).find(message) != std::string::npos);
        return;
    }
    assert(false && "expected checkpoint validation failure");
}
int resume(const fs::path& path) {
    const auto saved = build::checkpoint::read(path);
    return build::run_build_plan(saved.plan.dependencies, saved.plan.directories, saved.options,
        saved.config, static_cast<int>(saved.options.build_jobs), saved.plan.build_only);
}
}
namespace pacmkr::alpm {
bool uses_system_root() { return false; }
void reload() { assert(getpid() == parent); }
std::string build_environment_snapshot() {
    assert(getpid() == parent);
    std::string result = "/fixture-root\n/fixture-db\n";
    for (const auto& [name, version] : packages) result += name + '\t' + version + "\tany\n";
    return result;
}
Package load_package_file(const std::string& path) {
    assert(getpid() == parent);
    Package result;
    std::ifstream(path) >> result.name >> result.version >> result.arch;
    if (result.name.empty() || result.version.empty() || result.arch.empty()) throw package_error("invalid fixture archive");
    return result;
}
int install_sync_packages(const std::vector<std::string>&, const std::vector<std::string>&, bool) {
    assert(getpid() == parent);
    return 0;
}
int install_files(const std::vector<std::string>& archives, bool, const std::set<std::string>&) {
    assert(getpid() == parent);
    for (const auto& path : archives) {
        const auto package = load_package_file(path);
        packages[package.name] = package.version;
        ++installations[package.name];
    }
    if (interrupt_install) {
        interrupt_install = false;
        throw package_error("simulated interruption after installation");
    }
    return 0;
}
}
int main() {
    if (getuid() == 0 || geteuid() == 0) return 77;
    char pattern[] = "/tmp/pacmkr-checkpoint-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary, tools = root / "tools", control = root / "control", counter = root / "counter";
    fs::create_directories(tools);
    fs::create_directory(control);
    const auto tool = tools / "makepkg";
    write(tool, R"SH(#!/bin/sh
name=${PWD##*/}
for arg in "$@"; do
    if [ "$arg" = '--packagelist' ]; then
        printf '%s\n' "$PWD/$name.pkg.tar"
        exit 0
    fi
done
printf '%s %s\n' "$name" "$MAKEFLAGS" >> "$PACMKR_CHECKPOINT_COUNTER"
[ ! -f "$PACMKR_CHECKPOINT_CONTROL/$name.fail" ] || exit 7
if [ -f "$PACMKR_CHECKPOINT_CONTROL/$name.wait" ]; then
    trap '' INT TERM
    : > "$PACMKR_CHECKPOINT_CONTROL/$name.ready"
    while [ -f "$PACMKR_CHECKPOINT_CONTROL/$name.wait" ]; do sleep 0.01; done
fi
version=1
if [ "$name" = vcs ]; then
    sed -i -e 's/^pkgver=1/pkgver=2/' -e 's/^pkgrel=3/pkgrel=1/' PKGBUILD
    mkdir -p remote
    printf 'downloaded VCS mirror\n' > remote/HEAD
    version=2
fi
printf '%s %s any\n' "$name" "$version" > "$name.pkg.tar"
)SH");
    fs::permissions(tool, fs::perms::owner_all);
    const std::string original_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", (tools.string() + ':' + original_path).c_str(), 1);
    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
    setenv("XDG_STATE_HOME", (root / "state").c_str(), 1);
    setenv("PACMKR_CHECKPOINT_COUNTER", counter.c_str(), 1);
    setenv("PACMKR_CHECKPOINT_CONTROL", control.c_str(), 1);
    const auto create = [&](const std::string& name) {
        const auto directory = root / name;
        fs::create_directory(directory);
        write(directory / "PKGBUILD", "pkgname=" + name + "\npkgver=1\npkgrel=1\narch=('any')\npackage() { :; }\n");
        return directory.string();
    };
    const auto count = [&](const std::string& name) {
        unsigned int result{};
        std::istringstream lines(read(counter));
        for (std::string line; std::getline(lines, line);) if (line.starts_with(name + ' ')) ++result;
        return result;
    };
    const std::map<std::string, std::vector<std::string>> edges{{"dep", {}}, {"app", {"dep"}}};
    const std::map<std::string, std::string> directories{{"dep", create("dep")}, {"app", create("app")}};
    cli::Cli cli;
    cli.install = true;
    cli.checkpoint = root / "plan.json";
    cli.mflags = {"-j2"};
    write(control / "app.fail", "");
    assert(build::run_build_plan(edges, directories, cli, {}, 2) == 7);
    assert(count("dep") == 1 && count("app") == 1 && installations["dep"] == 1 && installations["app"] == 0);
    auto state = checkpoint_data(cli.checkpoint);
    assert(state.at("stages") == json::array({0}));
    assert(state.at("built").contains(directories.at("dep")));
    assert(!state.at("complete").get<bool>());
    fs::remove(control / "app.fail");
    assert(resume(cli.checkpoint) == 0);
    assert(count("dep") == 1 && count("app") == 2 && installations["dep"] == 1 && installations["app"] == 1);
    assert(resume(cli.checkpoint) == 0 && count("app") == 2 && installations["app"] == 1);

    const auto original_recipe = read(fs::path(directories.at("app")) / "PKGBUILD");
    write(fs::path(directories.at("app")) / "PKGBUILD", original_recipe + "# changed\n");
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    write(fs::path(directories.at("app")) / "PKGBUILD", original_recipe);
    write(fs::path(directories.at("app")) / "new.patch", "new input\n");
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    fs::remove(fs::path(directories.at("app")) / "new.patch");
    const auto archive = fs::path(directories.at("app")) / "app.pkg.tar";
    const auto original_archive = read(archive);
    write(archive, original_archive + "tampered\n");
    fails([&] { (void)resume(cli.checkpoint); }, "archive, signature or source receipt changed");
    write(archive, original_archive);
    fs::remove(archive);
    fails([&] { (void)resume(cli.checkpoint); }, "missing checkpoint archive");
    write(archive, original_archive);
    for (const auto* suffix : {".sig", ".pacmkr-sources.json"}) {
        write(archive.string() + suffix, "unrecorded\n");
        fails([&] { (void)resume(cli.checkpoint); }, "archive, signature or source receipt changed");
        fs::remove(archive.string() + suffix);
    }
    packages["outside"] = "2";
    fails([&] { (void)resume(cli.checkpoint); }, "installed packages changed");
    packages.erase("outside");
    const auto original_tool = read(tool);
    write(tool, original_tool + "# changed\n");
    fails([&] { (void)resume(cli.checkpoint); }, "configuration, tools or environment changed");
    write(tool, original_tool);
    const bool had_cflags = std::getenv("CFLAGS");
    const std::string original_cflags = had_cflags ? std::getenv("CFLAGS") : "";
    setenv("CFLAGS", "-DRESUME_CHANGED=1", 1);
    fails([&] { (void)resume(cli.checkpoint); }, "configuration, tools or environment changed");
    if (had_cflags) setenv("CFLAGS", original_cflags.c_str(), 1);
    else unsetenv("CFLAGS");
    {
        auto saved = build::checkpoint::read(cli.checkpoint);
        saved.options.mflags = {"-j3"};
        fails([&] { (void)build::run_build_plan(saved.plan.dependencies, saved.plan.directories, saved.options,
            saved.config, 2, saved.plan.build_only); }, "configuration, tools or environment changed");
    }
    {
        const auto saved = build::checkpoint::read(cli.checkpoint);
        build::checkpoint::Session held(saved.plan, saved.options, saved.config);
        fails([&] { (void)resume(cli.checkpoint); }, "already in use");
    }
    fs::create_symlink(cli.checkpoint, root / "link.json");
    fails([&] { (void)resume(root / "link.json"); }, "private, user-owned regular file");
    fs::permissions(cli.checkpoint, fs::perms::group_read, fs::perm_options::add);
    fails([&] { (void)resume(cli.checkpoint); }, "private, user-owned regular file");
    fs::permissions(cli.checkpoint, fs::perms::group_read, fs::perm_options::remove);
    const auto checkpoint_bytes = read(cli.checkpoint);
    auto corrupt = checkpoint_data(cli.checkpoint);
    corrupt["stages"] = json::array();
    write(cli.checkpoint, corrupt.dump());
    fails([&] { (void)resume(cli.checkpoint); }, "contents are corrupt");
    write(cli.checkpoint, checkpoint_bytes);
    fails([&] { (void)build::run_build_plan(edges, directories, cli, {}, 2); }, "already exists");

    // Preserve successful siblings when another worker is cancelled. Keep
    // compiler job allocation identical after the pending set shrinks.
    const std::map<std::string, std::vector<std::string>> parallel{{"left", {}}, {"right", {}}};
    const std::map<std::string, std::string> siblings{{"left", create("left")}, {"right", create("right")}};
    cli.checkpoint = root / "parallel.json";
    write(control / "right.wait", "");
    std::jthread interrupter([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < deadline) {
            try {
                if (checkpoint_data(cli.checkpoint).at("built").contains(siblings.at("left")) &&
                    fs::exists(control / "right.ready")) {
                    assert(kill(parent, SIGTERM) == 0);
                    return;
                }
            } catch (const std::exception&) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(false && "did not observe a committed sibling build");
    });
    assert(build::run_build_plan(parallel, siblings, cli, {}, 2) == 143);
    interrupter.join();
    assert(count("left") == 1 && count("right") == 1 && installations["left"] == 0);
    fs::remove(control / "right.wait");
    assert(resume(cli.checkpoint) == 0);
    assert(count("left") == 1 && count("right") == 2 && installations["left"] == 1 && installations["right"] == 1);
    {
        std::istringstream lines(read(counter));
        std::string first, second;
        for (std::string line; std::getline(lines, line);) if (line.starts_with("right ")) {
            if (first.empty()) first = line;
            else second = line;
        }
        assert(first == second);
    }

    // An interrupted installation is repeated using the same verified bytes,
    // including when libalpm committed before the checkpoint could be saved.
    const std::map<std::string, std::vector<std::string>> installing{{"installing", {}}};
    const std::map<std::string, std::string> install_directory{{"installing", create("installing")}};
    cli.checkpoint = root / "installing.json";
    interrupt_install = true;
    fails([&] { (void)build::run_build_plan(installing, install_directory, cli, {}, 1); }, "simulated interruption");
    assert(checkpoint_data(cli.checkpoint).at("phase") == "install");
    packages["outside"] = "3";
    fails([&] { (void)resume(cli.checkpoint); }, "interrupted transaction cannot be verified");
    packages.erase("outside");
    assert(resume(cli.checkpoint) == 0);
    assert(count("installing") == 1 && installations["installing"] == 2);

    // makepkg legitimately rewrites pkgver() recipes. Pin their other inputs
    // and output bytes while ignoring the generated VCS mirror and version.
    const std::map<std::string, std::vector<std::string>> vcs_edges{{"vcs", {}}, {"vcsapp", {"vcs"}}};
    const std::map<std::string, std::string> vcs_dirs{{"vcs", create("vcs")}, {"vcsapp", create("vcsapp")}};
    write(fs::path(vcs_dirs.at("vcs")) / "PKGBUILD", "pkgname=vcs\npkgver=1\npkgrel=3\narch=('any')\n"
        "source=('remote::git+https://example.invalid/repo.git')\nsha256sums=('SKIP')\n"
        "pkgver() { echo 2; }\npackage() { :; }\n");
    cli.checkpoint = root / "vcs.json";
    write(control / "vcsapp.fail", "");
    assert(build::run_build_plan(vcs_edges, vcs_dirs, cli, {}, 2) == 7);
    assert(packages.at("vcs") == "2");
    fs::remove(control / "vcsapp.fail");
    assert(resume(cli.checkpoint) == 0 && count("vcs") == 1);
    fs::remove_all(root);
    std::cout << "Checkpoint recovery and validation regressions passed\n";
}
