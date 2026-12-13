#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/core/error.h"

#include <httplib.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <charconv>
#include <cstdlib>
#include <memory>
#include <set>
#include <thread>

namespace pacmkr::aur_rpc {
namespace {

// The vendored client passes socket timeouts to poll() as signed int
// milliseconds. Larger durations can wrap into an unbounded negative wait.
constexpr auto kMaximumTimeout = std::chrono::milliseconds(std::numeric_limits<int>::max());

void validate_request_limits(const Options& options) {
    if (options.attempts == 0 || options.attempts > 5 || options.timeout.count() <= 0 ||
        options.timeout > kMaximumTimeout)
        throw source_error("invalid AUR request retry/timeout limits");
}

// Validate consumed optional fields too: search objects can overwrite richer
// cached info objects, and a single bad type must not poison that shared cache.
void validate_metadata_impl(const nlohmann::json& package) {
    if (!package.is_object()) throw source_error("invalid AUR package object");
    const auto nonnegative_integer = [](const nlohmann::json& value, unsigned long long maximum) {
        if (value.is_number_unsigned()) return value.get<unsigned long long>() <= maximum;
        return value.is_number_integer() && value.get<long long>() >= 0 &&
               static_cast<unsigned long long>(value.get<long long>()) <= maximum;
    };
    bool has_name = false;
    // Visit present fields once instead of looking up every possible optional
    // field. This also keeps validation cheap for name-only catalog records.
    for (const auto& [field, value] : package.items()) {
        if (field == "Name" || field == "Version" || field == "PackageBase") {
            if (!value.is_string() || value.get_ref<const std::string&>().empty())
                throw source_error("invalid AUR identity field: " + field);
            if (field == "Name") has_name = true;
        } else if (field == "Description" || field == "URL" || field == "URLPath" || field == "Maintainer") {
            if (!value.is_null() && !value.is_string()) throw source_error("invalid AUR text field: " + field);
        } else if (field == "NumVotes") {
            if (!nonnegative_integer(value, std::numeric_limits<unsigned int>::max()))
                throw source_error("invalid AUR vote count");
        } else if (field == "Popularity") {
            if (!value.is_number() || !std::isfinite(value.get<double>()) || value.get<double>() < 0)
                throw source_error("invalid AUR popularity");
        } else if (field == "OutOfDate" || field == "LastModified" || field == "FirstSubmitted") {
            if (!value.is_null() && !nonnegative_integer(value, std::numeric_limits<unsigned long long>::max()))
                throw source_error("invalid AUR timestamp: " + field);
        } else if (field == "Depends" || field == "MakeDepends" || field == "CheckDepends" ||
                   field == "OptDepends" || field == "Provides" || field == "Conflicts" || field == "Replaces") {
            if (!value.is_array()) throw source_error("invalid AUR dependency array");
            for (const auto& entry : value)
                if (!entry.is_string()) throw source_error("invalid AUR dependency entry");
        }
    }
    if (!has_name) throw source_error("invalid AUR package name");
}

bool retryable_transport(httplib::Error error) {
    switch (error) {
        case httplib::Error::Connection:
        case httplib::Error::Read:
        case httplib::Error::Write:
        case httplib::Error::SSLConnection:
        case httplib::Error::ConnectionTimeout:
        case httplib::Error::ProxyConnection:
        case httplib::Error::ConnectionClosed:
        case httplib::Error::Timeout:
            return true;
        default:
            return false;
    }
}

bool retryable_status(int status) {
    return status == 408 || status == 429 || status == 500 || status == 502 || status == 503 || status == 504;
}

class Connection {
public:
    explicit Connection(const Options& options)
        : options_(options), client_(options.origin.empty() ? origin() : options.origin) {
        validate_request_limits(options);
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
                    std::set<std::string> seen;
                    for (const auto& package : data["results"]) {
                        validate_metadata(package);
                        if (!seen.insert(package["Name"].get<std::string>()).second)
                            throw source_error("duplicate AUR result package");
                    }
                    return data;
                } catch (const nlohmann::json::exception& e) {
                    throw source_error("invalid AUR RPC JSON: " + std::string(e.what()));
                }
            }
            const bool transient = response ? retryable_status(response->status) : retryable_transport(response.error());
            if (!transient || attempt + 1 == options_.attempts)
                throw source_error("AUR request failed (" +
                    (response ? "HTTP " + std::to_string(response->status) : httplib::to_string(response.error())) + ")");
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

    }
}

} // namespace

void validate_metadata(const nlohmann::json& package) { validate_metadata_impl(package); }

std::string origin() {
    const auto* value = std::getenv("PACMKR_AUR_ORIGIN");
    return value && *value ? value : "https://aur.archlinux.org";
}

nlohmann::json get(const std::string& path, const Options& options) {
    return Connection(options).get(path);
}

Download download(const std::string& path, std::chrono::seconds connect_timeout,
                  std::chrono::seconds read_timeout, std::size_t max_bytes) {
    const auto maximum = std::chrono::duration_cast<std::chrono::seconds>(kMaximumTimeout);
    if (connect_timeout.count() <= 0 || read_timeout.count() <= 0 || max_bytes == 0 ||
        connect_timeout > maximum || read_timeout > maximum - connect_timeout)
        throw source_error("invalid AUR download limits");
    httplib::Client client(origin());
    client.set_connection_timeout(connect_timeout);
    client.set_read_timeout(read_timeout);
    client.set_write_timeout(read_timeout);
    client.set_max_timeout(connect_timeout + read_timeout);
    client.set_payload_max_length(max_bytes);
    client.set_default_headers({{"User-Agent", "pacmkr/1 AUR client"}});
    auto response = client.Get(path);
    if (!response) return {0, {}, httplib::to_string(response.error())};
    return {response->status, std::move(response->body), {}};
}

InfoResult info(const std::vector<std::string>& names, const Options& options) {
    validate_request_limits(options);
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
