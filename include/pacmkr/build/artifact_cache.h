#pragma once
#include "pacmkr/app/cli.h"
#include "pacmkr/build/pkgbuild.h"
#include "pacmkr/core/config.h"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace pacmkr::build::artifact_cache {
struct Identity {
    std::filesystem::path manifest;
    std::string fingerprint;
};

/// Conservative opt-in cache for recipes whose remote sources have strong
/// checksums. Hash recipe inputs, configuration, tools, environment and the
/// caller's installed-package snapshot. VCS/dynamic-version recipes decline.
std::optional<Identity> identify(const pkgbuild::Pkgbuild& recipe, const cli::Cli& cli,
                                const config::Config& config, const std::string& dependencies);
std::optional<std::vector<std::string>> lookup(const Identity& identity);
bool record(const Identity& identity, const std::vector<std::string>& archives);
void invalidate(const Identity& identity);
std::string sha256_file(const std::filesystem::path& path);
std::string sha256_text(const std::string& text);
}
