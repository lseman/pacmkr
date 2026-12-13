#include "pacmkr/backend/hybrid_search.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/aur_cache.h"
#include <json.hpp>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
std::vector<pacmkr::alpm::SearchPackage> repositories;
std::vector<pacmkr::aur_cache::SearchResult> community;
unsigned number(const char* text) {
    unsigned value{};
    const std::string_view input{text};
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() || value == 0)
        throw std::invalid_argument("expected positive integer");
    return value;
}
std::uint64_t checksum(const std::vector<pacmkr::hybrid_search::Result>& results) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto& result : results) {
        for (const auto& field : {result.name, result.origin_db, result.version}) {
            for (const unsigned char byte : field) { hash ^= byte; hash *= 1099511628211ULL; }
            hash ^= 0; hash *= 1099511628211ULL;
        }
    }
    return hash;
}
}
namespace pacmkr::alpm {
std::vector<SearchPackage> get_sync_search_packages() { return repositories; }
}
namespace pacmkr::aur_cache {
std::vector<SearchResult> search(const std::string&, unsigned, SortOrder) { return community; }
}
int main(int argc, char** argv) {
    try {
        if (argc > 4) throw std::invalid_argument("usage: benchmark_hybrid_search [per-source] [repetitions] [limit]");
        const auto count = argc > 1 ? number(argv[1]) : 2000;
        const auto repetitions = argc > 2 ? number(argv[2]) : 15;
        const auto limit = argc > 3 ? number(argv[3]) : 50;
        for (unsigned i = 0; i < count; ++i) {
            pacmkr::alpm::SearchPackage repo;
            repo.name = i == 0 ? "editor" : "editor-repository-tool-" + std::to_string(i);
            repo.version = "1-1"; repo.desc = "editor workflow utilities";
            repo.origin_db = i % 2 ? "extra" : "core";
            repositories.push_back(std::move(repo));
            pacmkr::aur_cache::SearchResult aur{};
            aur.name = "editor-community-tool-" + std::to_string(i);
            aur.version = "1-1"; aur.desc = "editor workflow utilities";
            aur.numvotes = i % 1000; aur.popularity = (i % 100) / 10.0;
            aur.last_modified = 1700000000ULL + i;
            community.push_back(std::move(aur));
        }
        char pattern[] = "/tmp/pacmkr-hybrid-benchmark-XXXXXX";
        if (!mkdtemp(pattern)) throw std::runtime_error("cannot create benchmark cache");
        struct Cleanup { const char* path; ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); } } cleanup{pattern};
        if (setenv("XDG_CACHE_HOME", pattern, 1) != 0) throw std::runtime_error("cannot set benchmark cache");
        using namespace pacmkr;
        nlohmann::json output{{"packages_per_source", count}, {"repetitions", repetitions}, {"limit", limit}};
        for (const auto& [order, label] : {std::pair{hybrid_search::SortOrder::Votes, "votes"},
                {hybrid_search::SortOrder::Popular, "popular"}, {hybrid_search::SortOrder::Updated, "updated"}}) {
            const auto warm = hybrid_search::search("EDITOR", limit, order);
            if (warm.empty() || warm.front().name != "editor") throw std::runtime_error("lost exact-name priority");
            const auto expected = checksum(warm);
            auto& samples = output[label]["samples_us"] = nlohmann::json::array();
            for (unsigned repeat = 0; repeat < repetitions; ++repeat) {
                const auto started = std::chrono::steady_clock::now();
                const auto results = hybrid_search::search("EDITOR", limit, order);
                const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
                if (checksum(results) != expected) throw std::runtime_error("unstable ordering");
                samples.push_back(elapsed);
            }
            output[label]["checksum"] = expected;
            output[label]["returned"] = warm.size();
        }
        std::cout << output << '\n';
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
