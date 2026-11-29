#pragma once

#include <string>
#include <vector>
#include <optional>
#include <map>
#include <filesystem>
#include <json.hpp>
#include "pacmkr/backend/aur_rpc.h"

namespace pacmkr::aur_cache {

/// Sort order for AUR search results.
enum class SortOrder { Votes, Updated, Popular };

/// Initialize cache: load from disk or fetch fresh data.
void init(bool force_refresh = false);

/// Release in-memory cache state. Persisted entries can be reloaded with init.
void shutdown();

/// Merge validated successful info batches and their check times in one save.
/// Failed names retain their previous metadata and timestamps. Successful
/// negative answers remove obsolete metadata.
void apply_info(const aur_rpc::InfoResult& result);

/// Get all cached AUR package names (for iteration).
std::vector<std::string> get_all_names();

/// Get a single cached AUR package by name (fast lookup).
std::optional<nlohmann::json> get(const std::string& name);

/// Search names and descriptions, discovering remote candidates on demand.
/// Successful token searches are cached for three hours. Network failures
/// retain cached results; uncached typo-only description matches may be absent.
struct SearchResult {
    std::string name;
    std::string version;
    std::string pkgname;
    std::string desc;
    unsigned int numvotes;
    double popularity{0.0};             // AUR v5 Popularity score
    unsigned long long outofdate_ts{};  // For --sortby=updated
    double relevance_score{0.0};        // BM25 search relevance score
    std::vector<std::string> provides{}; // provided names, version constraints removed
};
std::vector<SearchResult> search(const std::string& query, unsigned int limit = 10, SortOrder order = SortOrder::Votes);

/// Check if a package exists in the AUR cache.
bool has(const std::string& name);

/// Whether cached metadata is recent enough for an upgrade check.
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

/// Get the out-of-date status for a local package (from cache).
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
CleanupStats cleanup_sources_and_logs(unsigned int max_age_days = 30);

} // namespace pacmkr::aur_cache
