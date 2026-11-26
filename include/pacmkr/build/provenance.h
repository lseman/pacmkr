#pragma once
#include <filesystem>
#include <vector>
#include <string>

namespace pacmkr::build::provenance {
/// Private libmakepkg extension captures worktree commits at build start and
/// packaging, using the resolved srcdir and active architecture source arrays.
std::filesystem::path prepare(const std::filesystem::path& log_directory,
                              const std::filesystem::path& library);
/// Hook usable from a private makepkg config, including after libmakepkg loads.
void write_hook(const std::filesystem::path& path);
bool publish(const std::filesystem::path& log_directory,
             const std::vector<std::string>& archives);
/// Call only after successful installation. Verify archive hashes before
/// advancing development-package state; unverified revisions remain unknown.
void installed(const std::vector<std::string>& archives);
}
