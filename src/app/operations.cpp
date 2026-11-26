#include "pacmkr/app/operations.h"

#include <algorithm>
#include <charconv>
#include <set>

namespace pacmkr::operations {

Shorthand classify_shorthand(const std::vector<std::string>& args) {
    // Options that make sense both when upgrading and when installing.
    static const std::set<std::string> flags{"--noconfirm", "-n", "--noreview", "--rmdeps",
        "--nocheck", "--pgpfetch", "--keepsrc", "--cleanafter", "--needed"};
    static const std::set<std::string> values{"--config", "--aur-dir", "--ignore", "--ignoregroup",
        "--overwrite", "--provider", "--lto", "--mold", "--graphite", "--polly", "--cc", "--mflags",
        "--build-jobs", "--fetch-jobs", "--chroot"};
    static const std::set<std::string> upgrade_flags{"--devel", "--nodevel", "--dry-run"};
    static const std::set<std::string> search_flags{"--force", "--rebuild"};

    bool terms = false, upgrade_only = false, search_only = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& argument = args[i];
        if (argument.empty()) return Shorthand::None;
        if (argument.front() != '-') { terms = true; continue; }
        const auto separator = argument.find('=');
        const auto name = argument.substr(0, separator);
        if (separator == std::string::npos && flags.contains(name)) continue;
        if (separator == std::string::npos && upgrade_flags.contains(name)) { upgrade_only = true; continue; }
        if (separator == std::string::npos && search_flags.contains(name)) { search_only = true; continue; }
        if (!values.contains(name) && name != "--limit") return Shorthand::None;
        if (name == "--limit") search_only = true;
        if (separator == std::string::npos && ++i == args.size()) return Shorthand::None;
    }
    if (terms) return upgrade_only ? Shorthand::None : Shorthand::Search;
    return search_only ? Shorthand::None : Shorthand::Upgrade;
}

std::optional<std::vector<std::size_t>> parse_selection(const std::string& input,
                                                        std::size_t count) {
    const auto separator = [](char c) { return c == ' ' || c == '\t' || c == ',' || c == '\r'; };
    const auto number = [count](const char* first, const char* last) -> std::optional<std::size_t> {
        std::size_t value{};
        const auto [end, error] = std::from_chars(first, last, value);
        if (error != std::errc{} || end != last || value == 0 || value > count) return std::nullopt;
        return value;
    };
    std::vector<std::size_t> chosen;
    for (auto begin = input.begin(); begin != input.end();) {
        if (separator(*begin)) { ++begin; continue; }
        const auto end = std::find_if(begin, input.end(), separator);
        const std::string part(begin, end);
        begin = end;
        const auto dash = part.find('-');
        const auto first = number(part.data(), part.data() + std::min(dash, part.size()));
        const auto last = dash == std::string::npos
            ? first : number(part.data() + dash + 1, part.data() + part.size());
        if (!first || !last || *first > *last) return std::nullopt;
        for (auto value = *first; value <= *last; ++value)
            if (std::find(chosen.begin(), chosen.end(), value) == chosen.end()) chosen.push_back(value);
    }
    return chosen;
}

bool is_sync_upgrade(const std::vector<std::string>& args) {
    bool sync = false;
    bool sysupgrade = false;

    for (const auto& arg : args) {
        if (arg == "--sync" || arg == "-S") {
            sync = true;
            continue;
        }
        if (arg == "--sysupgrade") {
            sysupgrade = true;
            continue;
        }
        if (arg.size() > 2 && arg[0] == '-' && arg[1] == 'S') {
            sync = true;
            for (std::size_t i = 2; i < arg.size(); ++i) {
                if (arg[i] == 'u') sysupgrade = true;
            }
        }
    }

    return sync && sysupgrade;
}

std::vector<std::string> repo_upgrade_args(bool refresh_databases,
                                           bool no_confirm) {
    std::vector<std::string> args;
    args.emplace_back(refresh_databases ? "-Syu" : "-Su");
    if (no_confirm) args.emplace_back("--noconfirm");
    return args;
}

bool is_foreign_package_query(const std::vector<std::string>& args) {
    for (const auto& arg : args) {
        if (arg == "--list-foreign") return true;
        if (arg.size() > 2 && arg[0] == '-' && arg[1] == 'Q' &&
            arg.find('m', 2) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_quiet_query(const std::vector<std::string>& args) {
    for (const auto& arg : args) {
        if (arg == "--quiet") return true;
        if (arg.size() > 2 && arg[0] == '-' && arg[1] == 'Q' &&
            arg.find('q', 2) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool requires_root(const std::vector<std::string>& args) {
    bool sync = false;
    bool sync_read_only = false;
    bool sync_mutating = false;

    for (const auto& arg : args) {
        if (arg == "repo" || arg == "--native-system-upgrade" ||
            arg == "--remove" || arg == "--upgrade" || arg == "--database" ||
            arg == "--clean" || arg == "--sysupgrade" || arg == "--downloadonly" ||
            arg == "--refresh" || arg == "--install" || arg == "-u")
            return true;
        if (arg == "--sync") { sync = true; continue; }
        if (arg == "--search" || arg == "--info" || arg == "--list" || arg == "--groups") {
            sync_read_only = true;
            continue;
        }
        if (arg.size() >= 2 && arg.front() == '-' && arg[1] != '-') {
            switch (arg[1]) {
                case 'R': case 'U': case 'D': return true;
                case 'S':
                    sync = true;
                    for (std::size_t i = 2; i < arg.size(); ++i) {
                        const char flag = arg[i];
                        if (flag == 's' || flag == 'i' || flag == 'l' || flag == 'g')
                            sync_read_only = true;
                        if (flag == 'c' || flag == 'u' || flag == 'y' || flag == 'w')
                            sync_mutating = true;
                    }
                    continue;
                default: continue;
            }
        }
    }

    return sync && (sync_mutating || !sync_read_only);
}

} // namespace pacmkr::operations
