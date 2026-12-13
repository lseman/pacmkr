#include "pacmkr/backend/aur_git.h"
#include "pacmkr/core/error.h"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <chrono>
#include <csignal>
#include <thread>
#include <sys/prctl.h>
#include <cerrno>
#include <cstdio>
#include <string_view>
#include <cstddef>

namespace {
bool check_child_allocations{}, forbid_child_allocations{};
std::string clone_reservation_race;
bool clone_reservation_raced{};
}
extern "C" int __real_mkdir(const char*, mode_t);
extern "C" int __wrap_mkdir(const char* path, mode_t mode) {
    if (!clone_reservation_race.empty() && clone_reservation_race == path) {
        clone_reservation_race.clear();
        clone_reservation_raced = true;
        assert(__real_mkdir(path, 0700) == 0);
        std::ofstream(std::filesystem::path(path) / "owned-by-other") << "preserve this checkout\n";
    }
    return __real_mkdir(path, mode);
}
extern "C" pid_t __real_fork();
extern "C" void* __real__Znwm(std::size_t);
extern "C" pid_t __wrap_fork() {
    const auto child = __real_fork();
    if (child == 0 && check_child_allocations) forbid_child_allocations = true;
    return child;
}
extern "C" void* __wrap__Znwm(std::size_t size) {
    // A child must reach exec without entering the C++ allocator, whose locks
    // may have belonged to another thread at fork. Scope this to direct fetches;
    // scheduler workers deliberately run C++ jobs after their own fork.
    if (forbid_child_allocations) _exit(94);
    return __real__Znwm(size);
}

