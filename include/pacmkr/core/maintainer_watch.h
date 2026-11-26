#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace pacmkr::maintainer {

/// Stored in place of a maintainer name for orphaned AUR packages.
inline constexpr const char* kOrphan = "<orphan>";

/// package name -> last trusted maintainer
using Store = std::map<std::string, std::string>;

/// $XDG_STATE_HOME/pacmkr/maintainers (falling back to ~/.local/state).
std::filesystem::path default_path();

/// Load the store; a missing or unreadable file yields an empty store.
Store load(const std::filesystem::path& path);

/// Atomically write the store (temp file + rename). Returns false on failure.
bool save(const std::filesystem::path& path, const Store& store);

/// Returns the previously trusted maintainer when `current` differs from it.
/// A package that has never been seen returns nullopt.
std::optional<std::string> changed_from(const Store& store,
                                        const std::string& name,
                                        const std::string& current);

}  // namespace pacmkr::maintainer
