#include "pacmkr/backend/hybrid_search.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/aur_cache.h"

#include <cassert>
#include <iostream>
#include <limits>
#include <cstdlib>
#include <filesystem>
#include <atomic>
#include <thread>
#include <semaphore>
#include <chrono>

namespace {
std::vector<pacmkr::alpm::SearchPackage> repositories;
std::vector<pacmkr::aur_cache::SearchResult> aur;
unsigned int last_limit{};
std::atomic_uint calls{};
const auto owner = std::this_thread::get_id();
bool verify_overlap{};
std::binary_semaphore repository_started{0}, aur_started{0};
}

// Offline source fixtures exercise retrieval and ranking together.
namespace pacmkr::alpm {
std::vector<SearchPackage> get_sync_search_packages() {
    assert(std::this_thread::get_id() == owner);
    if (verify_overlap) {
        repository_started.release();
        assert(aur_started.try_acquire_for(std::chrono::seconds(5)));
    }
    ++calls;
    return repositories;
}
}
namespace pacmkr::aur_cache {
std::vector<SearchResult> search(const std::string&, unsigned int limit, SortOrder) {
    assert(std::this_thread::get_id() != owner);
    if (verify_overlap) {
        aur_started.release();
        assert(repository_started.try_acquire_for(std::chrono::seconds(5)));
    }
    last_limit = limit;
    ++calls;
    return aur;
}
}

int main() {
    char pattern[] = "/tmp/pacmkr-hybrid-search-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const std::optional<std::string> previous_cache = std::getenv("XDG_CACHE_HOME")
        ? std::optional<std::string>(std::getenv("XDG_CACHE_HOME")) : std::nullopt;
    assert(setenv("XDG_CACHE_HOME", temporary, 1) == 0);
    using namespace pacmkr;
    alpm::SearchPackage terminal;
    terminal.name = "terminal";
    terminal.desc = "Fast terminal emulator";
    terminal.origin_db = "extra";
    repositories.push_back(terminal);
    aur_cache::SearchResult duplicate{};
    duplicate.name = terminal.name;
    duplicate.desc = terminal.desc;
    duplicate.popularity = 100.0;
    aur.push_back(duplicate);

    assert(hybrid_search::search("terminal", 0).empty());
    assert(hybrid_search::search("---").empty());
    assert(calls == 0);
    verify_overlap = true;
    const auto results = hybrid_search::search("termnal emulatr");
    verify_overlap = false;
    assert(results.size() == 2);
    assert(results[0].source == hybrid_search::Source::Repository);
    assert(results[0].relevance_score == results[1].relevance_score);
    assert(results[0].desc == terminal.desc);
    assert(hybrid_search::search("TERMINAL", 1).front().source == hybrid_search::Source::Repository);
    assert(hybrid_search::search("terminal missing").empty());
    hybrid_search::search("terminal", std::numeric_limits<unsigned int>::max());
    assert(last_limit == std::numeric_limits<unsigned int>::max());
    auto added = terminal;
    added.name = "astronomy";
    added.desc = "star catalog";
    repositories.push_back(added);
    assert(hybrid_search::search("astronomy", 1).front().name == "astronomy");
    // Repository priority, not the alphabet, orders builds of one package.
    added.name = "compiler";
    added.desc = "builds programs";
    added.origin_db = "zeta";
    repositories.push_back(added);
    added.origin_db = "alpha";
    repositories.push_back(added);
    const auto builds = hybrid_search::search("compiler", 2);
    assert(builds.size() == 2 && builds[0].origin_db == "zeta" && builds[1].origin_db == "alpha");
    // Community popularity outweighs a marginally better textual match.
    aur.clear();
    aur_cache::SearchResult obscure{};
    obscure.name = "editor-colors-theme";
    obscure.desc = "editor editor theme";
    aur.push_back(obscure);
    aur_cache::SearchResult popular{};
    popular.name = "editor-bin";
    popular.desc = "Popular code editor";
    popular.numvotes = 1500;
    popular.popularity = 9.0;
    aur.push_back(popular);
    const auto editors = hybrid_search::search("editor", 2);
    assert(editors.size() == 2 && editors[0].name == "editor-bin");

    // Explicit metric sorts reach beyond the relevance candidate window.
    repositories.clear();
    aur[0].numvotes = 3000;
    aur[0].popularity = 0.1;
    aur[0].last_modified = 1;
    aur[0].outofdate_ts = 9999;
    aur[1].last_modified = 100;
    assert(hybrid_search::search("editor", 1, SearchOrder::Votes).front().name == aur[0].name);
    assert(last_limit == std::numeric_limits<unsigned int>::max());
    assert(hybrid_search::search("editor", 1, SearchOrder::Popular).front().name == aur[1].name);
    assert(hybrid_search::search("editor", 1, SearchOrder::Updated).front().name == aur[1].name);
    auto literal = aur[1];
    literal.name = "editor";
    literal.numvotes = 0;
    literal.popularity = 0;
    literal.last_modified = 0;
    aur.push_back(literal);
    assert(hybrid_search::search("editor", 1, SearchOrder::Votes).front().name == "editor");

    // An exact provides match finds implementations; a package named so wins.
    aur.clear();
    added.name = "openjdk";
    added.desc = "Java development kit";
    added.origin_db = "extra";
    added.provides = {"java-runtime", "java-environment"};
    repositories.push_back(added);
    const auto runtimes = hybrid_search::search("java-runtime", 5);
    assert(!runtimes.empty() && runtimes[0].name == "openjdk");
    added.name = "java-runtime";
    added.desc = "Virtual runtime package";
    added.provides.clear();
    repositories.push_back(added);
    const auto named = hybrid_search::search("java-runtime", 5);
    assert(named.size() >= 2 && named[0].name == "java-runtime" && named[1].name == "openjdk");

    if (previous_cache) setenv("XDG_CACHE_HOME", previous_cache->c_str(), 1);
    else unsetenv("XDG_CACHE_HOME");
    std::filesystem::remove_all(temporary);
    std::cout << "All hybrid search tests passed.\n";
}
