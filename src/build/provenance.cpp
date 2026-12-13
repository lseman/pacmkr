#include "pacmkr/build/provenance.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/backend/devel.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/file_io.h"
#include <json.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unistd.h>

namespace pacmkr::build::provenance {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr auto hook = R"SH(
if [[ $(declare -p buildenv_functions 2>/dev/null) = 'declare -ar'* ]]; then
    _pacmkr_original=$(declare -f prepare_buildenv)
    eval "${_pacmkr_original/prepare_buildenv /_pacmkr_original_prepare_buildenv }"
    unset _pacmkr_original
    prepare_buildenv() { _pacmkr_original_prepare_buildenv "$@" || return $?; buildenv_pacmkr_sources; }
else
    buildenv_functions+=('buildenv_pacmkr_sources')
fi
buildenv_pacmkr_sources() {
    local output="$PACMKR_SOURCE_RECEIPT.start"
    (( INFAKEROOT )) && output="$PACMKR_SOURCE_RECEIPT.end"
    local temporary netfile protocol url fragment ref directory commit name
    local -a all_sources
    rm -f -- "$output" || return 1
    get_all_sources_for_arch all_sources || return 1
    temporary=$(mktemp -- "$output.XXXXXX") || return 1
    {
        printf '%s\0' PACMKR-SOURCES-1
        for name in "${pkgname[@]}"; do printf '%s\0%s\0' package "$name"; done
        for netfile in "${all_sources[@]}"; do
            protocol=$(get_protocol "$netfile") || { rm -f -- "$temporary"; return 1; }
            [[ $protocol = git ]] || continue
            if ! url=$(get_url "$netfile") || ! fragment=$(get_uri_fragment "$netfile"); then
                rm -f -- "$temporary"; return 1;
            fi
            url=${url#git+}
            ref=HEAD
            if [[ -n $fragment ]]; then
                case "$fragment" in
                    branch=*) ref="refs/heads/${fragment#branch=}";;
                    tag=*) ref="refs/tags/${fragment#tag=}";;
                    *) continue;;
                esac
            fi
            url=${url%%#*}; url=${url%%\?*}
            directory=$(get_filename "$netfile") || { rm -f -- "$temporary"; return 1; }
            directory=${directory##*/}
            if [[ -z $url || -z $directory || $directory = . || $directory = .. ]]; then
                rm -f -- "$temporary"; return 1;
            fi
            commit=$(git -C "$srcdir/$directory" rev-parse --verify 'HEAD^{commit}') || {
                rm -f -- "$temporary"; return 1;
            }
            printf '%s\0%s\0%s\0%s\0' source "$url" "$ref" "$commit"
        done
        printf '%s\0' complete
    } >| "$temporary" || { rm -f -- "$temporary"; return 1; }
    mv -fT -- "$temporary" "$output" || { rm -f -- "$temporary"; return 1; }
}
)SH";

json snapshot(const fs::path& path) {
    auto text = file_io::read_regular_file(path, 1024 * 1024);
    if (!text) throw source_error("cannot read complete source receipt");
    std::istringstream input(std::move(*text), std::ios::in | std::ios::binary);
    const auto next = [&] {
        std::string value;
        if (!std::getline(input, value, '\0') || input.eof()) throw source_error("truncated source receipt");
        return value;
    };
    if (next() != "PACMKR-SOURCES-1") throw source_error("unknown source receipt");
    json result{{"packages", json::array()}, {"sources", json::array()}};
    std::map<std::pair<std::string, std::string>, std::string> heads;
    for (;;) {
        const auto kind = next();
        if (kind == "complete") break;
        if (kind == "package") result["packages"].push_back(next());
        else if (kind == "source") {
            const auto url = next(), ref = next(), commit = next();
            if (!devel::valid_revision({{url, ref}, commit})) throw source_error("invalid captured source revision");
            const auto [entry, inserted] = heads.emplace(std::pair{url, ref}, commit);
            if (!inserted && entry->second != commit) throw source_error("conflicting captured source revisions");
            result["sources"].push_back({{"url", url}, {"ref", ref}, {"commit", commit}});
        } else throw source_error("invalid source receipt entry");
    }
    if (input.peek() != std::char_traits<char>::eof()) throw source_error("trailing source receipt bytes");
    return result;
}

