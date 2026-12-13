#include "pacmkr/backend/local_repo.h"
#include "pacmkr/core/process.h"

#include <cassert>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <cerrno>

namespace {
pid_t observed_lock_owner{};
int lock_notification{-1};
bool interrupt_lock_once{};
pid_t stream_check_owner{};
int closed_stream_mask{};
bool streams_checked{};
pid_t registry_read_owner{};
bool registry_read_failed{};
}

extern "C" ssize_t __real_getdelim(char**, std::size_t*, int, std::FILE*);
extern "C" ssize_t __wrap_getdelim(char** line, std::size_t* capacity, int delimiter, std::FILE* file) {
    if (getpid() == registry_read_owner) {
        registry_read_owner = 0;
        const int descriptor = fileno(file);
        const int flags = fcntl(descriptor, F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC));
        assert(setvbuf(file, nullptr, _IOFBF, 4096) == 0);
        const auto count = __real_getdelim(line, capacity, delimiter, file);
        assert(count > 0);
        const int unreadable = open("/dev/null", O_WRONLY | O_CLOEXEC);
        assert(unreadable >= 0 && dup2(unreadable, descriptor) == descriptor);
        close(unreadable);
        return count;
    }
    const auto count = __real_getdelim(line, capacity, delimiter, file);
    if (count < 0 && std::ferror(file)) registry_read_failed = true;
    return count;
}

extern "C" int __real_flock(int descriptor, int operation);
extern "C" int __wrap_flock(int descriptor, int operation) {
    if (getpid() == stream_check_owner && operation == LOCK_EX) {
        for (int stream = 0; stream <= STDERR_FILENO; ++stream) {
            if (!(closed_stream_mask & (1 << stream))) continue;
            errno = 0;
            if (fcntl(stream, F_GETFD) != -1 || errno != EBADF) _exit(91);
        }
        streams_checked = true;
    }
    if (getpid() == observed_lock_owner && operation == LOCK_EX) {
        if (interrupt_lock_once) {
            interrupt_lock_once = false;
            errno = EINTR;
            return -1;
        }
        const char attempt = 'L';
        if (write(lock_notification, &attempt, 1) != 1) _exit(90);
        observed_lock_owner = 0;
    }
    return __real_flock(descriptor, operation);
}

namespace fs = std::filesystem;

