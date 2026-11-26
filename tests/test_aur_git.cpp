#include "pacmkr/backend/aur_git.h"
#include "pacmkr/core/error.h"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <chrono>
#include <csignal>
#include <thread>
#include <sys/prctl.h>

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
int main() {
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
    const auto pkgbuild = command.checkout("split-base", cache, "file://" + remote.string());
    assert(read(pkgbuild) == "version one\n");
    assert(!fs::exists(pkgbuild.parent_path() / ".git/refs/remotes/origin/unrelated"));
    std::ofstream(remote / "PKGBUILD") << "version two\n";
    git({"-C", remote.string(), "commit", "-qam", "two"});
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
    // Force both clone commands to reach a barrier before either can finish.
    // This detects accidentally sequential fetching without timing assertions.
    fs::create_directories(root / "tools");
    fs::create_directory(root / "barrier");
    std::ofstream(root / "tools/git") << R"SH(#!/bin/sh
if [ "$1" = clone ]; then
    for last do :; done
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
for last do :; done
mkdir -p "$last"
trap '' INT TERM
sleep 60 &
printf '%s %s\n' "$$" "$!" > "$PACMKR_GIT_READY"
wait
)SH";
    fs::permissions(root / "tools/git", fs::perms::owner_all);
    const auto ready = root / "cancel-ready";
    setenv("PATH", ((root / "tools").string() + ":" + old_path).c_str(), 1);
    setenv("PACMKR_GIT_READY", ready.c_str(), 1);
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
        assert(pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
    }
    for (const auto& entry : fs::directory_iterator(cache)) {
        assert(!entry.path().filename().string().starts_with(".fetch-"));
        assert(entry.path().filename().string().find(".clone-") == std::string::npos);
    }
    fs::remove_all(root);
}