namespace fs = std::filesystem;
static void git(std::vector<std::string> args) {
    const auto child = fork();
    assert(child >= 0);
    if (child == 0) {
        std::vector<std::string> storage{"git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false"};
        storage.insert(storage.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (auto& arg : storage) argv.push_back(arg.data());
        argv.push_back(nullptr);
        execvp("git", argv.data());
        _exit(127);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
static std::string read(const fs::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), {}};
}
static int cancellation_helper(int argc, char** argv) {
    assert(argc >= 3);
    fs::create_directories(argv[argc - 1]);
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    assert(sigaction(SIGINT, &ignore, nullptr) == 0);
    assert(sigaction(SIGTERM, &ignore, nullptr) == 0);
    const auto child = fork();
    assert(child >= 0);
    // Both processes inherit ignored cancellation signals before readiness.
    // Neither can exit naturally or reap the other while cleanup is running.
    if (child == 0) for (;;) pause();
    std::ofstream ready(std::getenv("PACMKR_GIT_READY"));
    ready << getpid() << ' ' << child << '\n';
    ready.close();
    assert(ready);
    for (;;) pause();
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--cancel-helper")
        return cancellation_helper(argc, argv);
    char pattern[] = "/tmp/pacmkr-git-XXXXXX";
    const auto directory = mkdtemp(pattern);
    assert(directory);
    const fs::path root = directory, remote = root / "remote", cache = root / "cache";
    git({"init", "-q", "-b", "main", remote.string()});
    std::ofstream(remote / "PKGBUILD") << "version one\n";
    git({"-C", remote.string(), "add", "PKGBUILD"});
    git({"-C", remote.string(), "commit", "-qm", "one"});
    git({"-C", remote.string(), "branch", "unrelated"});
    pacmkr::aur_git::Fetcher command;
    check_child_allocations = true;
    const auto pkgbuild = command.checkout("split-base", cache, "file://" + remote.string());
    check_child_allocations = false;
    assert(read(pkgbuild) == "version one\n");
    assert(!fs::exists(pkgbuild.parent_path() / ".git/refs/remotes/origin/unrelated"));
    // Follow a directory symlink before processing parent navigation.
    const auto navigation_target = root / "navigation-target";
    fs::create_directories(navigation_target / "nested");
    const auto navigation_link = root / "navigation-link";
    fs::create_directory_symlink(navigation_target / "nested", navigation_link);
    const auto navigation_cache = navigation_link / ".." / "cache";
    pacmkr::aur_git::Fetcher navigation;
    const auto single = navigation.checkout("navigation-single", navigation_cache, "file://" + remote.string());
    assert(single == navigation_target / "cache/navigation-single/PKGBUILD");
    assert(read(single) == "version one\n" && !fs::exists(cache / "navigation-single"));
    const auto multiple = navigation.checkout_many({{"navigation-batch", "file://" + remote.string()}}, navigation_cache, 2);
    assert(multiple == std::vector<fs::path>{navigation_target / "cache/navigation-batch/PKGBUILD"});
    assert(read(multiple.front()) == "version one\n" && !fs::exists(cache / "navigation-batch"));
    std::ofstream(remote / "PKGBUILD") << "version two\n";
    git({"-C", remote.string(), "commit", "-qam", "two"});
    // Resolved aliases also retain the tree already reviewed by this fetcher.
    assert(navigation.checkout("navigation-single", navigation_target / "cache", "file://" + remote.string()) == single);
    assert(read(single) == "version one\n");
    const auto retained = navigation.checkout_many({{"navigation-batch", "file://" + remote.string()}}, navigation_target / "cache", 2);
    assert(retained == multiple && read(retained.front()) == "version one\n");
    // A second split-package request must not change a command's reviewed tree.
    assert(command.checkout("split-base", cache, "file://" + remote.string()) == pkgbuild);
    assert(read(pkgbuild) == "version one\n");
    pacmkr::aur_git::Fetcher next_command;
    assert(next_command.checkout("split-base", cache, "file://" + remote.string()) == pkgbuild);
    assert(read(pkgbuild) == "version two\n");
    std::ofstream(pkgbuild) << "local changes\n";
    std::ofstream(remote / "PKGBUILD") << "version three\n";
    git({"-C", remote.string(), "commit", "-qam", "three"});
    bool failed = false;
    try { pacmkr::aur_git::Fetcher{}.checkout("split-base", cache, "file://" + remote.string()); }
    catch (const pacmkr::source_error&) { failed = true; }
    assert(failed && read(pkgbuild) == "local changes\n");
    failed = false;
    try { pacmkr::aur_git::Fetcher{}.checkout("../escape", cache, "file://" + remote.string()); }
    catch (const pacmkr::source_error&) { failed = true; }
    assert(failed && !fs::exists(root / "escape"));
    failed = false;
    try { pacmkr::aur_git::Fetcher{}.checkout("missing", cache, "file://" + (root / "absent").string()); }
    catch (const pacmkr::source_error&) { failed = true; }
    assert(failed && !fs::exists(cache / "missing"));
    const auto absent_target = root / "absent-link-target";
    const auto dangling_checkout = cache / "dangling-checkout";
    fs::create_symlink(absent_target, dangling_checkout);
    for (const bool batched : {false, true}) {
        failed = false;
        try {
            pacmkr::aur_git::Fetcher fetch;
            if (batched) (void)fetch.checkout_many({{"dangling-checkout", "file://" + remote.string()}}, cache, 2);
            else (void)fetch.checkout("dangling-checkout", cache, "file://" + remote.string());
        } catch (const pacmkr::source_error&) { failed = true; }
        assert(failed && fs::is_symlink(fs::symlink_status(dangling_checkout)));
        assert(fs::read_symlink(dangling_checkout) == absent_target && !fs::exists(absent_target));
    }
    fs::remove(dangling_checkout);
    assert(read(pacmkr::aur_git::Fetcher{}.checkout("dangling-checkout", cache, "file://" + remote.string())) == "version three\n");
    const auto existing_clone = cache / ("preserve-clone.clone-" + std::to_string(getpid()));
    fs::create_symlink(absent_target, existing_clone);
    failed = false;
    try { (void)pacmkr::aur_git::Fetcher{}.checkout("preserve-clone", cache, "file://" + remote.string()); }
    catch (const pacmkr::source_error& error) {
        failed = std::string(error.what()).find("Clone path already exists") != std::string::npos;
    }
    assert(failed && fs::is_symlink(fs::symlink_status(existing_clone)));
    assert(fs::read_symlink(existing_clone) == absent_target && !fs::exists(cache / "preserve-clone"));
    fs::remove(existing_clone);
    assert(read(pacmkr::aur_git::Fetcher{}.checkout("preserve-clone", cache, "file://" + remote.string())) == "version three\n");
    const auto raced_clone = cache / ("raced-clone.clone-" + std::to_string(getpid()));
    clone_reservation_race = raced_clone.string();
    failed = false;
    try { (void)pacmkr::aur_git::Fetcher{}.checkout("raced-clone", cache, "file://" + remote.string()); }
    catch (const pacmkr::source_error& error) {
        failed = std::string(error.what()).find("Cannot reserve clone path") != std::string::npos;
    }
    assert(failed && clone_reservation_raced && clone_reservation_race.empty());
    assert(read(raced_clone / "owned-by-other") == "preserve this checkout\n");
    assert(!fs::exists(cache / "raced-clone"));
    fs::remove_all(raced_clone);
    const auto reserved = pacmkr::aur_git::Fetcher{}.checkout("raced-clone", cache, "file://" + remote.string());
    assert(read(reserved) == "version three\n");
    assert((fs::status(reserved.parent_path()).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    const auto valid_origin = "file://" + remote.string();
    const auto invalid_origin = valid_origin + std::string(1, '\0') + "suffix";
    const auto invalid_destination = fs::path{cache.string() + std::string(1, '\0') + "suffix"};
    const auto rejected = [&](auto action) {
        bool invalid = false;
        try { action(); }
        catch (const pacmkr::source_error& error) {
            invalid = std::string(error.what()).find("contains NUL byte") != std::string::npos;
        }
        assert(invalid);
    };
    rejected([&] { (void)pacmkr::aur_git::Fetcher{}.checkout("nul-path", invalid_destination, valid_origin); });
    rejected([&] { (void)pacmkr::aur_git::Fetcher{}.checkout("nul-origin", cache, invalid_origin); });
    rejected([&] { (void)pacmkr::aur_git::Fetcher{}.checkout_many({{"nul-path", valid_origin}}, invalid_destination, 2); });
    rejected([&] { (void)pacmkr::aur_git::Fetcher{}.checkout_many(
        {{"valid-before-nul", valid_origin}, {"nul-origin", invalid_origin}}, cache, 2); });
    // Validate even an origin supplied for an already reviewed checkout.
    rejected([&] { (void)command.checkout("split-base", cache, invalid_origin); });
    rejected([&] { (void)command.checkout_many({{"split-base", invalid_origin}}, cache, 2); });
    for (const auto* base : {"nul-path", "nul-origin", "valid-before-nul"})
        assert(!fs::exists(cache / base));
    assert(read(pkgbuild) == "local changes\n");
    const auto other_origin = "file://" + (root / "different-origin").string();
    const auto conflicts = [&](auto action) {
        bool invalid = false;
        try { action(); }
        catch (const pacmkr::source_error& error) {
            invalid = std::string(error.what()).find("Conflicting origins") != std::string::npos;
        }
        assert(invalid);
    };
    conflicts([&] { (void)command.checkout("split-base", cache, other_origin); });
    conflicts([&] { (void)command.checkout_many({{"split-base", valid_origin}, {"split-base", other_origin}}, cache, 2); });
    conflicts([&] { (void)command.checkout_many({{"before-conflict", valid_origin}, {"split-base", other_origin}}, cache, 2); });
    assert(!fs::exists(cache / "before-conflict") && read(pkgbuild) == "local changes\n");
    for (const bool reverse : {false, true}) {
        conflicts([&] { (void)pacmkr::aur_git::Fetcher{}.checkout_many({
            {"fresh-conflict", reverse ? other_origin : valid_origin},
            {"fresh-conflict", reverse ? valid_origin : other_origin}}, cache, 2); });
        assert(!fs::exists(cache / "fresh-conflict"));
    }
    // Force both clone commands to reach a barrier before either can finish.
    // This detects accidentally sequential fetching without timing assertions.
    fs::create_directories(root / "tools");
    fs::create_directory(root / "barrier");
    std::ofstream(root / "tools/git") << R"SH(#!/bin/sh
if [ "$1" = clone ]; then
    for last do :; done
    [ -d "$last" ] || exit 96
    case "$last" in
        */left.clone-*) name=left;;
        */right.clone-*) name=right;;
        *) exit 93;;
    esac
    mkdir "$PACMKR_GIT_BARRIER/$name" || exit 94
    n=0
    while [ ! -d "$PACMKR_GIT_BARRIER/left" ] || [ ! -d "$PACMKR_GIT_BARRIER/right" ]; do
        n=$((n+1)); [ "$n" -lt 300 ] || exit 95
        sleep 0.01
    done
fi
exec /usr/bin/git "$@"
)SH";
    fs::permissions(root / "tools/git", fs::perms::owner_all);
    const std::string old_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", ((root / "tools").string() + ":" + old_path).c_str(), 1);
    setenv("PACMKR_GIT_BARRIER", (root / "barrier").c_str(), 1);
    pacmkr::aur_git::Fetcher batch;
    const auto paths = batch.checkout_many({{"left", "file://" + remote.string()},
        {"right", "file://" + remote.string()}, {"left", "file://" + remote.string()}}, cache, 2);
    assert(paths.size() == 3 && paths[0] == paths[2] && paths[0] != paths[1]);
    assert(read(paths[0]) == "version three\n" && read(paths[1]) == "version three\n");
    setenv("PATH", old_path.c_str(), 1);
    unsetenv("PACMKR_GIT_BARRIER");
    std::ofstream(remote / "PKGBUILD") << "version four\n";
    git({"-C", remote.string(), "commit", "-qam", "four"});
    const auto again = batch.checkout_many({{"left", "file://" + remote.string()},
        {"right", "file://" + remote.string()}}, cache, 2);
    assert(read(again[0]) == "version three\n" && read(again[1]) == "version three\n");
    conflicts([&] { (void)batch.checkout("left", cache, other_origin); });
    conflicts([&] { (void)batch.checkout_many({{"left", other_origin}}, cache, 2); });
    assert(read(paths[0]) == "version three\n" && read(paths[1]) == "version three\n");
    // Workers must all finish and clean their staging dirs even on failure.
    failed = false;
    try {
        pacmkr::aur_git::Fetcher{}.checkout_many({{"good", "file://" + remote.string()},
            {"bad", "file://" + (root / "absent").string()}}, cache, 2);
    } catch (const pacmkr::source_error&) { failed = true; }
    assert(failed && !fs::exists(cache / "bad"));
    for (const auto& entry : fs::directory_iterator(cache))
        assert(!entry.path().filename().string().starts_with(".fetch-"));
    // A one-package fetch must use the same process-group cancellation path.
    // Partial clones live under the parent-owned staging tree and disappear
    // even when the worker and Git process cannot run C++ cleanup handlers.
    std::ofstream(root / "tools/git") << R"SH(#!/bin/sh
