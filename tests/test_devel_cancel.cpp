#include "pacmkr/backend/devel.h"
#include "pacmkr/core/error.h"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

static void assert_gone(pid_t pid) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        int status{};
        (void)waitpid(pid, &status, WNOHANG);
        if (kill(pid, 0) < 0 && errno == ESRCH) return;
        std::this_thread::sleep_for(5ms);
    }
    assert(false && "revision-check descendant survived");
}

static void exercise(const fs::path& root, int signal) {
    const auto directory = root / (signal == SIGINT ? "interrupt" : signal == SIGTERM ? "terminate" : "timeout");
    fs::create_directory(directory);
    setenv("PACMKR_TEST_PIDS", directory.c_str(), 1);
    setenv("PACMKR_TEST_CLOSE_STDOUT", signal ? "0" : "1", 1);
    const unsigned count = signal ? 9 : 1;
    std::vector<std::string> names;
    const std::string commit(40, 'a');
    for (unsigned i = 0; i < count; ++i) {
        const auto name = "fixture-" + std::to_string(i) + "-git";
        names.push_back(name);
        pacmkr::devel::record({{name, {{{"https://example.org/" + std::to_string(i), "HEAD"}, commit}}}});
    }
    std::ifstream before_file(root / "pacmkr/devel");
    const std::string before((std::istreambuf_iterator<char>(before_file)), {});
    const auto started = std::chrono::steady_clock::now();
    const auto driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        try {
            const auto result = pacmkr::devel::find_updates(names);
            _exit(result.empty() ? 0 : 1);
        } catch (const pacmkr::cancelled_error& error) { _exit(error.exit_code()); }
        catch (...) { _exit(2); }
    }
    std::vector<pid_t> processes;
    const auto ready_deadline = started + 5s;
    const auto active = signal ? 8u : 1u;
    for (unsigned i = 0; i < active; ++i) {
        pid_t git{}, descendant{};
        while (std::chrono::steady_clock::now() < ready_deadline) {
            if (std::ifstream(directory / std::to_string(i)) >> git >> descendant) break;
            std::this_thread::sleep_for(5ms);
        }
        assert(git > 0 && descendant > 0);
        processes.push_back(git);
        processes.push_back(descendant);
    }
    const auto interrupted = std::chrono::steady_clock::now();
    if (signal) assert(kill(driver, signal) == 0);
    int status{};
    pid_t waited{};
    const auto deadline = started + (signal ? 8s : 26s);
    while (std::chrono::steady_clock::now() < deadline && (waited = waitpid(driver, &status, WNOHANG)) == 0)
        std::this_thread::sleep_for(5ms);
    if (waited != driver) {
        for (unsigned i = 0; i < processes.size(); i += 2) kill(-processes[i], SIGKILL);
        kill(driver, SIGKILL);
        waitpid(driver, &status, 0);
        assert(false && "revision check failed to stop");
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == (signal ? 128 + signal : 0));
    if (signal) assert(std::chrono::steady_clock::now() - interrupted < 3s);
    else assert(std::chrono::steady_clock::now() - started >= 20s);
    assert(!fs::exists(directory / "8")); // queued ninth check never ran
    // Adopt/reap killed descendants so liveness checks cannot mistake zombies
    // for running processes. The direct Git children were reaped by the driver.
    for (const auto pid : processes) assert_gone(pid);
    std::ifstream after_file(root / "pacmkr/devel");
    assert(std::string((std::istreambuf_iterator<char>(after_file)), {}) == before);
}

int main() {
    char pattern[] = "/tmp/pacmkr-devel-cancel-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary;
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    fs::create_directory(root / "tools");
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\ntrap '' INT TERM\n"
        "url=$3; name=${url##*/}\n"
        "if test \"$PACMKR_TEST_CLOSE_STDOUT\" = 1; then exec 1>&-; fi\n"
        "sleep 60 & descendant=$!\n"
        "printf '%s %s\\n' \"$$\" \"$descendant\" > \"$PACMKR_TEST_PIDS/$name\"\n"
        "wait\n";
    fs::permissions(root / "tools/git", fs::perms::owner_all);
    const std::string previous_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", ((root / "tools").string() + ":" + previous_path).c_str(), 1);
    setenv("XDG_STATE_HOME", root.c_str(), 1);
    exercise(root, SIGINT);
    exercise(root, SIGTERM);
    exercise(root, 0);
    // A successful leader may leave a descendant holding stdout open. Reap
    // the leader only after killing that group and drain its actual output.
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\ntrap '' INT TERM\n"
        "sleep 60 & descendant=$!\n"
        "echo \"$descendant\" > \"$PACMKR_TEST_PIDS/finished\"\n"
        "printf '%040d\\tHEAD\\n' 1\n";
    pacmkr::devel::record({{"finished-git", {{{"https://example.org/finished", "HEAD"}, std::string(40, 'a')}}}});
    const auto started = std::chrono::steady_clock::now();
    assert(pacmkr::devel::find_updates({"finished-git"}) == std::vector<std::string>{"finished-git"});
    assert(std::chrono::steady_clock::now() - started < 3s);
    pid_t descendant{};
    assert(std::ifstream(root / "timeout/finished") >> descendant);
    assert(descendant > 0);
    assert_gone(descendant);
    fs::remove_all(root);
}
