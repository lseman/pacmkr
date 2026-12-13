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
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace pacmkr;
namespace {
const auto parent = getpid();
pid_t checkpoint_io_owner{};
int checkpoint_output = -1;
bool checkpoint_cloexec{}, checkpoint_fail_close{}, checkpoint_close_error{};
unsigned checkpoint_close_calls{}, checkpoint_directory_syncs{};
int checkpoint_lock_error{};
unsigned checkpoint_lock_faults{};
struct stat checkpoint_read_target{};
int checkpoint_read_fault{};
bool checkpoint_read_failed{};
struct CheckpointIo {
    explicit CheckpointIo(bool fail_close) {
        assert(checkpoint_io_owner == 0);
        checkpoint_io_owner = getpid();
        checkpoint_output = -1;
        checkpoint_cloexec = checkpoint_close_error = false;
        checkpoint_fail_close = fail_close;
        checkpoint_close_calls = checkpoint_directory_syncs = 0;
    }
    ~CheckpointIo() { checkpoint_io_owner = 0; }
};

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
extern "C" int __real_fsync(int descriptor);
extern "C" ssize_t __real_read(int, void*, std::size_t);
extern "C" ssize_t __wrap_read(int descriptor, void* buffer, std::size_t size) {
    if (getpid() == parent && checkpoint_read_fault != 0) {
        struct stat status{};
        if (fstat(descriptor, &status) == 0 && status.st_dev == checkpoint_read_target.st_dev &&
            status.st_ino == checkpoint_read_target.st_ino) {
            if (checkpoint_read_fault == 2) {
                checkpoint_read_fault = 0;
                checkpoint_read_failed = true;
                errno = EIO;
                return -1;
            }
            const auto count = __real_read(descriptor, buffer, size);
            if (count > 0) checkpoint_read_fault = 2;
            return count;
        }
    }
    return __real_read(descriptor, buffer, size);
}
extern "C" int __real_flock(int, int);
extern "C" int __wrap_flock(int descriptor, int operation) {
    if (getpid() == parent && checkpoint_lock_error != 0) {
        assert(operation == (LOCK_EX | LOCK_NB));
        errno = checkpoint_lock_error;
        checkpoint_lock_error = 0;
        ++checkpoint_lock_faults;
        return -1;
    }
    return __real_flock(descriptor, operation);
}
extern "C" int __real_close(int descriptor);
extern "C" int __wrap_fsync(int descriptor) {
    if (getpid() == checkpoint_io_owner) {
        struct stat status{};
        assert(fstat(descriptor, &status) == 0);
        if (S_ISREG(status.st_mode)) {
            checkpoint_output = descriptor;
            const auto flags = fcntl(descriptor, F_GETFD);
            checkpoint_cloexec = flags >= 0 && (flags & FD_CLOEXEC) != 0;
        } else if (S_ISDIR(status.st_mode)) ++checkpoint_directory_syncs;
    }
    return __real_fsync(descriptor);
}
extern "C" int __wrap_close(int descriptor) {
    if (getpid() == checkpoint_io_owner && descriptor == checkpoint_output) {
        struct stat status{};
        if (fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode)) {
            ++checkpoint_close_calls;
            if (checkpoint_fail_close) {
                const auto result = __real_close(descriptor);
                checkpoint_fail_close = false;
                checkpoint_close_error = true;
                if (result != 0) return result;
                errno = EIO;
                return -1;
            }
        }
    }
    return __real_close(descriptor);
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
    const auto declared_target = root / "declared-target";
    fs::create_directories(declared_target / "nested");
    fs::create_directory_symlink(declared_target / "nested", root / "declared-link");
    const auto declared_path = root / "declared-link" / ".." / "declared-input";
    write(declared_target / "declared-input", "intended local input\n");
    write(root / "declared-input", "unrelated local input\n");
    const auto app_recipe = fs::path(directories.at("app")) / "PKGBUILD";
    write(app_recipe, read(app_recipe) + "source=('" + declared_path.string() + "')\nsha256sums=('SKIP')\n"
        "install='" + declared_path.string() + "'\nchangelog='" + declared_path.string() + "'\n");
    const auto input_directory = fs::path(directories.at("app")) / "source-tree";
    fs::create_directory(input_directory);
    fs::permissions(input_directory, fs::perms::owner_all);
    cli::Cli cli;
    cli.install = true;
    const auto generated_target = root / "generated-target";
    fs::create_directories(generated_target / "nested");
    const auto generated_link = fs::path(directories.at("app")) / "src";
    fs::create_directory_symlink(generated_target / "nested", generated_link);
    fs::create_directory(generated_target / "cache");
    const auto generated_alias = fs::path(directories.at("app")) / "generated-alias";
    fs::create_directory_symlink(generated_target / "cache", generated_alias);
    cli.extra_env = {"LOGDEST=" + (generated_link / ".." / "source-tree").string(),
        "BUILDDIR=" + generated_alias.string()};
    const auto checkpoint_target = root / "checkpoint-target";
    fs::create_directories(checkpoint_target / "nested");
    fs::create_directory_symlink(checkpoint_target / "nested", root / "checkpoint-link");
    const auto decoy_checkpoint = root / "plan.json";
    write(decoy_checkpoint, "unrelated checkpoint");
    cli.checkpoint = root / "checkpoint-link" / ".." / "plan.json";
    cli.mflags = {"-j2"};
    write(control / "app.fail", "");
    assert(build::run_build_plan(edges, directories, cli, {}, 2) == 7);
    assert(count("dep") == 1 && count("app") == 1 && installations["dep"] == 1 && installations["app"] == 0);
    assert(fs::is_regular_file(checkpoint_target / "plan.json"));
    assert(fs::is_regular_file(checkpoint_target / "plan.json.lock"));
    assert(!fs::exists(root / "plan.json.lock"));
    assert(read(decoy_checkpoint) == "unrelated checkpoint");
    auto state = checkpoint_data(cli.checkpoint);
    assert(state.at("stages") == json::array({0}));
    const auto& generated_rules = state.at("rules").at(directories.at("app")).at("generated");
    assert(std::find(generated_rules.begin(), generated_rules.end(), (generated_target / "source-tree").string()) != generated_rules.end());
    assert(std::find(generated_rules.begin(), generated_rules.end(), input_directory.string()) == generated_rules.end());
    assert(std::find(generated_rules.begin(), generated_rules.end(), generated_alias.string()) != generated_rules.end());
    assert(std::find(generated_rules.begin(), generated_rules.end(), (generated_target / "cache").string()) != generated_rules.end());
    assert(state.at("built").contains(directories.at("dep")));
    assert(!state.at("complete").get<bool>());
    fs::remove(control / "app.fail");
    assert(resume(cli.checkpoint) == 0);
    assert(count("dep") == 1 && count("app") == 2 && installations["dep"] == 1 && installations["app"] == 1);
    assert(resume(cli.checkpoint) == 0 && count("app") == 2 && installations["app"] == 1);
    const auto& declared_rules = state.at("rules").at(directories.at("app")).at("local");
    assert(declared_rules == json::array({declared_path.string(), declared_path.string(), declared_path.string()}));
    write(declared_target / "declared-input", "changed local input\n");
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    assert(read(root / "declared-input") == "unrelated local input\n");
    write(declared_target / "declared-input", "intended local input\n");
    assert(resume(cli.checkpoint) == 0 && count("app") == 2 && installations["app"] == 1);
    const auto directory_time = fs::last_write_time(input_directory);
    fs::permissions(input_directory, fs::perms::owner_read | fs::perms::owner_exec);
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    fs::permissions(input_directory, fs::perms::owner_all);
    fs::last_write_time(input_directory, directory_time - std::chrono::hours(1));
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    fs::last_write_time(input_directory, directory_time);
    fs::remove(input_directory);
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    fs::create_directory(input_directory);
    fs::permissions(input_directory, fs::perms::owner_all);
    fs::last_write_time(input_directory, directory_time);
    const auto log_named_directory = fs::path(directories.at("app")) / "feature.log";
    fs::create_directory(log_named_directory);
    fails([&] { (void)resume(cli.checkpoint); }, "recipe or local inputs changed");
    fs::remove(log_named_directory);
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
        fails([&] { (void)resume(checkpoint_target / "plan.json"); }, "already in use");
        assert(read(decoy_checkpoint) == "unrelated checkpoint");
    }
    {
        const auto saved = build::checkpoint::read(cli.checkpoint);
        checkpoint_lock_error = EINTR;
        {
            build::checkpoint::Session retried(saved.plan, saved.options, saved.config);
            assert(checkpoint_lock_error == 0 && checkpoint_lock_faults == 1);
        }
        checkpoint_lock_error = EIO;
        fails([&] { build::checkpoint::Session denied(saved.plan, saved.options, saved.config); }, "cannot lock checkpoint");
        assert(checkpoint_lock_error == 0 && checkpoint_lock_faults == 2);
        auto invalid = saved.options;
        invalid.resume = fs::path{(root / "invalid-path" / "checkpoint").string() + std::string(1, '\0') + "suffix"};
        fails([&] { build::checkpoint::Session denied(saved.plan, invalid, saved.config); }, "invalid checkpoint path");
        assert(!fs::exists(root / "invalid-path"));
    }
    const auto io_checkpoint = root / "checkpoint-io.json";
    for (const bool fail_close : {true, false}) {
        fs::copy_file(cli.checkpoint, io_checkpoint, fs::copy_options::overwrite_existing);
        const auto saved = build::checkpoint::read(io_checkpoint);
        build::checkpoint::Session session(saved.plan, saved.options, saved.config);
        const auto previous = read(io_checkpoint);
        {
            CheckpointIo observation{fail_close};
            if (fail_close) fails([&] { session.begin_sync(); }, "cannot close checkpoint");
            else session.begin_sync();
            assert(checkpoint_cloexec && checkpoint_close_calls == 1);
            assert(checkpoint_close_error == fail_close);
            assert(checkpoint_directory_syncs == (fail_close ? 0u : 1u));
        }
        if (fail_close) assert(read(io_checkpoint) == previous);
        else assert(checkpoint_data(io_checkpoint).at("phase") == "sync");
        (void)build::checkpoint::read(io_checkpoint); // Digest and private-file checks still pass.
        for (const auto& entry : fs::directory_iterator(root))
            assert(!entry.path().filename().string().starts_with("checkpoint-io.json.tmp."));
    }
    fs::create_symlink(cli.checkpoint, root / "link.json");
    fails([&] { (void)resume(root / "link.json"); }, "private, user-owned regular file");
    const auto fifo_checkpoint = root / "checkpoint-fifo";
    assert(mkfifo(fifo_checkpoint.c_str(), 0600) == 0);
    fails([&] { (void)build::checkpoint::read(fifo_checkpoint); }, "private, user-owned regular file");
    const auto invalid_checkpoint = fs::path{cli.checkpoint.string() + std::string(1, '\0') + "suffix"};
    fails([&] { (void)build::checkpoint::read(invalid_checkpoint); }, "invalid checkpoint path");
    (void)build::checkpoint::read(cli.checkpoint); // Rejected reads preserve the valid checkpoint.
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
    // A valid recipe prefix followed by a read error cannot earn a resume.
    const auto vcs_checkpoint = read(cli.checkpoint);
    assert(stat((fs::path(vcs_dirs.at("vcs")) / "PKGBUILD").c_str(), &checkpoint_read_target) == 0);
    checkpoint_read_fault = 1;
    fails([&] { (void)resume(cli.checkpoint); }, "cannot read complete checkpoint input");
    assert(checkpoint_read_failed && checkpoint_read_fault == 0);
    assert(read(cli.checkpoint) == vcs_checkpoint && count("vcs") == 1);
    assert(resume(cli.checkpoint) == 0 && count("vcs") == 1);
    // Repeated declarations share the content budget and digest for one path.
    const auto budget_directory = fs::path(create("budget"));
    write(budget_directory / "shared.log", "");
    fs::resize_file(budget_directory / "shared.log", 48 * 1024 * 1024);
    write(budget_directory / "PKGBUILD", "pkgname=budget\npkgver=1\npkgrel=1\narch=('any')\n"
        "source=('shared.log')\nsha256sums=('SKIP')\ninstall=shared.log\nchangelog=shared.log\npackage() { :; }\n");
    cli.checkpoint = root / "budget.json";
    assert(build::run_build_plan({{"budget", {}}}, {{"budget", budget_directory.string()}}, cli, {}, 1) == 0);
    assert(resume(cli.checkpoint) == 0 && count("budget") == 1 && installations["budget"] == 1);
    const auto excessive_directory = fs::path(create("excessive"));
    write(excessive_directory / "first.log", "");
    write(excessive_directory / "second.log", "");
    fs::resize_file(excessive_directory / "first.log", 48 * 1024 * 1024);
    fs::resize_file(excessive_directory / "second.log", 81 * 1024 * 1024);
    write(excessive_directory / "PKGBUILD", "pkgname=excessive\npkgver=1\npkgrel=1\narch=('any')\n"
        "source=('first.log' 'second.log')\nsha256sums=('SKIP' 'SKIP')\npackage() { :; }\n");
    cli.checkpoint = root / "excessive.json";
    fails([&] { (void)build::run_build_plan({{"excessive", {}}}, {{"excessive", excessive_directory.string()}}, cli, {}, 1); },
        "checkpoint input budget exceeded");
    assert(count("excessive") == 0);
    fs::remove_all(root);
    std::cout << "Checkpoint recovery and validation regressions passed\n";
}
