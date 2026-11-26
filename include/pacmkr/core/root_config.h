#pragma once
#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <glob.h>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace pacmkr::root_config {
// Resolve symlinks as the build root would: /usr/... symlink targets refer to
// that root, never to a coincidentally installed host tool or configuration.
inline std::filesystem::path path(const std::filesystem::path& root, const std::filesystem::path& relative) {
    namespace fs = std::filesystem;
    std::deque<fs::path> pending;
    for (const auto& part : relative.relative_path()) pending.push_back(part);
    auto result = fs::canonical(root);
    const auto boundary = result;
    unsigned int links{};
    while (!pending.empty()) {
        const auto part = pending.front(); pending.pop_front();
        if (part == "." || part.empty()) continue;
        if (part == "..") { if (result != boundary) result = result.parent_path(); continue; }
        const auto candidate = result / part;
        std::error_code error;
        const auto status = fs::symlink_status(candidate, error);
        if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory)
            throw fs::filesystem_error("cannot inspect build-root path", candidate, error);
        if (!fs::is_symlink(status)) { result = candidate; continue; }
        if (++links > 40) throw std::runtime_error("too many symlinks in build-root path");
        const auto target = fs::read_symlink(candidate);
        if (target.is_absolute()) result = boundary;
        const auto components = target.relative_path();
        std::vector<fs::path> parts(components.begin(), components.end());
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) pending.push_front(*it);
    }
    return result;
}
struct Configuration {
    std::string text;
    std::vector<std::filesystem::path> files;
};
// Expand pacman Include directives with target-root path semantics. This is a
// read-only view; it never downloads databases or alters the global ALPM handle.
inline Configuration pacman(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    Configuration result;
    std::set<fs::path> active;
    const auto trim = [](const std::string& value) {
        const auto first = value.find_first_not_of(" \t\r\n");
        return first == std::string::npos ? std::string{} : value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
    };
    std::function<void(const fs::path&, unsigned int)> load;
    load = [&](const fs::path& relative, unsigned int depth) {
        const auto file = path(root, relative);
        if (depth > 16 || result.files.size() >= 512 || !active.insert(file).second)
            throw std::runtime_error("recursive or excessive build-root configuration includes");
        if (fs::file_size(file) > 1024 * 1024) throw std::runtime_error("oversized build-root configuration");
        std::ifstream input(file);
        if (!input) throw std::runtime_error("cannot read build-root configuration: " + file.string());
        result.files.push_back(file);
        for (std::string line; std::getline(input, line);) {
            const auto content = line.substr(0, line.find('#'));
            const auto separator = content.find('=');
            if (separator == std::string::npos || trim(content.substr(0, separator)) != "Include") {
                result.text += line + '\n';
                if (result.text.size() > 8 * 1024 * 1024) throw std::runtime_error("build-root configuration exceeds 8 MiB");
                continue;
            }
            fs::path include = trim(content.substr(separator + 1));
            if (include.is_relative()) throw std::runtime_error("build-root Include paths must be absolute");
            const auto parent = path(root, include.parent_path());
            std::string prefix;
            for (const auto c : parent.string()) {
                if (std::string("[]?*\\").find(c) != std::string::npos) prefix += '\\';
                prefix += c;
            }
            const auto pattern = prefix + '/' + include.filename().string();
            glob_t matches{};
            const auto status = glob(pattern.c_str(), 0, nullptr, &matches);
            struct Free { glob_t* value; ~Free() { globfree(value); } } cleanup{&matches};
            if (status != 0) throw std::runtime_error("cannot expand build-root Include: " + include.string());
            for (std::size_t i = 0; i < matches.gl_pathc; ++i)
                load(fs::path(matches.gl_pathv[i]).lexically_relative(fs::canonical(root)), depth + 1);
        }
        active.erase(file);
    };
    load("etc/pacman.conf", 0);
    return result;
}
}
