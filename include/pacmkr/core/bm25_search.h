#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pacmkr::bm25 {

/// Split on non-alphanumeric characters, preserving case. Returned views borrow
/// the input; its storage must outlive them. Scoring normalizes case internally.
std::vector<std::string_view> tokenize(std::string_view text);

/// Single-document convenience scores. For ranking a collection, use search()
/// so IDF and average field lengths reflect the entire supplied corpus.
double score(std::string_view query, std::string_view text);
double score_fields(std::string_view query,
                    std::string_view name,
                    std::string_view description);

struct RankedResult {
    std::string label;
    double score;
    std::size_t index{}; // original item position, including duplicate labels
};

/// Immutable, reusable inverted index. Queries share corpus statistics and
/// score postings rather than repeatedly tokenizing every document.
class Index {
public:
    using Item = std::pair<std::string, std::string>;
    explicit Index(std::span<const Item> items);
    std::vector<RankedResult> search(std::string_view query, unsigned int limit = 10) const;
    /// Portable binary cache with a corpus fingerprint and corruption checksum.
    /// Stale, old-format or malformed data is ignored. Writes are atomic.
    /// Saved cache files are user-private; failed writes preserve the old cache.
    bool save(const std::filesystem::path& path, std::uint64_t fingerprint) const;
    static std::optional<Index> load(const std::filesystem::path& path, std::uint64_t fingerprint);
    /// Load without knowing the fingerprint yet; returns the stored one so
    /// the caller can validate it once its corpus is known.
    static std::optional<std::pair<Index, std::uint64_t>> load_any(const std::filesystem::path& path);
    static std::uint64_t fingerprint(std::span<const Item> items);
private:
    struct Data;
    explicit Index(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
    std::shared_ptr<const Data> data_;
};

/// Rank (name, description) documents using field-weighted BM25 (name weight 2,
/// description weight 1), corpus IDF, and per-field length normalization.
/// Every distinct query word must match either field. Exact tokens, prefixes,
/// infixes (3+ characters), and bounded Levenshtein typos (4+ characters) are
/// supported. Full exact names rank first; score ties resolve by name then index.
/// A zero limit or empty/punctuation-only query returns no results.
std::vector<RankedResult> search(
    std::string_view query,
    const std::vector<std::pair<std::string, std::string>>& items,
    unsigned int limit = 10);

} // namespace pacmkr::bm25
