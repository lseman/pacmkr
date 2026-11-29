// Which packages pacmkr may touch: orphan listing, held-back upgrades and
// --rmdeps. Runs the real binary against an isolated package database.
#include "pacmkr/core/package.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <csignal>
#include <poll.h>
#include <pty.h>
#include <iostream>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <json.hpp>

namespace fs = std::filesystem;

struct Fixture {
    fs::path base, config;

    // Runs pacmkr, returning its exit status and output (stderr optional).
    std::pair<int, std::string> run(const std::vector<std::string>& arguments, bool errors = true) const {
        const auto output = base / "output";
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            const int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            const int discarded = open("/dev/null", O_WRONLY);
            assert(fd >= 0 && discarded >= 0 && dup2(fd, STDOUT_FILENO) >= 0 &&
                   dup2(errors ? fd : discarded, STDERR_FILENO) >= 0);
            // The elevated child's mode flag must come first.
            const bool native = !arguments.empty() && arguments.front().starts_with("--native-repo-");
            std::vector<std::string> storage{PACMKR_TEST_EXECUTABLE};
            if (native) storage.push_back(arguments.front());
            storage.insert(storage.end(), {"--config", config.string()});
            storage.insert(storage.end(), arguments.begin() + (native ? 1 : 0), arguments.end());
            std::vector<char*> argv;
            for (auto& value : storage) argv.push_back(value.data());
            argv.push_back(nullptr);
            execv(PACMKR_TEST_EXECUTABLE, argv.data());
            _exit(126);
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        std::ifstream input(output);
        std::string text{std::istreambuf_iterator<char>(input), {}};
        return {WIFEXITED(status) ? WEXITSTATUS(status) : 128, text};
    }

    // Runs pacmkr on a pseudo-terminal, answering each expected prompt in turn.
    // Fails rather than hanging if a prompt never appears or nobody is asked.
    std::pair<int, std::string> interact(const std::vector<std::string>& arguments,
        const std::vector<std::pair<std::string, std::string>>& replies) const {
        std::vector<std::string> storage{PACMKR_TEST_EXECUTABLE, "--config", config.string()};
        storage.insert(storage.end(), arguments.begin(), arguments.end());
        int terminal = -1;
        const pid_t child = forkpty(&terminal, nullptr, nullptr, nullptr);
        assert(child >= 0);
        if (child == 0) {
            std::vector<char*> argv;
            for (auto& value : storage) argv.push_back(value.data());
            argv.push_back(nullptr);
            execv(PACMKR_TEST_EXECUTABLE, argv.data());
            _exit(126);
        }
        std::string transcript;
        std::size_t reply = 0, searched = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            if (std::chrono::steady_clock::now() > deadline) {
                kill(child, SIGKILL);
                std::cerr << transcript << "\n[timed out]\n";
                break;
            }
            pollfd waiting{terminal, POLLIN, 0};
            if (poll(&waiting, 1, 100) <= 0) continue;
            char buffer[4096];
            const auto count = read(terminal, buffer, sizeof(buffer));
            if (count <= 0) break;
            transcript.append(buffer, static_cast<std::size_t>(count));
            if (reply >= replies.size()) continue;
            const auto prompt = transcript.find(replies[reply].first, searched);
            if (prompt == std::string::npos) continue;
            searched = prompt + replies[reply].first.size();
            const auto& answer = replies[reply++].second;
            assert(write(terminal, answer.data(), answer.size()) == static_cast<ssize_t>(answer.size()));
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        close(terminal);
        if (reply != replies.size()) std::cerr << transcript;
        assert(reply == replies.size());
        return {WIFEXITED(status) ? WEXITSTATUS(status) : 128, transcript};
    }

    std::set<std::string> lines(const std::vector<std::string>& arguments) const {
        const auto [status, text] = run(arguments, false);
        if (status != 0) std::cerr << run(arguments).second;
        assert(status == 0);
        std::set<std::string> result;
        std::istringstream input(text);
        for (std::string line; std::getline(input, line);) result.insert(line);
        return result;
    }

    bool installed(const std::string& name) const { return run({"-Q", name}).first == 0; }

