#pragma once

#include <string>
#include <vector>
#include <optional>

namespace pacmkr::hybrid_search {

/// Unified search result that can hold either a repo package or AUR package.
enum class Source { Repository, AUR };

struct Result {
    Source source;
    std::string name;
    std::string version;
    std::optional<std::string> desc;
    std::string origin_db;      // For repos: "core", "extra", etc.
    double relevance_score{0.0}; // BM25 search relevance score
    unsigned int numvotes{0};    // For AUR packages
    double popularity{0.0};      // For AUR packages
    bool out_of_date{false};     // For AUR packages flagged out of date
};

/// Search both repositories and AUR, returning unified results sorted by relevance.
std::vector<Result> search(
    const std::string& query,
    unsigned int limit = 10);

} // namespace pacmkr::hybrid_search
