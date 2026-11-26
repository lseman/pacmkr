#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace pacmkr::operations {

/// pacmkr's own forms, which name no operation.
enum class Shorthand { None, Upgrade, Search };

/// Upgrade is a bare invocation, with at most upgrade options. Search is one or
/// more terms with install options. Anything unrecognized is None, so a
/// mistyped flag never starts an upgrade or an install.
Shorthand classify_shorthand(const std::vector<std::string>& args);

/// Parse menu input such as "1 3 5-7" into choices from 1 to count, keeping the
/// order and dropping repeats. Empty input chooses nothing; any invalid part
/// rejects the whole input.
std::optional<std::vector<std::size_t>> parse_selection(const std::string& input,
                                                        std::size_t count);

/// True only for a system-upgrade invocation (-Su/-Syu or long equivalents).
/// A database-only refresh (-Sy) is deliberately not an upgrade.
bool is_sync_upgrade(const std::vector<std::string>& args);

/// Build the single, atomic pacman transaction used for repository upgrades.
std::vector<std::string> repo_upgrade_args(bool refresh_databases,
                                           bool no_confirm);

/// True for pacman's -Qm form or pacmkr's --list-foreign alias.
bool is_foreign_package_query(const std::vector<std::string>& args);

/// True when a query requests names-only output (-q/--quiet).
bool is_quiet_query(const std::vector<std::string>& args);

/// True when the invocation can modify the system package database or cache.
bool requires_root(const std::vector<std::string>& args);

} // namespace pacmkr::operations
