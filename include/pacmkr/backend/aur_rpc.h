#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>
#include <json.hpp>

#include "pacmkr/core/error.h"

namespace pacmkr::aur_rpc {

struct Options {
    std::string origin; // Empty uses PACMKR_AUR_ORIGIN or the official AUR.
    std::size_t concurrency{4};
    std::size_t names_per_request{150};
    std::size_t max_path_bytes{7000};
    unsigned int attempts{3};
    std::chrono::milliseconds timeout{15000}; // Positive, at most INT_MAX milliseconds (poll limit).
};

struct Failure {
    std::vector<std::string> names;
    std::string message;
};

struct InfoResult {
    nlohmann::json packages = nlohmann::json::array();
    // Includes successfully queried names that do not exist in the AUR.
    std::vector<std::string> checked;
    std::vector<Failure> failures;
};

std::string origin();

/// The AUR refuses searches matching too many packages. Unlike a transport
/// failure, repeating such a search is pointless, so callers can remember it.
class too_broad_error : public source_error {
public:
    using source_error::source_error;
};

/// One GET for endpoints outside the RPC interface. Body bytes are bounded;
/// the client applies a connect_timeout + read_timeout request deadline plus
/// individual socket limits. System DNS resolution can outlast socket limits.
/// The timeout sum must fit the client's signed-int millisecond poll limit.
/// Zero status means no complete response.
struct Download {
    int status{};
    std::string body;
    std::string error; // Transport diagnostic when status is zero; no response body.
};
Download download(const std::string& path, std::chrono::seconds connect_timeout,
                  std::chrono::seconds read_timeout, std::size_t max_bytes = 16 * 1024 * 1024);

/// Validate one package record, including consumed optional fields. Throws
/// source_error for malformed metadata; identity fields beyond Name are optional.
void validate_metadata(const nlohmann::json& package);

/// Validated RPC response, with bounded retries only for transient failures.
nlohmann::json get(const std::string& path, const Options& options = {});

/// Deduplicate and split by both encoded URL bytes and package count. Each
/// worker owns its HTTP connection; workers never mutate caller/cache state.
/// Results and failures follow request order regardless of completion order.
/// Invalid request/batch limits throw before starting workers, even for no names.
InfoResult info(const std::vector<std::string>& names, const Options& options = {});

} // namespace pacmkr::aur_rpc
