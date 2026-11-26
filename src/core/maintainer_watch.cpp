#include "pacmkr/core/maintainer_watch.h"

#include <cstdlib>
#include <fstream>
#include <string>
#include <system_error>

#include <unistd.h>

namespace pacmkr::maintainer {

std::filesystem::path default_path() {
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg)
        return std::filesystem::path{xdg} / "pacmkr" / "maintainers";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path{home} / ".local" / "state" / "pacmkr" / "maintainers";
    return std::filesystem::temp_directory_path() / "pacmkr-maintainers";
}

Store load(const std::filesystem::path& path) {
    Store store;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) continue;
        store[line.substr(0, tab)] = line.substr(tab + 1);
    }
    return store;
}

bool save(const std::filesystem::path& path, const Store& store) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;

    auto tmp = path;
    tmp += ".tmp." + std::to_string(::getpid());
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        for (const auto& [name, who] : store) out << name << '\t' << who << '\n';
        out.flush();
        if (!out) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

std::optional<std::string> changed_from(const Store& store,
                                        const std::string& name,
                                        const std::string& current) {
    const auto it = store.find(name);
    if (it == store.end() || it->second == current) return std::nullopt;
    return it->second;
}

}  // namespace pacmkr::maintainer
