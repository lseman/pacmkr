#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/core/error.h"

#include <httplib.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <memory>
#include <set>
#include <thread>

namespace pacmkr::aur_rpc {
namespace {

class Connection {
public:
    explicit Connection(const Options& options)
        : options_(options), client_(options.origin.empty() ? origin() : options.origin) {
        if (options.attempts == 0 || options.attempts > 5 || options.timeout.count() <= 0)
            throw source_error("invalid AUR request retry/timeout limits");
        client_.set_connection_timeout(std::min(options.timeout, std::chrono::milliseconds(5000)));
        client_.set_read_timeout(options.timeout);
        client_.set_write_timeout(options.timeout);
        client_.set_max_timeout(options.timeout);
        client_.set_payload_max_length(16 * 1024 * 1024);
        client_.set_keep_alive(true);
        client_.set_default_headers({{"User-Agent", "pacmkr/1 AUR client"}});
    }

    nlohmann::json get(const std::string& path) {
        for (unsigned int attempt = 0; attempt < options_.attempts; ++attempt) {
            const auto response = client_.Get(path);
            if (response && response->status == 200) {
                try {
                    auto data = nlohmann::json::parse(response->body);
                    if (data.is_object() && data.value("type", std::string{}) == "error" &&
                        data.value("error", std::string{}).starts_with("Too many package results"))
                        throw too_broad_error("AUR search matches too many packages");
                    if (!data.is_object() || data.value("type", std::string{}) == "error" ||
                        !data.contains("results") || !data["results"].is_array())
                        throw source_error("invalid AUR RPC response");
                    return data;
                } catch (const nlohmann::json::exception& e) {
                    throw source_error("invalid AUR RPC JSON: " + std::string(e.what()));
                }
            }
            const bool transient = !response || response->status == 408 || response->status == 429 ||
                                   (response->status >= 500 && response->status <= 599);
            if (!transient || attempt + 1 == options_.attempts)
                throw source_error("AUR request failed (" +
                    (response ? "HTTP " + std::to_string(response->status) : "connection error") + ")");
            auto delay = std::chrono::milliseconds(250 * (1 << attempt));
            if (response && response->status == 429) {
                const auto header = response->get_header_value("Retry-After");
                unsigned int seconds{};
                const auto parsed = std::from_chars(header.data(), header.data() + header.size(), seconds);
                if (parsed.ec == std::errc{} && parsed.ptr == header.data() + header.size())
                    delay = std::chrono::milliseconds(std::min(seconds, 5u) * 1000);
            }
            std::this_thread::sleep_for(delay);
        }
        throw source_error("AUR request exhausted retries");
    }

private:
    Options options_;
    httplib::Client client_;
};

void validate_packages(const nlohmann::json& packages, const std::vector<std::string>& names) {
    const std::set<std::string> requested(names.begin(), names.end());
    std::set<std::string> seen;
    for (const auto& package : packages) {
        for (const auto* field : {"Name", "PackageBase", "Version"}) {
            if (!package.is_object() || !package.contains(field) || !package[field].is_string() ||
                package[field].get_ref<const std::string&>().empty())
                throw source_error("invalid AUR info field: " + std::string(field));
        }
        const auto name = package["Name"].get<std::string>();
        if (!requested.contains(name) || !seen.insert(name).second)
            throw source_error("unexpected or duplicate AUR info package: " + name);
        for (const auto* field : {"Depends", "MakeDepends", "CheckDepends", "OptDepends", "Provides",
                                  "Conflicts", "Replaces"}) {
            if (!package.contains(field)) continue;
            if (!package[field].is_array()) throw source_error("invalid AUR dependency array");
            for (const auto& entry : package[field])
                if (!entry.is_string()) throw source_error("invalid AUR dependency entry");
        }
    }
}

} // namespace

std::string origin() {
    const auto* value = std::getenv("PACMKR_AUR_ORIGIN");
    return value && *value ? value : "https://aur.archlinux.org";
}

nlohmann::json get(const std::string& path, const Options& options) {
    return Connection(options).get(path);
}

Download download(const std::string& path, std::chrono::seconds connect_timeout,
                  std::chrono::seconds read_timeout) {
    httplib::Client client(origin());
    client.set_connection_timeout(connect_timeout);
    client.set_read_timeout(read_timeout);
    auto response = client.Get(path);
    if (!response) return {};
    return {response->status, std::move(response->body)};
}

InfoResult info(const std::vector<std::string>& names, const Options& options) {
    if (options.concurrency == 0 || options.concurrency > 16 || options.names_per_request == 0 ||
        options.max_path_bytes < 32 || options.max_path_bytes > 7000)
        throw source_error("invalid AUR batch limits");
    struct Batch {
        std::string path{"/rpc?v=5&type=info"};
        std::vector<std::string> names;
        nlohmann::json packages = nlohmann::json::array();
        std::string error;
    };
    std::vector<Batch> batches;
    std::set<std::string> seen;
    for (const auto& name : names) {
        if (!seen.insert(name).second) continue;
        if (name.empty()) throw source_error("empty AUR package name");
        const auto argument = "&arg[]=" + detail::url_encode(name);
        if (argument.size() + std::string_view("/rpc?v=5&type=info").size() > options.max_path_bytes)
            throw source_error("AUR package name exceeds request byte limit");
        if (batches.empty() || batches.back().names.size() >= options.names_per_request ||
            batches.back().path.size() + argument.size() > options.max_path_bytes)
            batches.emplace_back();
        batches.back().path += argument;
        batches.back().names.push_back(name);
    }
    std::atomic<std::size_t> next{};
    {
        std::vector<std::jthread> workers;
        for (std::size_t i = 0; i < std::min(options.concurrency, batches.size()); ++i) {
            workers.emplace_back([&] {
                // Lazy construction makes even setup failures attributable to
                // the batch. No exceptions may escape the worker entry point.
                std::unique_ptr<Connection> connection;
                for (;;) {
                    const auto index = next.fetch_add(1, std::memory_order_relaxed);
                    if (index >= batches.size()) break;
                    auto& batch = batches[index];
                    try {
                        if (!connection) connection = std::make_unique<Connection>(options);
                        auto data = connection->get(batch.path);
                        validate_packages(data["results"], batch.names);
                        batch.packages = std::move(data["results"]);
                    } catch (const std::exception& e) {
                        batch.error = e.what();
                    }
                }
            });
        }
    } // All connections and workers are gone before returning (or forking).
    InfoResult result;
    for (auto& batch : batches) {
        if (!batch.error.empty()) {
            result.failures.push_back({std::move(batch.names), std::move(batch.error)});
            continue;
        }
        result.checked.insert(result.checked.end(), batch.names.begin(), batch.names.end());
        for (auto& package : batch.packages) result.packages.push_back(std::move(package));
    }
    return result;
}

} // namespace pacmkr::aur_rpc
