#pragma once

#include <string>
#include <optional>
#include <filesystem>
#include <vector>

namespace pacmkr::build_cache {

/// Compute a deterministic cache key for a package build.
/// Combines PKGBUILD content hash, source checksums, and optimization flags.
std::string compute_cache_key(
    const std::string& pkgbuild_content,
    const std::vector<std::string>& source_checksums,
    const std::string& opt_flags);

/// Get the cache directory path for a package.
std::filesystem::path cache_dir(const std::string& pkgname);

/// Check if a cached build exists for the given key.
/// Returns the path to the cached .tar.zst if found, std::nullopt otherwise.
std::optional<std::filesystem::path> find_cached(
    const std::string& pkgname,
    const std::string& cache_key);

/// Store a built package in the cache.
void store(
    const std::string& pkgname,
    const std::string& cache_key,
    const std::filesystem::path& built_package);

/// Clean old cache entries older than max_age days (default: 30).
void prune(unsigned max_age_days = 30);

} // namespace pacmkr::build_cache
