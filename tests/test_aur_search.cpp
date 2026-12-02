#include "pacmkr/backend/aur_cache.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <httplib.h>
#include <atomic>
#include <thread>

int main() {
    using namespace pacmkr::aur_cache;
    char pattern[] = "/tmp/pacmkr-aur-search-XXXXXX";
    const auto* directory = mkdtemp(pattern);
    assert(directory);
    const std::filesystem::path temporary = directory;
    const auto* old_cache = std::getenv("XDG_CACHE_HOME");
    const auto previous = old_cache ? std::optional<std::string>(old_cache) : std::nullopt;
    assert(setenv("XDG_CACHE_HOME", directory, 1) == 0);
    httplib::Server server;
    std::atomic<unsigned int> requests{};
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        if (request.get_param_value("type") == "info") { response.status = 503; return; }
        assert(request.get_param_value("type") == "search");
        assert(request.get_param_value("by") == "name-desc");
        const auto term = request.get_param_value("arg");
        if (term == "broken") { response.status = 503; return; }
        if (term == "everything") {
            // The AUR reports this with HTTP 200.
            response.set_content(R"({"type":"error","error":"Too many package results.","results":[]})",
                                 "application/json");
            return;
        }
        if (term == "malformed") {
            response.set_content(R"({"type":"search","results":[{"Name":12}]})", "application/json");
            return;
        }
        const auto matches = term == "galactic" ? nlohmann::json::array({
            {{"Name", "delta"}, {"Version", "2"}, {"Description", "galactic star catalog"}}})
            : nlohmann::json::array();
        response.set_content(nlohmann::json{{"type", "search"}, {"results", matches}}.dump(), "application/json");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    const auto* old_origin = std::getenv("PACMKR_AUR_ORIGIN");
    const auto previous_origin = old_origin ? std::optional<std::string>(old_origin) : std::nullopt;
    assert(setenv("PACMKR_AUR_ORIGIN", origin.c_str(), 1) == 0);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct StopServer { httplib::Server& server; ~StopServer() { server.stop(); } } stop{server};
    std::filesystem::create_directories(cache_path().parent_path());
    // Fully cached metadata must support offline description-only search.
    const nlohmann::json packages = {
        {"alpha", {{"Name", "alpha"}, {"Version", "1"}, {"Description", "terminal emulator"},
                   {"OutOfDate", nullptr}}},
        {"beta", {{"Name", "beta"}, {"Version", "1"}, {"Description", "image viewer"}}},
        {"terminal", {{"Name", "terminal"}, {"Version", "2"}, {"Description", nullptr}}},
        {"delta", {{"Name", "delta"}, {"Version", ""}}},
        {"uncached-only", {{"Name", "uncached-only"}, {"Version", ""}}},
        {"offline", {{"Name", "offline"}, {"Version", "1"}, {"Description", "broken network"}}},
    };
    {
        std::ofstream file(cache_path());
        file << nlohmann::json{{"packages", packages}, {"checked", nlohmann::json::object()},
                              {"search_index_complete", true}};
    }
    init();
    // Complete legacy caches migrate their name-only records out of JSON;
    // enriched metadata and offline name membership must survive migration.
    nlohmann::json migrated;
    std::ifstream(cache_path()) >> migrated;
    assert(migrated.contains("name_index"));
    assert(!migrated["packages"].contains("uncached-only"));
    assert(has("uncached-only"));
    assert(get_all_names().size() == packages.size());
    const auto names_only = search("uncached-only");
    assert(!names_only.empty() && names_only.front().name == "uncached-only");
    assert(names_only.front().version.empty()); // failed hydration retains offline name discovery
    assert(search("terminal", 0).empty());
    assert(search("---").empty());
    const auto results = search("termnal emulatr");
    assert(results.size() == 1 && results[0].name == "alpha");
    assert(results[0].desc == "terminal emulator" && results[0].outofdate_ts == 0);
    assert(search("terminal", 1).front().name == "terminal");
    assert(search("terminal missing").empty());
    assert(search("image viewer").front().name == "beta");
    assert(std::filesystem::is_regular_file(cache_path().parent_path() / "aur-search.index"));
    merge_results(nlohmann::json::array({{{"Name", "gamma"}, {"Version", "1"},
        {"Description", "astronomy star catalog"}}}));
    assert(search("astronomy").front().name == "gamma");
    const auto discovered = search("galactic catalog");
    assert(discovered.size() == 1 && discovered.front().name == "delta");
    assert(discovered.front().version == "2");
    assert(discovered.front().desc == "galactic star catalog");
    const auto count = requests.load();
    assert(search("galactic catalog", 1).front().name == "delta");
    assert(search("GALACTIC catalog", 1).front().name == "delta");
    assert(requests == count); // successful searches are reused, not just hits
    shutdown();
    init();
    assert(search("galactic catalog").front().name == "delta");
    assert(requests == count); // discovery survives process/cache reload
    // A refused broad term is remembered instead of asked again, across
    // reloads, and does not block discovery through the other query words.
    assert(search("everything").empty());
    assert(requests == count + 1);
    assert(search("everything").empty());
    shutdown();
    init();
    assert(search("everything").empty());
    assert(search("everything galactic").empty()); // AND ranking still applies
    assert(requests == count + 1);
    // Negative info answers override the complete name catalog, including a
    // persisted index already built from that catalog. A later positive answer
    // makes the package searchable again.
    pacmkr::aur_rpc::InfoResult removed;
    removed.checked = {"terminal"};
    apply_info(removed);
    assert(!has("terminal"));
    assert(search("terminal", 1).front().name == "alpha");
    shutdown();
    init();
    assert(!has("terminal"));
    assert(search("terminal", 1).front().name == "alpha");
    merge_results(nlohmann::json::array({{{"Name", "terminal"}, {"Version", "3"}, {"Description", nullptr}}}));
    assert(search("terminal", 1).front().name == "terminal");
    assert(search("broken").front().name == "offline");
    assert(search("malformed").empty());
    assert(!has("12"));
    server.stop();
    serving.join();
    assert(search("star catalog").front().name == "delta"); // offline fallback
    std::ifstream(cache_path()) >> migrated;
    const auto names = cache_path().parent_path() /
        ("aur-names-" + std::to_string(migrated["name_index"].get<std::uint64_t>()) + ".txt");
    std::ofstream(names, std::ios::trunc) << "tampered-name\n";
    shutdown();
    init();
    assert(!has("uncached-only") && !has("tampered-name"));
    assert(search("star catalog").front().name == "delta"); // corrupt names retain real metadata
    migrated["name_index"] = "invalid generation";
    std::ofstream(cache_path()) << migrated;
    shutdown();
    init();
    assert(search("star catalog").front().name == "delta"); // malformed generation also retains metadata
    shutdown();
    // Cleanup removes only entries older than the threshold, under XDG_CACHE_HOME.
    for (const auto* kind : {"aur", "logs"}) {
        for (const auto* name : {"old", "recent"})
            std::filesystem::create_directories(cache_path().parent_path() / kind / name);
        std::filesystem::last_write_time(cache_path().parent_path() / kind / "old",
            std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 40));
    }
    const auto cleaned = cleanup_sources_and_logs(30);
    assert(cleaned.sources_removed == 1 && cleaned.logs_removed == 1);
    for (const auto* kind : {"aur", "logs"}) {
        assert(!std::filesystem::exists(cache_path().parent_path() / kind / "old"));
        assert(std::filesystem::exists(cache_path().parent_path() / kind / "recent"));
    }
    if (previous_origin) setenv("PACMKR_AUR_ORIGIN", previous_origin->c_str(), 1);
    else unsetenv("PACMKR_AUR_ORIGIN");
    if (previous) assert(setenv("XDG_CACHE_HOME", previous->c_str(), 1) == 0);
    else assert(unsetenv("XDG_CACHE_HOME") == 0);
    std::filesystem::remove_all(temporary);
    std::cout << "All cached AUR search tests passed.\n";
}
