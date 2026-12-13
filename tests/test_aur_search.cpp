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
#include <unistd.h>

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
        if (request.get_param_value("type") == "info") {
            if (request.get_param_value("arg[]") == "partial-description") {
                response.set_content(R"({"type":"multiinfo","results":[
                    {"Name":"partial-description","PackageBase":"partial-description","Version":"3","Description":null}
                ]})", "application/json");
            } else response.status = 503;
            return;
        }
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
        if (term == "poisoned") {
            response.set_content(R"({"type":"search","results":[
                {"Name":"fresh-injection","Version":"1","Description":"poisoned fresh"},
                {"Name":"poisoned-cache","Version":"1","Description":"poisoned overwritten","NumVotes":"many"}
            ]})", "application/json");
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
    // Status-only persistence must keep the warm index. A deliberately invalid
    // disk copy would be replaced if either request discarded the warm index.
    const auto index_path = cache_path().parent_path() / "aur-search.index";
    std::string persisted_index;
    {
        std::ifstream input(index_path, std::ios::binary);
        persisted_index.assign(std::istreambuf_iterator<char>(input), {});
    }
    const std::string sentinel = "invalid index sentinel";
    std::ofstream(index_path, std::ios::binary) << sentinel;
    assert(search("empty-response").empty());
    assert(search("everything").empty());
    assert(requests == count + 2);
    assert(search("galactic catalog").front().name == "delta");
    assert(requests == count + 2);
    {
        std::ifstream input(index_path, std::ios::binary);
        const std::string retained(std::istreambuf_iterator<char>(input), {});
        assert(retained == sentinel);
    }
    std::ofstream(index_path, std::ios::binary) << persisted_index;
    assert(search("everything").empty());
    shutdown();
    init();
    assert(search("everything").empty());
    assert(search("everything galactic").empty()); // AND ranking still applies
    assert(requests == count + 2);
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
    nlohmann::json sorted_packages = nlohmann::json::array();
    for (unsigned i = 0; i < 12; ++i) {
        const auto name = "sortfixture-" + std::to_string(i);
        sorted_packages.push_back({{"Name", name}, {"Version", "1"}, {"Description", "sortfixture"}});
    }
    sorted_packages.push_back({{"Name", "winner"}, {"Version", "1"},
        {"Description", "sortfixture with additional words"}, {"NumVotes", 900},
        {"Popularity", 12.0}, {"LastModified", 500}});
    sorted_packages.push_back({{"Name", "flagged"}, {"Version", "1"},
        {"Description", "sortfixture with additional words"}, {"OutOfDate", 9999}, {"LastModified", -1}});
    merge_results(sorted_packages);
    for (const auto order : {SortOrder::Votes, SortOrder::Popular, SortOrder::Updated}) {
        const auto sorted = search("sortfixture", 1, order);
        assert(sorted.size() == 1 && sorted.front().name == "winner" && sorted.front().last_modified == 500);
    }
    merge_results(nlohmann::json::array({{{"Name", "poisoned-cache"}, {"Version", "1"},
        {"Description", "poisoned cached"}, {"NumVotes", 3}, {"Depends", {"retained-dependency"}}}}));
    const auto before_poisoned = requests.load();
    assert(search("poisoned", 1).front().name == "poisoned-cache");
    assert(!has("fresh-injection")); // even valid records in a malformed response stay uncommitted
    assert(get("poisoned-cache")->at("Description") == "poisoned cached");
    assert(get("poisoned-cache")->at("NumVotes") == 3);
    assert(get("poisoned-cache")->at("Depends")[0] == "retained-dependency");
    nlohmann::json after_poisoned;
    std::ifstream(cache_path()) >> after_poisoned;
    assert(!after_poisoned["search_checked"].contains("poisoned"));
    shutdown();
    init();
    assert(search("poisoned", 1).front().name == "poisoned-cache");
    assert(requests == before_poisoned + 2); // rejected searches are not persisted as fresh
    // A description field alone is not full metadata. Even a recently checked
    // negative marker cannot suppress hydration after discovering a partial row.
    pacmkr::aur_rpc::InfoResult partial_absence;
    partial_absence.checked = {"partial-description"};
    apply_info(partial_absence);
    merge_results(nlohmann::json::array({{{"Name", "partial-description"}, {"Description", nullptr}}}));
    assert(checked_recently("partial-description"));
    const auto before_partial = requests.load();
    const auto hydrated = search("partial", 1);
    assert(hydrated.size() == 1 && hydrated.front().name == "partial-description" && hydrated.front().version == "3");
    assert(requests == before_partial + 2); // one discovery and one info request
    const auto after_partial = requests.load();
    assert(search("partial", 1).front().version == "3");
    assert(requests == after_partial); // null descriptions are complete when a version is present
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
    const auto outside = temporary / "outside-cache";
    std::filesystem::create_directories(outside / "old");
    std::ofstream(outside / "old" / "retain") << "external contents";
    const auto old_time = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 40);
    std::filesystem::last_write_time(outside / "old", old_time);
    for (const auto* kind : {"aur", "logs"}) {
        for (const auto* name : {"old", "recent"})
            std::filesystem::create_directories(cache_path().parent_path() / kind / name);
        const auto base = cache_path().parent_path() / kind;
        std::ofstream(base / "old" / "payload") << "owned";
        std::filesystem::create_symlink(outside / "old" / "retain", base / "old" / "external-file");
        std::filesystem::create_symlink(outside / "missing", base / "old" / "dangling-file");
        std::filesystem::create_directory_symlink(outside / "old", base / "external-directory");
        std::filesystem::create_directory_symlink(outside / "missing", base / "dangling-directory");
        std::filesystem::last_write_time(base / "old", old_time);
    }
    // Failure to delete must not report the candidate's contents as freed.
    if (geteuid() != 0) {
        for (const auto* kind : {"aur", "logs"}) {
            std::filesystem::permissions(cache_path().parent_path() / kind,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
            std::filesystem::permissions(cache_path().parent_path() / kind / "old",
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
        }
        const auto denied = cleanup_sources_and_logs(30);
        assert(denied.sources_removed == 0 && denied.logs_removed == 0 && denied.bytes_freed == 0);
        for (const auto* kind : {"aur", "logs"}) {
            std::filesystem::permissions(cache_path().parent_path() / kind, std::filesystem::perms::owner_all);
            std::filesystem::permissions(cache_path().parent_path() / kind / "old", std::filesystem::perms::owner_all);
        }
    }
    const auto cleaned = cleanup_sources_and_logs(30);
    assert(cleaned.sources_removed == 1 && cleaned.logs_removed == 1 && cleaned.bytes_freed == 10);
    for (const auto* kind : {"aur", "logs"}) {
        const auto base = cache_path().parent_path() / kind;
        assert(!std::filesystem::exists(base / "old"));
        assert(std::filesystem::exists(base / "recent"));
        assert(std::filesystem::is_symlink(base / "external-directory"));
        assert(std::filesystem::is_symlink(base / "dangling-directory"));
        // Even a symlink replacing the cleanup root must not expose its target.
        std::filesystem::remove_all(base);
        std::filesystem::create_directory_symlink(outside, base);
    }
    const auto linked_roots = cleanup_sources_and_logs(30);
    assert(linked_roots.sources_removed == 0 && linked_roots.logs_removed == 0 && linked_roots.bytes_freed == 0);
    assert(std::filesystem::exists(outside / "old" / "retain"));
    if (previous_origin) setenv("PACMKR_AUR_ORIGIN", previous_origin->c_str(), 1);
    else unsetenv("PACMKR_AUR_ORIGIN");
    if (previous) assert(setenv("XDG_CACHE_HOME", previous->c_str(), 1) == 0);
    else assert(unsetenv("XDG_CACHE_HOME") == 0);
    std::filesystem::remove_all(temporary);
    std::cout << "All cached AUR search tests passed.\n";
}
