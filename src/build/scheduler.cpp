#include "pacmkr/build/scheduler.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/cancellation.h"
#include "pacmkr/app/terminal.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <poll.h>
#include <thread>
#include <sys/wait.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace pacmkr::build {
namespace {
using Cancellation = process::SignalCancellation;
constexpr int kOutputChunkSize = 4096;

// A single build may ask makepkg questions on stdin. Give its group the
// foreground terminal until it finishes, then return it to the caller.
class Foreground {
public:
    explicit Foreground(bool single) : owner_(single ? tcgetpgrp(STDIN_FILENO) : -1) {
        if (owner_ != getpgrp()) owner_ = -1;
        if (owner_ < 0) return;
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGTTOU);
        if (sigprocmask(SIG_BLOCK, &blocked, &previous_mask_) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot control build terminal");
    }
    ~Foreground() {
        restore();
        if (owner_ >= 0) sigprocmask(SIG_SETMASK, &previous_mask_, nullptr);
    }
    void assign(pid_t child) const {
        if (owner_ >= 0 && tcsetpgrp(STDIN_FILENO, child) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot give build the terminal");
    }
    void restore() const { if (owner_ >= 0) (void)tcsetpgrp(STDIN_FILENO, owner_); }
    void reset_child() const {
        if (owner_ >= 0 && sigprocmask(SIG_SETMASK, &previous_mask_, nullptr) != 0) _exit(127);
    }
private:
    pid_t owner_;
    sigset_t previous_mask_{};
};
}

int run_jobs(const std::vector<std::filesystem::path>& directories, int max_jobs,
             const std::function<int(const std::filesystem::path&, unsigned int)>& job,
             unsigned int cpu_budget, bool limit_by_cpus,
             const std::function<void(const std::filesystem::path&, int)>& completed) {
    if (directories.empty()) return 0;
    Cancellation cancellation;
    const auto hardware = std::max(1u, std::thread::hardware_concurrency());
    const auto cpus = cpu_budget ? std::min(hardware, cpu_budget) : hardware;
    const auto slots = std::min({static_cast<std::size_t>(std::max(1, max_jobs)),
                                 directories.size(), limit_by_cpus ? static_cast<std::size_t>(cpus) : directories.size()});
    const auto threads = std::max(1u, cpus / static_cast<unsigned int>(slots));
    Foreground foreground{slots == 1};
    struct Worker {
        process::FileDescriptor output;
        std::filesystem::path directory;
        std::string label, pending;
        bool reaped{false};
    };
    struct Children {
        std::map<pid_t, Worker> processes;
        ~Children() {
            // Exception paths must terminate the whole job, including a
            // compiler or downloader still holding the output pipe open.
            for (auto& [pid, worker] : processes) {
                if (!worker.reaped) kill(-pid, SIGKILL);
                worker.output.reset();
            }
            for (const auto& [pid, worker] : processes) {
                if (!worker.reaped)
                    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
        }
    } children;
    auto& running = children.processes;
    const auto emit = [](Worker& worker, bool final) {
        for (;;) {
            const auto newline = worker.pending.find('\n');
            if (newline == std::string::npos && worker.pending.size() < 4096 && !final) break;
            if (worker.pending.empty()) break;
            const auto length = newline != std::string::npos && newline < 4096
                ? newline : std::min<std::size_t>(4096, worker.pending.size());
            terminal::output(worker.label + worker.pending.substr(0, length) + "\n");
            worker.pending.erase(0, length + (newline == length ? 1 : 0));
        }
    };
    const auto drain = [&](Worker& worker, std::size_t byte_limit = 16 * kOutputChunkSize, bool whole_tail = false) {
        if (worker.output.get() < 0) return true;
        std::array<char, kOutputChunkSize> buffer;
        std::size_t consumed = 0;
        // Bound each turn so a noisy package cannot starve other packages.
        for (int reads = 0; consumed < byte_limit && (whole_tail || reads < 16); ++reads) {
            const auto count = read(worker.output.get(), buffer.data(), std::min(buffer.size(), byte_limit - consumed));
            if (count < 0 && errno == EINTR) { --reads; continue; }
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (count <= 0) {
                worker.output.reset();
                emit(worker, true);
                return count == 0;
            }
            consumed += static_cast<std::size_t>(count);
            worker.pending.append(buffer.data(), static_cast<std::size_t>(count));
            emit(worker, false);
        }
        return true;
    };
    std::size_t next = 0;
    int failure = 0;
    int cancellation_signal = 0;
    auto kill_deadline = std::chrono::steady_clock::time_point::max();
    while (next < directories.size() || !running.empty()) {
        if (const auto signal = cancellation.signal(); signal && !cancellation_signal) {
            cancellation_signal = signal;
            failure = 128 + signal;
            kill_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            for (const auto& [pid, worker] : running) { (void)worker; kill(-pid, signal); }
        }
        if (cancellation_signal && std::chrono::steady_clock::now() >= kill_deadline)
            for (const auto& [pid, worker] : running) { (void)worker; kill(-pid, SIGKILL); }
        while (!failure && !cancellation.signal() &&
               next < directories.size() && running.size() < slots) {
            const auto directory = std::filesystem::absolute(directories[next++]);
            int descriptors[2];
            if (process::pipe_cloexec(descriptors) != 0) { failure = 1; break; }
            process::FileDescriptor reader{descriptors[0]}, writer{descriptors[1]};
            if (fcntl(reader.get(), F_SETFL, O_NONBLOCK) < 0) { failure = 1; break; }
            process::FileDescriptor start{eventfd(0, EFD_CLOEXEC)};
            if (start.get() < 0) { failure = 1; break; }
            std::cout.flush();
            std::cerr.flush();
            const auto child = fork();
            if (child < 0) { failure = 1; break; }
            if (child == 0) {
                // The worker and all of its descendants share this group.
                // Set it in both processes to close the fork/exec race.
                if (setpgid(0, 0) != 0) _exit(127);
                Cancellation::reset_child();
                foreground.reset_child();
                std::uint64_t ready{};
                ssize_t count;
                do { count = read(start.get(), &ready, sizeof(ready)); } while (count < 0 && errno == EINTR);
                if (count != static_cast<ssize_t>(sizeof(ready))) _exit(127);
                start.reset();
                reader.reset();
                for (auto& [pid, worker] : running) { (void)pid; worker.output.reset(); }
                if (dup2(writer.get(), STDOUT_FILENO) < 0 || dup2(writer.get(), STDERR_FILENO) < 0) _exit(127);
                writer.reset();
                int rc = 1;
                try {
                    std::filesystem::current_path(directory);
                    rc = job(directory, threads);
                } catch (const std::exception& e) {
                    std::cerr << "error: " << directory.string() << ": " << e.what() << '\n';
                }
                std::cout.flush();
                std::cerr.flush();
                _exit(rc > 0 && rc <= 255 ? rc : rc == 0 ? 0 : 1);
            }
            if (setpgid(child, child) != 0 && errno != EACCES && errno != ESRCH) {
                kill(child, SIGKILL);
                failure = 1;
            }
            writer.reset();
            auto label = directory.filename().string();
            for (auto& character : label)
                if (static_cast<unsigned char>(character) < 32 || character == 127) character = '?';
            running.emplace(child, Worker{std::move(reader), directory, "[" + label + "#" + std::to_string(child) + "] ", {}});
            foreground.assign(child);
            const std::uint64_t ready = 1;
            if (write(start.get(), &ready, sizeof(ready)) != static_cast<ssize_t>(sizeof(ready))) failure = 1;
        }
        if (running.empty()) break;
        std::vector<pollfd> descriptors;
        for (const auto& [pid, worker] : running) {
            (void)pid;
            descriptors.push_back({worker.output.get(), POLLIN, 0});
        }
        int polled;
        do { polled = poll(descriptors.data(), descriptors.size(), 10); }
        while (polled < 0 && errno == EINTR && !cancellation.signal());
        if (polled < 0 && errno != EINTR) failure = 1;
        for (auto entry = running.begin(); entry != running.end();) {
            if (!drain(entry->second)) failure = 1;
            siginfo_t observed{};
            int observation;
            do { observation = waitid(P_PID, static_cast<id_t>(entry->first), &observed,
                                      WEXITED | WSTOPPED | WNOHANG | WNOWAIT); }
            while (observation < 0 && errno == EINTR);
            if (observation == 0 && observed.si_pid == 0) { ++entry; continue; }
            // Descendants must not outlive their job, even if the group
            // leader exited first. Keep its PID reserved until the group is
            // terminated, so cleanup cannot signal a reused process group.
            int status{};
            pid_t waited = -1;
            if (observation == 0) {
                kill(-entry->first, SIGKILL);
                if (observed.si_code == CLD_STOPPED)
                    terminal::output(entry->second.label + "job stopped; use one build job for interactive prompts\n");
                do { waited = waitpid(entry->first, &status, 0); } while (waited < 0 && errno == EINTR);
            }
            entry->second.reaped = waited > 0 || (waited < 0 && errno == ECHILD);
            foreground.restore();
            if (!failure && (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0))
                failure = waited > 0 && WIFEXITED(status) ? WEXITSTATUS(status) :
                    waited > 0 && WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
            // Preserve output buffered at exit, but do not wait for a detached
            // writer to stop refilling the pipe. One capacity covers the
            // buffered tail; the read end closes below, even after short reads.
            if (entry->second.output.get() >= 0) {
                const auto capacity = fcntl(entry->second.output.get(), F_GETPIPE_SZ);
                const auto bytes = capacity > 0 ? static_cast<std::size_t>(capacity) : 1024 * 1024;
                if (!drain(entry->second, bytes, true)) failure = 1;
            }
            emit(entry->second, true);
            const auto directory = entry->second.directory;
            entry = running.erase(entry);
            // A throwing completion callback must not leave a reaped PID in
            // Children, whose destructor terminates outstanding process groups.
            if (completed) completed(directory,
                waited > 0 && WIFEXITED(status) ? WEXITSTATUS(status) :
                waited > 0 && WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
        }
    }
    const auto signal = cancellation.signal();
    return signal ? 128 + signal : failure;
}
}
