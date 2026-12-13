#pragma once
#include "pacmkr/core/search_order.h"

#include <string>
#include <vector>
#include <optional>

namespace pacmkr::hybrid_search {

using SortOrder = SearchOrder;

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
    unsigned long long last_modified{0};
};

/// Search both repositories and AUR. Relevance is the default; explicit metric
/// sorts retain exact-name priority and consider all matches before truncation.
std::vector<Result> search(
    const std::string& query,
    unsigned int limit = 10, SortOrder order = SortOrder::Relevance);

} // namespace pacmkr::hybrid_search
