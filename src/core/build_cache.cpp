#include "pacmkr/build_cache.h"

#include <unistd.h>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <array>

namespace pacmkr::build_cache {

namespace {

/// Compute SHA256 hash of data by writing to a temp file and piping to sha256sum.
std::string sha256(const std::string& data) {
    // Write data to a temporary file to avoid shell quoting issues
    char tmpl[] = "/tmp/pacmkr-hash-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return "";

    {
        std::array<char, 8192> buf;
        size_t offset = 0;
        while (offset < data.size()) {
            size_t to_write = std::min(buf.size(), data.size() - offset);
            memcpy(buf.data(), data.data() + offset, to_write);
            ssize_t n = write(fd, buf.data(), to_write);
            if (n <= 0) break;
            offset += n;
        }
    }
    close(fd);

    std::array<char, 128> output{};
    std::unique_ptr<FILE, decltype(&pclose)> pipe(
        popen(("sha256sum " + std::string(tmpl)).c_str(), "r"), pclose);
    if (!pipe) {
        unlink(tmpl);
        return "";
    }

    if (fgets(output.data(), output.size(), pipe.get())) {
        output[strcspn(output.data(), " \n")] = 0;
        unlink(tmpl);
        return std::string(output.data());
    }

    unlink(tmpl);
    return "";
}

/// Get the cache base directory.
std::filesystem::path base_dir() {
    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    std::filesystem::path base;
    if (xdg_cache && std::string(xdg_cache).size() > 0) {
        base = xdg_cache;
    } else {
        const char* home = std::getenv("HOME");
        if (!home) return std::filesystem::temp_directory_path() / "pacmkr" / "build-cache";
        base = home;
    }
    return base / ".cache" / "pacmkr" / "build-cache";
}

} // anonymous

std::string compute_cache_key(
    const std::string& pkgbuild_content,
    const std::vector<std::string>& source_checksums,
    const std::string& opt_flags) {

    std::ostringstream stream;
    stream << "pkgbuild:" << pkgbuild_content << "|"
           << "opt:" << opt_flags << "|";
    for (auto& cs : source_checksums) {
        stream << "sha256:" << cs << "|";
    }

    return sha256(stream.str());
}

std::filesystem::path cache_dir(const std::string& pkgname) {
    return base_dir() / pkgname;
}

std::optional<std::filesystem::path> find_cached(
    const std::string& pkgname,
    const std::string& cache_key) {

    auto dir = cache_dir(pkgname) / cache_key;
    auto pkg_path = dir / (pkgname + ".pkg.tar.zst");

    if (!std::filesystem::exists(pkg_path) || !std::filesystem::is_regular_file(pkg_path)) {
        return std::nullopt;
    }

    // Check modification time — skip cache entries older than 30 days
    auto file_time = std::filesystem::last_write_time(pkg_path);
    auto file_epoch = file_time.time_since_epoch();
    auto file_secs = std::chrono::duration_cast<std::chrono::seconds>(file_epoch).count();

    auto now_epoch = std::chrono::system_clock::now().time_since_epoch();
    auto now_secs = std::chrono::duration_cast<std::chrono::seconds>(now_epoch).count();

    if ((now_secs - file_secs) < 30 * 86400) {
        return pkg_path;
    }

    return std::nullopt;
}

void store(
    const std::string& pkgname,
    const std::string& cache_key,
    const std::filesystem::path& built_package) {

    auto dir = cache_dir(pkgname) / cache_key;
    std::filesystem::create_directories(dir);

    // Copy the built package into cache
    auto cached_pkg = dir / built_package.filename();
    std::filesystem::copy_file(built_package, cached_pkg,
                               std::filesystem::copy_options::overwrite_existing);
}

void prune(unsigned max_age_days) {
    auto base = base_dir();
    if (!std::filesystem::exists(base)) return;

    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto limit_secs = static_cast<long long>(max_age_days) * 86400;

    for (auto& entry : std::filesystem::directory_iterator(base)) {
        if (!entry.is_directory()) continue;

        for (auto& cache_entry : std::filesystem::directory_iterator(entry.path())) {
            if (!cache_entry.is_directory()) continue;

            auto file_time = cache_entry.last_write_time();
            auto file_epoch = file_time.time_since_epoch();
            auto age = std::chrono::duration_cast<std::chrono::seconds>(now - file_epoch).count();

            if (age > static_cast<long long>(limit_secs)) {
                std::filesystem::remove_all(cache_entry.path());
            }
        }
    }
}

} // namespace pacmkr::build_cache
