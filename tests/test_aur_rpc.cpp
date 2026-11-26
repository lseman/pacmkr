#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/core/error.h"

#include <httplib.h>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>

using namespace pacmkr;
using json = nlohmann::json;

int main() {
    httplib::Server server;
    std::mutex mutex;
    std::condition_variable arrived;
    unsigned int active{}, peak{}, parallel_arrivals{};
    std::atomic<unsigned int> retry_calls{}, permanent_calls{}, rate_calls{}, malformed_calls{};
    std::atomic<unsigned int> requests{};
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        const auto name = request.get_param_value("arg[]");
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
        const auto type = name == "api-error" ? "error" : "multiinfo";
        response.set_content(json{{"type", type}, {"results", packages}}.dump(), "application/json");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    aur_rpc::Options options;
    options.origin = "http://127.0.0.1:" + std::to_string(port);
    options.names_per_request = 1;
    options.concurrency = 2;
    const auto parallel = aur_rpc::info({"parallel-a", "parallel-b", "parallel-a", "missing"}, options);
    assert(parallel.failures.empty() && parallel.packages.size() == 2 && parallel.checked.size() == 3);
    assert(parallel.packages[0]["Name"] == "parallel-a" && parallel.packages[1]["Name"] == "parallel-b");
    assert(peak == 2);

    const auto retried = aur_rpc::info({"retry", "rate", "permanent", "good"}, options);
    assert(retried.failures.size() == 1 && retried.failures[0].names[0] == "permanent");
    assert(retried.checked.size() == 3 && retry_calls == 3 && rate_calls == 2 && permanent_calls == 1);
    const auto malformed = aur_rpc::info({"malformed", "baddeps", "badversion", "unexpected", "duplicate", "api-error"}, options);
    assert(malformed.failures.size() == 6 && malformed.checked.empty() && malformed.packages.empty());
    assert(malformed_calls == 1); // Invalid responses are never retried.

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
    server.stop();
    serving.join();
    std::cout << "AUR RPC batching, concurrency and failure tests passed.\n";
}
