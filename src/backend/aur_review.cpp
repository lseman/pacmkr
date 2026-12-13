#include "pacmkr/backend/aur_review.h"

#include "pacmkr/app/terminal.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string_view>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace pacmkr::aur_review {
namespace {

// Approvals recorded as "pacmkr.reviewedCommit" are ignored: first reviews
// made under that key showed only the latest commit, not the complete files.
constexpr const char* kApprovedKey = "pacmkr.approvedCommit";

struct CommandResult {
    int status{};
    std::string output;
};

CommandResult git(const std::filesystem::path& repository,
                  const std::vector<std::string>& arguments) {
    std::vector<std::string> storage{"git", "-C", repository.string()};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& value : storage) argv.push_back(value.data());
    argv.push_back(nullptr);
    int output_pipe[2];
    if (process::pipe_cloexec(output_pipe) != 0) throw source_error("cannot create Git review pipe");

    const pid_t child = fork();
    if (child < 0) {
        close(output_pipe[0]);
        close(output_pipe[1]);
        throw source_error("cannot start Git review process");
    }
    if (child == 0) {
        close(output_pipe[0]);
        if (dup2(output_pipe[1], STDOUT_FILENO) < 0 || dup2(output_pipe[1], STDERR_FILENO) < 0) _exit(127);
        close(output_pipe[1]);
        execvp(argv.front(), argv.data());
        _exit(127);
    }

    close(output_pipe[1]);
    process::Child command{child};
    process::FileDescriptor reader{output_pipe[0]};
    std::string output;
    char buffer[8192];
    bool read_failed = false;
    for (;;) {
        const auto count = process::read_retry(reader.get(), buffer, sizeof(buffer));
        if (count > 0) output.append(buffer, static_cast<size_t>(count));
        else if (count == 0) break;
        else { read_failed = true; break; }
    }
    reader.reset();

    const auto status = command.wait().value_or(127);
    return {read_failed && status == 0 ? 127 : status, std::move(output)};
}

std::string require_git(const std::filesystem::path& repository,
                        const std::vector<std::string>& arguments,
                        std::string_view action) {
    auto result = git(repository, arguments);
    if (result.status != 0) {
        throw source_error(std::string(action) + ": " + result.output);
    }
    while (!result.output.empty() &&
           (result.output.back() == '\n' || result.output.back() == '\r')) {
        result.output.pop_back();
    }
    return result.output;
}

std::vector<std::string> changed_files(const std::string& name_status) {
    std::vector<std::string> files;
    std::istringstream lines(name_status);
    for (std::string line; std::getline(lines, line);) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        // Renames have two paths. The final path is the file the user is about
        // to execute or package, so it is the useful review identity.
        const auto final_tab = line.rfind('\t');
        files.push_back(line.substr(final_tab + 1));
    }
    return files;
}

bool added_line_contains(const std::string& patch, std::string_view needle) {
    std::istringstream lines(patch);
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with("+++") || line.empty() || line.front() != '+') continue;
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

std::vector<std::string> risk_warnings(const std::vector<std::string>& files,
                                       const std::string& patch) {
    std::vector<std::string> warnings;
    for (const auto& file : files) {
        if (file.ends_with(".install")) {
            warnings.emplace_back("install script changed; it can run as root during transactions");
            break;
        }
    }
    if (added_line_contains(patch, "SKIP"))
        warnings.emplace_back("a checksum verification entry containing SKIP was added");
    if (added_line_contains(patch, "curl ") || added_line_contains(patch, "wget "))
        warnings.emplace_back("a direct network command was added to build files");
    if (added_line_contains(patch, "sudo ") || added_line_contains(patch, " su "))
        warnings.emplace_back("a privilege-changing command was added to build files");
    return warnings;
}

/// Code points that are invisible or change the order text is displayed in.
bool deceptive(std::uint32_t point) {
    return (point >= 0x80 && point <= 0x9f) || point == 0x061c || point == 0xfeff ||
           (point >= 0x200b && point <= 0x200f) || (point >= 0x2028 && point <= 0x202e) ||
           (point >= 0x2060 && point <= 0x2064) || (point >= 0x2066 && point <= 0x2069);
}

