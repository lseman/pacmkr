// Which packages pacmkr may touch: orphan listing, held-back upgrades and
// --rmdeps. Runs the real binary against an isolated package database.
#include "pacmkr/core/package.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <json.hpp>

namespace fs = std::filesystem;

struct Fixture {
    fs::path base, config;

    // Runs pacmkr, returning its exit status and combined output.
    std::pair<int, std::string> run(const std::vector<std::string>& arguments) const {
        const auto output = base / "output";
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            const int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            assert(fd >= 0 && dup2(fd, STDOUT_FILENO) >= 0 && dup2(fd, STDERR_FILENO) >= 0);
            std::vector<std::string> storage{PACMKR_TEST_EXECUTABLE, "--config", config.string()};
            storage.insert(storage.end(), arguments.begin(), arguments.end());
            std::vector<char*> argv;
            for (auto& value : storage) argv.push_back(value.data());
            argv.push_back(nullptr);
            execv(PACMKR_TEST_EXECUTABLE, argv.data());
            _exit(126);
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        std::ifstream input(output);
        std::string text{std::istreambuf_iterator<char>(input), {}};
        return {WIFEXITED(status) ? WEXITSTATUS(status) : 128, text};
    }

    std::set<std::string> lines(const std::vector<std::string>& arguments) const {
        const auto [status, text] = run(arguments);
        if (status != 0) std::cerr << text;
        assert(status == 0);
        std::set<std::string> result;
        std::istringstream input(text);
        for (std::string line; std::getline(input, line);) result.insert(line);
        return result;
    }

    bool installed(const std::string& name) const { return run({"-Q", name}).first == 0; }

    fs::path archive(const std::string& name, const std::string& metadata = {}) const {
        const auto content = base / ("content-" + name);
        fs::create_directories(content / "usr/share" / name);
        std::ofstream(content / "usr/share" / name / "file") << name << '\n';
        std::ofstream(content / ".PKGINFO")
            << "pkgname = " << name << "\npkgbase = " << name << "\npkgver = 1.0-1\n"
            << "pkgdesc = fixture\nbuilddate = 1\npackager = tests\nsize = 4\narch = any\n" << metadata;
        auto package = pacmkr::package::Package::make(name, "1.0-1", "any", base);
        package.create_archive(content);
        return package.dest;
    }
};

