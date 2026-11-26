#pragma once

#include "pacmkr/app/cli.h"
#include "pacmkr/core/config.h"
#include "pacmkr/build/pkgbuild.h"

#include <string>
#include <vector>
#include <filesystem>
#include <map>

namespace pacmkr::build {
namespace checkpoint { class Session; }

/// Install finished archives with a narrow privileged child when needed,
/// then commit verified source receipts in the invoking user's state.
int install_archives(const std::vector<std::string>& archives, const cli::Cli& cli);

/// Query makepkg for the exact split-package outputs, regardless of compression
/// or PKGDEST. Throws on missing output files or a failed package-list query.
std::vector<std::string> package_archives(const std::filesystem::path& pkgbuild,
                                        const cli::Cli& cli, const config::Config& config);

/// Orchestrate makepkg with our optimization flags.
struct BuildOrchestrator {
    const cli::Cli& cli;
    const config::Config& config;
    pkgbuild::Pkgbuild pkgbuild;

    BuildOrchestrator(const cli::Cli& cli, const config::Config& config,
                      pkgbuild::Pkgbuild pkgbuild, std::string dependency_snapshot = {});

    /// Run makepkg, then install its exact output archives when requested.
    int run();

    /// Get the package version string.
    std::string version() const;

    /// Total build duration in milliseconds (set by run()).
    int total_duration_ms() const { return static_cast<int>(total_duration_.count()); }

private:
    std::filesystem::path log_dir_{};
    std::chrono::milliseconds total_duration_{};
    std::uint64_t event_sequence_{};
    std::string dependency_snapshot_;
    int run_build();
    void record_event(const std::string& type, const std::string& text = {}, int exit_code = -1);
    void setup_environment();
    
    /// Execute makepkg with the given arguments, capturing output to log_file.
    int execute_makepkg(const std::vector<std::string>& args,
                         const std::filesystem::path& log_file);
};

/// Check that required tools are available.
void check_requirements();

/// Run builds for multiple packages in parallel (limited by max_jobs).
/// Returns 0 on success, non-zero on failure.
int run_parallel_builds(const std::vector<std::string>& package_dirs,
                        const cli::Cli& base_cli, const config::Config& config,
                        int max_jobs = 4,
                        const std::vector<std::string>& build_only_dirs = {},
                        checkpoint::Session* checkpoint = nullptr,
                        std::map<std::string, std::vector<std::string>>* built_archives = nullptr);

/// Shared grouped scheduler for installs, upgrades and explicit AUR builds.
/// Build-only targets produce archives; dependency groups still install before
/// their consumers. No output of a failed stage is installed.
int run_build_plan(const std::map<std::string, std::vector<std::string>>& dependencies,
                   const std::map<std::string, std::string>& directories,
                   const cli::Cli& cli, const config::Config& config, int max_jobs = 4,
                   const std::vector<std::string>& build_only_targets = {});

} // namespace pacmkr::build
