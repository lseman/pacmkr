#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/optimize.h"
#include "pacmkr/core/checksum.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/file_io.h"
#include <json.hpp>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sys/utsname.h>
#include <unistd.h>

namespace pacmkr::build::artifact_cache {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;


bool strong_checksum(const std::vector<std::string>& sums, std::size_t index, std::size_t length) {
    return index < sums.size() && sums[index].size() == length &&
        std::all_of(sums[index].begin(), sums[index].end(), [](unsigned char c) { return std::isxdigit(c); });
}

json artifact(const fs::path& path) {
    if (!fs::is_regular_file(path)) throw package_error("missing cached archive");
    json result{{"path", fs::absolute(path).lexically_normal().string()}, {"sha256", checksum::sha256_file(path)}};
    const auto signature = path.string() + ".sig";
    if (fs::exists(signature) && !fs::is_regular_file(signature))
        throw package_error("invalid cached archive signature");
    result["signature"] = fs::exists(signature) ? json(checksum::sha256_file(signature)) : json(nullptr);
    return result;
}
}

std::optional<Identity> identify(const pkgbuild::Pkgbuild& recipe, const cli::Cli& cli,
                                const config::Config& config, const std::string& dependencies) {
    if (!cli.chroot.empty() || !cli.reuse || dependencies.empty() || recipe.source_path.empty() || recipe.has_function("pkgver") ||
        cli.nobuild || cli.noarchive || cli.verifysource || cli.repackage || cli.noextract || cli.noprepare ||
        cli.skipchecksums || cli.skipinteg || cli.skippgpcheck || cli.nodeps || cli.sign || cli.key) return {};
    try {
        // These change tool/config discovery in the build child. Decline
        // rather than fingerprinting the parent's different configuration.
        for (const auto& assignment : cli.extra_env) {
            const auto name = assignment.substr(0, assignment.find('='));
            if (name == "PATH" || name == "HOME" || name == "XDG_CONFIG_HOME" ||
                name == "CC" || name == "CXX" || name == "MAKEPKG_CONF") return {};
        }
        if (const auto* custom = std::getenv("MAKEPKG_CONF"); custom && *custom) return {};
        const auto root = fs::canonical(recipe.source_path).parent_path();
        if (!fs::equivalent(root, fs::current_path())) return {};
        json material{{"format", 1}, {"workdir", root.string()}, {"recipe", recipe.raw_content},
            {"packages", recipe.pkgname}, {"version", recipe.version()}, {"dependencies", dependencies}};
        material["metadata"] = {recipe.source, recipe.sha256sums, recipe.sha512sums, recipe.b2sums,
            recipe.depends, recipe.makedepends, recipe.checkdepends, recipe.arch, recipe.install, recipe.changelog};
        std::uintmax_t input_bytes{};
        std::size_t input_count{};
        struct Input {
            std::uintmax_t size;
            std::optional<std::string> digest;
        };
        std::map<fs::path, Input> accounted_inputs;
        const auto account = [&](const fs::path& path, std::uintmax_t size) {
            const auto [entry, inserted] = accounted_inputs.emplace(path, Input{size, {}});
            if (!inserted) return entry->second.size == size;
            if (input_count >= 1000 || size > 64 * 1024 * 1024 - input_bytes) return false;
            ++input_count;
            input_bytes += size;
            return true;
        };
        const auto hash_input = [&](const fs::path& path) -> const std::string& {
            auto& digest = accounted_inputs.at(path).digest;
            if (!digest) digest = checksum::sha256_file(path);
            return *digest;
        };
        for (const auto& filename : {recipe.install, recipe.changelog}) {
            if (filename.empty()) continue;
            const auto path = fs::canonical(root / filename);
            const auto relative = path.lexically_relative(root);
            if (relative.empty() || relative.begin()->string() == ".." || !fs::is_regular_file(path)) return {};
            if (!account(path, fs::file_size(path))) return {};
            material["package_files"][filename] = {hash_input(path),
                static_cast<unsigned int>(fs::status(path).permissions()),
                fs::last_write_time(path).time_since_epoch().count(), relative.string()};
        }
        std::set<fs::path> downloaded;
        for (std::size_t i = 0; i < recipe.source.size(); ++i) {
            auto source = recipe.source[i];
            std::string filename;
            if (const auto alias = source.find("::"); alias != std::string::npos) {
                filename = source.substr(0, alias);
                source.erase(0, alias + 2);
            }
            if (source.find("://") != std::string::npos) {
                if ((!source.starts_with("https://") && !source.starts_with("http://")) ||
                    !(strong_checksum(recipe.sha256sums, i, 64) || strong_checksum(recipe.sha512sums, i, 128) ||
                      strong_checksum(recipe.b2sums, i, 128))) return {};
                if (filename.empty()) {
                    const auto end = source.find_first_of("?#");
                    filename = fs::path(source.substr(0, end)).filename().string();
                }
                downloaded.insert((root / filename).lexically_normal());
            } else {
                const auto local = fs::canonical(root / source);
                const auto relative = local.lexically_relative(root);
                if (relative.empty() || relative.begin()->string() == ".." || !fs::is_regular_file(local)) return {};
                if (!account(local, fs::file_size(local))) return {};
                material["local_sources"][source] = {hash_input(local),
                    static_cast<unsigned int>(fs::status(local).permissions()),
                    fs::last_write_time(local).time_since_epoch().count(), relative.string()};
            }
        }
        for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
            const auto relative = it->path().lexically_relative(root);
            const auto first = relative.begin()->string();
            if (first == ".git" || first == "src" || first == "pkg") {
                if (it->is_directory()) it.disable_recursion_pending();
                continue;
            }
            const auto name = it->path().filename().string();
            if (downloaded.contains(it->path())) continue; // Pinned by strong source checksums above.
            if (it->is_regular_file() && it->path().parent_path() == root &&
                (name.find(".pkg.tar.") != std::string::npos || name.ends_with(".log"))) continue;
            if (it->is_symlink()) return {}; // Unknown external inputs cannot earn a cache hit.
            if (it->is_directory()) {
                if (!account(it->path(), 0)) return {};
                material["directories"][relative.string()] = {
                    static_cast<unsigned int>(it->status().permissions()),
                    it->last_write_time().time_since_epoch().count()};
                continue;
            }
            if (!it->is_regular_file()) return {};
            if (!account(it->path(), it->file_size())) return {};
            material["inputs"][relative.string()] = {hash_input(it->path()),
                static_cast<unsigned int>(it->status().permissions()),
                it->last_write_time().time_since_epoch().count()};
        }
        material["environment"] = json::object();
        for (auto** entry = ::environ; *entry; ++entry) {
            const std::string value(*entry);
            const auto separator = value.find('=');
            const auto name = value.substr(0, separator);
            if (name == "_" || name == "PWD" || name == "OLDPWD" || name == "SHLVL") continue;
            material["environment"][name] = value.substr(separator + 1);
        }
        material["extra_env"] = cli.extra_env;
        material["settings"] = {cli.nocheck, cli.check, cli.ignorearch, cli.holdver, cli.nosign,
            static_cast<int>(cli.lto), static_cast<int>(cli.mold), static_cast<int>(cli.graphite),
            static_cast<int>(cli.polly), cli.cc ? static_cast<int>(*cli.cc) : -1, cli.mflags,
            config.cflags, config.cxxflags, config.ldflags, config.makeflags, config.pkgdest.string(),
            config.srcdest.string(), config.builddir.string(), config.packager, config.buildenv, config.options};
        std::vector<fs::path> configuration{"/etc/makepkg.conf"};
        const auto* user_home = std::getenv("HOME");
        const auto* xdg = std::getenv("XDG_CONFIG_HOME");
        if (user_home) configuration.emplace_back(fs::path(user_home) / ".makepkg.conf");
        if (xdg && *xdg) configuration.emplace_back(fs::path(xdg) / "pacman/makepkg.conf");
        else if (user_home) configuration.emplace_back(fs::path(user_home) / ".config/pacman/makepkg.conf");
        if (fs::is_directory("/etc/makepkg.conf.d"))
            for (const auto& entry : fs::directory_iterator("/etc/makepkg.conf.d"))
                if (entry.is_regular_file()) configuration.push_back(entry.path());
        for (const auto& path : configuration)
            material["configuration"][path.string()] = fs::exists(path) ? json(checksum::sha256_file(path)) : json(nullptr);
        const auto optimization = optimize::OptConfig::from_cli(cli);
        const std::vector<std::string> tools{"makepkg", "bash", "sha256sum",
            optimization.compiler == cli::Compiler::Gcc ? "gcc" : "clang",
            optimization.compiler == cli::Compiler::Gcc ? "g++" : "clang++"};
        std::map<fs::path, std::string> tool_digests;
        for (const auto& tool : tools) {
            const auto path = optimize::find_tool(tool);
            if (!path) return {};
            const auto [entry, inserted] = tool_digests.try_emplace(fs::canonical(*path));
            if (inserted) entry->second = checksum::sha256_file(*path);
            material["tools"][tool] = {*path, entry->second};
        }
        material["executable"] = checksum::sha256_file("/proc/self/exe");
        utsname machine{};
        if (uname(&machine) != 0) return {};
        material["machine"] = {machine.sysname, machine.machine, machine.release};
        std::ifstream cpu("/proc/cpuinfo");
        if (!cpu) return {};
        std::set<std::string> features;
        for (std::string line; std::getline(cpu, line);)
            if (line.starts_with("flags") || line.starts_with("Features") || line.starts_with("model name") ||
                line.starts_with("vendor_id") || line.starts_with("Hardware")) features.insert(line);
        material["cpu"] = features;
        const auto* cache = std::getenv("XDG_CACHE_HOME");
        const auto base = cache && *cache ? fs::path(cache) :
            user_home ? fs::path(user_home) / ".cache" : fs::temp_directory_path() / ("pacmkr-" + std::to_string(getuid()));
        return Identity{base / "pacmkr/artifacts" / (checksum::sha256_text(root.string()) + ".json"), checksum::sha256_text(material.dump())};
    } catch (const std::exception&) {
        return {}; // Unknown inputs or unavailable hashing means build normally.
    }
}

