#include "pacmkr/build/build.h"
#include "pacmkr/build/privileges.h"
#include "pacmkr/build/scheduler.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/build/provenance.h"
#include "pacmkr/build/checkpoint.h"
#include "pacmkr/build/chroot.h"
#include "pacmkr/backend/devel.h"
#include "pacmkr/core/process.h"
#include <set>
#include "pacmkr/core/optimize.h"
#include "pacmkr/core/disk.h"
#include "pacmkr/core/error.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/dep_graph.h"
#include "pacmkr/app/terminal.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <charconv>
#include <sys/wait.h>
#include <unistd.h>
#include <json.hpp>

namespace pacmkr::build {

namespace fs = std::filesystem;

namespace {

bool check_tool(const std::string& name) {
    return optimize::find_tool(name).has_value();
}

bool valid_environment_name(const std::string& name) {
    if (name.empty() || (!std::isalpha(static_cast<unsigned char>(name.front())) &&
                         name.front() != '_')) return false;
    return std::all_of(name.begin() + 1, name.end(), [](unsigned char character) {
        return std::isalnum(character) != 0 || character == '_';
    });
}

void apply_build_environment(const cli::Cli& cli, const config::Config& config) {
    for (const auto& assignment : cli.extra_env) {
        const auto separator = assignment.find('=');
        if (separator == std::string::npos) continue;
        const auto name = assignment.substr(0, separator);
        if (!valid_environment_name(name))
            throw package_error("invalid build environment variable: " + name);
        if (setenv(name.c_str(), assignment.substr(separator + 1).c_str(), 1) != 0)
            throw package_error("cannot set build environment variable: " + name);
    }
    // Leave makepkg.conf defaults in control unless pacmkr overrides them.
    if (config.pkgdest != "." && !config.pkgdest.empty() && !std::getenv("PKGDEST"))
        setenv("PKGDEST", fs::absolute(config.pkgdest).c_str(), 1);
}

int install_archives_impl(const std::vector<std::string>& archives, const cli::Cli& cli) {
    const auto record_installed = [&] {
        if (getuid() == 0 || geteuid() == 0) return; // Privileged children do not own user tracking state.
        try { provenance::installed(archives); }
        catch (const std::exception& e) {
            std::cerr << "warning: installed packages but could not record source revisions: " << e.what() << '\n';
        }
    };
    if (geteuid() == 0 || !alpm::uses_system_root()) {
        const auto status = alpm::install_files(archives, cli.noconfirm,
            {cli.dependency_packages.begin(), cli.dependency_packages.end()});
        if (status == 0) record_installed();
        return status;
    }
    // A user build stays unprivileged; elevate only the finished transaction.
    const auto executable = fs::read_symlink("/proc/self/exe");
    std::vector<std::string> command{"sudo", "--", executable.string(), "-U"};
    if (cli.noconfirm) command.push_back("--noconfirm");
    if (!cli.config.empty()) {
        command.push_back("--config");
        command.push_back(fs::absolute(cli.config).string());
    }
    for (const auto& name : cli.dependency_packages) {
        command.push_back("--dependency-package");
        command.push_back(name);
    }
    command.push_back("--");
    command.insert(command.end(), archives.begin(), archives.end());
    std::cout.flush();
    std::cerr.flush();
    const auto child = fork();
    if (child < 0) throw package_error("cannot start privileged package installation");
    if (child == 0) {
        std::vector<char*> argv;
        for (auto& argument : command) argv.push_back(argument.data());
        argv.push_back(nullptr);
        execvp("sudo", argv.data());
        _exit(127);
    }
    process::Child installer{child};
    const int result = installer.wait().value_or(1);
    if (result == 0) {
        alpm::reload();
        record_installed();
    }
    return result;
}

} // anonymous

int install_archives(const std::vector<std::string>& archives, const cli::Cli& cli) {
    return install_archives_impl(archives, cli);
}

std::vector<std::string> package_archives(const fs::path& source, const cli::Cli& cli,
                                        const config::Config& config) {
    require_unprivileged();
    if (!cli.chroot.empty()) return chroot::archives(cli, source);
    const auto path = fs::absolute(source);
    int descriptors[2];
    if (process::pipe_cloexec(descriptors) != 0) throw package_error("cannot create package-list pipe");
    std::optional<process::Child> child_process;
    process::FileDescriptor reader{descriptors[0]}, writer{descriptors[1]};
    std::cout.flush();
    std::cerr.flush();
    const auto child = fork();
    if (child < 0) {
        throw package_error("cannot start package-list query");
    }
    if (child == 0) {
        reader.reset();
        if (dup2(descriptors[1], STDOUT_FILENO) < 0 || chdir(path.parent_path().c_str()) != 0) _exit(127);
        writer.reset();
        try { apply_build_environment(cli, config); }
        catch (...) { _exit(1); }
        execlp("makepkg", "makepkg", "--packagelist", "--nocolor", "-p", path.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    child_process.emplace(child);
    writer.reset();
    std::string output;
    char buffer[4096];
    bool failed = false;
    for (;;) {
        const auto n = read(descriptors[0], buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { failed |= n < 0; break; }
        if (output.size() + static_cast<std::size_t>(n) > 1024 * 1024) failed = true;
        else output.append(buffer, static_cast<std::size_t>(n));
    }
    reader.reset();
    const auto result = child_process->wait();
    if (failed || !result || *result != 0)
        throw package_error("makepkg --packagelist failed for " + path.string());
    std::vector<std::string> archives;
    std::set<fs::path> seen;
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        if (line.empty()) continue;
        if (line.find('\0') != std::string::npos) throw package_error("invalid NUL byte in makepkg --packagelist output");
        const auto reported = fs::path(line).is_absolute() ? fs::path(line) : path.parent_path() / line;
        if (!fs::is_regular_file(reported)) throw package_error("missing built archive: " + reported.string());
        const auto resolved = fs::canonical(reported);
        auto archive = reported.lexically_normal();
        // Lexical removal of '..' can select a different file after a symlink.
        // Return a resolved path in that case so later consumers stay correct.
        if (std::find(reported.begin(), reported.end(), fs::path{".."}) != reported.end()) archive = resolved;
        if (seen.insert(resolved).second) archives.push_back(archive.string());
    }
    if (archives.empty()) throw package_error("makepkg produced no package archives for " + path.string());
    return archives;
}

void check_requirements() {
    static const char* tools[] = {"bash", "fakeroot", "bsdtar", "zstd", "sha256sum"};
    for (auto* tool : tools) {
        if (!check_tool(tool)) {
            throw missing_tool_error(tool);
        }
    }
}

BuildOrchestrator::BuildOrchestrator(const cli::Cli& cli, const config::Config& config,
                                      pkgbuild::Pkgbuild pkgbuild, std::string dependency_snapshot)
    : cli(cli), config(config), pkgbuild(std::move(pkgbuild)), dependency_snapshot_(std::move(dependency_snapshot)) {}

int BuildOrchestrator::run() {
    require_unprivileged();
    try {
        const int result = run_build();
        record_event("finished", {}, result);
        return result;
    } catch (const std::exception& e) {
        if (!log_dir_.empty()) record_event("failed", e.what(), 1);
        throw;
    }
}

void BuildOrchestrator::record_event(const std::string& type, const std::string& text, int exit_code) {
    if (log_dir_.empty()) return;
    nlohmann::json event{{"event", type}, {"sequence", event_sequence_++},
        {"build_id", log_dir_.filename().string()}, {"pkgbase", pkgbuild.pkgbase()},
        {"pid", getpid()}, {"uid", getuid()},
        {"timestamp_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()}};
    if (!text.empty()) event["text"] = text;
    if (exit_code >= 0) event["exit_code"] = exit_code;
    std::ofstream output(log_dir_ / "events.jsonl", std::ios::app);
    output << event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    output.flush();
    if (!output) throw package_error("cannot write build events: " + log_dir_.string());
}

int BuildOrchestrator::run_build() {
    auto workdir = std::filesystem::current_path();

    // ─── Start build timer ───────────────────────────────────────
    auto build_start = std::chrono::steady_clock::now();

    // ─── Set up build log directory ──────────────────────────────
    namespace fs = std::filesystem;
    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    const fs::path cache_base = xdg_cache ? fs::path(xdg_cache) / "pacmkr"
        : (home ? fs::path(home) / ".cache" / "pacmkr"
                : fs::temp_directory_path() / "pacmkr");
    const fs::path logs_dir = cache_base / "logs";
    const std::string ts = pkgbuild.pkgbase() + "-" +
        std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()) + "-" +
        std::to_string(getpid()) + "-" +
        std::to_string(build_start.time_since_epoch().count());
    log_dir_ = logs_dir / ts;
    fs::create_directories(log_dir_);
    record_event("started");

    // Write a build manifest (metadata for log reconstruction)
    {
        std::ofstream meta(log_dir_ / "manifest.json");
        if (meta) {
            meta << nlohmann::json{{"pkgbase", pkgbuild.pkgbase()},
                {"version", pkgbuild.full_version()}, {"build_id", ts}, {"pid", getpid()},
                {"uid", getuid()}, {"workdir", workdir.string()},
                {"timestamp", std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()},
                {"compiler", cli.cc ? (*cli.cc == cli::Compiler::Clang ? "clang" : "gcc") : "auto"}}.dump(2) << '\n';
        }
    }

    terminal::section("Build: " + pkgbuild.pkgbase());
    terminal::kv("Build log", (log_dir_ / "makepkg.log").string());

    // ─── Sync missing build dependencies (makedepends/checkdepends) ─
    if (cli.syncdeps && cli.chroot.empty()) {
        terminal::info("Syncing build dependencies...");
        auto dependencies = pkgbuild.depends;
        dependencies.insert(dependencies.end(), pkgbuild.makedepends.begin(), pkgbuild.makedepends.end());
        const int rc = alpm::install_sync_packages(dependencies,
            cli.nocheck ? std::vector<std::string>{} : pkgbuild.checkdepends, cli.noconfirm);
        if (rc != 0) {
            std::cerr << "error: failed to sync build dependencies\n";
            return rc;
        }
    }

    if (cli.reuse && dependency_snapshot_.empty()) dependency_snapshot_ = alpm::build_environment_snapshot();
    const auto identity = artifact_cache::identify(pkgbuild, cli, config, dependency_snapshot_);
    if (cli.reuse && !identity) terminal::detail("Archive reuse unavailable for this build; running makepkg");

    // ─── Delegate to makepkg ─────────────────────────────────────
    // All source acquisition, checksum verification, prepare/build/check/
    // package functions, and archive creation are handled by the real
    // makepkg. We only inject our optimization flags and collect post-
    // build results.
    std::vector<std::string> args;
    
    // Determine PKGBUILD path
    const auto pkgbuild_path = pkgbuild.source_path.empty()
        ? (cli.packagefile.empty() ? "PKGBUILD" : cli.packagefile.string())
        : pkgbuild.source_path.string();

    // Build makepkg command line from CLI flags
    if (cli.cleanbuild || identity) args.push_back("-C");
    if (cli.clean)       args.push_back("-c");
    if (cli.nodeps)      args.push_back("--nodeps");
    if (cli.noconfirm)   args.push_back("--noconfirm");
    if (cli.ignorearch)  args.push_back("--ignorearch");
    if (cli.log)         args.push_back("--log");
    if (cli.nobuild)     args.push_back("-o");
    if (cli.noextract)   args.push_back("-e");
    if (cli.noprepare)   args.push_back("--noprepare");
    if (cli.nocheck)     args.push_back("--nocheck");
    if (cli.check)       args.push_back("--check");
    // Sync plans rebuild selected AUR packages even when an earlier attempt
    // left archives behind. Only the validated cache above may skip a build.
    if (cli.force || identity || cli.operation == cli::Cli::Op::Sync) args.push_back("-f");
    if (cli.holdver)     args.push_back("--holdver");
    if (cli.noarchive)   args.push_back("--noarchive");
    if (cli.sign && !cli.nosign) {
        args.push_back("--sign");
        if (cli.key) args.push_back("--key");
        if (cli.key) args.push_back(*cli.key);
    }
    if (cli.nosign)      args.push_back("--nosign");
    if (cli.skipchecksums) args.push_back("--skipchecksums");
    if (cli.skipinteg)   args.push_back("--skipinteg");
    if (cli.skippgpcheck) args.push_back("--skippgpcheck");
    if (cli.verifysource) args.push_back("--verifysource");
    
    // Add PKGBUILD path as last argument
    args.push_back("-p");
    args.push_back(pkgbuild_path);

    // Execute makepkg and capture output to log file
    const auto log_file = log_dir_ / "makepkg.log";
    bool reused = false;
    if (identity && !cli.force && !cli.cleanbuild) {
        if (const auto cached = artifact_cache::lookup(*identity)) {
            try { reused = package_archives(pkgbuild.source_path, cli, config) == *cached; }
            catch (const package_error&) { /* Missing/mismatched outputs must be rebuilt. */ }
        }
    }
    if (reused) {
        std::ofstream(log_file) << "";
        record_event("reused", identity->fingerprint);
        terminal::info("Reusing validated archives for " + pkgbuild.pkgbase());
    } else if (identity) {
        // A failed rebuild must not revive a previous successful manifest.
        artifact_cache::invalidate(*identity);
    }
    const int exit_code = reused ? 0 : execute_makepkg(args, log_file);
    
    if (exit_code != 0) {
        terminal::error("Build failed for " + pkgbuild.pkgbase() +
                        " (exit " + std::to_string(exit_code) + ")");
        terminal::detail("Full build log: " + log_file.string());
        return exit_code;
    }

    std::string source_info;
    for (const auto& source : pkgbuild.source) source_info += "source = " + source + "\n";
    if (!devel::parse_git_sources(source_info).empty() && !cli.nobuild && !cli.noarchive && !cli.verifysource) {
        const auto archives = package_archives(pkgbuild.source_path, cli, config);
        if (!provenance::publish(log_dir_, archives))
            std::cerr << "warning: source revisions could not be verified; development tracking remains unknown\n";
    }

    if (identity && !reused) {
        // Decline reuse if the recipe/config/tools changed while it built.
        const auto after = artifact_cache::identify(pkgbuild, cli, config, dependency_snapshot_);
        if (after && after->fingerprint == identity->fingerprint) {
            const auto archives = package_archives(pkgbuild.source_path, cli, config);
            if (!artifact_cache::record(*identity, archives))
                std::cerr << "warning: could not record reusable archives\n";
        }
    }

    // Building and installation are separate: only the parent owns libalpm.
    if (cli.install && !cli.nobuild && !cli.noarchive && !cli.verifysource) {
        const auto archives = package_archives(pkgbuild.source_path, cli, config);
        if (archives.empty()) throw package_error("makepkg produced no package archives");
        const int rc = install_archives(archives, cli);
        if (rc != 0) return rc;
    }

    // ─── Report build timing ─────────────────────────────────────
    auto build_end = std::chrono::steady_clock::now();
    total_duration_ = std::chrono::duration_cast<std::chrono::milliseconds>(build_end - build_start);
    
    terminal::success(std::string(reused ? "Reused archives for " : "Built ") + pkgbuild.pkgbase() + " in " +
                      terminal::format_duration(total_duration_.count() / 1000.0));
    return 0;
}

int BuildOrchestrator::execute_makepkg(const std::vector<std::string>& args,
                                        const std::filesystem::path& log_file) {
    // Build full command: makepkg [flags] PKGBUILD
    std::vector<std::string> cmd = {"makepkg"};
    cmd.insert(cmd.end(), args.begin(), args.end());
    cmd.push_back("--log");  // Enable makepkg's own logging to stderr
    cmd.push_back("--nocolor");
    std::optional<chroot::Invocation> chroot_build;
    if (!cli.chroot.empty()) {
        chroot_build = chroot::prepare(cli, config, pkgbuild, log_dir_, args);
        cmd = chroot_build->command;
    }

    // Open log file for writing
    std::ofstream log_out(log_file, std::ios::trunc);
    if (!log_out) {
        throw package_error("cannot open log file: " + log_file.string());
    }
    std::string source_info;
    for (const auto& source : pkgbuild.source) source_info += "source = " + source + "\n";
    std::optional<fs::path> library;
    if (cli.chroot.empty() && !devel::parse_git_sources(source_info).empty()) {
        const auto* configured = std::getenv("MAKEPKG_LIBRARY");
        library = provenance::prepare(log_dir_, configured && *configured ? configured : "/usr/share/makepkg");
    }

    // Create pipe for capturing makepkg output
    int pipefd[2];
    if (process::pipe_cloexec(pipefd) < 0) {
        throw package_error("cannot create pipe for makepkg output");
    }
    std::optional<process::Child> child_process;
    process::FileDescriptor reader{pipefd[0]}, writer{pipefd[1]};

    const pid_t child = fork();
    if (child < 0) {
        throw package_error("cannot create makepkg process");
    }

    if (child == 0) {
        try {
            if (chroot_build) {
                unsetenv("BASH_ENV"); unsetenv("ENV"); unsetenv("CDPATH");
                for (const auto& [name, value] : chroot_build->environment)
                    if (setenv(name.c_str(), value.c_str(), 1) != 0) _exit(127);
                fs::current_path(chroot_build->directory);
            } else setup_environment();
        }
        catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << '\n';
            _exit(1);
        }
        if (library) {
            setenv("MAKEPKG_LIBRARY", library->c_str(), 1);
            setenv("PACMKR_SOURCE_RECEIPT", (fs::absolute(log_dir_) / "sources").c_str(), 1);
        }
        std::cout.flush();
        std::cerr.flush();
        // Child: redirect stdout/stderr to log file and pipe

        reader.reset();
        if (dup2(writer.get(), STDOUT_FILENO) < 0 || dup2(writer.get(), STDERR_FILENO) < 0) _exit(127);
        writer.reset();

        // Build argv
        std::vector<char*> argv;
        for (const auto& arg : cmd) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);

        execvp(cmd.front().c_str(), argv.data());
        _exit(127);
    }

    // Parent: read from pipe and write to log file
    child_process.emplace(child);
    writer.reset();
    terminal::info("Running " + cmd.front() + " for " + pkgbuild.pkgbase());
    bool needs_newline = false;
    bool read_failed = false;
    {
        char buf[8192];
        ssize_t n;
        while (true) {
            n = read(reader.get(), buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                read_failed = n < 0;
                break;
            }
            needs_newline = buf[n - 1] != '\n';
            log_out.write(buf, static_cast<std::streamsize>(n));
            log_out.flush();
            record_event("output", std::string(buf, static_cast<std::size_t>(n)));
            terminal::output(std::string_view(buf, static_cast<std::size_t>(n)));
        }
    }
    reader.reset();
    if (needs_newline) terminal::output("\n");

    // Wait for child
    const auto result = child_process->wait();
    if (!result || read_failed || !log_out)
        throw package_error("cannot capture build output: " + log_file.string());
    if (*result == 0 && chroot_build) chroot::publish(*chroot_build, cli);
    return *result;
}

void BuildOrchestrator::setup_environment() {
    apply_build_environment(cli, config);

    auto opt = optimize::OptConfig::from_cli(cli);
    opt.apply_compiler_env();

    auto baseline = [&](char const* name, std::string const& configured) {
        if (auto const* value = std::getenv(name)) return std::string(value);
        return configured;
    };
    auto [cflags, cxxflags, ldflags] = opt.apply_flags_to(
        baseline("CFLAGS", config.cflags), baseline("CXXFLAGS", config.cxxflags),
        baseline("LDFLAGS", config.ldflags));
    setenv("CFLAGS", cflags.c_str(), 1);
    setenv("CXXFLAGS", cxxflags.c_str(), 1);
    setenv("LDFLAGS", ldflags.c_str(), 1);

    // Apply --mflags as MAKEFLAGS for the package's underlying build tool.
    if (!cli.mflags.empty()) {
        std::ostringstream mflags_env;
        for (size_t i = 0; i < cli.mflags.size(); ++i) {
            if (i > 0) mflags_env << " ";
            mflags_env << cli.mflags[i];
        }
        setenv("MAKEFLAGS", mflags_env.str().c_str(), 1);
        terminal::info("Makeflags: " + mflags_env.str());
    } else if (std::getenv("MAKEFLAGS") == nullptr && !config.makeflags.empty()) {
        auto makeflags = config.makeflags;
        auto const marker = makeflags.find("$(nproc)");
        if (marker != std::string::npos)
            makeflags.replace(marker, 8, std::to_string(std::max(1u, std::thread::hardware_concurrency())));
        setenv("MAKEFLAGS", makeflags.c_str(), 1);
        terminal::info("Makeflags: " + makeflags);
    } else if (std::getenv("MAKEFLAGS") == nullptr) {
        // Default aggressive parallelism: -j for CPU count, -l for load limit.
        // Uses hardware_concurrency() with a floor of 2 to avoid spawning
        // trivially-parallel builds on single-core machines.
        const unsigned int nproc = std::max(2u, std::thread::hardware_concurrency());
        const std::string default_mflags = "-j" + std::to_string(nproc) + " -l" + std::to_string(nproc);
        setenv("MAKEFLAGS", default_mflags.c_str(), 1);
        terminal::info("Makeflags: " + default_mflags + " (default)");
    }

    terminal::info("Compiler: " + std::string(opt.compiler == cli::Compiler::Gcc ? "gcc" : "clang"));
    terminal::info("Optimizations: " + opt.summary());
    if (!cflags.empty())   terminal::info("CFLAGS: " + cflags);
    if (!cxxflags.empty()) terminal::info("CXXFLAGS: " + cxxflags);
    if (!ldflags.empty())  terminal::info("LDFLAGS: " + ldflags);
}

// ─── Parallel Build Support ──────────────────────────────────────────

int run_parallel_builds(const std::vector<std::string>& package_dirs,
                        const cli::Cli& base_cli, const config::Config& config,
                        int max_jobs, const std::vector<std::string>& build_only_dirs,
                        checkpoint::Session* checkpoint,
                        std::map<std::string, std::vector<std::string>>* built_archives) {
    if (package_dirs.empty()) return 0;
    require_unprivileged();

    std::vector<std::filesystem::path> directories;
    std::set<std::filesystem::path> seen;
    struct Results {
        fs::path directory;
        ~Results() { if (!directory.empty()) { std::error_code error; fs::remove_all(directory, error); } }
    } results;
    std::map<fs::path, cli::Cli> directory_options;
    if (!base_cli.chroot.empty()) {
        chroot::validate(base_cli);
        auto pattern = (fs::temp_directory_path() / "pacmkr-chroot-results-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw package_error("cannot create chroot result channels");
        results.directory = pattern;
    }
    const auto recipe_path = [&](const fs::path& directory) {
        return base_cli.packagefile.empty() ? directory / "PKGBUILD" : fs::absolute(base_cli.packagefile);
    };
    if (checkpoint && base_cli.syncdeps && base_cli.chroot.empty()) checkpoint->begin_sync();
    for (const auto& dir : package_dirs) {
        const auto absolute = std::filesystem::canonical(dir);
        if (!seen.insert(absolute).second) continue;
        directories.push_back(absolute);
        auto options = base_cli;
        if (!options.chroot.empty()) options.chroot_manifest = results.directory / (artifact_cache::sha256_text(absolute.string()) + ".json");
        directory_options.emplace(absolute, std::move(options));
        // Repository dependencies must be installed serially before workers run.
        if (base_cli.syncdeps && base_cli.chroot.empty() && (!checkpoint || !checkpoint->built(absolute))) {
            const auto metadata = pkgbuild::Pkgbuild::parse(recipe_path(absolute));
            auto dependencies = metadata.depends;
            dependencies.insert(dependencies.end(), metadata.makedepends.begin(), metadata.makedepends.end());
            const int rc = alpm::install_sync_packages(dependencies,
                base_cli.nocheck ? std::vector<std::string>{} : metadata.checkdepends,
                base_cli.noconfirm);
            if (rc != 0) {
                if (checkpoint) checkpoint->end_sync(rc);
                return rc;
            }
        }
    }
    if (checkpoint && base_cli.syncdeps && base_cli.chroot.empty()) checkpoint->end_sync(0);
    std::string configured_flags;
    if (!base_cli.mflags.empty()) {
        for (const auto& flag : base_cli.mflags) configured_flags += flag + " ";
    } else if (const auto* flags = std::getenv("MAKEFLAGS")) configured_flags = flags;
    else configured_flags = config.makeflags;
    unsigned int cpu_budget = 0;
    std::istringstream flags(configured_flags);
    for (std::string flag; flags >> flag;) {
        std::string count;
        if (flag == "-j" || flag == "--jobs") { if (!(flags >> count)) break; }
        else if (flag.starts_with("-j")) count = flag.substr(2);
        else if (flag.starts_with("--jobs=")) count = flag.substr(7);
        if (count.empty()) continue;
        unsigned int parsed{};
        const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), parsed);
        if (error == std::errc{} && end == count.data() + count.size() && parsed > 0) cpu_budget = parsed;
    }
    const auto dependency_snapshot = base_cli.reuse ? alpm::build_environment_snapshot() : std::string{};
    std::vector<fs::path> pending;
    for (const auto& directory : directories) {
        if (!checkpoint || !checkpoint->built(directory)) pending.push_back(directory);
        else terminal::info("Resuming verified archives for " + directory.filename().string());
    }
    if (!base_cli.chroot.empty() && !pending.empty()) {
        if (const auto status = chroot::authorize(); status != 0) return status;
    }
    const auto hardware = std::max(1u, std::thread::hardware_concurrency());
    const auto cpus = cpu_budget ? std::min(cpu_budget, hardware) : hardware;
    const auto original_slots = std::min({directories.size(), static_cast<std::size_t>(std::max(1, max_jobs)), static_cast<std::size_t>(cpus)});
    const auto original_threads = std::max(1u, cpus / static_cast<unsigned int>(original_slots));
    const int result = run_jobs(pending, max_jobs, [&](const auto& directory, unsigned int threads) {
        cli::Cli worker = directory_options.at(directory);
        worker.install = false;
        worker.syncdeps = false;
        if (checkpoint) {
            // Unfinished units may contain partial makepkg outputs. Completed
            // units were verified before filtering and never enter this path.
            worker.force = true;
            worker.cleanbuild = true;
            threads = original_threads;
        }
        // Compiler jobs share one CPU budget across concurrent package builds.
        std::vector<std::string> flags;
        for (std::size_t i = 0; i < worker.mflags.size(); ++i) {
            const auto& flag = worker.mflags[i];
            if (flag.starts_with("-j") || flag.starts_with("-l") || flag == "--jobs" || flag.starts_with("--jobs=") ||
                flag == "--load-average" || flag.starts_with("--load-average=")) {
                if ((flag == "-j" || flag == "-l" || flag == "--jobs" || flag == "--load-average") && i + 1 < worker.mflags.size() &&
                    !worker.mflags[i + 1].empty() && std::isdigit(static_cast<unsigned char>(worker.mflags[i + 1][0]))) ++i;
                continue;
            }
            flags.push_back(flag);
        }
        flags.push_back("-j" + std::to_string(threads));
        worker.mflags = std::move(flags);
        BuildOrchestrator orchestrator{worker, config, pkgbuild::Pkgbuild::parse(recipe_path(directory)), dependency_snapshot};
        return orchestrator.run();
    }, cpu_budget, true, [&](const auto& directory, int status) {
        if (checkpoint && status == 0) checkpoint->record_build(directory, package_archives(recipe_path(directory), directory_options.at(directory), config));
    });
    if (result != 0 || base_cli.nobuild || base_cli.noarchive || base_cli.verifysource)
        return result;
    if (!base_cli.install && !built_archives) return 0;
    std::vector<std::string> archives;
    std::set<fs::path> excluded;
    for (const auto& directory : build_only_dirs) excluded.insert(fs::canonical(directory));
    for (const auto& directory : directories) {
        const auto outputs = checkpoint ? checkpoint->archives(directory) : package_archives(recipe_path(directory), directory_options.at(directory), config);
        if (built_archives) (*built_archives)[directory.string()] = outputs;
        if (excluded.contains(directory)) continue;
        archives.insert(archives.end(), outputs.begin(), outputs.end());
    }
    if (!base_cli.install) return 0;
    if (archives.empty() && excluded.size() == directories.size()) return 0;
    if (archives.empty()) throw package_error("makepkg produced no package archives");
    terminal::section("Installing " + std::to_string(archives.size()) + " built package(s)");
    if (checkpoint) checkpoint->begin_install(archives);
    const auto status = install_archives(archives, base_cli);
    if (checkpoint) checkpoint->end_install(status);
    return status;
}

int run_build_plan(const std::map<std::string, std::vector<std::string>>& dependencies,
                   const std::map<std::string, std::string>& directories,
                   const cli::Cli& cli, const config::Config& config, int max_jobs,
                   const std::vector<std::string>& build_only_targets) {
    std::map<std::string, std::string> groups;
    for (const auto& [name, edges] : dependencies) {
        (void)edges;
        groups[name] = fs::canonical(directories.at(name)).string();
    }
    const auto schedule = dep_graph::schedule_grouped(dependencies, groups);
    std::vector<std::string> build_only;
    for (const auto& name : build_only_targets) build_only.push_back(groups.at(name));
    auto options = cli;
    options.install = cli.chroot.empty() || build_only_targets.empty() || cli.install;
    options.build_jobs = static_cast<unsigned int>(std::max(1, max_jobs));
    if (!options.packagefile.empty()) options.packagefile = fs::absolute(options.packagefile);
    std::unique_ptr<checkpoint::Session> checkpoint;
    if (!options.checkpoint.empty() || !options.resume.empty())
        checkpoint = std::make_unique<checkpoint::Session>(checkpoint::Plan{dependencies, groups, build_only_targets}, options, config);
    if (checkpoint && checkpoint->complete()) return 0;
    std::map<std::string, std::vector<std::string>> chroot_outputs;
    std::map<std::string, std::string> dependency_hashes;
    for (const auto& path : options.chroot_packages) dependency_hashes[path] = artifact_cache::sha256_file(path);
    for (const auto& stage : schedule.stages) {
        if (checkpoint && checkpoint->completed_stage(stage.level)) {
            if (!options.chroot.empty())
                for (const auto& directory : stage.packages) chroot_outputs[directory] = checkpoint->archives(directory);
        } else {
        if (checkpoint) checkpoint->begin_stage(stage.level);
        std::vector<std::string> excluded;
        for (const auto& directory : stage.packages)
            if (std::find(build_only.begin(), build_only.end(), directory) != build_only.end())
                excluded.push_back(directory);
        auto stage_options = options;
        if (!options.chroot.empty()) {
            stage_options.install = false;
            for (const auto& [path, hash] : dependency_hashes)
                if (artifact_cache::sha256_file(path) != hash) throw package_error("chroot dependency archive changed between stages");
        }
        if (const auto status = run_parallel_builds(stage.packages, stage_options, config, max_jobs, excluded, checkpoint.get(),
            options.chroot.empty() ? nullptr : &chroot_outputs); status != 0) {
            if (checkpoint) checkpoint->finish(status);
            return status;
        }
        if (checkpoint) checkpoint->end_stage(stage.level);
        }
        if (!options.chroot.empty()) {
            for (const auto& directory : stage.packages)
                for (const auto& path : chroot_outputs.at(directory)) {
                    dependency_hashes[path] = artifact_cache::sha256_file(path);
                    if (std::find(options.chroot_packages.begin(), options.chroot_packages.end(), path) == options.chroot_packages.end())
                        options.chroot_packages.push_back(path);
                }
        }
    }
    if (!options.chroot.empty() && options.install) {
        std::vector<std::string> archives;
        for (const auto& [directory, outputs] : chroot_outputs) {
            if (std::find(build_only.begin(), build_only.end(), directory) != build_only.end()) continue;
            archives.insert(archives.end(), outputs.begin(), outputs.end());
        }
        if (!archives.empty()) {
            if (checkpoint) checkpoint->begin_install(archives);
            const auto status = install_archives(archives, options);
            if (checkpoint) checkpoint->end_install(status);
            if (status != 0) { if (checkpoint) checkpoint->finish(status); return status; }
        }
    }
    if (checkpoint) checkpoint->finish(0);
    return 0;
}

} // namespace pacmkr::build
