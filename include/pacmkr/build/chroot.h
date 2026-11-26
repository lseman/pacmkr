#pragma once
#include "pacmkr/app/cli.h"
#include "pacmkr/core/config.h"
#include "pacmkr/build/pkgbuild.h"
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace pacmkr::build::chroot {
struct Invocation {
    std::vector<std::string> command;
    std::map<std::string, std::string> environment;
    std::filesystem::path directory, products, destination, manifest, recipe;
    std::vector<std::string> names;
    std::string base;
};
void validate(const cli::Cli& options);
int authorize();
// Prepare private configuration and output directories; all arguments remain
// separate argv entries. Only devtools performs privileged chroot setup.
Invocation prepare(const cli::Cli& options, const config::Config& config,
                   const pkgbuild::Pkgbuild& recipe, const std::filesystem::path& log_directory,
                   const std::vector<std::string>& makepkg_arguments);
// Publish only outputs from this invocation's initially empty product directory.
// The manifest binds exact archive/signature hashes for the parent installer.
void publish(const Invocation& invocation, const cli::Cli& options);
std::vector<std::string> archives(const cli::Cli& options, const std::filesystem::path& recipe);
// Pin the prepared root's package metadata, known configuration and build tools.
std::string snapshot(const std::filesystem::path& directory);
}