std::optional<std::vector<std::string>> lookup(const Identity& identity) {
    try {
        const auto input = file_io::read_regular_file(identity.manifest, 1024 * 1024);
        if (!input) return {};
        const auto data = json::parse(*input);
        if (data.at("format") != 1 || data.at("fingerprint") != identity.fingerprint ||
            !data.at("archives").is_array() || data["archives"].empty()) return {};
        std::vector<std::string> paths;
        for (const auto& entry : data["archives"]) {
            const auto path = entry.at("path").get<std::string>();
            if (artifact(path) != entry) return {};
            paths.push_back(path);
        }
        return paths;
    } catch (const std::exception&) { return {}; }
}

void invalidate(const Identity& identity) {
    if (identity.manifest.empty() || identity.manifest.native().find('\0') != std::string::npos)
        throw package_error("invalid archive manifest path");
    std::error_code error;
    fs::remove(identity.manifest, error);
    if (error) throw package_error("cannot invalidate archive manifest: " + error.message());
}

std::string sha256_file(const fs::path& path) { return checksum::sha256_file(path); }
std::string sha256_text(const std::string& text) { return checksum::sha256_text(text); }

bool record(const Identity& identity, const std::vector<std::string>& archives) {
    try {
        if (archives.empty() || identity.manifest.native().find('\0') != std::string::npos) return false;
        json entries = json::array();
        for (const auto& path : archives) entries.push_back(artifact(path));
        const auto data = json{{"format", 1}, {"fingerprint", identity.fingerprint}, {"archives", entries}}.dump();
        atomic_file::write_private(identity.manifest, data);
        return true;
    } catch (const std::exception&) { return false; }
}
}
