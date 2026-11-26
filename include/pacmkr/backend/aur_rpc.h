#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>
#include <json.hpp>

namespace pacmkr::aur_rpc {

struct Options {
    std::string origin; // Empty uses PACMKR_AUR_ORIGIN or the official AUR.
    std::size_t concurrency{4};
    std::size_t names_per_request{150};
    std::size_t max_path_bytes{7000};
    unsigned int attempts{3};
    std::chrono::milliseconds timeout{15000};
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

/// Validated RPC response, with bounded retries only for transient failures.
nlohmann::json get(const std::string& path, const Options& options = {});

/// Deduplicate and split by both encoded URL bytes and package count. Each
/// worker owns its HTTP connection; workers never mutate caller/cache state.
/// Results and failures follow request order regardless of completion order.
InfoResult info(const std::vector<std::string>& names, const Options& options = {});

} // namespace pacmkr::aur_rpc
