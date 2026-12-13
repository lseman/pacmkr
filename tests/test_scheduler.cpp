#include "pacmkr/build/scheduler.h"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <csignal>
#include <cerrno>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <stdexcept>
#include <poll.h>

namespace {
void refilled_exit_output_test(const std::filesystem::path& root) {
    const auto directory = root / "refilled-output";
    std::filesystem::create_directory(directory);
    int control[2], acknowledged[2];
    assert(pipe2(control, O_CLOEXEC) == 0 && pipe2(acknowledged, O_CLOEXEC) == 0);
    constexpr unsigned refill_limit = 4096;
    struct RefillingOutput : std::streambuf {
        std::filesystem::path directory;
        int control, acknowledged;
        unsigned refills{};
        bool worker_exited{};
        RefillingOutput(std::filesystem::path path, int command, int reply)
            : directory(std::move(path)), control(command), acknowledged(reply) {}
        std::streamsize xsputn(const char*, std::streamsize count) override {
            if (count < 4096) return count;
            if (!worker_exited) {
                pid_t worker{};
                assert(std::ifstream(directory / "worker") >> worker);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                siginfo_t observed{};
                while (std::chrono::steady_clock::now() < deadline) {
                    assert(waitid(P_PID, static_cast<id_t>(worker), &observed, WEXITED | WNOHANG | WNOWAIT) == 0);
                    if (observed.si_pid == worker) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                assert(observed.si_pid == worker);
                worker_exited = true;
            }
            if (refills < refill_limit) {
                const char command = 'r';
                assert(write(control, &command, 1) == 1);
                pollfd reply{acknowledged, POLLIN, 0};
                assert(poll(&reply, 1, 5000) > 0);
                char received{};
                assert(read(acknowledged, &received, 1) == 1 && received == 'r');
                ++refills;
            }
            return count;
        }
    } capture{directory, control[1], acknowledged[0]};
    auto* previous = std::cout.rdbuf(&capture);
    const auto result = pacmkr::build::run_jobs({directory}, 1, [&](const auto& path, unsigned int) {
        std::ofstream(path / "worker") << getpid();
        const auto detached = fork();
        assert(detached >= 0);
        if (detached == 0) {
            assert(setsid() >= 0);
            close(control[1]);
            close(acknowledged[0]);
            const std::string chunk(4096, 'x');
            if (write(STDOUT_FILENO, chunk.data(), chunk.size()) != static_cast<ssize_t>(chunk.size())) _exit(1);
            char command{};
            for (;;) {
                const auto count = read(control[0], &command, 1);
                if (count == 0) _exit(0);
                if (count < 0 && errno == EINTR) continue;
                if (count != 1 || write(STDOUT_FILENO, chunk.data(), chunk.size()) != static_cast<ssize_t>(chunk.size()) ||
                    write(acknowledged[1], &command, 1) != 1) _exit(1);
            }
        }
        std::ofstream(path / "detached") << detached;
        for (const auto descriptor : {control[0], control[1], acknowledged[0], acknowledged[1]}) close(descriptor);
        return 0;
    });
    std::cout.rdbuf(previous);
    for (const auto descriptor : {control[0], control[1], acknowledged[0], acknowledged[1]}) close(descriptor);
    pid_t detached{};
    assert(std::ifstream(directory / "detached") >> detached);
    int status{};
    assert(waitpid(detached, &status, 0) == detached && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(result == 0 && capture.worker_exited && capture.refills > 0 && capture.refills < refill_limit);
}

void closed_stdio_test(const std::filesystem::path& directory) {
    for (int mask = 1; mask < 8; ++mask) {
        const auto driver = fork();
        assert(driver >= 0);
        if (driver == 0) {
            const auto null = open("/dev/null", O_RDWR | O_CLOEXEC);
            assert(null > STDERR_FILENO);
            assert(dup2(null, STDIN_FILENO) >= 0 && dup2(null, STDOUT_FILENO) >= 0 && dup2(null, STDERR_FILENO) >= 0);
            close(null);
            for (int descriptor = 0; descriptor <= STDERR_FILENO; ++descriptor)
                if (mask & (1 << descriptor)) close(descriptor);
            const auto status = pacmkr::build::run_jobs({directory}, 1, [](const auto&, unsigned int) {
                return write(STDOUT_FILENO, "stdout\n", 7) == 7 && write(STDERR_FILENO, "stderr\n", 7) == 7 ? 0 : 9;
            });
            _exit(status);
        }
        int status{};
        assert(waitpid(driver, &status, 0) == driver);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

void completion_exception_test(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    const auto first = root / "completed", second = root / "outstanding";
    fs::create_directories(first);
    fs::create_directories(second);
    bool caught = false;
    try {
        (void)pacmkr::build::run_jobs({first, second}, 2, [&](const auto& directory, unsigned int) {
            if (directory == first) {
                std::ofstream(directory / "worker") << getpid();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!fs::exists(second / "started") && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                assert(fs::exists(second / "started"));
                return 0;
            }
            const auto grandchild = fork();
            assert(grandchild >= 0);
            if (grandchild == 0) for (;;) pause();
            std::ofstream(directory / "started") << getpid() << ' ' << grandchild;
            for (;;) pause();
            return 0;
        }, 1, false, [&](const auto& directory, int status) {
            assert(directory == first && status == 0);
            throw std::runtime_error("completion failed");
        });
    } catch (const std::runtime_error& error) {
        assert(std::string(error.what()) == "completion failed");
        caught = true;
    }
    assert(caught);
    pid_t first_worker{}, second_worker{}, grandchild{};
    assert(std::ifstream(first / "worker") >> first_worker);
    assert(std::ifstream(second / "started") >> second_worker >> grandchild);
    int status{};
    assert(waitpid(first_worker, &status, WNOHANG) == -1 && errno == ECHILD);
    assert(waitpid(second_worker, &status, WNOHANG) == -1 && errno == ECHILD);
    assert(waitpid(grandchild, &status, 0) == grandchild);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

void exited_worker_test(const std::filesystem::path& root) {
    const auto directory = root / "exited-worker";
    std::filesystem::create_directory(directory);
    assert(pacmkr::build::run_jobs({directory}, 1, [](const auto& path, unsigned int) {
        const auto grandchild = fork();
        assert(grandchild >= 0);
        if (grandchild == 0) for (;;) pause(); // holds the output pipe open
        std::ofstream(path / "grandchild") << grandchild;
        return 0;
    }) == 0);
    pid_t grandchild{};
    assert(std::ifstream(directory / "grandchild") >> grandchild);
    int status{};
    assert(waitpid(grandchild, &status, 0) == grandchild);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    const auto stopped = root / "stopped-worker", queued = root / "after-stopped";
    std::filesystem::create_directory(stopped);
    std::filesystem::create_directory(queued);
    assert(pacmkr::build::run_jobs({stopped, queued}, 1, [](const auto& path, unsigned int) {
        std::ofstream(path / "started") << getpid();
        raise(SIGSTOP);
        return 0;
    }) == 128 + SIGKILL);
    assert(!std::filesystem::exists(queued / "started"));
}

void terminal_test(const std::filesystem::path& root, bool interrupt) {
    namespace fs = std::filesystem;
    const auto directory = root / (interrupt ? "terminal-interrupt" : "terminal-input");
    fs::create_directory(directory);
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    const auto* slave_name = ptsname(master);
    assert(slave_name);
    const auto driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        assert(setsid() >= 0);
        const int slave = open(slave_name, O_RDWR);
        assert(slave >= 0 && dup2(slave, STDIN_FILENO) >= 0);
        close(slave);
        close(master);
        assert(tcgetpgrp(STDIN_FILENO) == getpgrp());
        const auto status = pacmkr::build::run_jobs({directory}, 1, [](const auto& path, unsigned int) {
            assert(tcgetpgrp(STDIN_FILENO) == getpgrp());
            std::ofstream(path / "ready") << getpid() << '\n';
            std::string input;
            assert(std::getline(std::cin, input) && input == "answer");
            return 0;
        });
        assert(tcgetpgrp(STDIN_FILENO) == getpgrp());
        _exit(status);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    pid_t worker{};
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::ifstream(directory / "ready") >> worker) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(worker > 0);
    if (interrupt) assert(write(master, "\003", 1) == 1);
    else assert(write(master, "answer\n", 7) == 7);
    int status{};
    pid_t waited{};
    while (std::chrono::steady_clock::now() < deadline && (waited = waitpid(driver, &status, WNOHANG)) == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (waited != driver) {
        kill(-worker, SIGKILL);
        kill(driver, SIGKILL);
        waitpid(driver, &status, 0);
        assert(false && "terminal job did not finish");
    }
    close(master);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == (interrupt ? 128 + SIGINT : 0));
}

void cancellation_test(const std::filesystem::path& root, int signal) {
    namespace fs = std::filesystem;
    const auto first = root / ("cancel-" + std::to_string(signal));
    const auto queued = root / ("queued-" + std::to_string(signal));
    fs::create_directories(first);
    fs::create_directories(queued);
    const auto driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        struct sigaction previous{};
        previous.sa_handler = SIG_IGN;
        sigemptyset(&previous.sa_mask);
        assert(sigaction(signal, &previous, nullptr) == 0);
        const auto status = pacmkr::build::run_jobs({first, queued}, 1, [](const auto& directory, unsigned int) {
            // Both generations ignore graceful termination. The scheduler
            // must escalate and must not launch the queued job.
            std::signal(SIGINT, SIG_IGN);
            std::signal(SIGTERM, SIG_IGN);
            const auto grandchild = fork();
            assert(grandchild >= 0);
            if (grandchild == 0) for (;;) pause();
            std::ofstream(directory / "started") << getpid() << ' ' << grandchild << '\n';
            for (;;) pause();
            return 0;
        });
        struct sigaction restored{};
        assert(sigaction(signal, nullptr, &restored) == 0 && restored.sa_handler == SIG_IGN);
        _exit(status);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    pid_t worker = 0, grandchild = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream ready(first / "started");
        if (ready >> worker >> grandchild) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(worker > 0 && grandchild > 0);
    assert(kill(driver, signal) == 0);
    int status{};
    pid_t waited = 0;
    while (std::chrono::steady_clock::now() < deadline && (waited = waitpid(driver, &status, WNOHANG)) == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (waited != driver) {
        kill(-worker, SIGKILL);
        kill(driver, SIGKILL);
        waitpid(driver, &status, 0);
        assert(false && "cancellation did not finish within its deadline");
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 128 + signal);
    assert(!fs::exists(queued / "started"));
    // As the subreaper, reap the orphaned grandchild and then prove that no
    // member of the cancelled job remains. A zombie is not a running process.
    assert(waitpid(grandchild, &status, 0) == grandchild);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(kill(worker, 0) == -1 && errno == ESRCH);
    assert(kill(grandchild, 0) == -1 && errno == ESRCH);
}
}

int main() {
    namespace fs = std::filesystem;
    char pattern[] = "/tmp/pacmkr-workers-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary;
    const auto original_directory = fs::current_path();
    setenv("PACMKR_WORKER_TEST", "parent", 1);
    std::vector<fs::path> directories;
    for (const auto* name : {"one", "two", "three"}) {
        directories.push_back(root / name);
        fs::create_directories(directories.back());
    }
    assert(pacmkr::build::run_jobs(directories, 2, [&](const fs::path& directory, unsigned int threads) {
        assert(fs::current_path() == directory);
        assert(std::string(std::getenv("PACMKR_WORKER_TEST")) == "parent");
        assert(threads >= 1 && threads <= std::max(1u, std::thread::hardware_concurrency()));
        setenv("PACMKR_WORKER_TEST", directory.filename().c_str(), 1);
        std::ofstream("built") << getpid() << '\n' << threads;
        // The first two jobs must actually overlap when two CPUs are available.
        if (std::thread::hardware_concurrency() >= 2 && directory.filename() != "three") {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while ((!fs::exists(root / "one/built") || !fs::exists(root / "two/built")) &&
                   std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            assert(fs::exists(root / "one/built") && fs::exists(root / "two/built"));
        }
        return 0;
    }) == 0);
    assert(fs::current_path() == original_directory);
    assert(std::string(std::getenv("PACMKR_WORKER_TEST")) == "parent");
    for (const auto& directory : directories) assert(fs::is_regular_file(directory / "built"));
    // A failure stops new work, propagates its exit code and reaps the worker.
    assert(pacmkr::build::run_jobs(directories, 1, [](const auto& directory, unsigned int) {
        assert(directory.filename() == "one");
        return 7;
    }) == 7);
    assert(pacmkr::build::run_jobs({}, 0, [](const auto&, unsigned int) { return 1; }) == 0);
    assert(pacmkr::build::run_jobs(directories, 4, [](const auto&, unsigned int threads) {
        assert(threads == 1);
        return 0;
    }, 1) == 0);
    // Exercise real concurrent writes, split lines, oversized lines, stderr,
    // and final fragments. The parent must serialize and attribute every line.
    const auto captured = root / "captured";
    std::cout.flush();
    const int saved = dup(STDOUT_FILENO);
    const int output = open(captured.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    assert(saved >= 0 && output >= 0 && dup2(output, STDOUT_FILENO) >= 0);
    close(output);
    const int result = pacmkr::build::run_jobs(directories, 2, [](const auto&, unsigned int) {
        std::cout << "split" << std::flush;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::cout << " line\n" << std::string(20000, 'x') << '\n' << std::flush;
        std::cerr << "diagnostic\n";
        std::cout << "partial";
        return 0;
    });
    std::cout.flush();
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);
    assert(result == 0);
    std::ifstream input(captured);
    unsigned int split{}, diagnostics{}, partials{}, bytes{};
    for (std::string line; std::getline(input, line);) {
        assert(line.starts_with("[one#") || line.starts_with("[two#") || line.starts_with("[three#"));
        const auto delimiter = line.find("] ");
        assert(delimiter != std::string::npos && line.size() <= delimiter + 2 + 4096);
        const auto text = line.substr(delimiter + 2);
        split += text == "split line";
        diagnostics += text == "diagnostic";
        partials += text == "partial";
        if (!text.empty() && text.front() == 'x') bytes += static_cast<unsigned int>(text.size());
    }
    assert(split == 3 && diagnostics == 3 && partials == 3 && bytes == 60000);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    closed_stdio_test(directories.front());
    completion_exception_test(root);
    exited_worker_test(root);
    refilled_exit_output_test(root);
    cancellation_test(root, SIGINT);
    cancellation_test(root, SIGTERM);
    terminal_test(root, false);
    terminal_test(root, true);
    fs::remove_all(root);
}