void write_receipt(const fs::path& path, const std::string& contents) {
    // Receipts travel with archives: retain normal 0666-and-umask permissions,
    // while staging in an exclusive private directory without existing aliases.
    auto directory = (path.parent_path() / ".pacmkr-receipt-XXXXXX").string();
    if (!mkdtemp(directory.data())) throw source_error("cannot stage archive source receipt");
    std::string temporary;
    struct Cleanup {
        const std::string& directory;
        const std::string& file;
        ~Cleanup() {
            if (!file.empty()) (void)::unlink(file.c_str());
            (void)::rmdir(directory.c_str());
        }
    } cleanup{directory, temporary};
    temporary = directory + "/receipt";
    process::FileDescriptor output{open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666)};
    if (output.get() < 0) throw source_error("cannot create archive source receipt");
    for (std::size_t written = 0; written < contents.size();) {
        const auto count = write(output.get(), contents.data() + written, contents.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw source_error("cannot write archive source receipt");
        written += static_cast<std::size_t>(count);
    }
    if (close(output.release()) != 0) throw source_error("cannot close archive source receipt");
    fs::rename(temporary, path);
}

std::string package_name(const fs::path& archive) {
    int descriptors[2];
    if (process::pipe_cloexec(descriptors) != 0) throw source_error("cannot read archive metadata");
    process::FileDescriptor reader{descriptors[0]}, writer{descriptors[1]};
    const auto pid = fork();
    if (pid < 0) throw source_error("cannot start archive metadata reader");
    if (pid == 0) {
        reader.reset();
        if (dup2(writer.get(), STDOUT_FILENO) < 0) _exit(127);
        writer.reset();
        execlp("bsdtar", "bsdtar", "-xOf", archive.c_str(), ".PKGINFO", static_cast<char*>(nullptr));
        _exit(127);
    }
    process::Child child{pid};
    writer.reset();
    std::string output;
    std::array<char, 4096> bytes;
    for (;;) {
        const auto count = read(reader.get(), bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count == 0) break;
        if (count < 0 || output.size() + static_cast<std::size_t>(count) > 1024 * 1024) {
            reader.reset();
            throw source_error("cannot capture archive metadata");
        }
        output.append(bytes.data(), static_cast<std::size_t>(count));
    }
    if (child.wait().value_or(1) != 0) throw source_error("cannot extract .PKGINFO");
    std::istringstream lines(output);
    std::optional<std::string> name;
    for (std::string line; std::getline(lines, line);) {
        if (line.find('\0') != std::string::npos) throw source_error("NUL byte in archive package metadata");
        if (line.starts_with("pkgname = ")) {
            if (name) throw source_error("duplicate archive package name");
            name = line.substr(10);
        }
    }
    if (!name || name->empty()) throw source_error("missing archive package name");
    return *name;
}
}

fs::path prepare(const fs::path& log_directory, const fs::path& library) {
    const auto root = fs::canonical(library);
    if (!fs::is_regular_file(root / "buildenv.sh") || !fs::is_directory(root / "buildenv"))
        throw source_error("makepkg library does not provide buildenv hooks");
    const auto overlay = fs::absolute(log_directory / "makepkg-library");
    fs::create_directories(overlay / "buildenv");
    for (const auto& entry : fs::directory_iterator(root)) {
        if (entry.path().filename() == "buildenv") continue;
        fs::create_symlink(entry.path(), overlay / entry.path().filename());
    }
    for (const auto& entry : fs::directory_iterator(root / "buildenv"))
        fs::create_symlink(entry.path(), overlay / "buildenv" / entry.path().filename());
    write_hook(overlay / "buildenv/zz-pacmkr-sources.sh");
    return overlay;
}

