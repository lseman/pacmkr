#include "pacmkr/build/build.h"
#include "pacmkr/backend/devel.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include <set>
#include <httplib.h>
#include <cassert>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace {
int install_status = 7;
std::vector<std::string> installed_archives;
fs::path diagnostic;
std::string read(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), {}};
}
int run(std::vector<std::string> arguments) {
    const auto pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        const auto file = std::fopen(diagnostic.c_str(), "w");
        if (file) { dup2(fileno(file), STDOUT_FILENO); dup2(fileno(file), STDERR_FILENO); }
        std::vector<char*> argv;
        for (auto& value : arguments) argv.push_back(value.data());
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status{};
    assert(waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
void git(const fs::path& directory, std::vector<std::string> args) {
    std::vector<std::string> command{"git", "-C", directory.string(), "-c", "user.name=Test",
        "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false", "-c", "tag.gpgsign=false"};
    command.insert(command.end(), args.begin(), args.end());
    if (const auto status = run(command); status != 0) {
        std::cerr << read(diagnostic);
        assert(status == 0);
    }
}
}
namespace pacmkr::alpm {
Package load_package_file(const std::string&) { throw pacmkr::package_error("checkpoint is not enabled in this fixture"); }
bool uses_system_root() { return false; }
void reload() { assert(false); }
std::string build_environment_snapshot() { return "isolated fixture"; }
int install_sync_packages(const std::vector<std::string>&, const std::vector<std::string>&, bool) { return 0; }
int install_files(const std::vector<std::string>& paths, bool, const std::set<std::string>&) {
    installed_archives = paths;
    return install_status;
}
}
int main() {
    if (getuid() == 0 || geteuid() == 0) return 77;
    using namespace pacmkr;
    char pattern[] = "/tmp/pacmkr-devel-build-XXXXXX";
    const auto directory = mkdtemp(pattern);
    assert(directory);
    const fs::path root = directory, remote = root / "remote", recipe = root / "recipe";
    fs::create_directories(remote);
    fs::create_directories(recipe);
    diagnostic = root / "git.log";
    git(remote, {"init", "-q", "-b", "main"});
    std::ofstream(remote / "input") << "commit A\n";
    git(remote, {"add", "input"});
    git(remote, {"commit", "-qm", "A"});
    git(remote, {"rev-parse", "HEAD"});
    auto first = read(diagnostic); first.pop_back();
    std::ofstream(remote / "input") << "commit B\n";
    git(remote, {"commit", "-qam", "B"});
    git(remote, {"rev-parse", "HEAD"});
    auto second = read(diagnostic); second.pop_back();
    git(remote, {"branch", "future", second});
    git(remote, {"reset", "--hard", first});
    httplib::Server reservation;
    const auto port = reservation.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    reservation.stop();
    const auto daemon = fork();
    assert(daemon >= 0);
    if (daemon == 0) {
        const auto null = std::fopen("/dev/null", "w");
        if (null) { dup2(fileno(null), STDOUT_FILENO); dup2(fileno(null), STDERR_FILENO); }
        const auto port_arg = "--port=" + std::to_string(port);
        const auto base_arg = "--base-path=" + root.string();
        execlp("git", "git", "daemon", "--reuseaddr", "--listen=127.0.0.1",
            port_arg.c_str(), base_arg.c_str(), "--export-all", static_cast<char*>(nullptr));
        _exit(127);
    }
    struct Stop {
        pid_t pid;
        ~Stop() { kill(pid, SIGTERM); while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {} }
    } stop{daemon};
    const auto url = "git://127.0.0.1:" + std::to_string(port) + "/remote";
    bool ready = false;
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (run({"git", "ls-remote", url, "HEAD"}) == 0) { ready = true; break; }
        usleep(10000);
    }
    assert(ready);
    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
    setenv("XDG_STATE_HOME", (root / "state").c_str(), 1);
    setenv("XDG_CONFIG_HOME", (root / "config").c_str(), 1);
    setenv("BUILDDIR", (root / "custom build directory").c_str(), 1);
    fs::create_directories(root / "custom build directory");
    std::ofstream(recipe / "PKGBUILD") <<
        "pkgbase=fixture-source\npkgname=('fixture-git' 'fixture-helper')\n"
        "pkgver=1\npkgrel=1\narch=('any')\n"
        "source=('aliased::git+" << url << "#branch=main')\nsha256sums=('SKIP')\n"
        "build() {\n"
        "  git -C '" << remote.string() << "' update-ref refs/heads/main '" << second << "'\n"
        "}\n"
        "package_fixture-git() {\n mkdir -p \"$pkgdir/usr/share/fixture\"\n"
        " git -C \"$srcdir/aliased\" rev-parse HEAD > \"$pkgdir/usr/share/fixture/revision\"\n}\n"
        "package_fixture-helper() {\n mkdir -p \"$pkgdir/usr/share/fixture-helper\"\n"
        " git -C \"$srcdir/aliased\" rev-parse HEAD > \"$pkgdir/usr/share/fixture-helper/revision\"\n}\n";
    const auto previous = fs::current_path();
    fs::current_path(recipe);
    cli::Cli options;
    options.nodeps = true;
    options.install = true;
    options.lto = options.mold = options.graphite = options.polly = cli::OptMode::Disabled;
    config::Config config;
    const auto build = [&] {
        build::BuildOrchestrator builder{options, config, pkgbuild::Pkgbuild::parse(recipe / "PKGBUILD")};
        return builder.run();
    };
    assert(build() == 7);
    assert(installed_archives.size() == 2);
    assert(!devel::has_tracking("fixture-git") && !devel::has_tracking("fixture-helper"));
    options.force = true;
    options.noextract = true;
    install_status = 0;
    options.install = false;
    assert(build() == 0);
    assert(!devel::has_tracking("fixture-git"));
    assert(build::install_archives(installed_archives, options) == 0); // Later local -U installation.
    assert(devel::has_tracking("fixture-git") && devel::has_tracking("fixture-helper"));
    assert((devel::find_updates({"fixture-git", "fixture-helper"}) ==
            std::vector<std::string>{"fixture-git", "fixture-helper"}));
    const auto state = read(root / "state/pacmkr/devel");
    assert(state.find(first) != std::string::npos && state.find(second) == std::string::npos);
    const auto worktree = root / "custom build directory/fixture-source/src/aliased";
    git(worktree, {"checkout", "--detach", second});
    options.install = true;
    options.clean = true;
    assert(build() == 0);
    assert(devel::find_updates({"fixture-git", "fixture-helper"}).empty());
    assert(!fs::exists(worktree));
    // If a recipe moves a source during compilation, the two observations
    // disagree. Installing that archive invalidates the old verified baseline.
    std::ofstream(recipe / "PKGBUILD", std::ios::app) <<
        "\nbuild() { git -C \"$srcdir/aliased\" checkout --detach '" << first << "'; }\n";
    options.noextract = false;
    options.clean = false;
    assert(build() == 0);
    assert(!devel::has_tracking("fixture-git") && !devel::has_tracking("fixture-helper"));
    // Real annotated tags advertise a tag object plus a peeled commit. Installed
    // worktree receipts contain the commit, so unchanged tags must compare equal.
    git(remote, {"tag", "-a", "release", first, "-m", "release A"});
    git(remote, {"tag", "light", first});
    devel::record({{"annotated-git", {{{url, "refs/tags/release"}, first}}},
                   {"lightweight-git", {{{url, "refs/tags/light"}, first}}}});
    assert(devel::find_updates({"annotated-git", "lightweight-git"}).empty());
    const auto tag_state = read(root / "state/pacmkr/devel");
    git(remote, {"tag", "-fa", "release", first, "-m", "new annotation, same commit"});
    assert(devel::find_updates({"annotated-git", "lightweight-git"}).empty());
    git(remote, {"tag", "-fa", "release", second, "-m", "release B"});
    assert(devel::find_updates({"annotated-git", "lightweight-git"}) == std::vector<std::string>{"annotated-git"});
    assert(read(root / "state/pacmkr/devel") == tag_state);
    devel::record({{"annotated-git", {{{url, "refs/tags/release"}, second}}}});
    assert(devel::find_updates({"annotated-git", "lightweight-git"}).empty());
    git(remote, {"tag", "-f", "light", second});
    assert(devel::find_updates({"annotated-git", "lightweight-git"}) == std::vector<std::string>{"lightweight-git"});
    fs::current_path(previous);
    fs::remove_all(root);
    std::cout << "Real makepkg worktree revisions, split outputs and failed installs verified\n";
}
