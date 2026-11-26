#pragma once

#include <cerrno>
#include <expected>
#include <system_error>
#include <utility>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace pacmkr::process {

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
