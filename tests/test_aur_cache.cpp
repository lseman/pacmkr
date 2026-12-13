#include "pacmkr/backend/aur_cache.h"
#include <httplib.h>
#include <alpm.h>
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>
#include <vector>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
bool fail_cache_read{};
bool observed_read_error{};
}

extern "C" int __real_fgetc(std::FILE*);
extern "C" int __wrap_fgetc(std::FILE* stream) {
    if (fail_cache_read) {
        fail_cache_read = false;
        const int descriptor = fileno(stream);
        const int flags = fcntl(descriptor, F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC));
        assert(setvbuf(stream, nullptr, _IOFBF, 4096) == 0);
        const int first = __real_fgetc(stream); // buffer the small, valid document
        assert(first != EOF);
        const int unreadable = open("/dev/null", O_WRONLY | O_CLOEXEC);
        assert(unreadable >= 0 && dup2(unreadable, descriptor) == descriptor);
        close(unreadable);
        return first;
    }
    const int result = __real_fgetc(stream);
    if (result == EOF && std::ferror(stream)) observed_read_error = true;
    return result;
}

int main() {
    using namespace pacmkr::aur_cache;
    using json = nlohmann::json;
    namespace fs = std::filesystem;
    char pattern[] = "/tmp/pacmkr-cache-load-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary;
    setenv("XDG_CACHE_HOME", root.c_str(), 1);
    httplib::Server server;
    std::atomic<unsigned> info_requests{};
    std::atomic<bool> fail_info{};
    server.Get("/rpc", [&](const auto& request, auto& response) {
        if (request.get_param_value("type") == "info") {
            ++info_requests;
            if (fail_info) { response.status = 400; return; }
            response.set_content(R"({"type":"multiinfo","results":[]})", "application/json");
            return;
        }
        response.set_content(R"({"type":"search","results":[]})", "application/json");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    setenv("PACMKR_AUR_ORIGIN", origin.c_str(), 1);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    fs::create_directories(cache_path().parent_path());
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const json healthy{{"Name", "healthy"}, {"Version", "1"}, {"Description", "cache recovery"}, {"OutOfDate", nullptr}};
    const auto load = [&](const json& data) {
        shutdown();
        std::ofstream(cache_path()) << data;
        init();
    };
    load({{"search_index_complete", true},
          {"packages", {{"healthy", healthy},
              {"bad-votes", {{"Name", "bad-votes"}, {"Version", "1"}, {"NumVotes", "many"}}},
              {"mismatch", {{"Name", "different"}, {"Version", "1"}}},
              {"bad-description", {{"Name", "bad-description"}, {"Description", 42}}}}},
          {"checked", {{"healthy", now}, {"bad-votes", now}, {"mismatch", now}, {"bad-description", now},
              {"known-absence", now}, {"", 0}, {std::string(3000, '+'), 0}, {std::string(5000, 'x'), 0}, {"negative", std::numeric_limits<long long>::min()},
              {"overflow", std::numeric_limits<unsigned long long>::max()}, {"fractional", 1.5}}},
          {"search_checked", {{"recovery", now}}}});
    assert(get("healthy") && checked_recently("healthy"));
    assert(checked_recently("known-absence")); // genuine successful negatives survive
    for (const auto* name : {"bad-votes", "mismatch", "bad-description", "negative", "overflow", "fractional", "future"})
        assert(!checked_recently(name));
    assert(!get("bad-votes") && !get("mismatch") && !get("different") && !get("bad-description"));
    assert(search("recovery", 1).front().name == "healthy"); // recovery works even without a catalog download
    assert(info_requests == 0);
    assert(!checked_recently("") && !checked_recently(std::string(3000, '+')));

    // Name-only records may remain useful, but are not fresh positive info
    // even when a legacy/non-complete cache supplies a recent checked marker.
    load({{"packages", {{"partial", {{"Name", "partial"}, {"Description", nullptr}}},
                        {"empty-version", {{"Name", "empty-version"}, {"Version", ""}}}}},
          {"checked", {{"partial", now}, {"empty-version", now}, {"known-absence", now}}},
          {"search_index_complete", false}});
    assert(get("partial") && !checked_recently("partial"));
    assert(get("empty-version") && !checked_recently("empty-version"));
    assert(checked_recently("known-absence"));

    // An invalid top-level package collection must not publish its timestamps.
    load({{"packages", false}, {"checked", {{"ghost", now}}}, {"search_index_complete", true}});
    assert(!get("healthy") && !checked_recently("ghost"));

    // Legacy arrays can contain malformed identities and duplicates. Healthy
    // siblings survive, but unknown identities invalidate negative freshness.
    load({{"packages", json::array({healthy, {{"Name", 42}},
        {{"Name", "duplicate"}, {"Version", "1"}}, {{"Name", "duplicate"}, {"Version", "2"}}})},
        {"checked", {{"healthy", now}, {"duplicate", now}, {"known-absence", now}}}});
    assert(get("healthy") && !get("duplicate"));
    assert(!checked_recently("duplicate") && !checked_recently("known-absence"));

    // A complete legacy name-only catalog still migrates; placeholders must
    // not become fresh negative info answers when removed from rich metadata.
    load({{"search_index_complete", true}, {"packages", {{"healthy", healthy},
        {"legacy-name", {{"Name", "legacy-name"}, {"Version", ""}}}}},
        {"checked", {{"healthy", now}, {"legacy-name", now}}}});
    assert(get("healthy") && has("legacy-name") && !get("legacy-name"));
    assert(!checked_recently("legacy-name"));
    json migrated;
    std::ifstream(cache_path()) >> migrated;
    assert(migrated.contains("name_index"));

    // A wrong header type cannot hide usable package records.
    load({{"search_index_complete", "broken"}, {"packages", {{"healthy", healthy}}}});
    assert(get("healthy"));
    shutdown();
    std::ofstream(cache_path()) << R"({"checked":{"ghost":1},"packages":)";
    init();
    assert(!get("healthy") && !checked_recently("ghost"));
    // An optional cache that cannot be opened must not escape initialization
    // through a throwing pathname existence check.
    shutdown();
    fs::remove(cache_path());
    fs::create_symlink(cache_path().filename(), cache_path());
    init(false, InitMode::LoadOnly);
    assert(!get("healthy") && !checked_recently("ghost") && !is_fresh());
    assert(fs::is_symlink(fs::symlink_status(cache_path())));
    pacmkr::aur_rpc::InfoResult repaired;
    repaired.packages = json::array({healthy});
    repaired.checked = {"healthy"};
    apply_info(repaired);
    assert(!fs::is_symlink(cache_path()));
    shutdown();
    init(false, InitMode::LoadOnly);
    assert(get("healthy") && checked_recently("healthy"));
    assert(is_fresh());
    const auto original_time = fs::last_write_time(cache_path());
    fs::last_write_time(cache_path(), fs::file_time_type::clock::now() + std::chrono::hours(4));
    assert(!is_fresh() && get("healthy") && checked_recently("healthy"));
    fs::last_write_time(cache_path(), fs::file_time_type::clock::now() - std::chrono::hours(4));
    assert(!is_fresh());
    fs::last_write_time(cache_path(), original_time);
    assert(is_fresh());
    // Replacing a loaded cache with a recent directory or FIFO does not make
    // that path a fresh metadata file. In-memory answers remain usable.
    for (const bool fifo : {false, true}) {
        fs::remove(cache_path());
        if (fifo) assert(mkfifo(cache_path().c_str(), 0600) == 0);
        else fs::create_directory(cache_path());
        assert(!is_fresh() && get("healthy") && checked_recently("healthy"));
        fs::remove(cache_path());
    }
    apply_info(repaired);
    assert(is_fresh());
    fs::remove(cache_path());
    fs::create_symlink(cache_path().filename(), cache_path());
    assert(!is_fresh() && get("healthy") && checked_recently("healthy"));
    apply_info(repaired);
    assert(!fs::is_symlink(cache_path()));
    // Non-regular cache paths are cache misses, including a FIFO with no
    // writer. Opening it as a blocking stream would hang initialization.
    for (const bool fifo : {false, true}) {
        shutdown();
        fs::remove(cache_path());
        if (fifo) assert(mkfifo(cache_path().c_str(), 0600) == 0);
        else fs::create_directory(cache_path());
        init(false, InitMode::LoadOnly);
        assert(!get("healthy") && !checked_recently("healthy"));
        assert(fifo ? fs::is_fifo(cache_path()) : fs::is_directory(cache_path()));
        fs::remove(cache_path());
    }
    // A complete JSON prefix followed by an I/O error must not publish either
    // its package records or its fresh positive/negative check markers.
    const json readable{{"packages", {{"healthy", healthy}}},
                        {"checked", {{"healthy", now}, {"known-absence", now}}}};
    std::ofstream(cache_path()) << readable;
    shutdown();
    fail_cache_read = true;
    init(false, InitMode::LoadOnly);
    assert(!fail_cache_read && observed_read_error);
    assert(!get("healthy") && !checked_recently("healthy") && !checked_recently("known-absence"));
    shutdown();
    init(false, InitMode::LoadOnly);
    assert(get("healthy") && checked_recently("healthy") && checked_recently("known-absence"));
    // The public cache helper must agree with pacman's version semantics,
    // including epoch, pkgrel, suffixes and numeric segments beyond uint64.
    const std::vector<std::string> versions{
        "1.9-1", "1.10-1", "1.0-1", "1.0-2", "2:1.0-1", "1:99.0-9",
        "1.0rc1-1", "1.0beta1-1", "1.0alpha1-1", "1.0-10", "1.0.a", "1.0A",
        "1.0_1", "1.0+1", "0", "000", "1.0", "1.0-01", "1.0-1.1",
        "9999999999999999999999", "10000000000000000000000", "2019.10-1", "2020.1-1"};
    for (const auto& available : versions) {
        merge_results(json::array({{{"Name", "versioned"}, {"Version", available}, {"OutOfDate", nullptr}}}));
        for (const auto& installed : versions) {
            const auto result = check_ootd("versioned", installed);
            assert(result.aur_version == available && result.outofdate_ts == 0);
            assert(result.is_out_of_date == (alpm_pkg_vercmp(installed.c_str(), available.c_str()) < 0));
        }
    }
    assert(!check_ootd("missing", "1").is_out_of_date);
    for (const auto& unavailable : {json::object(), json{{"Version", ""}}, json{{"Version", nullptr}}}) {
        auto package = unavailable;
        package["Name"] = "name-only";
        package["OutOfDate"] = 123;
        merge_results(json::array({package}));
        const auto result = check_ootd("name-only", "1");
        assert(!result.is_out_of_date && result.aur_version.empty() && result.outofdate_ts == 123);
    }
    const auto predictable = cache_path().string() + ".tmp-" + std::to_string(getpid());
    const auto untouched = root / "untouched-cache-target";
    std::ofstream(untouched) << "retain this file";
    fs::create_symlink(untouched, predictable);
    merge_results(json::array({{{"Name", "atomic-entry"}, {"Version", "1"}}}));
    assert(fs::is_symlink(predictable) && !fs::is_symlink(cache_path()));
    {
        std::ifstream file(untouched);
        assert(std::string(std::istreambuf_iterator<char>{file}, {}) == "retain this file");
    }
    assert((fs::status(cache_path()).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    shutdown();
    init(false, InitMode::LoadOnly);
    assert(get("atomic-entry") && get("atomic-entry")->at("Version") == "1");

    // Clock rollback and entries at least one TTL old trigger startup repair.
    // Permanent failures retain old metadata without making checks fresh.
    const auto before_repair = info_requests.load();
    fail_info = true;
    load({{"packages", {{"healthy", healthy}}},
          {"checked", {{"healthy", std::numeric_limits<long long>::max()}, {"expired", now - 3 * 60 * 60}}}});
    assert(info_requests == before_repair + 1);
    assert(get("healthy") && !checked_recently("healthy") && !checked_recently("expired"));
    shutdown();
    fail_info = false;
    init();
    assert(info_requests == before_repair + 2);
    assert(!get("healthy") && checked_recently("healthy") && checked_recently("expired"));
    shutdown();
    init();
    assert(info_requests == before_repair + 2); // repaired negatives stay fresh
    shutdown();
    server.stop();
    serving.join();
    fs::remove_all(root);
}