int main() {
    const auto id = std::to_string(getpid()) + "-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const Fixture fixture{fs::temp_directory_path() / ("pacmkr-policy-test-" + id),
                          fs::temp_directory_path() / ("pacmkr-policy-test-" + id) / "pacman.conf"};
    const auto& base = fixture.base;
    fs::create_directories(base / "root");
    fs::create_directories(base / "db");
    fs::create_directories(base / "hooks");
    const std::string options =
        "[options]\nRootDir = " + (base / "root").string() + "\nDBPath = " + (base / "db").string() +
        "\nCacheDir = " + (base / "cache").string() + "\nLogFile = " + (base / "pacman.log").string() +
        "\nGPGDir = " + (base / "gnupg").string() + "\nHookDir = " + (base / "hooks").string() +
        "\nSigLevel = Never\nLocalFileSigLevel = Never\n";
    std::ofstream(fixture.config) << options;
    // Isolate every user directory and keep all AUR traffic on a closed port.
    assert(setenv("XDG_CACHE_HOME", (base / "xdg-cache").c_str(), 1) == 0);
    assert(setenv("XDG_STATE_HOME", (base / "xdg-state").c_str(), 1) == 0);
    assert(setenv("XDG_CONFIG_HOME", (base / "xdg-config").c_str(), 1) == 0);
    assert(setenv("PACMKR_AUR_ORIGIN", "http://127.0.0.1:9", 1) == 0);

    // ─── Orphans honour optional dependencies ────────────────────
    const std::vector<std::string> install{"-U", "--noconfirm", "--",
        fixture.archive("app", "depend = library\noptdepend = extra: more features\n").string(),
        fixture.archive("library").string(), fixture.archive("extra").string(),
        fixture.archive("orphan").string()};
    assert(fixture.run(install).first == 0);
    assert(fixture.run({"-D", "--asdeps", "library", "extra", "orphan"}).first == 0);
    assert((fixture.lines({"-Qdt"}) == std::set<std::string>{"orphan 1.0-1"}));
    assert((fixture.lines({"-Qdtq"}) == std::set<std::string>{"orphan"}));
    assert((fixture.lines({"-Qdttq"}) == std::set<std::string>{"extra", "orphan"}));
    assert((fixture.lines({"-Qtq"}) == std::set<std::string>{"app", "orphan"}));
    assert((fixture.lines({"-Qetq"}) == std::set<std::string>{"app"}));
    const auto orphans = fixture.run({"--orphans"}).second;
    assert(orphans.find("orphan") != std::string::npos && orphans.find("extra") == std::string::npos);
    assert(fixture.run({"-R", "--noconfirm", "app", "library", "extra", "orphan"}).first == 0);

    // ─── Ignored AUR updates are held back ───────────────────────
    const std::vector<std::string> foreign{"held-name", "held-grouped", "held-glob-one", "moving"};
    std::vector<std::string> arguments{"-U", "--noconfirm", "--"};
    for (const auto& name : foreign)
        arguments.push_back(fixture.archive(name, name == "held-grouped" ? "group = frozen\n" : "").string());
    assert(fixture.run(arguments).first == 0);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    nlohmann::json cache{{"packages", nlohmann::json::object()}, {"checked", nlohmann::json::object()},
                         {"search_index_complete", true}};
    for (const auto& name : foreign) {
        cache["packages"][name] = {{"Name", name}, {"PackageBase", name}, {"Version", "2.0-1"}};
        cache["checked"][name] = now;
    }
    fs::create_directories(base / "xdg-cache/pacmkr");
    std::ofstream(base / "xdg-cache/pacmkr/aur-cache.json") << cache;

    const auto pending = [](const std::string& text, const std::string& name) {
        return text.find("aur/" + name + ": 1.0-1 -> 2.0-1") != std::string::npos;
    };
    const auto ignored = [](const std::string& text, const std::string& name) {
        return text.find(name + ": ignoring package upgrade (1.0-1 => 2.0-1)") != std::string::npos;
    };
    auto preview = fixture.run({"-Su", "--dry-run"}).second;
    for (const auto& name : foreign) assert(pending(preview, name) && !ignored(preview, name));

    // Command-line names, comma lists, shell patterns and groups.
    preview = fixture.run({"-Su", "--dry-run", "--ignore", "held-name,held-glob-*",
                           "--ignoregroup=frozen"}).second;
    for (const std::string name : {"held-name", "held-grouped", "held-glob-one"})
        assert(!pending(preview, name) && ignored(preview, name));
    assert(pending(preview, "moving") && !ignored(preview, "moving"));

    // pacman.conf IgnorePkg and IgnoreGroup.
    std::ofstream(fixture.config) << options << "IgnorePkg = held-name held-glob-*\nIgnoreGroup = frozen\n";
    preview = fixture.run({"-Su", "--dry-run"}).second;
    for (const std::string name : {"held-name", "held-grouped", "held-glob-one"})
        assert(!pending(preview, name) && ignored(preview, name));
    assert(pending(preview, "moving"));

    // The real upgrade path must not reach the AUR for held-back packages.
    const auto upgrade = fixture.run({"-Su", "--noconfirm", "--ignore", "moving"});
    if (upgrade.first != 0) std::cerr << upgrade.second;
    assert(upgrade.first == 0 && ignored(upgrade.second, "moving"));
    assert(upgrade.second.find("AUR packages are already current") != std::string::npos);
    std::ofstream(fixture.config) << options;
    assert(fixture.run({"-R", "--noconfirm", "held-name", "held-grouped", "held-glob-one", "moving"}).first == 0);
    fs::remove(base / "xdg-cache/pacmkr/aur-cache.json");

    // ─── --rmdeps removes only what the run made unnecessary ─────
    const auto tools = base / "tools";
    const auto build_dir = base / "build";
    fs::create_directories(tools);
    fs::create_directories(build_dir);
    // Dependencies come from a local repository through the real sync step; only
    // the compilation itself is faked.
    std::ofstream(tools / "makepkg") <<
        "#!/bin/sh\n"
        "for arg in \"$@\"; do\n"
        "  if [ \"$arg\" = '--packagelist' ]; then printf '%s\\n' \"$PACMKR_TEST_ARCHIVE\"; exit 0; fi\ndone\n";
    fs::permissions(tools / "makepkg", fs::perms::owner_all);
    const auto repository = base / "repository";
    fs::create_directories(repository);
    std::string add = "repo-add '" + (repository / "fixture.db.tar.gz").string() + "'";
    for (const auto& [name, metadata] : std::vector<std::pair<std::string, std::string>>{
             {"compiler", "depend = compiler-library\n"}, {"compiler-library", ""}, {"runtime", ""}}) {
        const auto package = fixture.archive(name, metadata);
        fs::copy_file(package, repository / package.filename());
        add += " '" + (repository / package.filename()).string() + "'";
    }
    assert(std::system((add + " >/dev/null 2>&1").c_str()) == 0);
    fs::create_directories(base / "db/sync");
    fs::copy_file(repository / "fixture.db.tar.gz", base / "db/sync/fixture.db");
    std::ofstream(fixture.config) << options << "[fixture]\nServer = file://" << repository.string() << "\n";
    std::ofstream(build_dir / "PKGBUILD") <<
        "pkgname=built\npkgver=1.0\npkgrel=1\narch=('any')\n"
        "depends=('runtime')\nmakedepends=('compiler')\npackage() { :; }\n";
    const auto built = fixture.archive("built", "depend = runtime\n");
    const auto bystander = fixture.archive("bystander");
    assert(fixture.run({"-U", "--noconfirm", "--", bystander.string()}).first == 0);
    assert(fixture.run({"-D", "--asdeps", "bystander"}).first == 0);
    const std::string old_path = std::getenv("PATH");
    assert(setenv("PATH", (tools.string() + ":" + old_path).c_str(), 1) == 0);
    assert(setenv("PACMKR_TEST_ARCHIVE", built.c_str(), 1) == 0);
    // A user's directory next to the recipe must survive.
    fs::create_directories(base / "work/aur/keep-me");
    const auto previous = fs::current_path();
    fs::current_path(base / "work");
    const std::vector<std::string> build{"--build", "--install", "--noconfirm", "--dir", build_dir.string(),
        "--lto=no", "--mold=no", "--graphite=no", "--polly=no"};
    const auto plain = fixture.run(build);
    if (plain.first != 0) std::cerr << plain.second;
    assert(plain.first == 0 && fixture.installed("built"));
    for (const std::string name : {"compiler", "compiler-library", "runtime"}) assert(fixture.installed(name));
    assert(fixture.run({"-R", "--noconfirm", "built", "runtime", "compiler", "compiler-library"}).first == 0);
    auto with_removal = build;
    with_removal.push_back("--rmdeps");
    const auto removal = fixture.run(with_removal);
    if (removal.first != 0) std::cerr << removal.second;
    assert(removal.first == 0);
    assert(fixture.installed("built") && fixture.installed("runtime"));
    assert(!fixture.installed("compiler") && !fixture.installed("compiler-library"));
    assert(fixture.installed("bystander"));   // Already installed, even though orphaned.
    assert(fs::is_directory(base / "work/aur/keep-me"));
    assert(fixture.run({"-R", "--noconfirm", "built", "runtime"}).first == 0);
    auto build_only = with_removal;
    std::erase(build_only, "--install");
    const auto unused = fixture.run(build_only);
    if (unused.first != 0) std::cerr << unused.second;
    assert(unused.first == 0);
    for (const std::string name : {"built", "compiler", "compiler-library", "runtime"})
        assert(!fixture.installed(name));
    assert(fixture.installed("bystander"));
    const auto rejected = fixture.run({"--build", "--rmdeps", "--checkpoint", (base / "plan").string()});
    assert(rejected.first != 0 && rejected.second.find("--rmdeps cannot be combined") != std::string::npos);
    fs::current_path(previous);
    assert(setenv("PATH", old_path.c_str(), 1) == 0);

    fs::remove_all(base);
    std::cout << "package policy checks passed\n";
}
