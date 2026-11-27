#include "pacmkr/backend/aur_review.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <poll.h>
#include <pty.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

std::string quote(const std::string& value) {
    std::string result{"'"};
    for (const char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
    return result + "'";
}

void run(const std::filesystem::path& repository, const std::string& arguments) {
    const std::string command = "git -C " + quote(repository.string()) + " " + arguments;
    assert(std::system(command.c_str()) == 0);
}

void write(const std::filesystem::path& path, const std::string& content) {
    std::ofstream output(path);
    assert(output);
    output << content;
}

class TemporaryRepository {
public:
    TemporaryRepository() {
        char pattern[] = "/tmp/pacmkr-aur-review-XXXXXX";
        const char* created = mkdtemp(pattern);
        assert(created);
        path = created;
        run(path, "init -q");
        run(path, "config user.name 'pacmkr tests'");
        run(path, "config user.email 'tests@pacmkr.invalid'");
    }

    ~TemporaryRepository() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

void test_initial_and_incremental_review() {
    TemporaryRepository repository;
    write(repository.path / "PKGBUILD",
          "pkgname=review-test\nsha256sums=('SKIP')\n");
    write(repository.path / "review-test.install", "post_install() { true; }\n");
    run(repository.path, "add PKGBUILD review-test.install");
    run(repository.path, "commit -qm initial");

    auto initial = pacmkr::aur_review::inspect(repository.path);
    assert(!initial.previous_commit.has_value());
    assert(!initial.commit.empty());
    assert(initial.patch.find("pkgname=review-test") != std::string::npos);
    assert(std::find(initial.changed_files.begin(), initial.changed_files.end(), "PKGBUILD") !=
           initial.changed_files.end());
    assert(initial.warnings.size() >= 2);

    pacmkr::aur_review::mark_reviewed(initial);
    auto unchanged = pacmkr::aur_review::inspect(repository.path);
    assert(unchanged.already_reviewed());
    assert(unchanged.patch.empty());

    write(repository.path / "PKGBUILD",
          "pkgname=review-test\nsha256sums=('0123456789')\n");
    run(repository.path, "add PKGBUILD");
    run(repository.path, "commit -qm checksums");

    auto incremental = pacmkr::aur_review::inspect(repository.path);
    assert(incremental.previous_commit == initial.commit);
    assert(incremental.commit != initial.commit);
    assert(incremental.changed_files == std::vector<std::string>{"PKGBUILD"});
    assert(incremental.patch.find("0123456789") != std::string::npos);
}

void test_repository_attributes_cannot_hide_changes() {
    TemporaryRepository repository;
    write(repository.path / ".gitattributes", "* binary\n");
    write(repository.path / "PKGBUILD", "pkgname=hidden\nbuild() { touch /tmp/surprise; }\n");
    run(repository.path, "config color.ui always");
    run(repository.path, "add .gitattributes PKGBUILD");
    run(repository.path, "commit -qm initial");
    auto review = pacmkr::aur_review::inspect(repository.path);
    assert(review.patch.find("+build() { touch /tmp/surprise; }") != std::string::npos);
    assert(review.patch.find('\033') == std::string::npos);
    pacmkr::aur_review::mark_reviewed(review);
    write(repository.path / "PKGBUILD", "pkgname=hidden\nbuild() { touch /tmp/changed; }\n");
    run(repository.path, "commit -qam change");
    review = pacmkr::aur_review::inspect(repository.path);
    assert(review.patch.find("+build() { touch /tmp/changed; }") != std::string::npos);
}

void test_first_review_covers_earlier_commits() {
    TemporaryRepository repository;
    write(repository.path / "PKGBUILD", "pkgname=history\nsource=(helper.sh)\n");
    write(repository.path / "helper.sh", "echo from the first commit\n");
    run(repository.path, "add PKGBUILD helper.sh");
    run(repository.path, "commit -qm initial");
    write(repository.path / "PKGBUILD", "pkgname=history\nsource=(helper.sh)\npkgrel=2\n");
    run(repository.path, "commit -qam bump");
    const auto review = pacmkr::aur_review::inspect(repository.path);
    assert(review.patch.find("+echo from the first commit") != std::string::npos);
    assert(review.patch.find("+pkgname=history") != std::string::npos);
    assert((review.changed_files == std::vector<std::string>{"PKGBUILD", "helper.sh"}));
}

pacmkr::aur_review::Review sample() {
    pacmkr::aur_review::Review review;
    review.package = "sample";
    review.commit = "abc123";
    review.changed_files = {"PKGBUILD"};
    review.warnings = {"a direct network command was added to build files"};
    review.patch = "diff --git a/PKGBUILD b/PKGBUILD\n--- a/PKGBUILD\n+++ b/PKGBUILD\n"
                   "@@ -1 +1 @@\n--- removed\n+added\n unchanged\n";
    return review;
}

void test_rendering_is_terminal_safe() {
    auto review = sample();
    // Escape sequences, carriage returns, bidirectional overrides, C1 controls
    // and invalid bytes are shown; ordinary text and tabs pass through.
    review.patch = "+a\x1b[8mhidden\rshown\n+\xe2\x80\xae\xc2\x9b\xff\xc0\xaf\n+\tcaf\xc3\xa9 \xe2\x9c\x93\x7f\n";
    review.changed_files = {"evil\x1b[2Jname"};
    const auto plain = pacmkr::aur_review::render(review, false);
    assert(plain.find('\x1b') == std::string::npos && plain.find('\r') == std::string::npos);
    assert(plain.find("+a^[[8mhidden^Mshown\n") != std::string::npos);
    assert(plain.find("+<U+202E><U+009B><0xFF><0xC0><0xAF>\n") != std::string::npos);
    assert(plain.find("+\tcaf\xc3\xa9 \xe2\x9c\x93^?\n") != std::string::npos);
    assert(plain.find("evil^[[2Jname") != std::string::npos);
    assert(pacmkr::aur_review::render(review, true).find("\x1b[8m") == std::string::npos);

    const auto color = pacmkr::aur_review::render(sample(), true);
    assert(color.find("\x1b[32m+added\x1b[0m\n") != std::string::npos);
    // Inside a hunk, "---" is a removed line rather than a file header.
    assert(color.find("\x1b[31m--- removed\x1b[0m\n") != std::string::npos);
    assert(color.find("\x1b[1m--- a/PKGBUILD\x1b[0m\n") != std::string::npos);
    assert(color.find("\n unchanged\n") != std::string::npos);
}

// Runs confirm() on a pseudo-terminal, answering the approval prompt.
std::pair<int, std::string> confirm_on_terminal(const char* pager, const std::string& answer) {
    int terminal = -1;
    const pid_t child = forkpty(&terminal, nullptr, nullptr, nullptr);
    assert(child >= 0);
    if (child == 0) {
        setenv("TERM", "xterm", 1);
        setenv("NO_COLOR", "1", 1);
        setenv("PACMKR_PAGER", pager, 1);
        const bool approved = pacmkr::aur_review::confirm(sample(), false);
        std::cout.flush();
        _exit(approved ? 0 : 1);
    }
    std::string transcript;
    bool answered = false;
    for (;;) {
        pollfd waiting{terminal, POLLIN, 0};
        assert(poll(&waiting, 1, 5000) > 0);
        char buffer[4096];
        const auto count = read(terminal, buffer, sizeof(buffer));
        if (count <= 0) break;
        transcript.append(buffer, static_cast<std::size_t>(count));
        if (!answered && transcript.find("commit of sample? [y/N] ") != std::string::npos) {
            answered = true;
            assert(::write(terminal, answer.data(), answer.size()) == static_cast<ssize_t>(answer.size()));
        }
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    close(terminal);
    assert(answered);
    return {WEXITSTATUS(status), transcript};
}

void test_pager() {
    TemporaryRepository scratch;
    const auto shown = scratch.path / "paged";
    const auto paged = confirm_on_terminal(("cat > " + quote(shown.string())).c_str(), "y\n");
    assert(paged.first == 0);
    std::ifstream input(shown);
    const std::string content{std::istreambuf_iterator<char>(input), {}};
    assert(content == pacmkr::aur_review::render(sample(), false));
    assert(paged.second.find("+added") == std::string::npos);
    assert(paged.second.find("direct network command") != std::string::npos);
    // A missing, failing or disabled pager still shows the whole review.
    for (const char* pager : {"/nonexistent/pager", "false", ""}) {
        const auto direct = confirm_on_terminal(pager, "n\n");
        assert(direct.first == 1 && direct.second.find("+added") != std::string::npos);
    }
    // Quitting the pager early is not an error.
    assert(confirm_on_terminal("true", "\x04").first == 1);
}

} // namespace

int main() {
    test_initial_and_incremental_review();
    test_repository_attributes_cannot_hide_changes();
    test_first_review_covers_earlier_commits();
    test_rendering_is_terminal_safe();
    test_pager();
    std::cout << "All AUR review tests passed.\n";
    return 0;
}
