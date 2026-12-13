#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/package.h"

#include <cassert>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <json.hpp>

namespace fs = std::filesystem;

static std::string read_text(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    assert(input);
    return {std::istreambuf_iterator<char>(input), {}};
}

static int run(const fs::path& config, const fs::path& cache,
               const std::vector<std::string>& arguments, const fs::path& output = {},
               const fs::path& interrupt_ready = {}, int interrupt_signal = SIGINT) {
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        if (!output.empty()) {
            const int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            assert(fd >= 0);
            assert(dup2(fd, STDOUT_FILENO) >= 0);
            assert(dup2(fd, STDERR_FILENO) >= 0);
            close(fd);
        }
        setenv("XDG_CACHE_HOME", cache.c_str(), 1);
        setenv("XDG_STATE_HOME", (cache / "state").c_str(), 1);
        std::vector<std::string> storage{PACMKR_TEST_EXECUTABLE};
        const bool native = !arguments.empty() && arguments.front().starts_with("--native-repo-");
        if (native) storage.push_back(arguments.front());
        if (arguments.empty() || arguments.front() != "--resume")
            storage.insert(storage.end(), {"--config", config.string()});
        storage.insert(storage.end(), arguments.begin() + (native ? 1 : 0), arguments.end());
        std::vector<char*> argv;
        for (auto& value : storage) argv.push_back(value.data());
        argv.push_back(nullptr);
        execv(PACMKR_TEST_EXECUTABLE, argv.data());
        _exit(126);
    }
    if (!interrupt_ready.empty()) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool ready = false;
        while (std::chrono::steady_clock::now() < deadline) {
            pid_t first{}, second{};
            if (std::ifstream(interrupt_ready) >> first >> second) { ready = first > 0 && second > 0; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(ready);
        assert(kill(child, interrupt_signal) == 0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

// A cancelled descendant is either reaped by its own parent inside pacmkr or
// reparented to this subreaper. Which one happens first depends on scheduling.
static void assert_terminated(pid_t pid) {
    assert(pid > 0);
    int status{};
    const auto reaped = waitpid(pid, &status, 0);
    if (reaped == pid) assert(WIFSIGNALED(status));
    else assert(reaped == -1 && errno == ECHILD);
    assert(kill(pid, 0) == -1 && errno == ESRCH);
}

int main() {
    const auto id = std::to_string(getpid()) + "-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path base = fs::temp_directory_path() / ("pacmkr-cli-test-" + id);
    const fs::path root = base / "root";
    const fs::path db = base / "db";
    const fs::path package_dir = base / "package";
    const fs::path config = base / "pacman.conf";
    fs::create_directories(root);
    fs::create_directories(db);
    fs::create_directories(base / "hooks");
    fs::create_directories(package_dir / "usr/share/pacmkr-cli-test");
    std::ofstream(package_dir / "usr/share/pacmkr-cli-test/owned") << "cli\n";
    std::ofstream metadata(package_dir / ".PKGINFO");
    metadata << "pkgname = pacmkr-cli-test\npkgbase = pacmkr-cli-test\npkgver = 1.0-1\n"
                "pkgdesc = isolated CLI fixture\nbuilddate = 1\npackager = tests\nsize = 4\narch = any\n";
    metadata.close();
    std::ofstream conf(config);
    conf << "[options]\nRootDir = " << root.string() << "\nDBPath = " << db.string()
         << "\nCacheDir = " << (base / "cache").string() << "\nLogFile = " << (base / "pacman.log").string()
         << "\nGPGDir = " << (base / "gnupg").string() << "\nSigLevel = Never\nLocalFileSigLevel = Never\n";
    conf << "HookDir = " << (base / "hooks").string() << "\n";
    conf.close();

    auto archive = pacmkr::package::Package::make("pacmkr-cli-test", "1.0-1", "any", base);
    archive.create_archive(package_dir);
    // --config's argument must not be mistaken for a package archive.
    assert(run(config, base / "xdg", {"-U", "--noconfirm", "--", archive.dest.string()}) == 0);

    assert(run(config, base / "xdg", {"-Q", "pacmkr-cli-test"}) == 0);

    // Search flags can appear before the query; separate query words must be
    // combined. Seed discovery metadata so this regression needs no network.
    fs::create_directories(base / "xdg/pacmkr");
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::ofstream(base / "xdg/pacmkr/aur-cache.json") << nlohmann::json{
        {"packages", {{"needle", {{"Name", "needle"}, {"Version", "1"},
                                  {"Description", "needle viewer"}}}}},
        {"checked", nlohmann::json::object()}, {"search_index_complete", true},
        {"search_checked", {{"needle", now}, {"viewer", now}}}};
    assert(run(config, base / "xdg", {"-Ss", "--json", "--limit", "1", "needle", "viewer"},
               base / "search-output") == 0);
    const auto search = nlohmann::json::parse(read_text(base / "search-output"));
    assert(search.at("query") == "needle viewer");
    assert(search.at("results").size() == 1 && search.at("results")[0].at("name") == "needle");
    // Explicit sorts must reach metric winners outside the two-candidate
    // relevance window; an out-of-date flag is not a modification date.
    nlohmann::json sorting = nlohmann::json::object();
    for (unsigned i = 0; i < 12; ++i) {
        const auto name = "editor-theme-" + std::to_string(i);
        sorting[name] = {{"Name", name}, {"Version", "1"}, {"Description", "editor"}};
    }
    for (const auto* name : {"z-voted", "z-popular", "z-recent", "z-flagged"})
        sorting[name] = {{"Name", name}, {"Version", "1"},
            {"Description", "editor supporting many unrelated features and extensions"}};
    sorting["z-voted"]["NumVotes"] = 9999;
    sorting["z-popular"]["Popularity"] = 99.0;
    sorting["z-recent"]["LastModified"] = 1000;
    sorting["z-flagged"]["LastModified"] = 1;
    sorting["z-flagged"]["OutOfDate"] = 9999;
    std::ofstream(base / "xdg/pacmkr/aur-cache.json") << nlohmann::json{
        {"packages", sorting}, {"checked", nlohmann::json::object()},
        {"search_index_complete", true}, {"search_checked", {{"editor", now}}}};
    for (const auto& [order, winner] : std::vector<std::pair<std::string, std::string>>{
            {"votes", "z-voted"}, {"popular", "z-popular"}, {"updated", "z-recent"}}) {
        assert(run(config, base / "xdg", {"-Ss", "--json", "--limit", "1", "--sortby", order, "editor"},
                   base / "sorted-output") == 0);
        const auto sorted = nlohmann::json::parse(read_text(base / "sorted-output"));
        assert(sorted.at("results").size() == 1 && sorted.at("results")[0].at("name") == winner);
        if (order == "updated") assert(sorted.at("results")[0].at("last_modified") == 1000);
    }
    assert(run(config, base / "xdg", {"-Qo", "/usr/share/pacmkr-cli-test/owned"}) == 0);
    assert(run(config, base / "xdg", {"-T", "pacmkr-cli-test"}) == 0);
    assert(run(config, base / "xdg", {"-T", "definitely-missing>=1"}) == 127);
    assert(run(config, base / "xdg", {"-D", "--asdeps", "pacmkr-cli-test"}) == 0);
    assert(run(config, base / "xdg", {"-Qdt"}) == 0);
    assert(run(config, base / "xdg", {"-Qp", archive.dest.string()}) == 0);
    assert(run(config, base / "xdg", {"-Qip", archive.dest.string()}) == 0);
    assert(run(config, base / "xdg", {"-Qlp", archive.dest.string()}) == 0);
    assert(run(config, base / "xdg", {"-Qp", (base / "not-here.pkg.tar").string()}) == 1);

    assert(run(config, base / "xdg", {"-Sc", "--noconfirm"}) == 0);
    assert(run(config, base / "xdg", {"-Sw", "--noconfirm"}) == 1);   // no targets
    assert(run(config, base / "xdg", {"-Suw", "--noconfirm"}) == 0);  // nothing pending
    assert(run(config, base / "xdg", {"--native-repo-upgrade", "-Su", "--noconfirm"}) == 0);
    assert(run(config, base / "xdg", {"--native-repo-install", "-S", "definitely-missing"},
               base / "native-missing") == 1);
    assert(read_text(base / "native-missing").find("not found") != std::string::npos);
    assert(run(config, base / "xdg", {"-R", "--noconfirm", "pacmkr-cli-test"}) == 0);
    assert(run(config, base / "xdg", {"-Q", "pacmkr-cli-test"}) == 1);

    // A fake tool tests our output capture and exit handling, independent of
    // makepkg's build policy, host configuration, or root restrictions.
    const auto tools = base / "tools";
    const auto build_dir = base / "build";
    fs::create_directories(tools);
    fs::create_directories(build_dir);
    std::ofstream(build_dir / "PKGBUILD") <<
        "pkgname=pacmkr-log-test\npkgver=1\npkgrel=1\narch=('any')\n"
        "package() { :; }\n";
    std::ofstream(tools / "makepkg") <<
        "#!/bin/sh\n"
        "for arg in \"$@\"; do\n"
        "  [ \"$arg\" != '-i' ] || exit 99\n"
        "  [ \"$arg\" != '--mflags' ] || exit 98\n"
        "  if [ \"$arg\" = '--packagelist' ]; then\n"
        "    [ -z \"$PACMKR_TEST_ARCHIVE\" ] || printf '%s\\n' \"$PACMKR_TEST_ARCHIVE\"\n"
        "    exit 0\n"
        "  fi\ndone\n"
        "if [ -n \"$PACMKR_TEST_CANCEL_FILE\" ] && [ ! -f \"$PACMKR_TEST_CANCEL_FILE.release\" ]; then\n"
        "  trap '' INT TERM\n"
        "  sleep 60 &\n"
        "  printf '%s %s\\n' \"$$\" \"$!\" > \"$PACMKR_TEST_CANCEL_FILE\"\n"
        "  wait\n"
        "fi\n"
        "printf 'compiler output\\n'\n"
        "printf 'compiler diagnostic\\n' >&2\n"
        "printf 'last partial line'\nexit \"${PACMKR_TEST_EXIT:-0}\"\n";
    fs::permissions(tools / "makepkg", fs::perms::owner_all);
    const std::string old_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    const auto test_path = tools.string() + ":" + old_path;
    assert(setenv("PATH", test_path.c_str(), 1) == 0);
    for (const int exit_code : {0, 7}) {
        const auto capture = base / ("output-" + std::to_string(exit_code));
        assert(run(config, base / "xdg", {"--build", "--dir", build_dir.string(),
                   "--lto=no", "--mold=no", "--graphite=no", "--polly=no", "--",
                   "PACMKR_TEST_EXIT=" + std::to_string(exit_code)}, capture) == exit_code);
        const auto text = read_text(capture);
        const auto compiler_output = text.find("compiler output\n");
        const auto compiler_diagnostic = text.find("compiler diagnostic\n", compiler_output);
        assert(compiler_output != std::string::npos && compiler_diagnostic != std::string::npos);
        assert(text.find("last partial line\n", compiler_diagnostic) != std::string::npos);
        assert(text.find("makepkg.log") != std::string::npos);
        assert(text.find('\033') == std::string::npos);
        assert(text.find(exit_code ? "Build failed for pacmkr-log-test (exit 7)" :
                                    "Built pacmkr-log-test in ") != std::string::npos);
    }
    assert(setenv("PATH", old_path.c_str(), 1) == 0);
    std::size_t log_count = 0;
    for (const auto& entry : fs::recursive_directory_iterator(base / "xdg/pacmkr/logs")) {
        if (entry.path().filename() != "makepkg.log") continue;
        ++log_count;
        assert(read_text(entry.path()) == "compiler output\ncompiler diagnostic\nlast partial line");
    }
    assert(log_count == 2);  // Rapid successive builds must not overwrite logs.

    // Archive discovery must honor the exact package list, including paths
    // with spaces and compression suffixes other than .zst. Unrelated archives
    // in the build directory must never be picked up by directory scanning.
    const auto output_dir = base / "custom package destination";
    fs::create_directories(output_dir);
    const auto output_archive = output_dir / "package.pkg.tar.xz";
    fs::copy_file(archive.dest, output_archive);
    std::ofstream(build_dir / "unrelated.pkg.tar.zst") << "not an install target";
    assert(setenv("PATH", test_path.c_str(), 1) == 0);
    const std::vector<std::string> install_arguments{
        "--build", "--install", "--noconfirm", "--dir", build_dir.string(),
        "--lto=no", "--mold=no", "--graphite=no", "--polly=no", "--",
        "PACMKR_TEST_ARCHIVE=" + output_archive.string()};
    assert(run(config, base / "xdg", install_arguments, base / "install-output") == 0);
    assert(run(config, base / "xdg", {"-Q", "pacmkr-cli-test"}) == 0);
    assert(run(config, base / "xdg", {"-R", "--noconfirm", "pacmkr-cli-test"}) == 0);
    fs::remove(output_archive);
    assert(run(config, base / "xdg", install_arguments, base / "missing-output") == 1);
    assert(run(config, base / "xdg", {"-Q", "pacmkr-cli-test"}) == 1);
    assert(read_text(base / "missing-output").find("missing built archive") != std::string::npos);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    for (const auto signal : {SIGINT, SIGTERM}) {
        const auto ready = base / ("cancel-ready-" + std::to_string(signal));
        assert(run(config, base / "xdg", {"--build", "--dir", build_dir.string(),
                   "--lto=no", "--mold=no", "--graphite=no", "--polly=no", "--",
                   "PACMKR_TEST_CANCEL_FILE=" + ready.string()}, base / "cancel-output", ready, signal) == 128 + signal);
        pid_t makepkg_pid{}, compiler_pid{};
        std::ifstream(ready) >> makepkg_pid >> compiler_pid;
        assert(makepkg_pid > 0 && compiler_pid > 0);
        for (const auto pid : {makepkg_pid, compiler_pid}) assert_terminated(pid);
    }
    // Local checkpoints restore a custom build-script path, build-only intent,
    // effective options and the original isolated database after cancellation.
    fs::copy_file(archive.dest, output_archive);
    const auto custom_recipe = build_dir / "custom.PKGBUILD";
    fs::copy_file(build_dir / "PKGBUILD", custom_recipe);
    const auto progress = base / "local-checkpoint.json";
    const auto ready = base / "checkpoint-ready";
    assert(run(config, base / "xdg", {"--build", "--checkpoint", progress.string(),
        "--dir", build_dir.string(), "-p", "custom.PKGBUILD", "--lto=no", "--mold=no",
        "--graphite=no", "--polly=no", "--", "PACMKR_TEST_CANCEL_FILE=" + ready.string(),
        "PACMKR_TEST_ARCHIVE=" + output_archive.string()}, base / "checkpoint-output", ready, SIGINT) == 130);
    {
        pid_t makepkg_pid{}, compiler_pid{};
        std::ifstream(ready) >> makepkg_pid >> compiler_pid;
        for (const auto pid : {makepkg_pid, compiler_pid}) assert_terminated(pid);
    }
    std::ofstream(ready.string() + ".release") << "resume may finish\n";
    // --resume is intentionally used without --config or build arguments.
    const auto resumed = run(config, base / "xdg", {"--resume", progress.string()}, base / "resume-output");
    if (resumed != 0) std::cerr << read_text(base / "resume-output");
    assert(resumed == 0);
    assert(run(config, base / "xdg", {"-Q", "pacmkr-cli-test"}) == 1);
    assert(setenv("PATH", old_path.c_str(), 1) == 0);

    fs::remove_all(base);
    std::cout << "isolated CLI operations passed\n";
}
