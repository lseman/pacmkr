#include "pacmkr/backend/hybrid_search.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/core/bm25_search.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <map>
#include <set>
#include <unistd.h>

namespace pacmkr::hybrid_search {

namespace {

// Weights follow yay's blend: relevance dominates, community signals break
// near-ties decisively. Repository packages are curated, so they carry the
// highest prior, just as yay gives them maximum popularity.
constexpr double kRelevanceWeight = 0.65;
constexpr double kPopularityWeight = 0.35;
// An exact provides match ("java-runtime") is nearly as relevant as a name
// match, but a package actually named so still wins (yay uses 0.8 as well).
constexpr double kProvidesMatch = 0.8;

double popularity_prior(const Result& result) {
    if (result.source == Source::Repository) return 1.0;
    // Saturating curves: 30 votes or 0.5 popularity reach half weight.
    const double votes = 1.0 - 30.0 / (30.0 + result.numvotes);
    if (result.popularity <= 0.0) return votes / 2.0;
    const double popularity = 1.0 - 0.5 / (0.5 + result.popularity);
    return (votes + popularity) / 2.0;
}

std::string lowercase(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Provided names are indexed with the description, so capabilities match.
std::string indexed_text(const std::string& description, const std::vector<std::string>& provides) {
    auto text = description;
    for (const auto& name : provides) (text += ' ') += name;
    return text;
}

bool provides_exactly(const std::vector<std::string>& provides, const std::string& normalized) {
    return std::any_of(provides.begin(), provides.end(),
                       [&](const std::string& name) { return lowercase(name) == normalized; });
}

} // namespace

std::vector<Result> search(const std::string& query, unsigned int limit) {
    if (limit == 0 || bm25::tokenize(query).empty()) return {};

    const auto candidate_limit = limit > std::numeric_limits<unsigned int>::max() / 2
        ? limit : limit * 2;
    // AUR discovery/index work is independent of libalpm. Keep all database
    // access on the caller's thread while one owned task searches the AUR.
    // The future also joins on exception paths before cache state can escape.
    auto aur_task = std::async(std::launch::async, [query, candidate_limit] {
        return aur_cache::search(query, candidate_limit);
    });
    // Retrieve all repository documents so fuzzy and multi-word matches are
    // still considered, rather than pruning them through substring matching.
    const auto repo_packages = alpm::get_sync_search_packages();

    std::vector<bm25::Index::Item> repo_documents;
    repo_documents.reserve(repo_packages.size());
    for (const auto& pkg : repo_packages) repo_documents.emplace_back(pkg.name, indexed_text(pkg.desc, pkg.provides));
    const auto signature = bm25::Index::fingerprint(repo_documents);
    static std::optional<bm25::Index> repo_index;
    static std::uint64_t indexed_signature{};
    if (!repo_index || indexed_signature != signature) {
        const auto cache = [] {
            if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) return std::filesystem::path(xdg);
            if (const char* home = std::getenv("HOME"); home && *home) return std::filesystem::path(home) / ".cache";
            return std::filesystem::temp_directory_path() / ("pacmkr-" + std::to_string(getuid()));
        }();
        const auto path = cache / "pacmkr/repo-search.index";
        repo_index = bm25::Index::load(path, signature);
        if (!repo_index) {
            repo_index.emplace(repo_documents);
            repo_index->save(path, signature);
        }
        indexed_signature = signature;
    }
    const auto repo_matches = repo_index->search(query, candidate_limit);
    const auto normalized = lowercase(query);
    // Implementations of an exactly named capability are candidates even
    // when BM25 ranked them outside the candidate window.
    std::vector<std::size_t> repo_candidates;
    std::set<std::size_t> seen;
    for (const auto& match : repo_matches)
        if (seen.insert(match.index).second) repo_candidates.push_back(match.index);
    for (std::size_t i = 0; i < repo_packages.size(); ++i)
        if (provides_exactly(repo_packages[i].provides, normalized) && seen.insert(i).second)
            repo_candidates.push_back(i);
    const auto aur_packages = aur_task.get();

    std::vector<Result> candidates;
    std::vector<bool> provided;
    std::vector<std::pair<std::string, std::string>> documents;
    for (const auto index : repo_candidates) {
        const auto& pkg = repo_packages[index];
        candidates.push_back({Source::Repository, pkg.name, pkg.version,
                              pkg.desc.empty() ? std::nullopt : std::optional(pkg.desc),
                              pkg.origin_db});
        provided.push_back(provides_exactly(pkg.provides, normalized));
        documents.emplace_back(pkg.name, indexed_text(pkg.desc, pkg.provides));
    }
    for (const auto& pkg : aur_packages) {
        candidates.push_back({Source::AUR, pkg.name, pkg.version,
                              pkg.desc.empty() ? std::nullopt : std::optional(pkg.desc),
                              "aur", 0.0, pkg.numvotes, pkg.popularity, pkg.outofdate_ts != 0});
        provided.push_back(provides_exactly(pkg.provides, normalized));
        documents.emplace_back(pkg.name, indexed_text(pkg.desc, pkg.provides));
    }

    // Re-score both sources in the same corpus so their scores are comparable.
    const auto ranked = bm25::search(query, documents, std::numeric_limits<unsigned int>::max());
    double best = 0.0;
    for (const auto& match : ranked) best = std::max(best, match.score);
    std::vector<Result> results;
    std::vector<double> rank;
    for (const auto& match : ranked) {
        auto result = std::move(candidates[match.index]);
        result.relevance_score = match.score;
        double relevance = best > 0.0 ? match.score / best : 0.0;
        if (provided[match.index]) relevance = std::max(relevance, kProvidesMatch);
        rank.push_back(kRelevanceWeight * relevance + kPopularityWeight * popularity_prior(result));
        results.push_back(std::move(result));
    }
    const auto exact = [&](const std::string& name) { return lowercase(name) == normalized; };
    // Repository documents arrive in pacman.conf order, which decides between
    // equally relevant builds of one package just as it does for installation.
    std::map<std::string, std::size_t> priority;
    for (const auto& pkg : repo_packages) priority.emplace(pkg.origin_db, priority.size());
    std::vector<std::size_t> order(results.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) {
        const auto& a = results[x];
        const auto& b = results[y];
        if (exact(a.name) != exact(b.name)) return exact(a.name);
        if (rank[x] != rank[y]) return rank[x] > rank[y];
        if (a.source != b.source) return a.source == Source::Repository;
        if (a.popularity != b.popularity) return a.popularity > b.popularity;
        if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
        if (a.name != b.name) return a.name < b.name;
        if (a.source != Source::Repository) return false;
        return priority.at(a.origin_db) < priority.at(b.origin_db);
    });
    std::vector<Result> sorted;
    sorted.reserve(order.size());
    for (const auto index : order) sorted.push_back(std::move(results[index]));
    results = std::move(sorted);
    if (results.size() > limit) results.resize(limit);
    return results;
}

} // namespace pacmkr::hybrid_search
