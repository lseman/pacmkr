#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace pacmkr::aur_git {

/// One command's package checkouts. Each package base is refreshed once;
/// subsequent requests from the same origin reuse the reviewed working tree,
/// including split packages. Conflicting origins are rejected.
class Fetcher {
public:
    std::filesystem::path checkout(const std::string& base,
                                   const std::filesystem::path& destination,
                                   const std::string& url);
    /// Fetch unique bases in isolated processes; return paths in input order.
    /// All workers finish before callers can review or evaluate any recipe.
    std::vector<std::filesystem::path> checkout_many(
        const std::vector<std::pair<std::string, std::string>>& bases_and_urls,
        const std::filesystem::path& destination, int max_jobs = 4);
private:
    std::filesystem::path checkout_impl(const std::string& base,
        const std::filesystem::path& destination, const std::string& url,
        const std::filesystem::path& staging);
    struct Checkout {
        std::filesystem::path recipe;
        std::string origin;
    };
    std::map<std::filesystem::path, Checkout> fetched_;
};
}
