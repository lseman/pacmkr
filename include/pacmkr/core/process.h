#pragma once

#include <cerrno>
#include <cstddef>
#include <expected>
#include <system_error>
#include <utility>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

namespace pacmkr::process {

/// Retry a blocking read interrupted before receiving data. Preserve EOF and
/// other failures for the caller to distinguish from a complete response.
inline ssize_t read_retry(int descriptor, void* buffer, std::size_t size) noexcept {
    ssize_t count;
    do { count = ::read(descriptor, buffer, size); } while (count < 0 && errno == EINTR);
    return count;
}

/// Create close-on-exec pipe ends above stdin/stdout/stderr. Closed caller
/// streams stay closed, and later dup2/close sequences cannot alias the ends.
/// On failure, close both ends, set them to -1 and preserve errno.
inline int pipe_cloexec(int descriptors[2]) noexcept {
    descriptors[0] = descriptors[1] = -1;
    if (::pipe2(descriptors, O_CLOEXEC) != 0) return -1;
    for (int index = 0; index < 2; ++index) {
        if (descriptors[index] > STDERR_FILENO) continue;
        int moved;
        do { moved = fcntl(descriptors[index], F_DUPFD_CLOEXEC, STDERR_FILENO + 1); }
        while (moved < 0 && errno == EINTR);
        if (moved < 0) {
            const auto error = errno;
            ::close(descriptors[0]);
            ::close(descriptors[1]);
            descriptors[0] = descriptors[1] = -1;
            errno = error;
            return -1;
        }
        ::close(descriptors[index]);
        descriptors[index] = moved;
    }
    return 0;
}

/// Move-only owner for a POSIX descriptor.
class FileDescriptor {
public:
    explicit FileDescriptor(int descriptor = -1) noexcept : descriptor_(descriptor) {}
    ~FileDescriptor() { reset(); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept : descriptor_(std::exchange(other.descriptor_, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) { reset(); descriptor_ = std::exchange(other.descriptor_, -1); }
        return *this;
    }
    int get() const noexcept { return descriptor_; }
    int release() noexcept { return std::exchange(descriptor_, -1); }
    void reset() noexcept { if (descriptor_ >= 0) ::close(std::exchange(descriptor_, -1)); }
private:
    int descriptor_;
};

/// An owned child is always reaped, including on exception paths.
class Child {
public:
    explicit Child(pid_t pid) noexcept : pid_(pid) {}
    ~Child() { if (pid_ > 0) (void)wait(); }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    std::expected<int, std::error_code> wait() noexcept {
        if (pid_ <= 0) return std::unexpected(std::make_error_code(std::errc::no_child_process));
        int status{};
        pid_t result;
        do { result = ::waitpid(pid_, &status, 0); } while (result < 0 && errno == EINTR);
        const int error = errno;
        pid_ = -1;
        if (result < 0) return std::unexpected(std::error_code(error, std::generic_category()));
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
        return std::unexpected(std::make_error_code(std::errc::state_not_recoverable));
    }
private:
    pid_t pid_;
};

/// Elevate a narrowly scoped native transaction, leaving the caller's identity
/// and environment intact. Arguments must select a transaction, never a build.
inline int privileged_self(std::vector<std::string> arguments) {
    std::vector<std::string> command;
    if (geteuid() != 0) command = {"sudo", "--"};
    command.push_back(std::filesystem::read_symlink("/proc/self/exe").string());
    command.insert(command.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (auto& argument : command) argv.push_back(argument.data());
    argv.push_back(nullptr);
    std::cout.flush();
    std::cerr.flush();
    const auto pid = fork();
    if (pid < 0) throw std::system_error(errno, std::generic_category(), "cannot start package transaction");
    if (pid == 0) {
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    Child child{pid};
    return child.wait().value_or(1);
}
}
