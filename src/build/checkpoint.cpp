#include "pacmkr/build/checkpoint.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/build/pkgbuild.h"
#include "pacmkr/build/privileges.h"
#include "pacmkr/build/chroot.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/optimize.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/file_io.h"
#include "pacmkr/app/terminal.h"
#include <json.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>

namespace pacmkr::build::checkpoint {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;
using artifact_cache::sha256_file;
using artifact_cache::sha256_text;

// Store effective options, rather than reapplying mutable user defaults on
// resume. Environment assignments remain private in the mode-0600 checkpoint.
#define BUILD_OPTIONS(X) X(log) X(nodeps) X(syncdeps) X(nocheck) X(check) X(cleanbuild) X(clean) \
    X(force) X(reuse) X(build_jobs) X(fetch_jobs) X(install) X(skipchecksums) X(skipinteg) \
    X(skippgpcheck) X(sign) X(nosign) X(ignorearch) X(holdver) X(noconfirm) \
    X(graphite) X(polly) X(lto) X(mold) X(mflags) X(extra_env) X(no_review)
#define CONFIG_VALUES(X) X(cflags) X(cxxflags) X(ldflags) X(makeflags) X(packager) \
    X(buildenv) X(options) X(validpgpkeys)
#define CONFIG_PATHS(X) X(pkgdest) X(srcdest) X(srcpkgdest) X(logdest) X(builddir)

json options_json(const cli::Cli& options) {
    json result = json::object();
#define SAVE(name) result[#name] = options.name;
    BUILD_OPTIONS(SAVE)
#undef SAVE
    result["compiler"] = options.cc ? static_cast<int>(*options.cc) : -1;
    result["key"] = options.key ? json(*options.key) : json(nullptr);
    result["packagefile"] = options.packagefile.string();
    result["config"] = options.config.empty() ? "" : fs::absolute(options.config).string();
    result["chroot"] = options.chroot.string();
    result["chroot_packages"] = options.chroot_packages;
    result["dependency_packages"] = options.dependency_packages;
    return result;
}
cli::Cli options_from(const json& data) {
    cli::Cli result;
#define LOAD(name) data.at(#name).get_to(result.name);
    BUILD_OPTIONS(LOAD)
#undef LOAD
    const auto compiler = data.at("compiler").get<int>();
    if (compiler < -1 || compiler > 1) throw package_error("invalid checkpoint compiler");
    if (compiler >= 0) result.cc = static_cast<cli::Compiler>(compiler);
    for (const auto mode : {result.graphite, result.polly, result.lto, result.mold})
        if (static_cast<int>(mode) < 0 || static_cast<int>(mode) > 2)
            throw package_error("invalid checkpoint optimization mode");
    if (!data.at("key").is_null()) result.key = data.at("key").get<std::string>();
    result.packagefile = data.at("packagefile").get<std::string>();
    result.config = data.at("config").get<std::string>();
    result.chroot = data.at("chroot").get<std::string>();
    result.chroot_packages = data.at("chroot_packages").get<std::vector<std::string>>();
    result.dependency_packages = data.at("dependency_packages").get<std::vector<std::string>>();
    return result;
}
json config_json(const config::Config& config) {
    json result = json::object();
#define SAVE(name) result[#name] = config.name;
    CONFIG_VALUES(SAVE)
#undef SAVE
#define SAVE(name) result[#name] = config.name.string();
    CONFIG_PATHS(SAVE)
#undef SAVE
    return result;
}
config::Config config_from(const json& data) {
    config::Config result;
#define LOAD(name) data.at(#name).get_to(result.name);
    CONFIG_VALUES(LOAD)
#undef LOAD
#define LOAD(name) result.name = data.at(#name).get<std::string>();
    CONFIG_PATHS(LOAD)
#undef LOAD
    return result;
}
#undef BUILD_OPTIONS
#undef CONFIG_VALUES
#undef CONFIG_PATHS

json plan_json(const Plan& plan) {
    return {{"dependencies", plan.dependencies}, {"directories", plan.directories}, {"build_only", plan.build_only}};
}
Plan plan_from(const json& data) {
    return {data.at("dependencies").get<decltype(Plan::dependencies)>(),
            data.at("directories").get<decltype(Plan::directories)>(),
            data.at("build_only").get<decltype(Plan::build_only)>()};
}

void private_file(int descriptor) {
    struct stat status{};
    if (descriptor < 0 || fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != getuid() || status.st_nlink != 1 || (status.st_mode & 0077))
        throw package_error("checkpoint must be a private, user-owned regular file");
}
json read_json(const fs::path& path) {
    if (path.empty() || path.native().find('\0') != std::string::npos)
        throw package_error("invalid checkpoint path");
    process::FileDescriptor input{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
    private_file(input.get());
    std::string text;
    std::array<char, 8192> bytes;
    for (;;) {
        const auto count = ::read(input.get(), bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw package_error("cannot read checkpoint");
        if (count == 0) break;
        text.append(bytes.data(), static_cast<std::size_t>(count));
        if (text.size() > 16 * 1024 * 1024) throw package_error("checkpoint exceeds 16 MiB");
    }
    auto data = json::parse(text);
    if (data.at("format") != 1 || data.at("uid") != getuid()) throw package_error("unsupported checkpoint format or owner");
    const auto digest = data.at("sha256").get<std::string>();
    data.erase("sha256");
    if (digest != sha256_text(data.dump())) throw package_error("checkpoint contents are corrupt");
    return data;
}
void save_json(const fs::path& path, const json& data) {
    auto pattern = path.string() + ".tmp.XXXXXX";
    process::FileDescriptor output{mkostemp(pattern.data(), O_CLOEXEC)};
    if (output.get() < 0) throw package_error("cannot create checkpoint temporary file");
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { (void)::unlink(path.c_str()); }
    } cleanup{pattern};
    auto checked = data;
    checked["sha256"] = sha256_text(data.dump());
    const auto text = checked.dump(2) + '\n';
    if (text.size() > 16 * 1024 * 1024) throw package_error("checkpoint exceeds 16 MiB");
    std::size_t written{};
    while (written < text.size()) {
        const auto count = write(output.get(), text.data() + written, text.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw package_error("cannot write checkpoint");
        written += static_cast<std::size_t>(count);
    }
    if (fsync(output.get()) != 0) throw package_error("cannot sync checkpoint");
    if (::close(output.release()) != 0) throw package_error("cannot close checkpoint");
    fs::rename(pattern, path);
    process::FileDescriptor parent{open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (parent.get() < 0 || fsync(parent.get()) != 0) throw package_error("cannot sync checkpoint directory");
}

std::string file_text(const fs::path& path) {
    auto text = file_io::read_regular_file(path, 64 * 1024 * 1024);
    if (!text) throw package_error("cannot read complete checkpoint input: " + path.string());
    return std::move(*text);
}
std::map<std::string, std::string> environment(const cli::Cli& cli) {
    std::map<std::string, std::string> result;
    for (auto** entry = ::environ; *entry; ++entry) {
        const std::string text(*entry);
        const auto separator = text.find('=');
        const auto name = text.substr(0, separator);
        if (name != "_" && name != "PWD" && name != "OLDPWD" && name != "SHLVL" && name != "COLUMNS" && name != "LINES")
            result[name] = text.substr(separator + 1);
    }
    for (const auto& assignment : cli.extra_env) {
        const auto separator = assignment.find('=');
        if (separator != std::string::npos) result[assignment.substr(0, separator)] = assignment.substr(separator + 1);
    }
    return result;
}

json context(const cli::Cli& cli, const config::Config& config) {
    const auto env = environment(cli);
    json data{{"options", options_json(cli)}, {"config", config_json(config)}, {"environment", env}};
    std::vector<fs::path> files{"/etc/makepkg.conf", "/etc/pacman.conf", "/etc/pacmkr.conf"};
    if (!cli.config.empty()) files.push_back(cli.config);
    if (env.contains("HOME")) {
        const fs::path home = env.at("HOME");
        files.push_back(home / ".makepkg.conf");
        const auto xdg = env.contains("XDG_CONFIG_HOME") ? fs::path(env.at("XDG_CONFIG_HOME")) : home / ".config";
        files.push_back(xdg / "pacman/makepkg.conf");
        files.push_back(xdg / "pacmkr/config");
    }
    if (env.contains("MAKEPKG_CONF")) files.emplace_back(env.at("MAKEPKG_CONF"));
    for (const fs::path& directory : {fs::path("/etc/makepkg.conf.d"),
         env.contains("MAKEPKG_LIBRARY") ? fs::path(env.at("MAKEPKG_LIBRARY")) : fs::path("/usr/share/makepkg")}) {
        if (!fs::is_directory(directory)) continue;
        for (const auto& entry : fs::recursive_directory_iterator(directory))
            if (entry.is_regular_file()) files.push_back(entry.path());
    }
    for (const auto& file : files) data["files"][fs::absolute(file).string()] =
        fs::exists(file) ? json(sha256_file(file)) : json(nullptr);
    // Tool discovery must match the worker's effective PATH, not just the
    // parent's. Absolute tool paths and executable contents are both pinned.
    const auto search_path = env.contains("PATH") ? env.at("PATH") : "";
    for (const auto* tool : {"makepkg", "bash", "gcc", "g++", "clang", "clang++", "ld", "lld", "mold", "git", "fakeroot", "bsdtar", "zstd", "sha256sum"}) {
        json found = nullptr;
        std::istringstream paths(search_path);
        for (std::string directory; std::getline(paths, directory, ':');) {
            const auto path = fs::absolute((directory.empty() ? fs::path(".") : fs::path(directory)) / tool);
            if (access(path.c_str(), X_OK) == 0 && fs::is_regular_file(path)) {
                found = {path.string(), sha256_file(path)};
                break;
            }
        }
        data["tools"][tool] = found;
    }
    data["executable"] = sha256_file("/proc/self/exe");
    utsname system{};
    if (uname(&system) != 0) throw package_error("cannot identify checkpoint machine");
    data["machine"] = {system.sysname, system.release, system.machine, std::thread::hardware_concurrency()};
    std::set<std::string> cpu_features;
    std::ifstream cpu("/proc/cpuinfo");
    for (std::string line; std::getline(cpu, line);)
        if (line.starts_with("flags") || line.starts_with("Features") || line.starts_with("model name") || line.starts_with("vendor_id"))
            cpu_features.insert(line);
    data["cpu"] = cpu_features;
    if (!cli.chroot.empty()) data["chroot"] = chroot::snapshot(cli.chroot);
    for (const auto& archive : cli.chroot_packages) data["chroot_packages"][archive] = sha256_file(archive);
    auto tools = data.at("tools");
    data.erase("tools");
    return {{"static", sha256_text(data.dump())}, {"tools", tools}};
}

json input_rules(const fs::path& recipe, const cli::Cli& cli, const config::Config& config) {
    const auto metadata = pkgbuild::Pkgbuild::parse(recipe);
    const auto root = recipe.parent_path();
    json result{{"recipe", recipe.string()}, {"dynamic_version", metadata.has_function("pkgver")},
                {"remote", json::array()}, {"local", json::array()}, {"generated", json::array()}};
    for (auto source : metadata.source) {
        std::string name;
        if (const auto alias = source.find("::"); alias != std::string::npos) {
            name = source.substr(0, alias);
            source.erase(0, alias + 2);
        }
        if (source.find("://") == std::string::npos) {
            result["local"].push_back(fs::absolute(root / source).string());
            continue;
        }
        if (name.empty()) {
            const auto protocol = source.substr(0, source.find_first_of(":+"));
            const bool vcs = protocol == "git" || protocol == "hg" || protocol == "svn" || protocol == "bzr" || protocol == "fossil";
            if (vcs) {
                source = source.substr(0, source.find_first_of("#?"));
                while (source.ends_with('/')) source.pop_back();
            }
            name = fs::path(source).filename().string();
            if (protocol == "git" && name.find(".git") != std::string::npos) name.erase(name.find(".git"));
            if (protocol == "fossil") name += ".fossil";
        }
        result["remote"].push_back(fs::absolute(root / name).lexically_normal().string());
    }
    const auto env = environment(cli);
    for (const auto* name : {"BUILDDIR", "PKGDEST", "SRCDEST", "LOGDEST"}) {
        fs::path directory;
        if (env.contains(name)) directory = env.at(name);
        else if (std::string(name) == "PKGDEST") directory = config.pkgdest;
        if (!directory.empty()) {
            const auto specified = fs::absolute(root / directory);
            directory = fs::weakly_canonical(specified);
            if (specified != directory && specified != root)
                result["generated"].push_back(specified.string());
            if (directory != root) result["generated"].push_back(directory.string());
        }
    }
    for (const auto& filename : {metadata.install, metadata.changelog})
        if (!filename.empty()) result["local"].push_back(fs::absolute(root / filename).string());
    return result;
}

std::string inputs(const fs::path& root, const json& rules, const fs::path& checkpoint) {
    json data = json::object();
    std::size_t count{};
    std::uintmax_t bytes{};
    const fs::path recipe = rules.at("recipe").get<std::string>();
    const auto add = [&](const fs::path& path) {
        if (!fs::is_regular_file(path)) throw package_error("unsupported checkpoint input: " + path.string());
        const auto key = path.string();
        if (data.contains(key)) return;
        const auto size = fs::file_size(path);
        if (++count > 4096 || size > 128 * 1024 * 1024 - bytes)
            throw package_error("checkpoint input budget exceeded");
        bytes += size;
        std::string hash;
        if (path == recipe && rules.at("dynamic_version").get<bool>()) {
            std::istringstream file(file_text(path));
            std::string normalized;
            for (std::string line; std::getline(file, line);)
                normalized += (line.starts_with("pkgver=") ? "pkgver=@dynamic@" :
                    line.starts_with("pkgrel=") ? "pkgrel=@dynamic@" : line) + '\n';
            hash = sha256_text(normalized);
        } else hash = sha256_file(path);
        data[key] = {hash, static_cast<unsigned int>(fs::status(path).permissions()),
            fs::is_symlink(fs::symlink_status(path)) ? fs::read_symlink(path).string() : ""};
    };
    std::set<fs::path> excluded;
    for (const auto* key : {"remote", "generated"})
        for (const auto& value : rules.at(key)) excluded.emplace(value.get<std::string>());
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const auto path = it->path();
        const auto relative = path.lexically_relative(root);
        const auto first = relative.begin()->string();
        const auto filename = path.filename().string();
        const auto rotation = filename.rfind(".log.");
        const bool build_log = filename.ends_with(".log") || (rotation != std::string::npos &&
            rotation + 5 < filename.size() && std::all_of(filename.begin() + static_cast<std::ptrdiff_t>(rotation + 5), filename.end(),
                [](unsigned char c) { return c >= '0' && c <= '9'; }));
        if (first == ".git" || first == "src" || first == "pkg" || excluded.contains(path) ||
            path == checkpoint || path == checkpoint.string() + ".lock" ||
            path.string().starts_with(checkpoint.string() + ".tmp.") ||
            (it->is_regular_file() && path.parent_path() == root &&
                (filename.find(".pkg.tar") != std::string::npos || build_log))) {
            if (it->is_directory()) it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory() && !it->is_symlink()) {
            if (++count > 4096) throw package_error("checkpoint input budget exceeded");
            data[path.string()] = {"directory", static_cast<unsigned int>(it->status().permissions()),
                it->last_write_time().time_since_epoch().count()};
            continue;
        }
        add(path);
    }
    for (const auto& value : rules.at("local")) add(value.get<std::string>());
    // A custom -p recipe may be outside the working directory.
    add(recipe);
    return sha256_text(data.dump());
}

json archive(const std::string& filename) {
    const auto path = fs::absolute(filename).lexically_normal();
    if (!fs::is_regular_file(path)) throw package_error("missing checkpoint archive: " + path.string());
    const auto package = alpm::load_package_file(path.string());
    json result{{"path", path.string()}, {"sha256", sha256_file(path)},
                {"name", package.name}, {"version", package.version}, {"arch", package.arch}};
    for (const auto* suffix : {".sig", ".pacmkr-sources.json"}) {
        const auto extra = path.string() + suffix;
        result[suffix] = fs::exists(extra) ? json(sha256_file(extra)) : json(nullptr);
    }
    return result;
}
std::string installed_environment() {
    alpm::reload(); // Observe changes made by another process, not a stale handle.
    return alpm::build_environment_snapshot();
}

// Recovery may repeat an interrupted -U only when changes are confined to the
// exact archives being installed. Unrelated removals, upgrades or dependency
// changes require inspection rather than guessing that the transaction finished.
bool replayable(const std::string& before, const std::string& after, const json& archives) {
    const auto parse = [](const std::string& text) {
        std::istringstream lines(text);
        std::string root, database, line;
        std::getline(lines, root); std::getline(lines, database);
        std::map<std::string, std::string> packages;
        while (std::getline(lines, line)) {
            const auto separator = line.find('\t');
            if (separator == std::string::npos) throw package_error("invalid installed-package checkpoint snapshot");
            packages[line.substr(0, separator)] = line.substr(separator + 1);
        }
        return std::pair{root + '\n' + database, packages};
    };
    auto [before_root, old] = parse(before);
    auto [after_root, current] = parse(after);
    if (before_root != after_root) return false;
    for (const auto& entry : archives) {
        const auto name = entry.at("name").get<std::string>();
        const auto expected = entry.at("version").get<std::string>() + '\t' + entry.at("arch").get<std::string>();
        if (current.contains(name) && current.at(name) == expected) {
            old.erase(name);
            current.erase(name);
        }
    }
    return old == current;
}
}

Saved read(const fs::path& path) {
    require_unprivileged();
    const auto data = read_json(path);
    Saved result{plan_from(data.at("plan")), options_from(data.at("options")), config_from(data.at("config"))};
    result.options.resume = fs::absolute(path);
    return result;
}

struct Session::Impl {
    fs::path path;
    process::FileDescriptor lock;
    json data;
    cli::Cli options;
    config::Config config;
    void save() const { save_json(path, data); }
    void event(const std::string& type, int status = -1) {
        data["last_event"] = {{"type", type}, {"exit_code", status}};
        data["sequence"] = data.value("sequence", 0u) + 1;
        save();
    }
    void validate_inputs() const {
        for (const auto& [directory, rule] : data.at("rules").items())
            if (inputs(directory, rule, path) != data.at("inputs").at(directory))
                throw package_error("checkpoint recipe or local inputs changed: " + directory);
    }
    void validate_environment() const {
        if (installed_environment() != data.at("environment"))
            throw package_error("installed packages changed since checkpoint; start a new plan after inspecting the changes");
    }
    void validate_context(bool update_tools = false) {
        const auto current = context(options, config);
        if (current.at("static") != data.at("context").at("static") ||
            (!update_tools && current.at("tools") != data.at("context").at("tools")))
            throw package_error("checkpoint configuration, tools or environment changed during the plan");
        if (update_tools) data["context"] = current;
    }
};

Session::Session(const Plan& plan, const cli::Cli& options, const config::Config& config) : impl_(std::make_unique<Impl>()) {
    require_unprivileged();
    if (options.checkpoint.empty() == options.resume.empty())
        throw package_error("select exactly one checkpoint or resume file");
    if (options.nobuild || options.noarchive || options.verifysource || options.noextract || options.noprepare || options.repackage)
        throw package_error("checkpoints require complete builds with source extraction and preparation");
    auto& state = *impl_;
    state.options = options;
    state.config = config;
    const auto& selected = options.resume.empty() ? options.checkpoint : options.resume;
    if (selected.native().find('\0') != std::string::npos) throw package_error("invalid checkpoint path");
    const auto absolute = fs::absolute(selected);
    state.path = fs::weakly_canonical(absolute.parent_path()) / absolute.filename();
    fs::create_directories(state.path.parent_path());
    state.lock = process::FileDescriptor{open((state.path.string() + ".lock").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)};
    private_file(state.lock.get());
    int locked;
    do { locked = flock(state.lock.get(), LOCK_EX | LOCK_NB); } while (locked != 0 && errno == EINTR);
    if (locked != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) throw package_error("checkpoint is already in use");
        throw package_error("cannot lock checkpoint: " + std::error_code(errno, std::generic_category()).message());
    }
    const auto current_context = context(options, config);
    if (!options.resume.empty()) {
        state.data = read_json(state.path);
        if (state.data.at("plan") != plan_json(plan) || state.data.at("options") != options_json(options) ||
            state.data.at("config") != config_json(config) || state.data.at("context") != current_context)
            throw package_error("checkpoint options, configuration, tools or environment changed");
        state.validate_inputs();
        for (const auto& unit : state.data.at("built"))
            for (const auto& entry : unit)
                if (archive(entry.at("path").get<std::string>()) != entry)
                    throw package_error("checkpoint archive, signature or source receipt changed");
        const auto current_environment = installed_environment();
        if (current_environment != state.data.at("environment")) {
            if (state.data.value("phase", "") != "install" ||
                !replayable(state.data.at("environment"), current_environment, state.data.at("installing")))
                throw package_error("installed packages changed since checkpoint; interrupted transaction cannot be verified");
            state.data["environment"] = current_environment;
        }
        if (state.data.value("phase", "") == "install")
            terminal::info("Replaying the interrupted installation from verified archives");
        state.event("resumed");
        return;
    }
    // Refuse an existing checkpoint, including a symlink or stale empty file.
    process::FileDescriptor created{open(state.path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (created.get() < 0) throw package_error("checkpoint already exists; use --resume or a new checkpoint path");
    state.data = {{"format", 1}, {"uid", getuid()}, {"plan", plan_json(plan)},
        {"options", options_json(options)}, {"config", config_json(config)}, {"context", current_context},
        {"environment", installed_environment()}, {"rules", json::object()}, {"inputs", json::object()},
        {"built", json::object()}, {"stages", json::array()}, {"phase", "ready"}, {"complete", false}};
    for (const auto& [name, directory] : plan.directories) {
        (void)name;
        const auto root = fs::canonical(directory);
        const auto recipe = fs::canonical(options.packagefile.empty() ? root / "PKGBUILD" : options.packagefile);
        if (recipe.parent_path() != root) throw package_error("checkpoint build scripts must be inside their working directory");
        if (state.data["rules"].contains(root.string())) continue;
        const auto rule = input_rules(recipe, options, config);
        state.data["rules"][root.string()] = rule;
        state.data["inputs"][root.string()] = inputs(root, rule, state.path);
    }
    state.event("created");
    terminal::info("Build checkpoint: " + state.path.string());
}
Session::~Session() = default;
bool Session::built(const fs::path& directory) const { return impl_->data.at("built").contains(directory.string()); }
std::vector<std::string> Session::archives(const fs::path& directory) const {
    std::vector<std::string> result;
    for (const auto& entry : impl_->data.at("built").at(directory.string())) {
        const auto path = entry.at("path").get<std::string>();
        if (archive(path) != entry) throw package_error("checkpoint archive changed before installation");
        result.push_back(path);
    }
    return result;
}
void Session::record_build(const fs::path& directory, const std::vector<std::string>& archives) {
    auto& state = *impl_;
    state.validate_environment();
    state.validate_context();
    if (inputs(directory, state.data.at("rules").at(directory.string()), state.path) != state.data.at("inputs").at(directory.string()))
        throw package_error("recipe inputs changed during build: " + directory.string());
    if (archives.empty()) throw package_error("cannot checkpoint a build without archives");
    json entries = json::array();
    for (const auto& path : archives) {
        const auto recorded = archive(path);
        for (const auto& [other, unit] : state.data.at("built").items()) {
            if (other == directory.string()) continue;
            for (const auto& prior : unit)
                if (prior.at("path") == recorded.at("path") || prior.at("name") == recorded.at("name"))
                    throw package_error("different build units produced overlapping package archives");
        }
        entries.push_back(recorded);
    }
    state.data["built"][directory.string()] = entries;
    state.event("build_completed");
}
bool Session::completed_stage(int stage) const {
    const auto& completed = impl_->data.at("stages");
    return std::find(completed.begin(), completed.end(), stage) != completed.end();
}
bool Session::complete() const { return impl_->data.at("complete").get<bool>(); }
void Session::begin_stage(int stage) {
    impl_->validate_inputs();
    impl_->validate_environment();
    impl_->validate_context();
    impl_->data["stage"] = stage;
    // Retain an installation marker until its verified archives are replayed.
    if (impl_->data.value("phase", "") != "install") impl_->data["phase"] = "build";
    impl_->event("stage_started");
}
void Session::begin_sync() {
    impl_->validate_environment();
    impl_->data["phase"] = "sync";
    impl_->event("dependency_sync_started");
}
void Session::end_sync(int status) {
    if (status == 0) {
        impl_->data["environment"] = installed_environment();
        impl_->validate_context(true);
        impl_->data["phase"] = "build";
    }
    impl_->event("dependency_sync_finished", status);
}
void Session::begin_install(const std::vector<std::string>& archives) {
    impl_->validate_inputs();
    impl_->validate_environment();
    json entries = json::array();
    for (const auto& path : archives) {
        const auto entry = archive(path);
        bool recorded = false;
        for (const auto& unit : impl_->data.at("built"))
            if (std::find(unit.begin(), unit.end(), entry) != unit.end()) { recorded = true; break; }
        if (!recorded) throw package_error("installation archive was not recorded by a completed build");
        entries.push_back(entry);
    }
    impl_->data["installing"] = entries;
    impl_->data["phase"] = "install";
    impl_->event("installation_started");
}
void Session::end_install(int status) {
    if (status == 0) {
        impl_->data["environment"] = installed_environment();
        impl_->validate_context(true);
        impl_->data["phase"] = "build";
        impl_->data.erase("installing");
    }
    impl_->event("installation_finished", status);
}
void Session::end_stage(int stage) {
    impl_->data["stages"].push_back(stage);
    impl_->data["phase"] = "ready";
    impl_->event("stage_completed");
}
void Session::finish(int status) {
    impl_->data["complete"] = status == 0;
    impl_->event(status == 0 ? "completed" : status == 130 || status == 143 ? "interrupted" : "failed", status);
}
}