int main() {
    const auto id = std::to_string(getpid()) + "-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path base = fs::temp_directory_path() / ("pacmkr-repo-test-" + id);
    const fs::path config_home = base / "config";
    const fs::path repository = base / "packages";
    fs::create_directories(config_home);
    assert(setenv("XDG_CONFIG_HOME", config_home.c_str(), 1) == 0);

    assert(pacmkr::local_repo::run({"create", "custom", repository.string()}) == 0);
    assert(fs::is_directory(repository));

    const fs::path registry = config_home / "pacmkr" / "repositories";
    std::ifstream input(registry);
    std::string entry;
    assert(std::getline(input, entry));
    assert(entry == "custom\t" + fs::absolute(repository).lexically_normal().string());
    assert((fs::status(registry).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);

    auto registry_bytes = [&] {
        std::ifstream file(registry, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>{file}, {});
    };
    const auto original = registry_bytes();
    assert(original.size() > 16);
    const auto blocked = base / "blocked";
    for (const auto& command : {std::vector<std::string>{"list"},
            std::vector<std::string>{"create", "blocked", blocked.string()},
            std::vector<std::string>{"delete", "custom"}}) {
        registry_read_owner = getpid();
        registry_read_failed = false;
        assert(pacmkr::local_repo::run(command) == 1);
        assert(registry_read_owner == 0 && registry_read_failed);
        assert(registry_bytes() == original && !fs::exists(blocked));
    }
    const auto lock_path = registry.string() + ".lock";
    const auto lock_target = base / "external-lock-target";
    std::ofstream(lock_target) << "retain external lock target";
    for (const bool fifo : {false, true}) {
        fs::remove(lock_path);
        if (fifo) assert(mkfifo(lock_path.c_str(), 0600) == 0);
        else fs::create_symlink(lock_target, lock_path);
        assert(pacmkr::local_repo::run({"create", "blocked", blocked.string()}) == 1);
        assert(pacmkr::local_repo::run({"delete", "custom"}) == 1);
        assert(registry_bytes() == original && !fs::exists(blocked));
        assert(fifo ? fs::is_fifo(lock_path) : fs::is_symlink(lock_path));
        std::ifstream target(lock_target);
        assert(std::string(std::istreambuf_iterator<char>{target}, {}) == "retain external lock target");
        assert(pacmkr::local_repo::run({"list"}) == 0); // Readers do not need the writer lock.
    }
    fs::remove(lock_path);
    assert(pacmkr::local_repo::run({"create", "recovered", (base / "recovered").string()}) == 0);
    assert(pacmkr::local_repo::run({"delete", "recovered"}) == 0);
    assert(fs::is_regular_file(lock_path) && !fs::is_symlink(lock_path));
    assert(registry_bytes() == original);
    for (const auto& tail : {
             std::string{"missing-delimiter\n"}, std::string{"bad name\t/path\n"},
             std::string{"empty\t\n"}, std::string{"custom\t/duplicate\n"},
             std::string{"nul\t/path\0hidden\n", 17}}) {
        const auto damaged = original + tail;
        std::ofstream(registry, std::ios::binary) << damaged;
        assert(pacmkr::local_repo::run({"list"}) == 1);
        assert(pacmkr::local_repo::run({"create", "blocked", blocked.string()}) == 1);
        assert(pacmkr::local_repo::run({"delete", "custom"}) == 1);
        assert(registry_bytes() == damaged && !fs::exists(blocked));
    }
    std::ofstream(registry) << original;
    const auto backup = registry.string() + ".backup";
    fs::rename(registry, backup);
    fs::create_directory(registry);
    assert(pacmkr::local_repo::run({"list"}) == 1);
    fs::remove(registry);
    assert(mkfifo(registry.c_str(), 0600) == 0);
    assert(pacmkr::local_repo::run({"list"}) == 1);
    assert(pacmkr::local_repo::run({"create", "blocked", blocked.string()}) == 1);
    assert(fs::is_fifo(registry) && !fs::exists(blocked));
    fs::remove(registry);
    fs::create_symlink(base / "missing-registry", registry);
    assert(pacmkr::local_repo::run({"list"}) == 1);
    assert(pacmkr::local_repo::run({"create", "blocked", blocked.string()}) == 1);
    assert(fs::is_symlink(registry) && !fs::exists(blocked));
    fs::remove(registry);
    fs::rename(backup, registry);
    for (const auto& suffix : {std::string{"bad\npath"}, std::string{"bad\0path", 8}}) {
        assert(pacmkr::local_repo::run({"create", "blocked", (base / suffix).string()}) == 1);
        assert(registry_bytes() == original);
    }
    // Blank lines and a final record without a newline remain readable.
    const auto registration_target = base / "registration-target";
    fs::create_directories(registration_target / "nested");
    const auto registration_link = base / "registration-link";
    fs::create_directory_symlink(registration_target / "nested", registration_link);
    const auto requested_repository = registration_link / ".." / "new-repository";
    const auto intended_repository = registration_target / "new-repository";
    assert(pacmkr::local_repo::run({"create", "navigation-repo", requested_repository.string()}) == 0);
    assert(fs::is_directory(intended_repository) && !fs::exists(base / "new-repository"));
    assert(registry_bytes().find("navigation-repo\t" + intended_repository.string() + '\n') != std::string::npos);
    assert(pacmkr::local_repo::run({"delete", "navigation-repo"}) == 0);
    assert(registry_bytes() == original);
    std::ofstream(registry) << "\n" << original.substr(0, original.size() - 1);
    assert(pacmkr::local_repo::run({"list"}) == 0);
    std::ofstream(registry) << original;

    // Force a real short file write without changing limits in the test runner.
    const auto child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct rlimit limit{};
        assert(getrlimit(RLIMIT_FSIZE, &limit) == 0 && limit.rlim_max >= 16);
        limit.rlim_cur = 16;
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        assert(std::signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
        assert(pacmkr::local_repo::run({"create", "another", (base / "another").string()}) == 1);
        _exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(registry_bytes() == original);
    assert(!fs::exists(registry.string() + ".tmp"));
    for (const auto& temporary : fs::directory_iterator(registry.parent_path())) {
        assert(!temporary.path().filename().string().starts_with("repositories.tmp-"));
        assert(!temporary.path().filename().string().starts_with(".pacmkr-tmp-"));
    }
    // Once storage works again, the same registration can be saved normally.
    assert(pacmkr::local_repo::run({"create", "another", (base / "another").string()}) == 0);
    assert(pacmkr::local_repo::run({"delete", "another"}) == 0);
    assert(registry_bytes() == original);

    const auto predictable_temporary = registry.string() + ".tmp";
    const auto untouched = base / "untouched-registry-target";
    std::ofstream(untouched) << "preserve this target";
    fs::create_symlink(untouched, predictable_temporary);
    assert(pacmkr::local_repo::run({"create", "unique-staging", (base / "unique-staging").string()}) == 0);
    assert(fs::is_symlink(predictable_temporary));
    assert(!fs::is_symlink(registry));
    {
        std::ifstream file(untouched);
        const std::string contents(std::istreambuf_iterator<char>{file}, {});
        assert(contents == "preserve this target");
    }
    assert(pacmkr::local_repo::run({"delete", "unique-staging"}) == 0);
    assert(registry_bytes() == original);

    // Observe each writer reaching the actual blocking flock while the parent
    // holds the lock; no scheduling delay is used to manufacture contention.
    for (const bool deleting : {false, true}) {
        const auto lock_path = registry.string() + ".lock";
        const int held_lock = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        assert(held_lock >= 0 && flock(held_lock, LOCK_EX) == 0);
        std::vector<pid_t> writers;
        for (const auto* name : {"writer-one", "writer-two"}) {
            int notification[2];
            assert(pacmkr::process::pipe_cloexec(notification) == 0);
            const auto writer = fork();
            assert(writer >= 0);
            if (writer == 0) {
                close(held_lock);
                close(notification[0]);
                observed_lock_owner = getpid();
                lock_notification = notification[1];
                interrupt_lock_once = true;
                const std::vector<std::string> command = deleting ?
                    std::vector<std::string>{"delete", name} :
                    std::vector<std::string>{"create", name, (base / name).string()};
                assert(pacmkr::local_repo::run(command) == 0);
                assert(!interrupt_lock_once && observed_lock_owner == 0);
                close(notification[1]);
                _exit(0);
            }
            writers.push_back(writer);
            close(notification[1]);
            char attempt{};
            assert(pacmkr::process::read_retry(notification[0], &attempt, 1) == 1 && attempt == 'L');
            close(notification[0]);
        }
        if (!deleting) {
            assert(registry_bytes() == original);
            assert(!fs::exists(base / "writer-one") && !fs::exists(base / "writer-two"));
        }
        assert(flock(held_lock, LOCK_UN) == 0);
        close(held_lock);
        for (const auto writer : writers) {
            pacmkr::process::Child owned{writer};
            assert(owned.wait() == 0);
        }
        if (deleting) assert(registry_bytes() == original);
        else {
            const auto concurrent = registry_bytes();
            assert(concurrent.find("writer-one\t") != std::string::npos);
            assert(concurrent.find("writer-two\t") != std::string::npos);
        }
    }

    std::cout.flush();
    for (int mask = 1; mask < 8; ++mask) {
        const auto name = "closed-streams-" + std::to_string(mask);
        const auto writer = fork();
        assert(writer >= 0);
        if (writer == 0) {
            for (int stream = 0; stream <= STDERR_FILENO; ++stream)
                if (mask & (1 << stream)) close(stream);
            stream_check_owner = getpid();
            closed_stream_mask = mask;
            assert(pacmkr::local_repo::run({"create", name, (base / name).string()}) == 0);
            assert(streams_checked);
            _exit(0);
        }
        pacmkr::process::Child owned{writer};
        assert(owned.wait() == 0);
        assert(pacmkr::local_repo::run({"delete", name}) == 0);
        assert(registry_bytes() == original);
    }

    // Observe exactly what repo-add receives without requiring a real archive.
    const auto tools = base / "tools";
    fs::create_directories(tools);
    const auto capture = base / "received-package";
    const auto argument_count = base / "received-argument-count";
    const auto tool = tools / "repo-add";
    std::ofstream(tool) << "#!/bin/sh\nset -eu\n"
                          "printf '%s\\n' \"$#\" > \"$PACMKR_REPO_TEST_ARGC\"\n"
                          "cp -- \"$2\" \"$PACMKR_REPO_TEST_CAPTURE\"\n"
                          "if test -f \"$2.sig\"; then\n"
                          "  cp -- \"$2.sig\" \"$PACMKR_REPO_TEST_CAPTURE.sig\"\n"
                          "else\n"
                          "  rm -f -- \"$PACMKR_REPO_TEST_CAPTURE.sig\"\n"
                          "fi\n";
    fs::permissions(tool, fs::perms::owner_all);
    const std::string old_search_path = std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin";
    const auto search_path = tools.string() + ":" + old_search_path;
    assert(setenv("PATH", search_path.c_str(), 1) == 0);
    assert(setenv("PACMKR_REPO_TEST_CAPTURE", capture.c_str(), 1) == 0);
    assert(setenv("PACMKR_REPO_TEST_ARGC", argument_count.c_str(), 1) == 0);
    const auto incoming = base / "incoming archive's";
    fs::create_directories(incoming);
    const auto package = incoming / "fixture-1-1-any.pkg.tar.zst";
    const auto signature = fs::path{package.string() + ".sig"};
    const auto destination = repository / package.filename();
    const auto destination_signature = fs::path{destination.string() + ".sig"};
    auto bytes = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>{file}, {});
    };
    const auto remove_tool = tools / "repo-remove";
    std::ofstream(remove_tool) << "#!/bin/sh\nprintf '%s\\0' \"$@\" > \"$PACMKR_REPO_TEST_CAPTURE\"\n";
    fs::permissions(remove_tool, fs::perms::owner_all);
    std::ofstream(capture) << "tool not invoked";
    for (const auto* invalid : {"", "--sign", "-k", ".hidden", "../fixture", "fixture/name", "two names", "line\nbreak"}) {
        assert(pacmkr::local_repo::run({"remove", "custom", "fixture", invalid}) == 1);
        assert(bytes(capture) == "tool not invoked");
    }
    assert(pacmkr::local_repo::run({"remove", "custom", "fixture", "libfoo++", "@scope", "foo.bar_2"}) == 0);
    std::string expected_removal;
    for (const auto& value : { (repository / "custom.db.tar.gz").string(), std::string{"fixture"},
             std::string{"libfoo++"}, std::string{"@scope"}, std::string{"foo.bar_2"}}) {
        expected_removal += value;
        expected_removal += '\0';
    }
    assert(bytes(capture) == expected_removal);
    std::ofstream(package) << "signed-original";
    std::ofstream(signature) << "signature-original";
    assert(pacmkr::local_repo::run({"add", "custom", package.string()}) == 0);
    assert(bytes(capture) == "signed-original");
    assert(bytes(capture.string() + ".sig") == "signature-original");
    std::ofstream(package) << "unsigned-replacement";
    fs::remove(signature);
    assert(pacmkr::local_repo::run({"add", "custom", package.string()}) == 0);
    assert(bytes(capture) == "unsigned-replacement");
    assert(!fs::exists(destination_signature));
    assert(!fs::exists(capture.string() + ".sig"));
    std::ofstream(package) << "signed-replacement";
    std::ofstream(signature) << "signature-replacement";
    assert(pacmkr::local_repo::run({"add", "custom", package.string()}) == 0);
    assert(bytes(capture) == "signed-replacement");
    assert(bytes(capture.string() + ".sig") == "signature-replacement");
    const auto archive_target = base / "external-archive-target";
    const auto signature_target = base / "external-signature-target";
    std::ofstream(archive_target) << "retain external archive";
    std::ofstream(signature_target) << "retain external signature";
    fs::remove(destination);
    fs::remove(destination_signature);
    fs::create_symlink(archive_target, destination);
    fs::create_symlink(signature_target, destination_signature);
    assert(pacmkr::local_repo::run({"add", "custom", package.string()}) == 0);
    assert(!fs::is_symlink(destination) && !fs::is_symlink(destination_signature));
    assert(bytes(archive_target) == "retain external archive");
    assert(bytes(signature_target) == "retain external signature");
    assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
    for (const bool signature_failure : {false, true}) {
        std::ofstream(package) << (signature_failure ? "new archive" : std::string(128, 'x'));
        std::ofstream(signature) << (signature_failure ? std::string(128, 's') : "signature-replacement");
        const auto limited_copy = fork();
        assert(limited_copy >= 0);
        if (limited_copy == 0) {
            struct rlimit limit{};
            assert(getrlimit(RLIMIT_FSIZE, &limit) == 0 && limit.rlim_max >= 16);
            limit.rlim_cur = 16;
            assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
            std::signal(SIGXFSZ, SIG_IGN);
            assert(pacmkr::local_repo::run({"add", "custom", package.string()}) == 1);
            _exit(0);
        }
        pacmkr::process::Child copied{limited_copy};
        assert(copied.wait() == 0);
        assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
        for (const auto& entry : fs::directory_iterator(repository))
            assert(!entry.path().filename().string().starts_with(".pacmkr-repo-"));
    }
    // Every copy in the batch must finish before the first pair is published.
    const auto later_archive = incoming / "later-copy-failure.pkg.tar.zst";
    const auto later_signature = fs::path{later_archive.string() + ".sig"};
    const auto later_destination = repository / later_archive.filename();
    const auto later_destination_signature = fs::path{later_destination.string() + ".sig"};
    std::ofstream(later_destination) << "old later archive";
    std::ofstream(later_destination_signature) << "old later signature";
    std::ofstream(package) << "first new";
    std::ofstream(signature) << "first sig";
    for (const bool signature_failure : {false, true}) {
        std::ofstream(later_archive) << (signature_failure ? "later new" : std::string(128, 'x'));
        std::ofstream(later_signature) << (signature_failure ? std::string(128, 's') : "later sig");
        const auto limited_batch = fork();
        assert(limited_batch >= 0);
        if (limited_batch == 0) {
            struct rlimit limit{};
            assert(getrlimit(RLIMIT_FSIZE, &limit) == 0 && limit.rlim_max >= 16);
            limit.rlim_cur = 16;
            assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
            std::signal(SIGXFSZ, SIG_IGN);
            assert(pacmkr::local_repo::run({"add", "custom", package.string(), later_archive.string()}) == 1);
            _exit(0);
        }
        pacmkr::process::Child batch{limited_batch};
        assert(batch.wait() == 0);
        assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
        assert(bytes(later_destination) == "old later archive" && bytes(later_destination_signature) == "old later signature");
        assert(bytes(capture) == "signed-replacement");
        for (const auto& entry : fs::directory_iterator(repository))
            assert(!entry.path().filename().string().starts_with(".pacmkr-repo-"));
    }
    std::ofstream(package) << "signed-replacement";
    std::ofstream(signature) << "signature-replacement";
    for (const auto& entry : fs::directory_iterator(repository))
        assert(!entry.path().filename().string().starts_with(".pacmkr-repo-"));
    // Validate the entire add request before replacing even its first archive.
    const auto invalid_archive = incoming / "invalid-extension.txt";
    std::ofstream(invalid_archive) << "not an archive";
    std::ofstream(package) << "pending replacement";
    std::ofstream(signature) << "pending signature";
    const auto disabled_tool = tools / "disabled-repo-add";
    fs::rename(tool, disabled_tool);
    assert(setenv("PATH", tools.c_str(), 1) == 0);
    assert(pacmkr::local_repo::run({"add", "custom", package.string()}) == 1);
    assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
    assert(bytes(capture) == "signed-replacement" && bytes(capture.string() + ".sig") == "signature-replacement");
    fs::rename(disabled_tool, tool);
    assert(setenv("PATH", search_path.c_str(), 1) == 0);
    for (const auto& invalid : {incoming / "missing.pkg.tar.zst", invalid_archive, incoming,
                              fs::path{package.string() + std::string(1, '\0') + "suffix"}}) {
        assert(pacmkr::local_repo::run({"add", "custom", package.string(), invalid.string()}) == 1);
        assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
        assert(bytes(capture) == "signed-replacement" && bytes(capture.string() + ".sig") == "signature-replacement");
    }
    fs::create_directory(base / "conflicting-inputs");
    const auto overlapping_archive = base / "conflicting-inputs" / (package.filename().string() + ".sig");
    std::ofstream(overlapping_archive) << "archive overlapping another signature destination";
    for (const bool signed_input : {false, true}) {
        if (signed_input) std::ofstream(signature) << "pending signature";
        else fs::remove(signature);
        for (const bool reverse : {false, true}) {
            assert(pacmkr::local_repo::run({"add", "custom",
                (reverse ? overlapping_archive : package).string(),
                (reverse ? package : overlapping_archive).string()}) == 1);
            assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
            assert(bytes(capture) == "signed-replacement");
        }
    }
    const auto blocked_archive = incoming / "blocked-destination.pkg.tar.zst";
    const auto blocked_signature = fs::path{blocked_archive.string() + ".sig"};
    std::ofstream(blocked_archive) << "candidate archive";
    for (const bool signed_input : {false, true}) {
        if (signed_input) std::ofstream(blocked_signature) << "candidate signature";
        for (const bool signature_directory : {false, true}) {
            const auto occupied = fs::path{(repository / blocked_archive.filename()).string() +
                (signature_directory ? ".sig" : "")};
            fs::create_directory(occupied);
            std::ofstream(occupied / "retain") << "directory contents";
            assert(pacmkr::local_repo::run({"add", "custom", package.string(), blocked_archive.string()}) == 1);
            assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
            assert(bytes(occupied / "retain") == "directory contents");
            if (signature_directory) assert(!fs::exists(repository / blocked_archive.filename()));
            assert(bytes(capture) == "signed-replacement");
            fs::remove_all(occupied);
        }
    }
    const auto bad_signed_archive = incoming / "bad-signature-1-1-any.pkg.tar.zst";
    const auto bad_signature = fs::path{bad_signed_archive.string() + ".sig"};
    std::ofstream(bad_signed_archive) << "archive with invalid signature sidecar";
    for (int kind = 0; kind < 4; ++kind) {
        if (kind == 0) fs::create_directory(bad_signature);
        else if (kind == 1) assert(mkfifo(bad_signature.c_str(), 0600) == 0);
        else if (kind == 2) fs::create_symlink(base / "missing-signature", bad_signature);
        else fs::create_symlink(bad_signature.filename(), bad_signature);
        assert(pacmkr::local_repo::run({"add", "custom", package.string(), bad_signed_archive.string()}) == 1);
        assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
        assert(!fs::exists(repository / bad_signed_archive.filename()));
        assert(bytes(capture) == "signed-replacement");
        fs::remove(bad_signature);
    }
    const auto linked_signature = base / "valid-linked-signature";
    std::ofstream(linked_signature) << "valid linked signature";
    fs::create_symlink(linked_signature, bad_signature);
    assert(pacmkr::local_repo::run({"add", "custom", bad_signed_archive.string()}) == 0);
    assert(bytes(repository / bad_signature.filename()) == "valid linked signature");
    assert(bytes(linked_signature) == "valid linked signature");
    // Restore the tool capture for the independent collision cases below.
    std::ofstream(capture) << "signed-replacement";
    const auto conflicting_archive = base / "conflicting-inputs" / package.filename();
    std::ofstream(conflicting_archive) << "different archive, same destination";
    for (const bool reverse : {false, true}) {
        assert(pacmkr::local_repo::run({"add", "custom",
            (reverse ? conflicting_archive : package).string(),
            (reverse ? package : conflicting_archive).string()}) == 1);
        assert(bytes(destination) == "signed-replacement" && bytes(destination_signature) == "signature-replacement");
        assert(bytes(capture) == "signed-replacement");
    }
    std::ofstream(package) << "signed-replacement";
    std::ofstream(signature) << "signature-replacement";
    assert(pacmkr::local_repo::run({"add", "custom", package.string(), (incoming / "." / package.filename()).string(), package.string()}) == 0);
    assert(bytes(argument_count) == "2\n"); // database plus one unique archive
    const auto second_archive = incoming / "second-1-1-any.pkg.tar.zst";
    std::ofstream(second_archive) << "second archive";
    assert(pacmkr::local_repo::run({"add", "custom", package.string(), second_archive.string()}) == 0);
    assert(bytes(destination) == "signed-replacement" && bytes(repository / second_archive.filename()) == "second archive");
    assert(bytes(argument_count) == "3\n");
    // An archive already in the repository keeps its corresponding signature.
    assert(pacmkr::local_repo::run({"add", "custom", destination.string()}) == 0);
    assert(bytes(destination_signature) == "signature-replacement");
    assert(bytes(capture.string() + ".sig") == "signature-replacement");
    const auto import_target = base / "import-target";
    fs::create_directories(import_target / "nested");
    const auto import_link = incoming / "navigation";
    fs::create_directory_symlink(import_target / "nested", import_link);
    const auto intended_input = import_target / package.filename();
    std::ofstream(intended_input) << "intended archive";
    std::ofstream(intended_input.string() + ".sig") << "intended signature";
    assert(pacmkr::local_repo::run({"add", "custom", (import_link / ".." / package.filename()).string()}) == 0);
    assert(bytes(destination) == "intended archive" && bytes(destination_signature) == "intended signature");
    assert(bytes(capture) == "intended archive" && bytes(capture.string() + ".sig") == "intended signature");
    for (const auto* action : {"add", "remove"}) {
        const auto executable = tools / (std::string{"repo-"} + action);
        const auto argument = std::string{action} == "add" ? destination.string() : "fixture";
        std::ofstream(executable) << "#!/bin/sh\nexit 37\n";
        fs::permissions(executable, fs::perms::owner_all);
        assert(pacmkr::local_repo::run({action, "custom", argument}) == 37);
        for (const auto& [signal_name, signal_number] : {
                 std::pair{"TERM", SIGTERM}, std::pair{"INT", SIGINT}}) {
            std::ofstream(executable) << "#!/bin/sh\nkill -" << signal_name << " $$\n";
            assert(pacmkr::local_repo::run({action, "custom", argument}) == 128 + signal_number);
        }
    }
    assert(setenv("PATH", old_search_path.c_str(), 1) == 0);
    assert(unsetenv("PACMKR_REPO_TEST_CAPTURE") == 0);
    assert(unsetenv("PACMKR_REPO_TEST_ARGC") == 0);

    assert(pacmkr::local_repo::run({"list"}) == 0);
    assert(pacmkr::local_repo::run({"create", "custom", repository.string()}) == 1);
    assert(pacmkr::local_repo::run({"delete", "custom"}) == 0);
    assert(fs::is_directory(repository));
    assert(pacmkr::local_repo::run({"delete", "custom"}) == 1);

    fs::remove_all(base);
    std::cout << "local repository commands passed\n";
}