/// Spell out everything a terminal would interpret instead of showing.
std::string visible(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80) {
            if (lead == '\n' || lead == '\t' || (lead >= 0x20 && lead != 0x7f))
                result += static_cast<char>(lead);
            else
                result.append({'^', static_cast<char>(lead ^ 0x40)});
            ++i;
            continue;
        }
        const std::size_t length = lead >= 0xc2 && lead <= 0xdf ? 2
            : lead >= 0xe0 && lead <= 0xef ? 3 : lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
        bool valid = length != 0 && i + length <= text.size();
        std::uint32_t point = valid ? lead & (0x7fu >> length) : 0;
        for (std::size_t j = 1; valid && j < length; ++j) {
            const auto next = static_cast<unsigned char>(text[i + j]);
            valid = (next & 0xc0) == 0x80;
            point = (point << 6) | (next & 0x3f);
        }
        // Reject overlong forms, surrogates and values beyond Unicode.
        if (valid) valid = !(length == 3 && (point < 0x800 || (point >= 0xd800 && point <= 0xdfff))) &&
                           !(length == 4 && (point < 0x10000 || point > 0x10ffff));
        char escaped[16];
        if (!valid) {
            std::snprintf(escaped, sizeof(escaped), "<0x%02X>", lead);
            result += escaped;
            ++i;
            continue;
        }
        if (deceptive(point)) {
            std::snprintf(escaped, sizeof(escaped), "<U+%04X>", point);
            result += escaped;
        } else result.append(text.substr(i, length));
        i += length;
    }
    return result;
}

std::string colored_patch(const std::string& patch) {
    std::string result;
    bool in_hunk = false;
    std::istringstream lines(patch);
    for (std::string line; std::getline(lines, line);) {
        const char* code = nullptr;
        if (line.starts_with("diff --git ")) { in_hunk = false; code = "\033[1m"; }
        else if (line.starts_with("@@")) { in_hunk = true; code = "\033[36m"; }
        else if (!in_hunk) code = "\033[1m";  // File headers.
        else if (line.starts_with('+')) code = "\033[32m";
        else if (line.starts_with('-')) code = "\033[31m";
        if (code && !line.empty()) result += code + line + "\033[0m\n";
        else result += line + '\n';
    }
    return result;
}

/// Feed `text` to a pager command. False means it could not show the text.
bool page(const std::string& text, const char* command) {
    int input[2];
    if (process::pipe_cloexec(input) != 0) return false;
    // As in system(3), terminal signals are the pager's to handle; a pager
    // closed early must not kill pacmkr through SIGPIPE.
    struct IgnoredSignals {
        struct sigaction interrupt{}, quit{}, broken_pipe{};
        IgnoredSignals() {
            struct sigaction ignore{};
            ignore.sa_handler = SIG_IGN;
            sigaction(SIGINT, &ignore, &interrupt);
            sigaction(SIGQUIT, &ignore, &quit);
            sigaction(SIGPIPE, &ignore, &broken_pipe);
        }
        void restore() const {
            sigaction(SIGINT, &interrupt, nullptr);
            sigaction(SIGQUIT, &quit, nullptr);
            sigaction(SIGPIPE, &broken_pipe, nullptr);
        }
        ~IgnoredSignals() { restore(); }
    } signals;
    std::cout.flush();
    const pid_t child = fork();
    if (child == 0) {
        signals.restore();
        if (dup2(input[0], STDIN_FILENO) < 0) _exit(127);
        // Quit when one screen is enough, keep colors, leave the text visible.
        setenv("LESS", "FRX", 0);
        execl("/bin/sh", "sh", "-c", command, static_cast<char*>(nullptr));
        _exit(127);
    }
    close(input[0]);
    if (child < 0) { close(input[1]); return false; }
    for (std::size_t written = 0; written < text.size();) {
        const auto count = write(input[1], text.data() + written, text.size() - written);
        if (count > 0) written += static_cast<std::size_t>(count);
        else if (errno != EINTR) break;
    }
    close(input[1]);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != child) return false;
    if ((WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) ||
        (WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGINT))
        throw cancelled_error(128 + SIGINT);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace

