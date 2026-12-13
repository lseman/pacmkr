#pragma once
#include "pacmkr/core/search_order.h"

#include <string>
#include <vector>
#include <optional>
#include <map>
#include <filesystem>
#include <json.hpp>
#include "pacmkr/backend/aur_rpc.h"

namespace pacmkr::aur_cache {

/// Sort order for AUR search results.
using SortOrder = SearchOrder;

enum class InitMode { RefreshStale, LoadOnly };

/// Initialize cache: load from disk, then refresh stale checks by default.
/// LoadOnly leaves network selection to the caller (e.g. upgrade detection).
/// force_refresh explicitly fetches the catalog regardless of mode.
void init(bool force_refresh = false, InitMode mode = InitMode::RefreshStale);

/// Release in-memory cache state. Persisted entries can be reloaded with init.
void shutdown();

/// Merge validated successful info batches and their check times in one save.
/// Failed names retain their previous metadata and timestamps. Successful
/// negative answers remove obsolete metadata.
/// Disk-write failures warn and retain the successful answers in memory.
void apply_info(const aur_rpc::InfoResult& result);

/// Get all cached AUR package names (for iteration).
std::vector<std::string> get_all_names();

/// Get a single cached AUR package by name (fast lookup).
std::optional<nlohmann::json> get(const std::string& name);

/// Search names and descriptions, discovering remote candidates on demand.
/// Successful token searches are cached for three hours. Network failures
/// retain cached results; uncached typo-only description matches may be absent.
/// Explicit metric sorts inspect all matches before applying the result limit.
struct SearchResult {
    std::string name;
    std::string version;
    std::string pkgname;
    std::string desc;
    unsigned int numvotes;
    double popularity{0.0};             // AUR v5 Popularity score
    unsigned long long outofdate_ts{};  // AUR out-of-date flag timestamp
    double relevance_score{0.0};        // BM25 search relevance score
    std::vector<std::string> provides{}; // provided names, version constraints removed
    unsigned long long last_modified{}; // AUR recipe modification time
};
std::vector<SearchResult> search(const std::string& query, unsigned int limit = 10, SortOrder order = SortOrder::Relevance);

/// Check if a package exists in the AUR cache.
bool has(const std::string& name);

/// Whether metadata was loaded from disk and its regular cache file has a
/// non-future modification time less than three hours old. Individual upgrade
/// checks use checked_recently() for per-package freshness.
bool is_fresh();

/// Merge AUR RPC result objects into the memory and disk cache.
void merge_results(const nlohmann::json& results);

/// Record that `names` were just checked against the AUR. Names absent from the
/// merged results are thereby known to not exist in the AUR (rather than merely
/// missing from the cache), so a later upgrade check need not re-query them.
void note_checked(const std::vector<std::string>& names);

/// Whether `name` was checked against the AUR recently enough to trust the
/// cache (present -> use cached version; absent -> not an AUR package).
bool checked_recently(const std::string& name);

/// Compare the complete cached AUR version with the local version using
/// libalpm. Missing versions are unknown, not updates. The independent AUR
/// out-of-date flag is returned as outofdate_ts (zero for absent/null flags).
struct OutOfDateInfo {
    bool is_out_of_date;
    std::string aur_version;  // from AUR JSON "pkgver" or git clone
    unsigned long long outofdate_ts;  // AUR outofdate timestamp (0 = up-to-date)
};
OutOfDateInfo check_ootd(const std::string& pkgname, const std::string& local_version);

/// Get cache file path.
std::filesystem::path cache_path();

/// Force refresh the cache from the AUR API.
void refresh();

/// Cleanup structure for reporting results.
struct CleanupStats {
    std::uint64_t sources_removed{0};  // Number of source dirs removed
    std::uint64_t logs_removed{0};     // Number of build log dirs removed
    std::uint64_t bytes_freed{0};      // Approximate bytes freed
};

/// Remove AUR source directories and build logs older than `max_age_days`.
/// Skip symlinks and filesystem failures; estimate bytes only for directories
/// successfully removed, excluding symlink targets.
CleanupStats cleanup_sources_and_logs(unsigned int max_age_days = 30);

} // namespace pacmkr::aur_cache