void write_hook(const fs::path& path) {
    try { atomic_file::write_private(path, hook); }
    catch (const std::exception& error) {
        throw source_error("cannot write source capture hook: " + std::string(error.what()));
    }
}

bool publish(const fs::path& log_directory, const std::vector<std::string>& archives) {
    try {
        std::set<fs::path> archive_entries;
        for (const auto& archive : archives) {
            if (archive.empty() || archive.find('\0') != std::string::npos || !fs::is_regular_file(archive))
                throw source_error("invalid archive source-receipt path");
            const auto path = fs::absolute(archive);
            archive_entries.insert(fs::canonical(path.parent_path()) / path.filename());
        }
        for (auto sidecar : archive_entries) {
            sidecar += ".pacmkr-sources.json";
            if (archive_entries.contains(sidecar)) throw source_error("overlapping archive source-receipt paths");
        }
        for (const auto& archive : archives) {
            std::error_code error;
            fs::remove(archive + ".pacmkr-sources.json", error);
            if (error) throw source_error("cannot invalidate source receipt");
        }
        const auto start = snapshot(log_directory / "sources.start");
        const auto end = snapshot(log_directory / "sources.end");
        if (start != end || start["sources"].empty()) return false;
        bool published = false;
        for (const auto& archive : archives) {
            const auto name = package_name(archive);
            if (std::find(start["packages"].begin(), start["packages"].end(), name) == start["packages"].end()) continue;
            const auto path = fs::path(archive + ".pacmkr-sources.json");
            write_receipt(path, json{{"format", 1}, {"name", name}, {"sources", start["sources"]},
                           {"sha256", artifact_cache::sha256_file(archive)}}.dump());
            published = true;
        }
        return published;
    } catch (const std::exception&) { return false; }
}

void installed(const std::vector<std::string>& archives) {
    std::vector<devel::BuiltPackage> packages;
    const auto tracked = devel::tracked_packages();
    for (const auto& archive : archives) {
        std::string name;
        try {
            if (!fs::is_regular_file(archive)) continue; // Remote URLs have no local sidecar.
            const fs::path path = archive + ".pacmkr-sources.json";
            if (!fs::exists(path)) {
                if (tracked.empty()) continue;
                name = package_name(archive);
                if (tracked.contains(name)) packages.push_back({name, {}});
                continue;
            }
            name = package_name(archive);
            const auto input = file_io::read_regular_file(path, 1024 * 1024);
            if (!input) throw source_error("cannot read complete source receipt");
            const auto data = json::parse(*input);
            if (data.at("format") != 1 || data.at("name") != name ||
                data.at("sha256") != artifact_cache::sha256_file(archive)) throw source_error("stale source receipt");
            const auto& sources = data.at("sources");
            if (!sources.is_array() || sources.empty()) throw source_error("missing source receipt revisions");
            devel::BuiltPackage package{name, {}};
            std::map<std::pair<std::string, std::string>, std::string> heads;
            for (const auto& source : sources) {
                devel::Revision revision{{source.at("url"), source.at("ref")}, source.at("commit")};
                if (!devel::valid_revision(revision)) throw source_error("invalid source receipt revision");
                const auto [entry, inserted] = heads.emplace(
                    std::pair{revision.source.url, revision.source.ref}, revision.commit);
                if (!inserted && entry->second != revision.commit)
                    throw source_error("conflicting source receipt revisions");
                if (inserted) package.revisions.push_back(std::move(revision));
            }
            packages.push_back(std::move(package));
        } catch (const std::exception&) {
            if (!name.empty() && tracked.contains(name)) packages.push_back({name, {}});
        }
    }
    devel::record(packages);
}
}
