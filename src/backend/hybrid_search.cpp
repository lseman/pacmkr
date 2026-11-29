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
#include <unistd.h>

namespace pacmkr::hybrid_search {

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
    for (const auto& pkg : repo_packages) repo_documents.emplace_back(pkg.name, pkg.desc);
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
    const auto aur_packages = aur_task.get();

    std::vector<Result> candidates;
    std::vector<std::pair<std::string, std::string>> documents;
    for (const auto& match : repo_matches) {
        const auto& pkg = repo_packages[match.index];
        candidates.push_back({Source::Repository, pkg.name, pkg.version,
                              pkg.desc.empty() ? std::nullopt : std::optional(pkg.desc),
                              pkg.origin_db});
        documents.emplace_back(pkg.name, pkg.desc);
    }
    for (const auto& pkg : aur_packages) {
        candidates.push_back({Source::AUR, pkg.name, pkg.version,
                              pkg.desc.empty() ? std::nullopt : std::optional(pkg.desc),
                              "aur", 0.0, pkg.numvotes, pkg.popularity, pkg.outofdate_ts != 0});
        documents.emplace_back(pkg.name, pkg.desc);
    }

    // Re-score both sources in the same corpus so their scores are comparable.
    const auto ranked = bm25::search(query, documents, std::numeric_limits<unsigned int>::max());
    std::vector<Result> results;
    for (const auto& match : ranked) {
        auto result = std::move(candidates[match.index]);
        result.relevance_score = match.score;
        results.push_back(std::move(result));
    }
    std::string normalized = query;
    for (auto& c : normalized) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto exact = [&](const std::string& name) {
        if (name.size() != normalized.size()) return false;
        return std::equal(name.begin(), name.end(), normalized.begin(), [](unsigned char a, char b) {
            return std::tolower(a) == b;
        });
    };
    // Repository documents arrive in pacman.conf order, which decides between
    // equally relevant builds of one package just as it does for installation.
    std::map<std::string, std::size_t> priority;
    for (const auto& pkg : repo_packages) priority.emplace(pkg.origin_db, priority.size());
    std::sort(results.begin(), results.end(), [&](const Result& a, const Result& b) {
        if (exact(a.name) != exact(b.name)) return exact(a.name);
        if (a.relevance_score != b.relevance_score) return a.relevance_score > b.relevance_score;
        if (a.source != b.source) return a.source == Source::Repository;
        if (a.popularity != b.popularity) return a.popularity > b.popularity;
        if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
        if (a.name != b.name) return a.name < b.name;
        if (a.source != Source::Repository) return false;
        return priority.at(a.origin_db) < priority.at(b.origin_db);
    });
    if (results.size() > limit) results.resize(limit);
    return results;
}

} // namespace pacmkr::hybrid_search
