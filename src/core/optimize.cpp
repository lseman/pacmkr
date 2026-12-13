#include "pacmkr/core/optimize.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/root_config.h"

#include <cstdlib>
#include <iostream>
#include <fstream>
#include <sstream>
#include <thread>
#include <numeric>
#include <filesystem>
#include <unistd.h>

namespace pacmkr::optimize {

namespace {

bool tool_available(const cli::Cli& options, const std::string& name) {
    if (options.chroot.empty()) return find_tool(name).has_value();
    namespace fs = std::filesystem;
    const auto path = root_config::path(options.chroot / "root", fs::path("usr/bin") / name);
    const auto status = fs::status(path);
    return fs::is_regular_file(status) &&
        (status.permissions() & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) != fs::perms::none;
}

} // anonymous

// ─── OptConfig ───────────────────────────────────────────────────────

bool OptConfig::compiler_supports_graphite(cli::Compiler c) {
    return c == cli::Compiler::Gcc;
}

bool OptConfig::compiler_supports_polly(cli::Compiler c) {
    return c == cli::Compiler::Clang;
}

/// Check if an optimization mode is active (explicitly enabled or auto + available).
static bool opt_active(cli::OptMode mode, bool available) {
    if (mode == cli::OptMode::Enabled) return true;
    if (mode == cli::OptMode::Disabled) return false;
    // Auto: enable only if the underlying tool is available.
    return available;
}

OptConfig OptConfig::from_cli(const cli::Cli& cli) {
    OptConfig cfg{};

    // Detect compiler
    if (cli.cc.has_value()) {
        cfg.compiler = *cli.cc;
    } else if (const char* cc_env = std::getenv("CC")) {
        std::string cc(cc_env);
        cfg.compiler = (cc.find("clang") != std::string::npos) ? cli::Compiler::Clang : cli::Compiler::Gcc;
    } else {
        cfg.compiler = cli::Compiler::Gcc;  // default
    }

    // Resolve graphite/polly based on compiler compatibility and availability.
    const bool graphite_avail = cfg.compiler == cli::Compiler::Gcc &&
                                tool_available(cli, "gcc");
    const bool polly_avail = cfg.compiler == cli::Compiler::Clang &&
                             tool_available(cli, "polly-opt");

    cfg.graphite = opt_active(cli.graphite, graphite_avail);
    cfg.polly = opt_active(cli.polly, polly_avail);

    if (cfg.graphite && cfg.polly) {
        std::cerr << "warning: graphite and polly are incompatible, disabling both\n";
        cfg.graphite = false;
        cfg.polly = false;
    }

    // LTO: auto-detect by checking if the compiler supports -flto=auto.
    cfg.lto = opt_active(cli.lto, tool_available(cli, cfg.compiler == cli::Compiler::Gcc ? "gcc" : "clang"));

    // Mold: enabled if explicitly set, auto, and tool available.
    cfg.mold = opt_active(cli.mold, tool_available(cli, "mold"));

    return cfg;
}

std::tuple<std::string, std::string, std::string> OptConfig::apply_flags() const {
    auto get_env = [](const char* var) -> std::string {
        auto* val = std::getenv(var);
        return val ? val : "";
    };

    return apply_flags_to(get_env("CFLAGS"), get_env("CXXFLAGS"), get_env("LDFLAGS"));
}

std::tuple<std::string, std::string, std::string> OptConfig::apply_flags_to(
    std::string cflags, std::string cxxflags, std::string ldflags) const {

    // Graphite optimizations (GCC polyhedral)
    if (graphite) {
        std::string gf = " -fgraphite-identity -floop-interchange -floop-nest-optimize"
                         " -ftree-loop-distribution -ftree-vectorize";
        cflags += gf;
        cxxflags += gf;
    }

    // Polly optimizations (Clang polyhedral)
    if (polly) {
        std::string pf = " -mllvm -polly";
        cflags += pf;
        cxxflags += pf;
        ldflags += " -mllvm -polly";
    }

    // LTO
    if (lto) {
        std::string lto_flag = (compiler == cli::Compiler::Gcc) ? "-flto=auto" : "-flto";
        cflags += " " + lto_flag;
        cxxflags += " " + lto_flag;
        ldflags += " " + lto_flag;
        // GCC needs the linker plugin for full LTO
        if (compiler == cli::Compiler::Gcc) {
            ldflags += " -fuse-linker-plugin";
        }
    }

    // Mold linker
    if (mold) {
        if (ldflags.find("-fuse-ld=") != std::string::npos) {
            size_t pos = ldflags.find("-fuse-ld=");
            auto end = ldflags.find(' ', pos);
            std::string before = ldflags.substr(0, pos);
            std::string after = (end != std::string::npos) ? ldflags.substr(end) : "";
            ldflags = before + " -fuse-ld=mold" + after;
        } else {
            ldflags += " -fuse-ld=mold";
        }
        // GDB index speeds up symbol lookup in large binaries
        ldflags += " -Wl,--gdb-index";
    }

    // Trim
    auto trim = [](std::string& s) {
        auto start = s.find_first_not_of(" \t");
        if (start != std::string::npos) s = s.substr(start);
        auto end = s.find_last_not_of(" \t");
        if (end != std::string::npos) s = s.substr(0, end + 1);
    };
    trim(cflags); trim(cxxflags); trim(ldflags);

    return {cflags, cxxflags, ldflags};
}

void OptConfig::apply_compiler_env() const {
    setenv("CC", compiler == cli::Compiler::Gcc ? "gcc" : "clang", 1);
    setenv("CXX", compiler == cli::Compiler::Gcc ? "g++" : "clang++", 1);
}

std::string OptConfig::summary() const {
    std::vector<std::string> parts;
    if (graphite) parts.push_back("graphite");
    if (polly) parts.push_back("polly");
    if (lto) parts.push_back("lto");
    if (mold) parts.push_back("mold");

    return parts.empty() ? "none" : std::accumulate(parts.begin(), parts.end(), std::string{},
        [](std::string a, const std::string& b) { return a.empty() ? b : a + "," + b; });
}

// ─── Tool lookup ─────────────────────────────────────────────────────

std::optional<std::string> find_tool(const std::string& name) {
    if (name.empty() || name.find('\0') != std::string::npos) return std::nullopt;
    auto executable = [](const std::filesystem::path& candidate) -> std::optional<std::string> {
        std::error_code error;
        if (!std::filesystem::is_regular_file(candidate, error) ||
            access(candidate.c_str(), X_OK) != 0) return std::nullopt;
        return candidate.string();
    };
    if (name.find('/') != std::string::npos) return executable(name);

    std::string search_path;
    if (const auto* value = std::getenv("PATH")) {
        search_path = value;
    } else {
        const auto size = confstr(_CS_PATH, nullptr, 0);
        if (size == 0) return std::nullopt;
        search_path.resize(size);
        if (confstr(_CS_PATH, search_path.data(), size) != size) return std::nullopt;
        search_path.pop_back(); // confstr includes the terminating NUL.
    }
    std::size_t begin = 0;
    for (;;) {
        const auto end = search_path.find(':', begin);
        const auto directory = search_path.substr(begin, end - begin);
        const auto candidate = (directory.empty() ? std::filesystem::path{"."} :
                                                   std::filesystem::path{directory}) / name;
        if (auto result = executable(candidate)) return result;
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return std::nullopt;
}

} // namespace pacmkr::optimize
