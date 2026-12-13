#include "pacmkr/backend/aur_cache.h"
#include <httplib.h>
#include <zlib.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

static std::string gzip(const std::string& text) {
    z_stream stream{};
    assert(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(text.data()));
    stream.avail_in = static_cast<uInt>(text.size());
    std::string result;
    char buffer[65536];
    int status;
    do {
        stream.next_out = reinterpret_cast<Bytef*>(buffer);
        stream.avail_out = sizeof(buffer);
        status = deflate(&stream, Z_FINISH);
        assert(status == Z_OK || status == Z_STREAM_END);
        result.append(buffer, sizeof(buffer) - stream.avail_out);
    } while (status != Z_STREAM_END);
    assert(deflateEnd(&stream) == Z_OK);
    return result;
}

int main() {
    using namespace pacmkr::aur_cache;
    namespace fs = std::filesystem;
    char pattern[] = "/tmp/pacmkr-aur-catalog-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary;
    setenv("XDG_CACHE_HOME", root.c_str(), 1);
    std::mutex mutex;
    std::string body;
    std::atomic<unsigned> requests{};
    std::atomic<int> http_status{200};
    httplib::Server server;
    server.Get("/packages.gz", [&](const auto&, auto& response) {
        ++requests;
        std::lock_guard lock(mutex);
        response.status = http_status.load();
        response.set_content(body, "application/gzip");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    setenv("PACMKR_AUR_ORIGIN", origin.c_str(), 1);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    fs::create_directories(cache_path().parent_path());
    const auto set_body = [&](const std::string& value) { std::lock_guard lock(mutex); body = value; };
    const auto valid = [&](const std::string& compressed, const std::vector<std::string>& expected) {
        const auto before_requests = requests.load();
        shutdown();
        set_body(compressed);
        init(true);
        assert(get_all_names() == expected);
        shutdown();
        init(false, InitMode::LoadOnly);
        assert(get_all_names() == expected);
        assert(requests == before_requests + 1);
    };
    valid(gzip("first\n") + gzip("second\n"), {"first", "second"});
    valid(gzip("split-") + gzip("name\n"), {"split-name"});
    valid(gzip("") + gzip("nonempty\n"), {"nonempty"});
    valid(gzip("first\r\n\r\n# comment\r\nfirst\nsecond\r\n"), {"first", "second"});
    valid(gzip("legacy\t1.2-3\t42\t1.5\t123\tmaintainer\n"), {"legacy"});
    assert(get("legacy")->at("NumVotes") == 42 && get("legacy")->at("Popularity") == 1.5);
    assert(get("legacy")->at("OutOfDate") == 123 && get("legacy")->at("Version") == "1.2-3");
    valid(gzip("legacy-repeat\t1.2-3\t42\t1.5\t123\tmaintainer\r\n") +
        gzip("legacy-repeat\t1.2-3\t42\t1.5\t123\tmaintainer\n"), {"legacy-repeat"});
    const auto repeated_legacy = get("legacy-repeat");
    assert(repeated_legacy && repeated_legacy->at("NumVotes") == 42 && repeated_legacy->at("Version") == "1.2-3");
    valid(gzip("unknown\t1\t\t\t\t\n"), {"unknown"});
    assert(get("unknown")->at("NumVotes") == 0 && get("unknown")->at("OutOfDate") == 0);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const nlohmann::json cached{
        {"packages", {{"cached", {{"Name", "cached"}, {"Version", "9"}, {"Description", "retained metadata"}}}}},
        {"checked", {{"cached", now}}}, {"search_index_complete", false}};
    const auto invalid = [&](const std::string& compressed, unsigned expected_requests = 1) {
        const auto before_requests = requests.load();
        shutdown();
        const auto before = cached.dump();
        std::ofstream(cache_path()) << before;
        set_body(compressed);
        init(true);
        assert(get("cached") && get("cached")->at("Version") == "9" && checked_recently("cached"));
        std::ifstream file(cache_path());
        assert(std::string((std::istreambuf_iterator<char>(file)), {}) == before);
        assert(requests == before_requests + expected_requests);
    };
    invalid(gzip("first\n") + "garbage");
    auto truncated = gzip("second\n");
    truncated.resize(truncated.size() - 3);
    invalid(gzip("first\n") + truncated);
    auto corrupt = gzip("first\n");
    corrupt.back() ^= 1;
    invalid(corrupt);
    invalid(gzip(""));
    invalid(gzip("# comments only\n\n"));
    // The output limit spans members; resetting per-member counters must not
    // allow two individually valid members to exceed the total budget.
    const auto large = gzip(std::string(9 * 1024 * 1024, '\n') + "new-name\n");
    invalid(large + large);
    for (const auto* row : {
            "bad\t1\t-1\t0\t0\tmaintainer\n",
            "bad\t1\t4294967296\t0\t0\tmaintainer\n",
            "bad\t1\t12junk\t0\t0\tmaintainer\n",
            "bad\t1\t0\tnan\t0\tmaintainer\n",
            "bad\t1\t0\tinf\t0\tmaintainer\n",
            "bad\t1\t0\t-0.5\t0\tmaintainer\n",
            "bad\t1\t0\t1.2junk\t0\tmaintainer\n",
            "bad\t1\t0\t0\t-1\tmaintainer\n",
            "bad\t1\t0\t0\t18446744073709551616\tmaintainer\n",
            "bad\t1\t0\t0\t2junk\tmaintainer\n",
            "bad\t\t0\t0\t0\tmaintainer\n",
            "bad\t1\t0\n", "bad name\n"})
        invalid(gzip(std::string("valid-first\n") + row));
    invalid(gzip(std::string(4097, 'x') + "\n"));
    std::string too_many;
    too_many.reserve(2000002);
    for (unsigned i = 0; i < 1000001; ++i) too_many += "n\n";
    invalid(gzip(too_many));
    for (const auto* changed : {
            "duplicate\t2\t42\t1.5\t123\tmaintainer\n",
            "duplicate\t1\t43\t1.5\t123\tmaintainer\n",
            "duplicate\t1\t42\t1.6\t123\tmaintainer\n",
            "duplicate\t1\t42\t1.5\t124\tmaintainer\n"})
        invalid(gzip("duplicate\t1\t42\t1.5\t123\tmaintainer\nother\n" + std::string(changed)));
    http_status = 503;
    std::ostringstream http_warning;
    auto* previous = std::cerr.rdbuf(http_warning.rdbuf());
    invalid(gzip("ignored\n"));
    std::cerr.rdbuf(previous);
    assert(http_warning.str().find("HTTP 503") != std::string::npos);
    server.stop();
    serving.join();
    std::ostringstream transport_warning;
    previous = std::cerr.rdbuf(transport_warning.rdbuf());
    invalid(gzip("ignored\n"), 0);
    std::cerr.rdbuf(previous);
    assert(transport_warning.str().find("connection") != std::string::npos);
    assert(transport_warning.str().find("HTTP 0") == std::string::npos);
    shutdown();
    fs::remove_all(root);
}