    fs::path archive(const std::string& name, const std::string& metadata = {},
                     const std::string& version = "1.0-1") const {
        const auto content = base / ("content-" + name + "-" + version);
        fs::create_directories(content / "usr/share" / name);
        std::ofstream(content / "usr/share" / name / "file") << name << '\n';
        std::ofstream(content / ".PKGINFO")
            << "pkgname = " << name << "\npkgbase = " << name << "\npkgver = " << version << "\n"
            << "pkgdesc = fixture\nbuilddate = 1\npackager = tests\nsize = 4\narch = any\n" << metadata;
        auto package = pacmkr::package::Package::make(name, version, "any", base);
        package.create_archive(content);
        return package.dest;
    }
};

int main() {
    const auto id = std::to_string(getpid()) + "-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const Fixture fixture{fs::temp_directory_path() / ("pacmkr-policy-test-" + id),
                          fs::temp_directory_path() / ("pacmkr-policy-test-" + id) / "pacman.conf"};
    const auto& base = fixture.base;
    fs::create_directories(base / "root");
    fs::create_directories(base / "db");
    fs::create_directories(base / "hooks");
    const std::string options =
        "[options]\nRootDir = " + (base / "root").string() + "\nDBPath = " + (base / "db").string() +
        "\nCacheDir = " + (base / "cache").string() + "\nLogFile = " + (base / "pacman.log").string() +
        "\nGPGDir = " + (base / "gnupg").string() + "\nHookDir = " + (base / "hooks").string() +
        "\nSigLevel = Never\nLocalFileSigLevel = Never\n";
    std::ofstream(fixture.config) << options;
    // Isolate every user directory and keep all AUR traffic on a closed port.
    assert(setenv("XDG_CACHE_HOME", (base / "xdg-cache").c_str(), 1) == 0);
    assert(setenv("XDG_STATE_HOME", (base / "xdg-state").c_str(), 1) == 0);
    assert(setenv("XDG_CONFIG_HOME", (base / "xdg-config").c_str(), 1) == 0);
    assert(setenv("PACMKR_AUR_ORIGIN", "http://127.0.0.1:9", 1) == 0);

    // ─── Orphans honour optional dependencies ────────────────────
    const std::vector<std::string> install{"-U", "--noconfirm", "--",
        fixture.archive("app", "depend = library\noptdepend = extra: more features\n").string(),
        fixture.archive("library").string(), fixture.archive("extra").string(),
        fixture.archive("orphan").string()};
    assert(fixture.run(install).first == 0);
    assert(fixture.run({"-D", "--asdeps", "library", "extra", "orphan"}).first == 0);
    assert((fixture.lines({"-Qdt"}) == std::set<std::string>{"orphan 1.0-1"}));
    assert((fixture.lines({"-Qdtq"}) == std::set<std::string>{"orphan"}));
    assert((fixture.lines({"-Qdttq"}) == std::set<std::string>{"extra", "orphan"}));
    assert((fixture.lines({"-Qtq"}) == std::set<std::string>{"app", "orphan"}));
    assert((fixture.lines({"-Qetq"}) == std::set<std::string>{"app"}));
    const auto orphans = fixture.run({"--orphans"}).second;
    assert(orphans.find("orphan") != std::string::npos && orphans.find("extra") == std::string::npos);
    assert(fixture.run({"-R", "--noconfirm", "app", "library", "extra", "orphan"}).first == 0);

    // ─── Ignored AUR updates are held back ───────────────────────
    const std::vector<std::string> foreign{"held-name", "held-grouped", "held-glob-one", "moving"};
    std::vector<std::string> arguments{"-U", "--noconfirm", "--"};
    for (const auto& name : foreign)
        arguments.push_back(fixture.archive(name, name == "held-grouped" ? "group = frozen\n" : "").string());
    assert(fixture.run(arguments).first == 0);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    nlohmann::json cache{{"packages", nlohmann::json::object()}, {"checked", nlohmann::json::object()},
                         {"search_index_complete", true}};
    for (const auto& name : foreign) {
        cache["packages"][name] = {{"Name", name}, {"PackageBase", name}, {"Version", "2.0-1"}};
        cache["checked"][name] = now;
    }
    fs::create_directories(base / "xdg-cache/pacmkr");
    std::ofstream(base / "xdg-cache/pacmkr/aur-cache.json") << cache;

    const auto pending = [](const std::string& text, const std::string& name) {
        return text.find("aur/" + name + ": 1.0-1 -> 2.0-1") != std::string::npos;
    };
    const auto ignored = [](const std::string& text, const std::string& name) {
        return text.find(name + ": ignoring package upgrade (1.0-1 => 2.0-1)") != std::string::npos;
    };
    auto preview = fixture.run({"-Su", "--dry-run"}).second;
    for (const auto& name : foreign) assert(pending(preview, name) && !ignored(preview, name));

    // Command-line names, comma lists, shell patterns and groups.
    preview = fixture.run({"-Su", "--dry-run", "--ignore", "held-name,held-glob-*",
                           "--ignoregroup=frozen"}).second;
    for (const std::string name : {"held-name", "held-grouped", "held-glob-one"})
        assert(!pending(preview, name) && ignored(preview, name));
    assert(pending(preview, "moving") && !ignored(preview, "moving"));

    // pacman.conf IgnorePkg and IgnoreGroup.
    std::ofstream(fixture.config) << options << "IgnorePkg = held-name held-glob-*\nIgnoreGroup = frozen\n";
    preview = fixture.run({"-Su", "--dry-run"}).second;
    for (const std::string name : {"held-name", "held-grouped", "held-glob-one"})
        assert(!pending(preview, name) && ignored(preview, name));
    assert(pending(preview, "moving"));

    // The real upgrade path must not reach the AUR for held-back packages.
    const auto upgrade = fixture.run({"-Su", "--noconfirm", "--ignore", "moving"});
    if (upgrade.first != 0) std::cerr << upgrade.second;
    assert(upgrade.first == 0 && ignored(upgrade.second, "moving"));
    assert(upgrade.second.find("AUR packages are already current") != std::string::npos);
    std::ofstream(fixture.config) << options;
    assert(fixture.run({"-R", "--noconfirm", "held-name", "held-grouped", "held-glob-one", "moving"}).first == 0);
    fs::remove(base / "xdg-cache/pacmkr/aur-cache.json");

    // ─── --noconfirm takes pacman's default answers ──────────────
    assert(fixture.run({"-U", "--noconfirm", "--", fixture.archive("stable").string()}).first == 0);
    const auto conflict = fixture.run({"-U", "--noconfirm", "--",
        fixture.archive("rival", "conflict = stable\n").string()});
    assert(conflict.first != 0 && fixture.installed("stable") && !fixture.installed("rival"));
    assert(conflict.second.find("rival conflicts with stable") != std::string::npos);
    // An unresolvable target fails the transaction instead of being dropped.
    const auto unresolved = fixture.run({"-U", "--noconfirm", "--",
        fixture.archive("broken", "depend = nowhere>=2\n").string(), fixture.archive("fine").string()});
    assert(unresolved.first != 0 && !fixture.installed("broken") && !fixture.installed("fine"));
    assert(unresolved.second.find("broken requires nowhere>=2") != std::string::npos);
    assert(fixture.run({"-R", "--noconfirm", "stable"}).first == 0);

    // The elevated transaction receives dependency names on its command line.
    assert(fixture.run({"-U", "--noconfirm", "--dependency-package", "helper", "--",
        fixture.archive("helper").string(), fixture.archive("wanted").string()}).first == 0);
    assert((fixture.lines({"-Qdq"}) == std::set<std::string>{"helper"}));
    assert(fixture.run({"-R", "--noconfirm", "helper", "wanted"}).first == 0);

    // ─── --rmdeps removes only what the run made unnecessary ─────
    const auto tools = base / "tools";
    const auto build_dir = base / "build";
    fs::create_directories(tools);
    fs::create_directories(build_dir);
    // Dependencies come from a local repository through the real sync step; only
    // the compilation itself is faked.
    std::ofstream(tools / "makepkg") <<
        "#!/bin/sh\n"
        "for arg in \"$@\"; do\n"
        "  if [ \"$arg\" = '--packagelist' ]; then printf '%s\\n' \"$PACMKR_TEST_ARCHIVE\"; exit 0; fi\ndone\n";
    fs::permissions(tools / "makepkg", fs::perms::owner_all);
    const auto repository = base / "repository";
    fs::create_directories(repository);
    std::string add = "repo-add '" + (repository / "fixture.db.tar.gz").string() + "'";
    for (const auto& [name, metadata] : std::vector<std::pair<std::string, std::string>>{
             {"compiler", "depend = compiler-library\n"}, {"compiler-library", ""}, {"runtime", ""}}) {
        const auto package = fixture.archive(name, metadata);
        fs::copy_file(package, repository / package.filename());
        add += " '" + (repository / package.filename()).string() + "'";
    }
    assert(std::system((add + " >/dev/null 2>&1").c_str()) == 0);
    fs::create_directories(base / "db/sync");
    fs::copy_file(repository / "fixture.db.tar.gz", base / "db/sync/fixture.db");
    std::ofstream(fixture.config) << options << "[fixture]\nServer = file://" << repository.string() << "\n";
    std::ofstream(build_dir / "PKGBUILD") <<
        "pkgname=built\npkgver=1.0\npkgrel=1\narch=('any')\n"
        "depends=('runtime')\nmakedepends=('compiler')\npackage() { :; }\n";
    const auto built = fixture.archive("built", "depend = runtime\n");
    const auto bystander = fixture.archive("bystander");
    assert(fixture.run({"-U", "--noconfirm", "--", bystander.string()}).first == 0);
    assert(fixture.run({"-D", "--asdeps", "bystander"}).first == 0);
    const std::string old_path = std::getenv("PATH");
    assert(setenv("PATH", (tools.string() + ":" + old_path).c_str(), 1) == 0);
    assert(setenv("PACMKR_TEST_ARCHIVE", built.c_str(), 1) == 0);
    // A user's directory next to the recipe must survive.
    fs::create_directories(base / "work/aur/keep-me");
    const auto previous = fs::current_path();
    fs::current_path(base / "work");
    const std::vector<std::string> build{"--build", "--install", "--noconfirm", "--dir", build_dir.string(),
        "--lto=no", "--mold=no", "--graphite=no", "--polly=no"};
    const auto plain = fixture.run(build);
    if (plain.first != 0) std::cerr << plain.second;
    assert(plain.first == 0 && fixture.installed("built"));
    // Synced dependencies are recorded as such; the requested package is not.
    assert((fixture.lines({"-Qdq"}) ==
            std::set<std::string>{"bystander", "compiler", "compiler-library", "runtime"}));
    assert(fixture.run({"-R", "--noconfirm", "built", "runtime", "compiler", "compiler-library"}).first == 0);
    // Upgrading an explicitly installed package for a build keeps it explicit.
    assert(fixture.run({"-U", "--noconfirm", "--",
        fixture.archive("compiler-library", {}, "0.9-1").string(),
        fixture.archive("compiler", "depend = compiler-library\n", "0.9-1").string()}).first == 0);
    std::ofstream(build_dir / "PKGBUILD") <<
        "pkgname=built\npkgver=1.0\npkgrel=1\narch=('any')\n"
        "depends=('runtime')\nmakedepends=('compiler>=1.0')\npackage() { :; }\n";
    const auto raised = fixture.run(build);
    if (raised.first != 0) std::cerr << raised.second;
    assert(raised.first == 0 && fixture.lines({"-Q", "compiler"}).contains("compiler 1.0-1"));
    assert(fixture.lines({"-Qeq"}).contains("compiler"));
    assert(fixture.run({"-R", "--noconfirm", "built", "runtime", "compiler", "compiler-library"}).first == 0);
    auto with_removal = build;
    with_removal.push_back("--rmdeps");
    const auto removal = fixture.run(with_removal);
    if (removal.first != 0) std::cerr << removal.second;
    assert(removal.first == 0);
    assert(fixture.installed("built") && fixture.installed("runtime"));
    assert(!fixture.installed("compiler") && !fixture.installed("compiler-library"));
    assert(fixture.installed("bystander"));   // Already installed, even though orphaned.
    assert(fs::is_directory(base / "work/aur/keep-me"));
    assert(fixture.run({"-R", "--noconfirm", "built", "runtime"}).first == 0);
    auto build_only = with_removal;
    std::erase(build_only, "--install");
    const auto unused = fixture.run(build_only);
    if (unused.first != 0) std::cerr << unused.second;
    assert(unused.first == 0);
    for (const std::string name : {"built", "compiler", "compiler-library", "runtime"})
        assert(!fixture.installed(name));
    assert(fixture.installed("bystander"));
    const auto rejected = fixture.run({"--build", "--rmdeps", "--checkpoint", (base / "plan").string()});
    assert(rejected.first != 0 && rejected.second.find("--rmdeps cannot be combined") != std::string::npos);
    // ─── Virtual and versioned build dependencies ────────────────
    const auto publish = [&](const fs::path& package) {
        fs::copy_file(package, repository / package.filename(), fs::copy_options::overwrite_existing);
        assert(std::system(("repo-add '" + (repository / "fixture.db.tar.gz").string() + "' '" +
            (repository / package.filename()).string() + "' >/dev/null 2>&1").c_str()) == 0);
    };
    const auto synchronize = [&] {
        fs::copy_file(repository / "fixture.db.tar.gz", base / "db/sync/fixture.db",
                      fs::copy_options::overwrite_existing);
    };
    publish(fixture.archive("toolchain", "provides = virtual-tool=2\n"));
    synchronize();
    const auto depend_on = [&](const std::string& dependencies) {
        std::ofstream(build_dir / "PKGBUILD") <<
            "pkgname=built\npkgver=1.0\npkgrel=1\narch=('any')\n"
            "depends=('runtime')\nmakedepends=(" << dependencies << ")\npackage() { :; }\n";
        return fixture.run(with_removal);
    };
    const auto provided = depend_on("'virtual-tool>=2'");
    if (provided.first != 0) std::cerr << provided.second;
    assert(provided.first == 0 && provided.second.find("toolchain (for virtual-tool>=2)") != std::string::npos);
    assert(!fixture.installed("toolchain"));  // Removed again by --rmdeps.
    // A literal request and a virtual one share the same package.
    const auto shared = depend_on("'virtual-tool' 'toolchain'");
    if (shared.first != 0) std::cerr << shared.second;
    assert(shared.first == 0 && shared.second.find("(for virtual-tool") == std::string::npos);
    const auto unavailable = depend_on("'virtual-tool>=3'");
    assert(unavailable.first != 0 && unavailable.second.find(
        "no repository package satisfies dependency 'virtual-tool>=3'") != std::string::npos);
    fs::current_path(previous);
    assert(setenv("PATH", old_path.c_str(), 1) == 0);

    // Replacements are accepted by default, as pacman does.
    assert(fixture.run({"-U", "--noconfirm", "--", fixture.archive("predecessor").string()}).first == 0);
    const auto successor = fixture.archive("successor", "replaces = predecessor\n");
    fs::copy_file(successor, repository / successor.filename());
    assert(std::system(("repo-add '" + (repository / "fixture.db.tar.gz").string() + "' '" +
        (repository / successor.filename()).string() + "' >/dev/null 2>&1").c_str()) == 0);
    fs::copy_file(repository / "fixture.db.tar.gz", base / "db/sync/fixture.db",
                  fs::copy_options::overwrite_existing);
    const auto replaced = fixture.run({"--native-repo-upgrade", "-Su", "--noconfirm"});
    if (replaced.first != 0) std::cerr << replaced.second;
    assert(replaced.first == 0 && fixture.installed("successor") && !fixture.installed("predecessor"));

    // ─── The elevated install receives its targets ───────────────
    // Exactly the argument shapes the unprivileged parent sends through sudo.
    assert(fixture.run({"--native-repo-install", "-S", "--noconfirm", "--", "toolchain"}).first == 0);
    assert(fixture.installed("toolchain") && !fixture.lines({"-Qdq"}).contains("toolchain"));
    assert(fixture.run({"-R", "--noconfirm", "toolchain"}).first == 0);
    assert(fixture.run({"--native-repo-install", "-S", "--asdeps", "--noconfirm", "--", "toolchain"}).first == 0);
    assert(fixture.lines({"-Qdq"}).contains("toolchain"));
    assert(fixture.run({"-R", "--noconfirm", "toolchain"}).first == 0);
    assert(fixture.run({"--native-repo-install", "-S", "--noconfirm"}).first != 0);

    // ─── Quiet output is names only, with nothing else on stdout ─
    publish(fixture.archive("successor", "replaces = predecessor\n", "2.0-1"));
    synchronize();
    // A stale AUR entry must neither refresh nor print during a local query.
    fs::create_directories(base / "xdg-cache/pacmkr");
    std::ofstream(base / "xdg-cache/pacmkr/aur-cache.json") << nlohmann::json{
        {"packages", nlohmann::json::object()}, {"checked", {{"successor", 1}}},
        {"search_index_complete", true}};
    std::set<std::string> names;
    for (const auto& line : fixture.lines({"-Q"})) names.insert(line.substr(0, line.find(' ')));
    assert(names.contains("successor") && fixture.lines({"-Qq"}) == names);
    assert(fixture.lines({"--query", "--quiet"}) == names);
    assert(fixture.run({"-Qq"}).second.find("Refreshing") == std::string::npos);
    assert((fixture.lines({"-Qq", "successor"}) == std::set<std::string>{"successor"}));
    assert((fixture.lines({"-Qsq", "successor"}) == std::set<std::string>{"successor"}));
    assert((fixture.lines({"-Quq"}) == std::set<std::string>{"successor"}));
    const auto files = fixture.lines({"-Qlq", "successor"});
    assert(files.contains("/usr/share/successor/file"));
    for (const auto& file : files) assert(file.starts_with('/'));
    assert(fixture.lines({"-Ql", "successor"}).contains("successor /usr/share/successor/file"));
    assert((fixture.lines({"-Ssq", "toolchain"}) == std::set<std::string>{"toolchain"}));
    const auto listed = fixture.lines({"-Slq"});
    assert(listed.contains("toolchain") && listed.contains("runtime"));
    for (const auto& name : listed) assert(name.find(' ') == std::string::npos);

    // ─── pacmkr TERM... lists matches and installs the chosen ones ─
    const std::string choose = "or Enter to cancel: ", proceed = "Proceed with transaction? [Y/n] ";
    // Without a terminal the numbered list is printed and nothing is asked.
    const auto listing = fixture.run({"compiler"}, false);
    assert(listing.first == 0 && listing.second.find(choose) == std::string::npos);
    const auto best = listing.second.find("  1 fixture/compiler 1.0-1");
    const auto other = listing.second.find("  2 fixture/compiler-library 1.0-1");
    assert(best != std::string::npos && other != std::string::npos && other < best);
    assert(!fixture.installed("compiler"));
    // -Ss never prompts, even on a terminal.
    const auto searched = fixture.interact({"-Ss", "compiler"}, {});
    assert(searched.first == 0 && searched.second.find("elect") == std::string::npos);
    // Invalid input asks again; Enter cancels.
    const auto cancelled = fixture.interact({"compiler"}, {{choose, "9\n"}, {choose, "\n"}});
    assert(cancelled.first == 0 && cancelled.second.find("Enter numbers from 1 to 2.") != std::string::npos);
    assert(!fixture.installed("compiler"));
    // Ctrl-D at the transaction prompt declines it despite the "yes" default.
    const auto closed = fixture.interact({"compiler"}, {{choose, "1-2\n"}, {proceed, "\x04"}});
    assert(closed.first != 0 && !fixture.installed("compiler"));
    const auto chosen = fixture.interact({"compiler"}, {{choose, "1-2\n"}, {proceed, "\n"}});
    if (chosen.first != 0) std::cerr << chosen.second;
    assert(chosen.first == 0);
    assert(fixture.lines({"-Qeq"}).contains("compiler"));
    assert(fixture.lines({"-Qeq"}).contains("compiler-library"));
    // A terminal gets colorized results; compare their visible text.
    const auto visible = [](std::string text) {
        for (auto at = text.find('\033'); at != std::string::npos; at = text.find('\033', at)) {
            const auto end = text.find('m', at);
            text.erase(at, end == std::string::npos ? std::string::npos : end - at + 1);
        }
        return text;
    };
    assert(visible(fixture.interact({"compiler"}, {{choose, "\n"}}).second).find(
        "fixture/compiler 1.0-1 [installed]") != std::string::npos);
    assert(fixture.run({"-R", "--noconfirm", "compiler", "compiler-library"}).first == 0);

    // A chosen repository wins over repository priority.
    const auto second = base / "second-repository";
    fs::create_directories(second);
    const auto newer = fixture.archive("toolchain", {}, "9.0-1");
    fs::copy_file(newer, second / newer.filename());
    assert(std::system(("repo-add '" + (second / "other.db.tar.gz").string() + "' '" +
        (second / newer.filename()).string() + "' >/dev/null 2>&1").c_str()) == 0);
    fs::copy_file(second / "other.db.tar.gz", base / "db/sync/other.db");
    std::ofstream(fixture.config, std::ios::app) << "[other]\nServer = file://" << second.string() << "\n";
    assert(fixture.run({"-S", "--noconfirm", "other/toolchain"}).first == 0);
    assert(fixture.lines({"-Q", "toolchain"}).contains("toolchain 9.0-1"));
    assert(fixture.run({"-S", "--noconfirm", "toolchain"}).first == 0);
    assert(fixture.lines({"-Q", "toolchain"}).contains("toolchain 1.0-1"));
    const auto unknown = fixture.run({"-S", "--noconfirm", "nowhere/toolchain"});
    assert(unknown.first != 0 && unknown.second.find(
        "repository package not found: nowhere/toolchain") != std::string::npos);
    assert(fixture.run({"-R", "--noconfirm", "toolchain"}).first == 0);

    // ─── -Syu plans against what the refresh will install ────────
    // "migrated" moved from the AUR into a repository since the last sync.
    assert(fixture.run({"-U", "--noconfirm", "--", fixture.archive("migrated", {}, "0.9-1").string()}).first == 0);
    fs::last_write_time(base / "db/sync/fixture.db",
                        fs::file_time_type::clock::now() - std::chrono::hours(1));
    publish(fixture.archive("migrated"));
    std::ofstream(base / "xdg-cache/pacmkr/aur-cache.json") << nlohmann::json{
        {"packages", {{"migrated", {{"Name", "migrated"}, {"PackageBase", "migrated"}, {"Version", "2.0-1"}}}}},
        {"checked", {{"migrated", std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()}}},
        {"search_index_complete", true}};
    const auto refreshed = fixture.run({"-Syu", "--noconfirm"});
    if (refreshed.first != 0) std::cerr << refreshed.second;
    assert(refreshed.first == 0);
    const auto sync = refreshed.second.find("Refreshing repository databases");
    assert(sync != std::string::npos);
    assert(refreshed.second.find("Refreshing repository databases", sync + 1) == std::string::npos);
    assert(refreshed.second.find("Refreshing a private copy") == std::string::npos);
    assert(refreshed.second.find("AUR packages are already current") != std::string::npos);
    assert(fixture.lines({"-Q", "migrated"}).contains("migrated 1.0-1"));

    // ─── A bare invocation upgrades; a mistyped option does not ──
    const auto previewed = fixture.run({"--dry-run"});
    assert(previewed.first == 0 && previewed.second.find("No changes were made") != std::string::npos);
    const auto bare = fixture.run({"--noconfirm"});
    if (bare.first != 0) std::cerr << bare.second;
    assert(bare.first == 0 && bare.second.find("Refreshing repository databases") != std::string::npos);
    assert(bare.second.find("System upgrade complete") != std::string::npos);
    const auto mistyped = fixture.run({"--noconfrim"});
    assert(mistyped.second.find("Usage:") != std::string::npos);
    assert(mistyped.second.find("Refreshing") == std::string::npos);

    fs::remove_all(base);
    std::cout << "package policy checks passed\n";
}
