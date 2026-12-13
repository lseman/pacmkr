#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/core/error.h"

#include <httplib.h>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <limits>
#include <thread>

using namespace pacmkr;
using json = nlohmann::json;
constexpr std::size_t kRpcBodyLimit = 16 * 1024 * 1024;

int main() {
    httplib::Server server;
    std::mutex mutex;
    std::condition_variable arrived;
    unsigned int active{}, peak{}, parallel_arrivals{};
    std::atomic<unsigned int> retry_calls{}, permanent_calls{}, rate_calls{}, malformed_calls{};
    std::atomic<unsigned int> requests{}, download_requests{};
    std::atomic<unsigned> unimplemented_calls{}, unsupported_version_calls{}, unsupported_encoding_calls{}, short_read_calls{};
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        const auto name = request.get_param_value("arg[]");
        if (name == "oversized-fixed") {
            response.set_content_provider(kRpcBodyLimit + 1, "application/json", [](size_t, size_t length, httplib::DataSink& sink) {
                const std::string chunk(4096, 'x');
                return sink.write(chunk.data(), std::min(length, chunk.size()));
            });
            return;
        }
        if (name == "oversized-chunked") {
            response.set_chunked_content_provider("application/json", [](size_t offset, httplib::DataSink& sink) {
                if (offset == kRpcBodyLimit + 1) { sink.done(); return true; }
                const std::string chunk(4096, 'x');
                return sink.write(chunk.data(), std::min(kRpcBodyLimit + 1 - offset, chunk.size()));
            });
            return;
        }
        if (name == "retry" && ++retry_calls < 3) { response.status = 503; return; }
        if (name == "permanent") { ++permanent_calls; response.status = 404; return; }
        if (name == "rate" && ++rate_calls < 2) {
            response.status = 429;
            response.set_header("Retry-After", "0");
            return;
        }
        if (name == "malformed") {
            ++malformed_calls;
            response.set_content("{", "application/json");
            return;
        }
        if (name == "unimplemented") { ++unimplemented_calls; response.status = 501; return; }
        if (name == "unsupported-version") { ++unsupported_version_calls; response.status = 505; return; }
        if (name == "unsupported-encoding") {
            ++unsupported_encoding_calls;
            // Unsupported without decoder support; invalid compressed bytes otherwise.
            response.set_header("Content-Encoding", "gzip");
        }
        if (name == "short-read" && ++short_read_calls == 1) {
            response.set_content_provider(100, "application/json", [](size_t offset, size_t, httplib::DataSink& sink) {
                return offset == 0 && sink.write("{", 1);
            });
            return;
        }
        if (name.starts_with("parallel")) {
            std::unique_lock lock(mutex);
            ++active;
            peak = std::max(peak, active);
            ++parallel_arrivals;
            arrived.notify_all();
            assert(arrived.wait_for(lock, std::chrono::seconds(3), [&] { return parallel_arrivals >= 2; }));
            // Keep both requests alive until they have overlapped.
            --active;
        }
        json packages = json::array();
        for (std::size_t i = 0; i < request.get_param_value_count("arg[]"); ++i) {
            const auto package_name = request.get_param_value("arg[]", i);
            if (package_name == "missing") continue;
            packages.push_back({{"Name", package_name}, {"PackageBase", package_name}, {"Version", "1-1"}});
        }
        if (name == "baddeps") packages[0]["Depends"] = json::array({42});
        if (name == "badversion") packages[0]["Version"] = nullptr;
        if (name == "unexpected") packages[0]["Name"] = "unrequested";
        if (name == "duplicate") packages.push_back(packages[0]);
        if (name == "bad-votes") packages[0]["NumVotes"] = -1;
        if (name == "overflow-votes") packages[0]["NumVotes"] = 4294967296ULL;
        if (name == "bad-popularity") packages[0]["Popularity"] = "many";
        if (name == "negative-popularity") packages[0]["Popularity"] = -0.1;
        if (name == "bad-date") packages[0]["LastModified"] = "yesterday";
        if (name == "negative-date") packages[0]["OutOfDate"] = -1;
        if (name == "bad-description") packages[0]["Description"] = 42;
        if (name.starts_with("identity-")) {
            const auto separator = name.rfind('-');
            const auto field = name.substr(9, separator - 9);
            const auto defect = name.substr(separator + 1);
            // Put the invalid record after a healthy row to verify that a
            // validated prefix cannot escape from a rejected info batch.
            if (defect == "absent") packages.back().erase(field);
            else packages.back()[field] = defect == "null" ? json(nullptr) : json("");
        }
        if (name == "nullable") {
            packages[0]["Description"] = nullptr;
            packages[0]["OutOfDate"] = nullptr;
            packages[0]["Maintainer"] = nullptr;
            packages[0]["Popularity"] = 0.5;
            packages[0]["NumVotes"] = 123;
        }
        const auto type = name == "api-error" ? "error" : "multiinfo";
        auto body = json{{"type", type}, {"results", packages}}.dump();
        if (name == "boundary-body") body.resize(kRpcBodyLimit, ' ');
        response.set_content(std::move(body), "application/json");
    });
    server.Get("/small", [&](const auto&, auto& response) {
        ++download_requests;
        response.set_content(std::string(128, 's'), "application/octet-stream");
    });
    server.Get("/large", [](const auto&, auto& response) {
        response.set_content(std::string(129, 'l'), "application/octet-stream");
    });
    server.Get("/chunked", [](const auto&, auto& response) {
        response.set_chunked_content_provider("application/octet-stream", [](size_t, httplib::DataSink& sink) {
            const std::string part(65, 'c');
            if (!sink.write(part.data(), part.size()) || !sink.write(part.data(), part.size())) return false;
            sink.done();
            return true;
        });
    });
    server.Get("/chunked-small", [](const auto&, auto& response) {
        response.set_chunked_content_provider("application/octet-stream", [](size_t, httplib::DataSink& sink) {
            const std::string body(128, 'c');
            if (!sink.write(body.data(), body.size())) return false;
            sink.done();
            return true;
        });
    });
    server.Get("/trickle", [](const auto&, auto& response) {
        response.set_chunked_content_provider("text/plain", [](size_t offset, httplib::DataSink& sink) {
            if (offset >= 10) { sink.done(); return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            return sink.write("x", 1);
        });
    });
    server.Get("/missing-download", [](const auto&, auto& response) {
        response.status = 404;
        response.set_content("missing", "text/plain");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    const auto download_origin = "http://127.0.0.1:" + std::to_string(port);
    setenv("PACMKR_AUR_ORIGIN", download_origin.c_str(), 1);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    aur_rpc::Options options;
    options.origin = "http://127.0.0.1:" + std::to_string(port);
    options.names_per_request = 1;
    options.concurrency = 2;
    const auto maximum_timeout = std::chrono::milliseconds(std::numeric_limits<int>::max());
    const auto before_bad_limits = requests.load();
    const auto rejects_request_limits = [&](const aur_rpc::Options& invalid_options) {
        bool rejected = false;
        try { (void)aur_rpc::get("/rpc?v=5&type=info&arg[]=bounded", invalid_options); }
        catch (const source_error&) { rejected = true; }
        assert(rejected);
        for (const auto& names : {std::vector<std::string>{}, std::vector<std::string>{"bounded"}}) {
            rejected = false;
            try { (void)aur_rpc::info(names, invalid_options); }
            catch (const source_error&) { rejected = true; }
            assert(rejected);
        }
    };
    for (const auto timeout : {std::chrono::milliseconds(0), std::chrono::milliseconds(-1),
                              maximum_timeout + std::chrono::milliseconds(1), std::chrono::milliseconds::max()}) {
        auto invalid_options = options;
        invalid_options.timeout = timeout;
        rejects_request_limits(invalid_options);
    }
    for (const auto attempts : {0u, 6u}) {
        auto invalid_options = options;
        invalid_options.attempts = attempts;
        rejects_request_limits(invalid_options);
    }
    assert(requests == before_bad_limits);
    auto boundary_options = options;
    boundary_options.timeout = maximum_timeout;
    boundary_options.attempts = 1;
    assert(aur_rpc::get("/rpc?v=5&type=info&arg[]=bounded", boundary_options)["results"].size() == 1);
    assert(aur_rpc::info({"bounded"}, boundary_options).checked == std::vector<std::string>{"bounded"});
    const auto parallel = aur_rpc::info({"parallel-a", "parallel-b", "parallel-a", "missing"}, options);
    assert(parallel.failures.empty() && parallel.packages.size() == 2 && parallel.checked.size() == 3);
    assert(parallel.packages[0]["Name"] == "parallel-a" && parallel.packages[1]["Name"] == "parallel-b");
    assert(peak == 2);

    const auto retried = aur_rpc::info({"retry", "rate", "permanent", "good"}, options);
    assert(retried.failures.size() == 1 && retried.failures[0].names[0] == "permanent");
    assert(retried.checked.size() == 3 && retry_calls == 3 && rate_calls == 2 && permanent_calls == 1);
    const auto retry_policy = aur_rpc::info({"unimplemented", "unsupported-version", "unsupported-encoding", "short-read"}, options);
    assert(retry_policy.failures.size() == 3 && retry_policy.checked == std::vector<std::string>{"short-read"});
    assert(unimplemented_calls == 1 && unsupported_version_calls == 1 && unsupported_encoding_calls == 1);
    assert(short_read_calls == 2 && retry_policy.packages.size() == 1);
    const auto before_payload_limits = requests.load();
    const auto oversized = aur_rpc::info({"oversized-fixed", "oversized-chunked", "boundary-body"}, options);
    assert(requests == before_payload_limits + 3); // permanent overflow must not retry
    assert(oversized.failures.size() == 2);
    assert(oversized.checked == std::vector<std::string>{"boundary-body"});
    assert(oversized.packages.size() == 1 && oversized.packages[0]["Name"] == "boundary-body");
    for (const auto& failure : oversized.failures)
        assert(failure.message.find("maximum payload size") != std::string::npos);
    const auto malformed = aur_rpc::info({"malformed", "baddeps", "badversion", "unexpected", "duplicate", "api-error"}, options);
    assert(malformed.failures.size() == 6 && malformed.checked.empty() && malformed.packages.empty());
    assert(malformed_calls == 1); // Invalid responses are never retried.

    const auto before_invalid_fields = requests.load();
    const auto invalid_fields = aur_rpc::info({"bad-votes", "overflow-votes", "bad-popularity",
        "negative-popularity", "bad-date", "negative-date", "bad-description", "nullable"}, options);
    assert(invalid_fields.failures.size() == 7 && invalid_fields.checked == std::vector<std::string>{"nullable"});
    assert(requests == before_invalid_fields + 8); // semantic errors are not retried
    assert(invalid_fields.packages.size() == 1 && invalid_fields.packages[0]["Name"] == "nullable");
    // Info consumers require all identity fields, even though generic search
    // metadata permits their omission. Rejected batches are atomic and must
    // not suppress a successful independent batch or earn freshness markers.
    options.names_per_request = 2;
    for (const auto* field : {"Name", "PackageBase", "Version"}) {
        for (const auto* defect : {"absent", "null", "empty"}) {
            const auto invalid_name = std::string("identity-") + field + '-' + defect;
            const auto before_identity = requests.load();
            const auto identity = aur_rpc::info({invalid_name, "paired-good", "surviving"}, options);
            assert(requests == before_identity + 2); // invalid metadata is not retried
            assert(identity.failures.size() == 1);
            assert((identity.failures[0].names == std::vector<std::string>{invalid_name, "paired-good"}));
            assert(identity.checked == std::vector<std::string>{"surviving"});
            assert(identity.packages.size() == 1 && identity.packages[0]["Name"] == "surviving");
        }
    }
    // Encoded bytes, rather than raw name lengths, determine request splits.
    options.names_per_request = 150;
    options.max_path_bytes = 70;
    const std::vector<std::string> encoded{"one+two+three", "four+five+six", "seven+eight+nine"};
    const auto previous_requests = requests.load();
    const auto split = aur_rpc::info(encoded, options);
    assert(split.failures.empty() && split.checked == encoded && split.packages.size() == 3);
    assert(requests - previous_requests == 2); // All three raw names fit; encoded names do not.
    bool rejected = false;
    try { (void)aur_rpc::info({std::string(100, '+')}, options); }
    catch (const source_error&) { rejected = true; }
    assert(rejected);
    assert(aur_rpc::info({}, options).checked.empty());
    using namespace std::chrono_literals;
    const auto small = aur_rpc::download("/small", 1s, 1s, 128);
    assert(small.status == 200 && small.body == std::string(128, 's') && small.error.empty());
    const auto chunked_small = aur_rpc::download("/chunked-small", 1s, 1s, 128);
    assert(chunked_small.status == 200 && chunked_small.body == std::string(128, 'c'));
    for (const auto* path : {"/large", "/chunked"}) {
        const auto oversized = aur_rpc::download(path, 1s, 1s, 128);
        assert(oversized.status == 0 && oversized.body.empty() && !oversized.error.empty());
        assert(oversized.error.find("maximum payload size") != std::string::npos);
    }
    const auto missing = aur_rpc::download("/missing-download", 1s, 1s, 128);
    assert(missing.status == 404 && missing.body == "missing" && missing.error.empty());
    const auto maximum_seconds = std::chrono::duration_cast<std::chrono::seconds>(maximum_timeout);
    assert(aur_rpc::download("/small", maximum_seconds - 1s, 1s, 128).status == 200);
    const auto before_overflowing_download = download_requests.load();
    bool overflowing_download = false;
    try { (void)aur_rpc::download("/small", maximum_seconds, 1s, 128); }
    catch (const source_error&) { overflowing_download = true; }
    assert(overflowing_download && download_requests == before_overflowing_download);
    const auto started = std::chrono::steady_clock::now();
    const auto trickle = aur_rpc::download("/trickle", 1s, 1s, 128);
    assert(trickle.status == 0 && trickle.body.empty() && !trickle.error.empty());
    assert(std::chrono::steady_clock::now() - started < 4s);
    for (const auto bad_timeout : {0s, -1s, std::chrono::seconds::max()}) {
        bool invalid = false;
        try { (void)aur_rpc::download("/small", bad_timeout, 1s, 128); }
        catch (const source_error&) { invalid = true; }
        assert(invalid);
        invalid = false;
        try { (void)aur_rpc::download("/small", 1s, bad_timeout, 128); }
        catch (const source_error&) { invalid = true; }
        assert(invalid);
    }
    bool invalid_size = false;
    try { (void)aur_rpc::download("/small", 1s, 1s, 0); }
    catch (const source_error&) { invalid_size = true; }
    assert(invalid_size);
    server.stop();
    serving.join();
    const auto disconnected = aur_rpc::download("/small", 1s, 1s, 128);
    assert(disconnected.status == 0 && disconnected.body.empty());
    assert(disconnected.error.find("connection") != std::string::npos);
    options.attempts = 1;
    const auto failed_info = aur_rpc::info({"disconnected"}, options);
    assert(failed_info.failures.size() == 1);
    assert(failed_info.failures[0].message.find(disconnected.error) != std::string::npos);
    std::cout << "AUR RPC batching, concurrency and failure tests passed.\n";
}
