#include "pacmkr/build/chroot.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/build/provenance.h"
#include "pacmkr/build/privileges.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/optimize.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/file_io.h"
#include "pacmkr/core/root_config.h"
#include "pacmkr/core/pacman_config.h"
#include <json.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <pwd.h>
#include <set>
#include <sstream>
#include <thread>
#include <system_error>
#include <unistd.h>

namespace pacmkr::build::chroot {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;
using artifact_cache::sha256_file;
using artifact_cache::sha256_text;

std::string quote(const std::string& value) {
    std::string result = "'";
    for (const auto character : value) result += character == '\'' ? "'\"'\"'" : std::string(1, character);
    return result + '\'';
}
std::string bind_path(const fs::path& path) {
    std::string result;
    for (const auto c : path.string()) { if (c == ':' || c == '\\') result += '\\'; result += c; }
    return result;
}
bool valid_variable(const std::string& name) {
    if (name.empty() || (!std::isalpha(static_cast<unsigned char>(name.front())) && name.front() != '_')) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}
std::map<std::string, std::string> extra_environment(const cli::Cli& options) {
    std::map<std::string, std::string> result;
    for (const auto& assignment : options.extra_env) {
        const auto separator = assignment.find('=');
        if (separator == std::string::npos) continue;
        const auto name = assignment.substr(0, separator);
        if (!valid_variable(name)) throw package_error("invalid build environment variable: " + name);
        result[name] = assignment.substr(separator + 1);
    }
    return result;
}
std::string setting(const std::map<std::string, std::string>& extra, const char* key, const std::string& fallback) {
    if (extra.contains(key)) return extra.at(key);
    if (const auto* value = std::getenv(key)) return value;
    return fallback;
}
void private_text(const fs::path& path, const std::string& text) {
    process::FileDescriptor output{open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
    if (output.get() < 0) throw package_error("cannot create chroot configuration: " + path.string());
    try {
        std::size_t written{};
        while (written < text.size()) {
            const auto count = write(output.get(), text.data() + written, text.size() - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw package_error("cannot write chroot configuration");
            written += static_cast<std::size_t>(count);
        }
        if (close(output.release()) != 0) throw package_error("cannot close chroot configuration");
    } catch (...) {
        (void)::unlink(path.c_str());
        throw;
    }
}
std::string capture(std::vector<std::string> command) {
    std::vector<char*> argv;
    argv.reserve(command.size() + 1);
    for (auto& argument : command) argv.push_back(argument.data());
    argv.push_back(nullptr);
    int descriptors[2];
    if (process::pipe_cloexec(descriptors) != 0) throw package_error("cannot inspect chroot archive");
    process::FileDescriptor reader{descriptors[0]}, writer{descriptors[1]};
    const auto pid = fork();
    if (pid < 0) throw package_error("cannot start archive inspection");
    if (pid == 0) {
        reader.reset();
        if (dup2(writer.get(), STDOUT_FILENO) < 0) _exit(127);
        writer.reset();
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    process::Child child{pid};
    writer.reset();
    std::string result;
    std::array<char, 4096> buffer;
    for (;;) {
        const auto count = read(reader.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count == 0) break;
        if (count < 0 || result.size() + static_cast<std::size_t>(count) > 1024 * 1024) {
            reader.reset();
            throw package_error("invalid chroot archive metadata");
        }
        result.append(buffer.data(), static_cast<std::size_t>(count));
    }
    if (child.wait().value_or(1) != 0) throw package_error("cannot read chroot archive metadata");
    return result;
}
struct StagedOutput {
    std::string directory, file, signature;
    explicit StagedOutput(const fs::path& destination) {
        if (destination.empty() || destination.native().find('\0') != std::string::npos)
            throw package_error("invalid chroot output destination");
        directory = (destination.parent_path() / ".pacmkr-stage-XXXXXX").string();
        if (!mkdtemp(directory.data()))
            throw std::system_error(errno, std::generic_category(), "cannot stage chroot output");
        try { file = directory + "/output"; signature = file + ".sig"; }
        catch (...) { (void)::rmdir(directory.c_str()); throw; }
    }
    StagedOutput(const StagedOutput&) = delete;
    StagedOutput& operator=(const StagedOutput&) = delete;
    ~StagedOutput() {
        (void)::unlink(signature.c_str());
        (void)::unlink(file.c_str());
        (void)::rmdir(directory.c_str());
    }
};
void sign(const fs::path& path, const cli::Cli& options) {
    const auto signature = path.string() + ".sig";
    const StagedOutput temporary{signature};
    std::vector<std::string> command{"gpg", "--yes", "--detach-sign", "--output", temporary.file};
    if (options.noconfirm) command.push_back("--batch");
    if (options.key) { command.push_back("--local-user"); command.push_back(*options.key); }
    command.push_back("--"); command.push_back(path.string());
    std::vector<char*> argv;
    argv.reserve(command.size() + 1);
    for (auto& argument : command) argv.push_back(argument.data());
    argv.push_back(nullptr);
    const auto pid = fork();
    if (pid < 0) throw package_error("cannot start archive signing");
    if (pid == 0) {
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    process::Child child{pid};
    if (child.wait().value_or(1) != 0) throw package_error("could not sign chroot archive");
    if (!fs::is_regular_file(temporary.file) || fs::is_symlink(fs::symlink_status(temporary.file)) || fs::file_size(temporary.file) == 0)
        throw package_error("missing or unsafe chroot signature");
    fs::rename(temporary.file, signature);
}
void publish_archive(const fs::path& source, const fs::path& destination, const cli::Cli& options) {
    const StagedOutput temporary{destination};
    fs::copy_file(source, temporary.file);
    const bool signed_archive = options.sign && !options.nosign;
    if (signed_archive) sign(temporary.file, options);
    fs::rename(temporary.file, destination);
    if (signed_archive) fs::rename(temporary.signature, destination.string() + ".sig");
    else {
        std::error_code error;
        fs::remove(destination.string() + ".sig", error);
        if (error) throw package_error("cannot invalidate an old archive signature");
    }
}
json entry(const fs::path& path) {
    if (!fs::is_regular_file(path) || fs::is_symlink(fs::symlink_status(path)))
        throw package_error("missing or unsafe chroot output: " + path.string());
    const auto signature = path.string() + ".sig";
    return {{"path", path.string()}, {"sha256", sha256_file(path)},
        {"signature", fs::exists(signature) ? json(sha256_file(signature)) : json(nullptr)}};
}
}

void validate(const cli::Cli& options) {
    require_unprivileged();
    const auto root = options.chroot / "root";
    if (options.chroot.empty() || !fs::is_directory(root) || !fs::is_regular_file(root / ".arch-chroot") ||
        !fs::is_regular_file(root / "etc/makepkg.conf") || !fs::is_regular_file(root / "etc/pacman.conf"))
        throw package_error("missing Arch devtools chroot; create it with mkarchroot DIR/root base-devel and use --chroot DIR");
    if (!optimize::find_tool("makechrootpkg")) throw missing_tool_error("makechrootpkg (Arch devtools)");
    if (options.nobuild || options.noarchive || options.verifysource || options.noextract || options.noprepare || options.repackage)
        throw package_error("chroot builds require complete builds with extraction and preparation");
    for (const auto& archive : options.chroot_packages)
        if (!fs::is_regular_file(archive)) throw package_error("missing chroot dependency archive: " + archive);
}

int authorize() {
    if (!optimize::find_tool("sudo")) throw missing_tool_error("sudo (Arch devtools)");
    const auto pid = fork();
    if (pid < 0) throw package_error("cannot authenticate chroot setup");
    if (pid == 0) { execlp("sudo", "sudo", "-v", static_cast<char*>(nullptr)); _exit(127); }
    process::Child child{pid};
    return child.wait().value_or(1);
}

Invocation prepare(const cli::Cli& options, const config::Config& config, const pkgbuild::Pkgbuild& recipe,
                   const fs::path& log_directory, const std::vector<std::string>& makepkg_arguments) {
    validate(options);
    if (options.chroot_manifest.empty()) throw package_error("chroot worker has no result channel");
    const auto extra = extra_environment(options);
    const auto original = fs::canonical(recipe.source_path);
    const auto log = fs::absolute(log_directory);
    Invocation result;
    result.directory = original.parent_path();
    result.recipe = original;
    result.names = recipe.pkgname;
    result.base = recipe.pkgbase();
    result.manifest = options.chroot_manifest;
    result.products = log / "chroot-products";
    if (!fs::create_directory(result.products)) throw package_error("chroot output directory is not fresh");
    result.destination = fs::weakly_canonical(fs::absolute(original.parent_path() / setting(extra, "PKGDEST", config.pkgdest.string())));
    fs::create_directories(result.destination);
    fs::create_directories(log / "chroot-logs");
    fs::create_directories(log / "chroot-sources");
    fs::create_directories(log / "source-packages");

    // Devtools' source verification and metadata lookup require PKGBUILD.
    // A custom -p script gets a private input copy with that conventional name.
    if (original.filename() != "PKGBUILD") {
        result.directory = log / "startdir";
        fs::create_directory(result.directory);
        for (const auto& item : fs::directory_iterator(original.parent_path())) {
            const auto name = item.path().filename().string();
            // Local sources may themselves be logs or package archives. Only
            // omit generated trees, including the staging tree being written.
            const auto relative_log = log.lexically_relative(fs::absolute(item.path()));
            if (name == ".git" || name == "src" || name == "pkg" ||
                (!relative_log.empty() && *relative_log.begin() != "..")) continue;
            fs::copy(item.path(), result.directory / item.path().filename(), fs::copy_options::recursive | fs::copy_options::copy_symlinks);
        }
        fs::copy_file(original, result.directory / "PKGBUILD", fs::copy_options::overwrite_existing);
    }

    std::string makeflags;
    for (const auto& flag : options.mflags) { if (!makeflags.empty()) makeflags += ' '; makeflags += flag; }
    if (makeflags.empty()) makeflags = setting(extra, "MAKEFLAGS", config.makeflags);
    if (const auto marker = makeflags.find("$(nproc)"); marker != std::string::npos)
        makeflags.replace(marker, 8, std::to_string(std::max(1u, std::thread::hardware_concurrency())));
    const auto optimization = optimize::OptConfig::from_cli(options);
    const auto [cflags, cxxflags, ldflags] = optimization.apply_flags_to(
        setting(extra, "CFLAGS", config.cflags), setting(extra, "CXXFLAGS", config.cxxflags), setting(extra, "LDFLAGS", config.ldflags));
    std::string script = "source /etc/makepkg.conf\nfor _pacmkr_config in /etc/makepkg.conf.d/*.conf; do\n"
        "    [[ ! -f $_pacmkr_config ]] || source \"$_pacmkr_config\"\ndone\nunset _pacmkr_config\n";
    for (const auto& [name, value] : extra) {
        if (name == "PKGDEST" || name == "SRCDEST" || name == "SRCPKGDEST" || name == "LOGDEST" || name == "BUILDDIR") continue;
        if (name == "MAKEPKG_LIBRARY" || name == "MAKEPKG_CONF" || name == "PACMKR_SOURCE_RECEIPT")
            throw package_error("cannot override chroot makepkg internals: " + name);
        script += "export " + name + '=' + quote(value) + '\n';
    }
    for (const auto& [name, value] : std::map<std::string, std::string>{{"CFLAGS", cflags}, {"CXXFLAGS", cxxflags},
        {"LDFLAGS", ldflags}, {"MAKEFLAGS", makeflags}, {"CC", optimization.compiler == cli::Compiler::Gcc ? "gcc" : "clang"},
        {"CXX", optimization.compiler == cli::Compiler::Gcc ? "g++" : "clang++"},
        {"PACKAGER", setting(extra, "PACKAGER", config.packager)}, {"PACMKR_SOURCE_RECEIPT", "/pacmkr/sources"}})
        script += "export " + name + '=' + quote(value) + '\n';
    script += "BUILDDIR=/build\nPKGDEST=/pkgdest\nSRCDEST=/srcdest\nSRCPKGDEST=/srcpkgdest\nLOGDEST=/logdest\n";
    if (options.lto == cli::OptMode::Disabled)
        script += "_pacmkr_options=()\nfor _pacmkr_option in \"${OPTIONS[@]}\"; do\n"
            "    [[ $_pacmkr_option = lto || $_pacmkr_option = '!lto' ]] || _pacmkr_options+=(\"$_pacmkr_option\")\n"
            "done\nOPTIONS=(\"${_pacmkr_options[@]}\" '!lto')\nunset _pacmkr_options _pacmkr_option\n";
    script += "source /pacmkr/source-hook.sh\n";
    private_text(log / "chroot-makepkg.conf", script);
    provenance::write_hook(log / "source-hook.sh");
    fs::permissions(log / "source-hook.sh", fs::perms::owner_read | fs::perms::owner_write);

    result.environment = {{"PKGDEST", result.products.string()}, {"LOGDEST", (log / "chroot-logs").string()},
        {"SRCPKGDEST", (log / "source-packages").string()}, {"MAKEFLAGS", makeflags},
        {"PACKAGER", setting(extra, "PACKAGER", config.packager)},
        {"SRCDEST", fs::weakly_canonical(fs::absolute(original.parent_path() / setting(extra, "SRCDEST",
            (log.parent_path().parent_path() / "chroot-sources" / sha256_text(original.string())).string()))).string()}};
    fs::create_directories(result.environment.at("SRCDEST"));
    result.command = {"makechrootpkg", "-c", "-T", "-r", fs::canonical(options.chroot).string(), "-l",
        "pacmkr-" + std::to_string(getuid()) + '-' + sha256_text(original.string()).substr(0, 16),
        "-d", bind_path(log) + ":/pacmkr"};
    const auto* user = getpwuid(getuid());
    if (!user || !user->pw_name || !*user->pw_name) throw package_error("cannot determine chroot build user");
    result.command.insert(result.command.end(), {"-U", user->pw_name});
    for (const auto& archive : options.chroot_packages) {
        result.command.push_back("-I"); result.command.push_back(fs::absolute(archive).string());
    }
    result.command.push_back("--");
    for (std::size_t i = 0; i < makepkg_arguments.size(); ++i) {
        const auto& argument = makepkg_arguments[i];
        if (argument == "-p" || argument == "--key") { ++i; continue; }
        if (argument == "--sign" || argument == "--nosign") continue;
        result.command.push_back(argument);
    }
    result.command.insert(result.command.end(), {"--nosign", "--config", "/pacmkr/chroot-makepkg.conf", "-p", "/startdir/PKGBUILD"});
    return result;
}

void publish(const Invocation& invocation, const cli::Cli& options) {
    std::vector<fs::path> products;
    for (const auto& file : fs::directory_iterator(invocation.products)) {
        const auto name = file.path().filename().string();
        if (name.ends_with(".sig")) continue;
        if (name.find(".pkg.tar") == std::string::npos || !file.is_regular_file() || file.is_symlink())
            throw package_error("unexpected devtools output: " + name);
        products.push_back(file.path());
    }
    std::sort(products.begin(), products.end());
    if (products.empty()) throw package_error("devtools produced no package archives");
    std::set<std::string> found;
    // Validate the complete output set before replacing any existing archive
    // or invalidating a signature from the previous successful build.
    for (const auto& path : products) {
        std::map<std::string, std::string> metadata;
        std::istringstream lines(capture({"bsdtar", "-xOf", path.string(), ".PKGINFO"}));
        for (std::string line; std::getline(lines, line);) {
            if (line.find('\0') != std::string::npos) throw package_error("NUL byte in devtools package metadata");
            const auto separator = line.find(" = ");
            if (separator != std::string::npos) {
                const auto key = line.substr(0, separator);
                if ((key == "pkgname" || key == "pkgbase" || key == "pkgver" || key == "arch") && metadata.contains(key))
                    throw package_error("duplicate identity field in devtools output: " + key);
                metadata[key] = line.substr(separator + 3);
            }
        }
        const auto name = metadata["pkgname"];
        if ((std::find(invocation.names.begin(), invocation.names.end(), name) == invocation.names.end() && name != invocation.base + "-debug") ||
            metadata["pkgver"].empty() || (!metadata["pkgbase"].empty() && metadata["pkgbase"] != invocation.base) || !found.insert(name).second)
            throw package_error("devtools output does not match the requested package base");
    }
    for (const auto& name : invocation.names)
        if (!found.contains(name)) throw package_error("missing devtools output for " + name);
    json entries = json::array();
    for (const auto& path : products) {
        const auto destination = invocation.destination / path.filename();
        publish_archive(path, destination, options);
        entries.push_back(entry(destination));
    }
    const auto data = json{{"format", 1}, {"root", fs::canonical(options.chroot).string()},
        {"recipe", invocation.recipe.string()}, {"archives", entries}};
    try { atomic_file::write_private(invocation.manifest, data.dump()); }
    catch (const std::exception& error) {
        throw package_error("cannot write chroot result manifest: " + std::string(error.what()));
    }
}

std::vector<std::string> archives(const cli::Cli& options, const fs::path& recipe) {
    const auto input = file_io::read_regular_file(options.chroot_manifest, 1024 * 1024);
    if (!input) throw package_error("cannot read complete chroot result manifest");
    const auto data = json::parse(*input);
    if (data.at("format") != 1 || data.at("root") != fs::canonical(options.chroot).string() ||
        data.at("recipe") != fs::canonical(recipe).string() || !data.at("archives").is_array() || data.at("archives").empty())
        throw package_error("chroot result does not match the build request");
    std::vector<std::string> result;
    std::set<fs::path> seen;
    for (const auto& item : data.at("archives")) {
        const fs::path path = item.at("path").get<std::string>();
        if (entry(path) != item) throw package_error("chroot archive or signature changed");
        if (!seen.insert(fs::canonical(path)).second) throw package_error("duplicate archive in chroot result manifest");
        result.push_back(path.string());
    }
    return result;
}

std::string snapshot(const fs::path& directory) {
    const auto root = fs::canonical(directory / "root");
    json material{{"root", root.string()}};
    for (const auto& relative : {".arch-chroot", "etc/makepkg.conf", "etc/pacman.conf", "usr/bin/makepkg", "usr/bin/fakeroot",
         "usr/bin/gcc", "usr/bin/g++", "usr/bin/clang", "usr/bin/clang++", "usr/bin/mold"}) {
        const auto path = root_config::path(root, relative);
        material[relative] = fs::is_regular_file(path) ? json(sha256_file(path)) : json(nullptr);
    }
    const auto configuration = root_config::pacman(root);
    for (const auto& path : configuration.files)
        material[path.lexically_relative(root).string()] = sha256_file(path);
    std::istringstream parsed(configuration.text);
    const auto database = root_config::path(root, pacman_config::parse(parsed).options.db_path) / "local";
    if (fs::is_directory(database))
        for (const auto& item : fs::directory_iterator(database))
            if (fs::is_regular_file(item.path() / "desc"))
                material[(item.path() / "desc").lexically_relative(root).string()] = sha256_file(item.path() / "desc");
    for (const auto& relative : {"etc/makepkg.conf.d", "etc/pacman.d/hooks", "usr/share/makepkg"}) {
        const auto path = root / relative;
        if (!fs::is_directory(path)) continue;
        for (const auto& item : fs::recursive_directory_iterator(path)) {
            if (!item.is_regular_file()) continue;
            material[item.path().lexically_relative(root).string()] = sha256_file(item.path());
        }
    }
    return sha256_text(material.dump());
}
}
