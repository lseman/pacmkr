#pragma once
#include <atomic>
#include <cerrno>
#include <csignal>
#include <system_error>
#include <unistd.h>

namespace pacmkr::process {
/// Scoped process-wide SIGINT/SIGTERM handling. Use from the main thread with
/// no other active signal scope or scheduler. Workers may read signal(); only
/// lock-free atomic operations execute in the handler. Restores prior handlers.
class SignalCancellation {
public:
    SignalCancellation() {
        interrupted.store(0, std::memory_order_relaxed);
        struct sigaction action{};
        action.sa_handler = cancel;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, &previous_int_) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot handle interruption");
        if (sigaction(SIGTERM, &action, &previous_term_) != 0) {
            const int error = errno;
            sigaction(SIGINT, &previous_int_, nullptr);
            throw std::system_error(error, std::generic_category(), "cannot handle termination");
        }
    }
    ~SignalCancellation() {
        sigaction(SIGINT, &previous_int_, nullptr);
        sigaction(SIGTERM, &previous_term_, nullptr);
    }
    static void reset_child() {
        struct sigaction action{};
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, nullptr) != 0 || sigaction(SIGTERM, &action, nullptr) != 0) _exit(127);
    }
    int signal() const noexcept { return interrupted.load(std::memory_order_relaxed); }
    SignalCancellation(const SignalCancellation&) = delete;
    SignalCancellation& operator=(const SignalCancellation&) = delete;
private:
    static inline std::atomic<int> interrupted{0};
    static_assert(std::atomic<int>::is_always_lock_free);
    static void cancel(int signal) { interrupted.store(signal, std::memory_order_relaxed); }
    struct sigaction previous_int_{}, previous_term_{};
};

} // namespace pacmkr::process