exec "$PACMKR_GIT_HELPER" --cancel-helper "$@"
)SH";
    fs::permissions(root / "tools/git", fs::perms::owner_all);
    const auto ready = root / "cancel-ready";
    setenv("PATH", ((root / "tools").string() + ":" + old_path).c_str(), 1);
    setenv("PACMKR_GIT_READY", ready.c_str(), 1);
    setenv("PACMKR_GIT_HELPER", fs::read_symlink("/proc/self/exe").c_str(), 1);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    const auto parent = getpid();
    std::jthread interrupt([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            pid_t first{}, second{};
            if (std::ifstream(ready) >> first >> second) {
                assert(first > 0 && second > 0 && kill(parent, SIGINT) == 0);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(false && "single Git fetch did not start");
    });
    bool cancelled = false;
    try { (void)pacmkr::aur_git::Fetcher{}.checkout_many({{"cancelled", "file://" + remote.string()}}, cache, 1); }
    catch (const pacmkr::cancelled_error& e) { cancelled = e.exit_code() == 130; }
    interrupt.join();
    assert(cancelled && !fs::exists(cache / "cancelled"));
    pid_t git_pid{}, downloader_pid{};
    std::ifstream(ready) >> git_pid >> downloader_pid;
    for (const auto pid : {git_pid, downloader_pid}) {
        int status{};
        pid_t waited;
        do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
        if (waited != pid) std::perror("reap cancelled Git helper");
        if (waited == pid && (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL))
            std::fprintf(stderr, "cancelled Git helper %d: unexpected wait status %d\n", pid, status);
        assert(pid > 0 && waited == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    }
    for (const auto& entry : fs::directory_iterator(cache)) {
        assert(!entry.path().filename().string().starts_with(".fetch-"));
        assert(entry.path().filename().string().find(".clone-") == std::string::npos);
    }
    fs::remove_all(root);
}
