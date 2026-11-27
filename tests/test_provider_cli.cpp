#include <httplib.h>
#include <json.hpp>
#include <cassert>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <map>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string read(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), {}};
}

int run(std::vector<std::string> command, const std::map<std::string, std::string>& overrides,
        const fs::path& output) {
    std::map<std::string, std::string> environment;
    for (auto** entry = ::environ; *entry; ++entry) {
        const std::string value(*entry);
        const auto separator = value.find('=');
        environment[value.substr(0, separator)] = value.substr(separator + 1);
    }
    for (const auto& [name, value] : overrides) environment[name] = value;
    std::vector<std::string> storage;
    for (const auto& [name, value] : environment) storage.push_back(name + "=" + value);
    std::vector<char*> argv, envp;
    for (auto& value : command) argv.push_back(value.data());
    for (auto& value : storage) envp.push_back(value.data());
    argv.push_back(nullptr);
    envp.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    assert(posix_spawn_file_actions_init(&actions) == 0);
    assert(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0);
    assert(posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600) == 0);
    assert(posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO) == 0);
    pid_t child{};
    const auto started = posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    assert(started == 0);
    int status{};
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

int main() {
    if (getuid() == 0 || geteuid() == 0) return 77;
    const auto* clean_directory = std::getenv("PACMKR_TEST_CHROOT");
    const bool clean = clean_directory && *clean_directory;
    const auto* override_program = std::getenv("PACMKR_TEST_PROGRAM");
    const std::string program = override_program && *override_program ? override_program : PACMKR_TEST_EXECUTABLE;
    char pattern[] = "/tmp/pacmkr-provider-cli-XXXXXX";
    const auto directory = mkdtemp(pattern);
    assert(directory);
    const fs::path base = directory, repositories = base / "repositories", root = base / "root", db = base / "db";
    fs::create_directories(repositories);
    fs::create_directory(root);
    fs::create_directory(db);
    fs::create_directory(base / "hooks");
    const auto diagnostic = base / "output";
    const auto git = [&](const fs::path& repository, std::vector<std::string> arguments) {
        std::vector<std::string> command{"git", "-C", repository.string(), "-c", "user.name=Test",
            "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false", "-c", "safe.bareRepository=all"};
        command.insert(command.end(), arguments.begin(), arguments.end());
        const auto status = run(command, {}, diagnostic);
        if (status != 0) std::cerr << read(diagnostic);
        assert(status == 0);
    };
    const auto create = [&](const std::string& name, const std::string& recipe) {
        const auto repository = repositories / (name + ".git");
        fs::create_directory(repository);
        git(repository, {"init", "-q", "-b", "main"});
        std::ofstream(repository / "PKGBUILD") << recipe;
        git(repository, {"add", "PKGBUILD"});
        git(repository, {"commit", "-qm", "fixture"});
        // Serve the actual Git objects through dumb HTTP, without a separate daemon.
        const auto exported = repositories / (name + "-export");
        assert(run({"git", "clone", "--bare", repository.string(), exported.string()}, {}, diagnostic) == 0);
        fs::remove_all(repository);
        fs::rename(exported, repository);
        git(repository, {"update-server-info"});
    };
    create("split-recipe",
        "pkgbase=split-recipe\npkgname=('actual-one' 'actual-two')\npkgver=2\npkgrel=1\narch=('any')\n"
        "provides=('virtual=2')\n"
        "package_actual-one() { depends=('actual-two'); mkdir -p \"$pkgdir/usr/share/actual-one\"; echo one > \"$pkgdir/usr/share/actual-one/file\"; }\n"
        "package_actual-two() { depends=('actual-one'); mkdir -p \"$pkgdir/usr/share/actual-two\"; echo two > \"$pkgdir/usr/share/actual-two/file\"; }\n");
    create("app", std::string("pkgname=app\npkgver=1\npkgrel=1\narch=('any')\ndepends=(") +
        (clean ? "'virtual>=2' 'target-only'" : "'virtual>=2'") + ")\n"
        "build() { [ ! -f \"$PACMKR_FAIL_APP\" ] || return 7; }\n"
        "package() { mkdir -p \"$pkgdir/usr/share/app\"; echo app > \"$pkgdir/usr/share/app/file\"; }\n");
    json catalog = {
        {"app", {{"Name", "app"}, {"PackageBase", "app"}, {"Version", "1-1"}, {"Depends", {"virtual>=2"}}}},
        {"actual-one", {{"Name", "actual-one"}, {"PackageBase", "split-recipe"}, {"Version", "2-1"}, {"Provides", {"virtual=2"}}, {"Depends", {"actual-two"}}}},
        {"actual-two", {{"Name", "actual-two"}, {"PackageBase", "split-recipe"}, {"Version", "2-1"}, {"Provides", {"virtual=2"}}, {"Depends", {"actual-one"}}}},
        {"alternative", {{"Name", "alternative"}, {"PackageBase", "unused-base"}, {"Version", "3-1"}, {"Provides", {"virtual=3"}}}}
    };
    // An upgrade whose new version needs a package that only a fresh sync knows.
    create("needs-repo", "pkgname=needs-repo\npkgver=1\npkgrel=1\narch=('any')\nmakedepends=('repo-only>=1')\n"
        "package() { mkdir -p \"$pkgdir/usr/share/needs-repo\"; echo ok > \"$pkgdir/usr/share/needs-repo/file\"; }\n");
    // An upgrade whose new version needs an AUR-only build dependency.
    create("helper", "pkgname=helper\npkgver=1\npkgrel=1\narch=('any')\n"
        "package() { mkdir -p \"$pkgdir/usr/share/helper\"; echo helper > \"$pkgdir/usr/share/helper/file\"; }\n");
    create("tool-user", "pkgname=tool-user\npkgver=1\npkgrel=1\narch=('any')\nmakedepends=('helper>=1')\n"
        "package() { mkdir -p \"$pkgdir/usr/share/tool-user\"; echo user > \"$pkgdir/usr/share/tool-user/file\"; }\n");
    catalog["helper"] = {{"Name", "helper"}, {"PackageBase", "helper"}, {"Version", "1-1"}};
    catalog["tool-user"] = {{"Name", "tool-user"}, {"PackageBase", "tool-user"}, {"Version", "1-1"},
                            {"MakeDepends", {"helper>=1"}}};
    catalog["needs-repo"] = {{"Name", "needs-repo"}, {"PackageBase", "needs-repo"}, {"Version", "1-1"},
                             {"MakeDepends", {"repo-only>=1"}}};
    const auto upstream = base / "upstream";
    httplib::Server server;
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    std::string first_revision;
    if (clean) {
        fs::create_directory(upstream);
        git(upstream, {"init", "-q", "-b", "main"});
        std::ofstream(upstream / "input") << "commit A\n";
        git(upstream, {"add", "input"}); git(upstream, {"commit", "-qm", "A"});
        git(upstream, {"rev-parse", "HEAD"}); first_revision = read(diagnostic); first_revision.pop_back();
        assert(run({"git", "clone", "--bare", upstream.string(), (repositories / "upstream.git").string()}, {}, diagnostic) == 0);
        git(repositories / "upstream.git", {"update-server-info"});
        create("target-only", "pkgname=target-only\npkgver=1\npkgrel=1\narch=('any')\nmakedepends=('git')\n"
            "source=('upstream::git+http://127.0.0.1:" + std::to_string(port) + "/upstream.git')\nsha256sums=('SKIP')\n"
            "pkgver() { echo 1; }\npackage() { mkdir -p \"$pkgdir/usr/share/target-only\"; cp \"$srcdir/upstream/input\" \"$pkgdir/usr/share/target-only/input\"; }\n");
        catalog["app"]["Depends"] = {"virtual>=2", "target-only"};
        catalog["target-only"] = {{"Name", "target-only"}, {"PackageBase", "target-only"}, {"Version", "1-1"}, {"MakeDepends", {"git"}}};
    }
    std::atomic<unsigned int> rpc_requests{};
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        ++rpc_requests;
        json result = json::array();
        const bool search = request.get_param_value("type") == "search";
        if (search) {
            result.push_back(catalog.at("actual-one"));
            result.push_back(catalog.at("alternative"));
        } else {
            for (std::size_t i = 0; i < request.get_param_value_count("arg[]"); ++i) {
                const auto name = request.get_param_value("arg[]", i);
                if (catalog.contains(name)) result.push_back(catalog.at(name));
            }
        }
        response.set_content(json{{"type", search ? "search" : "multiinfo"}, {"results", result}}.dump(), "application/json");
    });
    assert(server.set_mount_point("/", repositories.string()));
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    std::ofstream config(base / "pacman.conf");
    config << "[options]\nRootDir = " << root.string() << "\nDBPath = " << db.string()
           << "\nCacheDir = " << (base / "cache").string() << "\nLogFile = " << (base / "pacman.log").string()
           << "\nHookDir = " << (base / "hooks").string() << "\nArchitecture = auto\n"
           << "SigLevel = Never\nLocalFileSigLevel = Never\n";
    config.close();
    const std::map<std::string, std::string> environment{
        {"PACMKR_AUR_ORIGIN", "http://127.0.0.1:" + std::to_string(port)},
        {"XDG_CACHE_HOME", (base / "xdg-cache").string()}, {"XDG_CONFIG_HOME", (base / "xdg-config").string()},
        {"XDG_STATE_HOME", (base / "xdg-state").string()}, {"TERM", "dumb"}, {"NO_COLOR", "1"},
        {"BUILDDIR", (base / "build-directory").string()}, {"PKGDEST", (base / "packages").string()},
        {"PACMKR_FAIL_APP", clean ? "/pacmkr/fail-app" : (base / "fail-app").string()}
    };
    fs::create_directory(base / "build-directory");
    fs::create_directory(base / "packages");
    const auto cli = [&](std::vector<std::string> arguments) {
        if (clean && (std::find(arguments.begin(), arguments.end(), "--aur") != arguments.end() ||
                      std::find(arguments.begin(), arguments.end(), "-S") != arguments.end())) {
            arguments.erase(std::remove(arguments.begin(), arguments.end(), "--nodeps"), arguments.end());
            arguments.insert(std::find(arguments.begin(), arguments.end(), "--"), {"--chroot", clean_directory});
        }
        std::vector<std::string> command{program, "--config", (base / "pacman.conf").string()};
        command.insert(command.end(), arguments.begin(), arguments.end());
        return run(command, environment, diagnostic);
    };
    const auto build = [&](const std::string& target, const fs::path& checkout, bool choose) {
        std::vector<std::string> command{"--aur", "--aur-dir", checkout.string(),
            "--noreview", "--noconfirm", "--nodeps", "--force",
            "--lto=no", "--mold=no", "--polly=no", "--graphite=no", target};
        if (choose) command.insert(command.end(), {"--provider", "virtual=actual-one"});
        else command.push_back("--aur-deps");
        if (choose && target == "app") command.insert(command.end(), {"--checkpoint", (base / "app-checkpoint.json").string()});
        if (clean) command.insert(command.end(), {"--", "PACMKR_FAIL_APP=/pacmkr/fail-app"});
        return cli(command);
    };
    assert(build("app", base / "ambiguous", false) != 0);
    assert(read(diagnostic).find("--provider virtual=PACKAGE") != std::string::npos);
    assert(!fs::exists(base / "ambiguous/app"));
    const auto root_status = build("virtual", base / "root-checkout", true);
    if (root_status != 0) std::cerr << read(diagnostic);
    assert(root_status == 0);
    assert(fs::is_regular_file(base / "root-checkout/split-recipe/PKGBUILD"));
    assert(cli({"-Q", "actual-one"}) != 0); // Virtual build-only target must remain uninstalled.
    if (!clean) {
        // The configured AUR directory is a default; --aur-dir overrides it.
        const auto configuration = base / "xdg-config/pacmkr/config";
        fs::create_directories(configuration.parent_path());
        std::ofstream(configuration) << "aur_dir = " << (base / "configured-checkout").string() << "\n";
        assert(build("virtual", base / "explicit-checkout", true) == 0);
        assert(fs::is_regular_file(base / "explicit-checkout/split-recipe/PKGBUILD"));
        assert(!fs::exists(base / "configured-checkout"));
        assert(cli({"--aur", "--noreview", "--noconfirm", "--nodeps", "--force", "--lto=no", "--mold=no",
            "--polly=no", "--graphite=no", "--provider", "virtual=actual-one", "virtual"}) == 0);
        assert(fs::is_regular_file(base / "configured-checkout/split-recipe/PKGBUILD"));
        fs::remove(configuration);
        // Without either, the checkout lives in the cache, not the working directory.
        assert(cli({"--aur", "--noreview", "--noconfirm", "--nodeps", "--force", "--lto=no", "--mold=no",
            "--polly=no", "--graphite=no", "--provider", "virtual=actual-one", "virtual"}) == 0);
        assert(fs::is_regular_file(base / "xdg-cache/pacmkr/aur/split-recipe/PKGBUILD"));
        // -G clones from the configured origin, also into a leftover empty directory.
        fs::create_directories(base / "fetched/split-recipe");
        const auto fetched = cli({"-G", "--aur-dir", (base / "fetched").string(), "actual-one"});
        if (fetched != 0) std::cerr << read(diagnostic);
        assert(fetched == 0);
        assert(fs::is_regular_file(base / "fetched/split-recipe/PKGBUILD"));
        assert(fs::is_directory(base / "fetched/split-recipe/.git"));
    }
    if (clean) {
        fs::create_directory(base / "host-provider");
        std::ofstream(base / "host-provider/.PKGINFO") <<
            "pkgname = host-only-provider\npkgbase = host-only-provider\npkgver = 1-1\narch = any\n"
            "pkgdesc = host-only virtual dependency\nbuilddate = 1\nsize = 0\nprovides = target-only=1\n";
        const auto archive = base / "host-provider.pkg.tar";
        assert(run({"bsdtar", "-cf", archive.string(), "-C", (base / "host-provider").string(), ".PKGINFO"}, {}, diagnostic) == 0);
        assert(cli({"-U", "--noconfirm", archive.string()}) == 0);
    }
    std::ofstream(base / "fail-app") << "fail after dependencies were installed\n";
    std::jthread inject_failure;
    if (clean) inject_failure = std::jthread([&](std::stop_token stop) {
        const auto logs = base / "xdg-cache/pacmkr/logs";
        while (!stop.stop_requested()) {
            if (fs::is_directory(logs))
                for (const auto& entry : fs::directory_iterator(logs))
                    if (entry.is_directory() && entry.path().filename().string().starts_with("app-"))
                        std::ofstream(entry.path() / "fail-app") << "fail this invocation\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    assert(build("app", base / "app-checkout", true) != 0);
    if (inject_failure.joinable()) { inject_failure.request_stop(); inject_failure.join(); }
    assert((cli({"-Q", "actual-one"}) == 0) == !clean);
    if (!clean) {
        // AUR packages installed only to satisfy the plan are dependencies.
        assert(cli({"-Qdq"}) == 0);
        const auto dependencies = read(diagnostic);
        assert(dependencies.find("actual-one\n") != std::string::npos);
        assert(dependencies.find("actual-two\n") != std::string::npos);
    }
    if (clean) {
        assert(cli({"-Q", "target-only"}) != 0);
        assert(cli({"-Q", "host-only-provider"}) == 0);
        std::ofstream(upstream / "input") << "commit B\n";
        git(upstream, {"commit", "-qam", "B"});
        git(upstream, {"push", (repositories / "upstream.git").string(), "HEAD:refs/heads/main"});
        git(repositories / "upstream.git", {"update-server-info"});
    }
    const auto before_resume = rpc_requests.load();
    fs::remove(base / "fail-app");
    const auto checkpoint = base / "app-checkpoint.json";
    // Resume restores the original isolated database and plan without any
    // AUR RPC lookup, Git fetch or provider prompt.
    const auto app_status = run({program, "--resume", checkpoint.string()}, environment, diagnostic);
    assert(rpc_requests == before_resume);
    if (app_status != 0) std::cerr << read(diagnostic);
    assert(app_status == 0);
    assert((cli({"-Q", "actual-one"}) == 0) == !clean);
    assert(cli({"-Q", "app"}) != 0);
    assert(!fs::exists(base / "app-checkout/unused-base"));
    fs::path tracked_archive;
    if (clean) {
        for (const auto& entry : fs::directory_iterator(base / "packages"))
            if (entry.path().filename().string().starts_with("target-only-") && entry.path().extension() == ".json") {
                const auto receipt = json::parse(read(entry.path()));
                assert(receipt.at("sources")[0].at("commit") == first_revision);
                auto path = entry.path().string(); path.erase(path.size() - std::string(".pacmkr-sources.json").size());
                tracked_archive = path;
            }
        assert(!tracked_archive.empty());
        assert(cli({"-U", "--noconfirm", tracked_archive.string()}) == 0);
        assert(cli({"-Syu", "--dry-run", "--devel"}) == 0);
        assert(read(diagnostic).find("target-only") != std::string::npos);
    }
    // An explicit provider override must also work through -S when a literal
    // package with the virtual name is installed locally but absent in the AUR.
    fs::create_directory(base / "old-metadata");
    std::ofstream(base / "old-metadata/.PKGINFO") <<
        "pkgname = virtual\npkgbase = virtual\npkgver = 1-1\npkgdesc = old literal package\n"
        "builddate = 1\nsize = 0\narch = any\n";
    const auto old_archive = base / "old-virtual.pkg.tar";
    assert(run({"bsdtar", "-cf", old_archive.string(), "-C", (base / "old-metadata").string(), ".PKGINFO"},
               {}, diagnostic) == 0);
    assert(cli({"-U", "--noconfirm", old_archive.string()}) == 0);
    for (const auto& entry : fs::directory_iterator(base / "packages")) fs::remove(entry.path());
    const auto sync_status = cli({"-S", "--provider", "virtual=actual-one", "--aur-dir", (base / "sync-checkout").string(),
        "--noreview", "--noconfirm", "--nodeps", "--lto=no", "--mold=no", "--polly=no", "--graphite=no", "virtual"});
    if (sync_status != 0) std::cerr << read(diagnostic);
    assert(sync_status == 0);
    assert(cli({"-Q", "actual-one"}) == 0);
    if (!clean) {
        const auto install_old = [&](const std::string& name) {
            const auto content = base / ("old-" + name);
            fs::create_directory(content);
            std::ofstream(content / ".PKGINFO") << "pkgname = " << name << "\npkgbase = " << name
                << "\npkgver = 0.5-1\npkgdesc = old release\nbuilddate = 1\nsize = 0\narch = any\n";
            const auto archive = base / ("old-" + name + ".pkg.tar");
            assert(run({"bsdtar", "-cf", archive.string(), "-C", content.string(), ".PKGINFO"}, {}, diagnostic) == 0);
            assert(cli({"-U", "--noconfirm", archive.string()}) == 0);
        };
        install_old("tool-user");
        install_old("helper");
        for (const auto& entry : fs::directory_iterator(base / "packages")) fs::remove(entry.path());
        const auto checkouts = base / "upgrade-checkouts";
        fs::create_directories(checkouts / "unrelated");
        std::ofstream(checkouts / "unrelated/notes") << "not pacmkr's to delete\n";
        std::vector<std::string> upgrade{"-Su", "--aur-dir", checkouts.string(), "--noreview", "--noconfirm",
            "--nodeps", "--rmdeps", "--lto=no", "--mold=no", "--polly=no", "--graphite=no"};
        // A held-back package must not be rebuilt as another update's dependency.
        auto held = upgrade;
        held.insert(held.end(), {"--ignore", "helper"});
        assert(cli(held) != 0);
        assert(read(diagnostic).find("'helper' is ignored, but this upgrade needs to rebuild it") != std::string::npos);
        assert(read(diagnostic).find("Skipping AUR updates") != std::string::npos);
        assert(!fs::exists(checkouts / "tool-user"));
        assert(cli({"-R", "--noconfirm", "helper"}) == 0);
        const auto upgraded = cli(upgrade);
        if (upgraded != 0) std::cerr << read(diagnostic);
        assert(upgraded == 0);
        assert(cli({"-Q", "tool-user"}) == 0);
        assert(read(diagnostic).find("tool-user 1-1") != std::string::npos);
        // --rmdeps removes the new build dependency, never anything on disk
        // beyond what the build itself manages.
        assert(cli({"-Q", "helper"}) != 0);
        assert(cli({"-Q", "actual-one"}) == 0);
        assert(read(checkouts / "unrelated/notes") == "not pacmkr's to delete\n");
        assert(fs::is_regular_file(checkouts / "tool-user/PKGBUILD"));
        assert(fs::is_regular_file(checkouts / "helper/PKGBUILD"));
        // Without removal the helper stays, recorded as a dependency.
        assert(cli({"-R", "--noconfirm", "tool-user"}) == 0);
        fs::remove_all(base / "old-tool-user");
        install_old("tool-user");
        for (const auto& entry : fs::directory_iterator(base / "packages")) fs::remove(entry.path());
        std::erase(upgrade, "--rmdeps");
        const auto kept = cli(upgrade);
        if (kept != 0) std::cerr << read(diagnostic);
        assert(kept == 0);
        assert(cli({"-Qdq"}) == 0);
        const auto reasons = read(diagnostic);
        assert(reasons.find("helper\n") != std::string::npos);
        assert(reasons.find("tool-user\n") == std::string::npos);

        const auto binaries = base / "binary-repository";
        fs::create_directories(binaries);
        fs::create_directories(db / "sync");
        const auto publish = [&](const std::string& name) {
            const auto content = base / ("repo-" + name);
            fs::create_directory(content);
            std::ofstream(content / ".PKGINFO") << "pkgname = " << name << "\npkgbase = " << name
                << "\npkgver = 1-1\npkgdesc = repository fixture\nbuilddate = 1\nsize = 0\narch = any\n";
            const auto archive = binaries / (name + "-1-1-any.pkg.tar");
            assert(run({"bsdtar", "-cf", archive.string(), "-C", content.string(), ".PKGINFO"}, {}, diagnostic) == 0);
            assert(run({"repo-add", (binaries / "binary.db.tar.gz").string(), archive.string()}, {}, diagnostic) == 0);
        };
        // The system's copy predates the package the upgrade needs.
        publish("placeholder");
        fs::copy_file(binaries / "binary.db.tar.gz", db / "sync/binary.db");
        fs::last_write_time(db / "sync/binary.db", fs::file_time_type::clock::now() - std::chrono::hours(1));
        publish("repo-only");
        std::ofstream(base / "pacman.conf", std::ios::app)
            << "[binary]\nServer = file://" << binaries.string() << "\n";
        install_old("needs-repo");
        install_old("placeholder");
        for (const auto& entry : fs::directory_iterator(base / "packages")) fs::remove(entry.path());
        upgrade.front() = "-Syu";
        // A refused review skips the AUR updates but still upgrades the system.
        auto unreviewed = upgrade;
        std::erase(unreviewed, "--noreview");
        const auto stale = read(db / "sync/binary.db");
        assert(cli(unreviewed) != 0);
        assert(read(diagnostic).find("AUR review requires a terminal") != std::string::npos);
        assert(read(diagnostic).find("Skipping AUR updates") != std::string::npos);
        assert(read(db / "sync/binary.db") != stale);
        assert(cli({"-Q", "placeholder"}) == 0);
        assert(read(diagnostic).find("placeholder 1-1") != std::string::npos);
        assert(cli({"-Q", "needs-repo"}) == 0);
        assert(read(diagnostic).find("needs-repo 0.5-1") != std::string::npos);
        assert(cli({"-Q", "repo-only"}) != 0);
        const auto fresh = cli(upgrade);
        if (fresh != 0) std::cerr << read(diagnostic);
        assert(fresh == 0);
        assert(cli({"-Q", "needs-repo"}) == 0);
        assert(read(diagnostic).find("needs-repo 1-1") != std::string::npos);
        assert(cli({"-Qdq"}) == 0);
        assert(read(diagnostic).find("repo-only\n") != std::string::npos);

        // "repository/name" and "aur/name" pick between two builds of a name.
        publish("helper");
        fs::copy_file(binaries / "binary.db.tar.gz", db / "sync/binary.db", fs::copy_options::overwrite_existing);
        for (const auto& entry : fs::directory_iterator(base / "packages")) fs::remove(entry.path());
        assert(cli({"-R", "--noconfirm", "helper"}) == 0);
        const auto install_from = [&](const std::string& target) {
            const auto status = cli({"-S", "--aur-dir", checkouts.string(), "--noreview", "--noconfirm",
                "--nodeps", "--force", "--lto=no", "--mold=no", "--polly=no", "--graphite=no", target});
            if (status != 0) std::cerr << read(diagnostic);
            assert(status == 0);
            assert(cli({"-Qlq", "helper"}) == 0);
            return read(diagnostic).find("/usr/share/helper/file") != std::string::npos;
        };
        assert(!install_from("binary/helper"));
        assert(install_from("aur/helper"));
    }
    server.stop();
    serving.join();
    fs::remove_all(base);
    std::cout << "CLI provider selection, actual split members and build-only roots verified\n";
}