std::string render(const Review& review, bool color) {
    std::string text = "Commit: " + visible(review.commit) + "\n";
    text += review.previous_commit
        ? "Previously reviewed: " + visible(*review.previous_commit) + "\n"
        : std::string{"Previously reviewed: never (showing complete initial contents)\n"};
    if (!review.changed_files.empty()) {
        text += "Changed files:\n";
        for (const auto& file : review.changed_files) text += "  " + visible(file) + "\n";
    }
    for (const auto& warning : review.warnings)
        text += (color ? "\033[1;33mwarning:\033[0m " : "warning: ") + visible(warning) + "\n";
    const auto patch = visible(review.patch);
    text += '\n' + (color ? colored_patch(patch) : patch);
    if (text.back() != '\n') text += '\n';
    return text;
}

Review inspect(const std::filesystem::path& repository) {
    if (!std::filesystem::is_directory(repository / ".git"))
        throw source_error("cannot review a non-Git AUR directory: " + repository.string());

    Review review;
    review.repository = repository;
    review.package = repository.filename().string();
    review.commit = require_git(repository, {"rev-parse", "HEAD"}, "cannot identify AUR commit");

    auto previous = git(repository, {"config", "--local", "--get", kApprovedKey});
    if (previous.status == 0) {
        while (!previous.output.empty() &&
               (previous.output.back() == '\n' || previous.output.back() == '\r')) {
            previous.output.pop_back();
        }
        auto valid = git(repository, {"cat-file", "-e", previous.output + "^{commit}"});
        if (!previous.output.empty() && valid.status == 0) review.previous_commit = previous.output;
    }

    if (review.already_reviewed()) return review;

    // A first review compares with the empty tree: every file in full, not just
    // what the latest commit happened to change.
    const auto base = review.previous_commit ? *review.previous_commit
        : require_git(repository, {"hash-object", "-t", "tree", "/dev/null"},
                      "cannot identify the empty Git tree");
    const std::vector<std::string> diff_args{"diff", "--no-ext-diff", "--no-textconv",
        "--no-color", "--text", "--find-renames", base, review.commit, "--"};
    const std::vector<std::string> names_args{"diff", "--name-status", "--find-renames",
        base, review.commit, "--"};

    review.patch = require_git(repository, diff_args, "cannot create AUR review diff");
    review.changed_files = changed_files(
        require_git(repository, names_args, "cannot list changed AUR files"));
    review.warnings = risk_warnings(review.changed_files, review.patch);
    return review;
}

bool confirm(const Review& review, bool skip_review) {
    if (skip_review || review.already_reviewed()) return true;

    const auto package = visible(review.package);
    terminal::section("Review AUR files: " + package);

    const bool on_terminal = isatty(STDIN_FILENO) && terminal::interactive();
    const char* no_color = std::getenv("NO_COLOR");
    const auto report = render(review, on_terminal && !(no_color && *no_color));
    const char* pager = std::getenv("PACMKR_PAGER");
    if (!pager) pager = std::getenv("PAGER");
    if (!pager) pager = "less -R";
    // An empty pager setting prints the review directly.
    if (on_terminal && *pager && page(report, pager)) {
        // The warnings may have scrolled away inside the pager.
        for (const auto& warning : review.warnings) terminal::warning(warning);
    } else std::cout << report;

    if (!isatty(STDIN_FILENO)) {
        throw source_error("AUR review requires a terminal; inspect interactively or pass --noreview explicitly");
    }
    std::cout << "\nApprove this exact AUR commit of " << package << "? [y/N] " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    return !answer.empty() && (answer.front() == 'y' || answer.front() == 'Y');
}

void mark_reviewed(const Review& review) {
    require_git(review.repository,
                {"config", "--local", kApprovedKey, review.commit},
                "cannot record reviewed AUR commit");
}

} // namespace pacmkr::aur_review
