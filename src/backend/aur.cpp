#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/aur_git.h"
#include "pacmkr/backend/aur_rpc.h"
#include <map>
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/fuzzy_search.h"
#include "pacmkr/app/terminal.h"
#include "pacmkr/app/json_output.h"

// json.hpp is included via json_output.h; just alias it here.
using json = nlohmann::json;

#include <json.hpp>
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <fstream>
#include <thread>
#include <chrono>
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>

namespace pacmkr::aur {


namespace {

std::map<std::string, std::string> package_bases;

/// Read a JSON value with a safe fallback.
template<typename T>
T get_or(const nlohmann::json& v, const T& default_val) {
    if (v.is_null()) return default_val;
    try { return v.get<T>(); } catch (...) { return default_val; }
}

/// Specialization for std::optional — unwrap only if not null.
template<typename T>
std::optional<T> get_optional(const nlohmann::json& v) {
    if (v.is_null()) return std::nullopt;
    try { return v.get<T>(); } catch (...) { return std::nullopt; }
}

AurPackageInfo info_from_json(const nlohmann::json& obj) {
    AurPackageInfo info{};

    auto get_str = [&obj](const std::string& key) -> std::optional<std::string> {
        if (obj.is_object() && obj.find(key) != obj.end() && obj[key].is_string()) return obj[key].get<std::string>();
        return {};
    };

    auto get_vec = [&obj](const std::string& key) -> std::vector<std::string> {
        if (!obj.is_object()) return {};
        const auto value = obj.find(key);
        if (value == obj.end() || !value->is_array()) return {};
        std::vector<std::string> result;
        for (const auto& item : *value) {
            if (item.is_string()) result.push_back(item.get<std::string>());
        }
        return result;
    };

    info.name          = get_or(obj["Name"], std::string{});
    info.pkgname       = get_or(obj["PackageBase"], std::string{});
    info.version       = get_or(obj["Version"], std::string{});
    info.desc          = get_str("Description");
    info.url           = get_str("URL");
    info.license       = get_vec("License");
    info.depends       = get_vec("Depends");
    info.makedepends   = get_vec("MakeDepends");
    info.checkdepends  = get_vec("CheckDepends");
    info.optdepends    = get_vec("OptDepends");
    info.provides      = get_vec("Provides");
    info.conflicts     = get_vec("Conflicts");
    info.replaces      = get_vec("Replaces");
    info.backup        = get_vec("Backup");
    info.options       = get_vec("Options");
    info.source        = get_vec("Source");
    info.sha256sums    = get_vec("Sha256sums");
    info.md5sums       = get_vec("Md5sums");
    info.sha1sums      = get_vec("Sha1sums");
    info.sha384sums    = get_vec("Sha384sums");
    info.sha512sums    = get_vec("Sha512sums");
    info.subpackages   = get_vec("SubPackages");

    if (!info.name.empty() && !info.pkgname.empty()) {
        package_bases[info.name] = info.pkgname;
        package_bases[info.pkgname] = info.pkgname;
    }
    return info;
}

AurPackage pkg_from_json(const nlohmann::json& obj) {
    AurPackage pkg{};
    pkg.name         = get_or(obj["Name"], std::string{});
    pkg.pkgname      = get_or(obj["PackageBase"], std::string{});
    pkg.desc         = get_optional<std::string>(obj["Description"]);
    pkg.url          = get_optional<std::string>(obj["URL"]);
    pkg.numvotes     = get_or(obj["NumVotes"], 0u);
    pkg.popularity   = obj.contains("Popularity") && obj["Popularity"].is_number() ? obj["Popularity"].get<double>() : 0.0;
    pkg.outofdate    = get_optional<unsigned long long>(obj["OutOfDate"]);
    pkg.firstsubmitted = get_optional<unsigned long long>(obj["FirstSubmitted"]);
    pkg.lastmodified = get_or(obj["LastModified"], 0ULL);
    return pkg;
}

/// Make an HTTP GET request to the AUR API with retries.
nlohmann::json aur_get(const std::string& path) {
    return aur_rpc::get(path);
}

} // anonymous

// ─── Public API ──────────────────────────────────────────────────────

std::vector<AurPackage> search(const std::string& query) {
    auto data = aur_get("/rpc?v=5&type=search&by=name-desc&arg=" + detail::url_encode(query));

    if (!data.contains("results")) return {};

    std::vector<AurPackage> results;
    for (auto& item : data["results"]) {
        results.push_back(pkg_from_json(item));
    }

    // Apply fuzzy scoring to rank by relevance to query
    for (auto& pkg : results) {
        std::string text = pkg.name;
        if (pkg.desc.has_value()) {
            text += " " + *pkg.desc;
        }
        auto score = fuzzy::score_match(query, text);
        pkg.relevance_score = score.score;
    }

    // Sort by relevance (primary), then popularity, then votes
    // Relevance handles typos and partial matches; popularity/votes break ties
    std::sort(results.begin(), results.end(),
              [](const AurPackage& a, const AurPackage& b) {
                  if (a.relevance_score != b.relevance_score)
                      return a.relevance_score > b.relevance_score;
                  if (a.popularity != b.popularity)
                      return a.popularity > b.popularity;
                  return a.numvotes > b.numvotes;
              });

    return results;
}

AurPackageInfo fetch(const std::string& pkgname) {
    const auto packages = fetch_batch({pkgname});
    if (packages.empty()) {
        throw source_error("Package '" + pkgname + "' not found in AUR");
    }
    return packages.front();
}

std::vector<AurPackageInfo> fetch_batch(const std::vector<std::string>& pkgnames) {
    auto response = aur_rpc::info(pkgnames);
    if (!response.failures.empty())
        throw source_error("Incomplete AUR metadata: " + response.failures.front().message);
    std::vector<AurPackageInfo> results;
    results.reserve(response.packages.size());
    for (const auto& package : response.packages) results.push_back(info_from_json(package));
    return results;
}

std::vector<std::string> providers(const std::string& dep) {
    std::string name = dep;
    for (const char sep : {'>', '<', '='}) {
        if (const auto pos = name.find(sep); pos != std::string::npos) {
            name = name.substr(0, pos);
        }
    }
    if (name.empty()) return {};

    const auto data = aur_get("/rpc?v=5&type=search&by=provides&arg=" + detail::url_encode(name));
    if (!data.contains("results") || !data["results"].is_array()) return {};

    struct Candidate { std::string name; unsigned int votes; bool exact; };
    std::vector<Candidate> candidates;
    for (auto& item : data["results"]) {
        if (!item.is_object() || !item.contains("Name") || !item["Name"].is_string() ||
            item["Name"].get_ref<const std::string&>().empty())
            throw source_error("Invalid AUR provider search metadata");
        const auto package = item["Name"].get<std::string>();
        const auto votes = item.contains("NumVotes") && item["NumVotes"].is_number_unsigned()
            ? item["NumVotes"].get<unsigned int>() : 0u;
        candidates.push_back({package, votes, package == name});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) {
                  if (a.exact != b.exact) return a.exact;
                  return a.votes != b.votes ? a.votes > b.votes : a.name < b.name;
              });

    std::vector<std::string> names;
    for (const auto& candidate : candidates) {
        if (std::find(names.begin(), names.end(), candidate.name) == names.end()) {
            names.push_back(candidate.name);
        }
    }
    return names;
}

std::filesystem::path download_pkgbuild(const std::string& pkgname,
                                         const std::filesystem::path& dest) {
    return download_pkgbuilds({pkgname}, dest, 1).front();
}

std::vector<std::filesystem::path> download_pkgbuilds(const std::vector<std::string>& names,
                                                    const std::filesystem::path& dest, int max_jobs) {
    static aur_git::Fetcher fetcher;
    std::vector<std::string> unknown;
    for (const auto& name : names)
        if (!package_bases.contains(name)) unknown.push_back(name);
    if (!unknown.empty()) (void)fetch_batch(unknown);
    std::vector<std::pair<std::string, std::string>> requests;
    for (const auto& name : names) {
        const auto it = package_bases.find(name);
        if (it == package_bases.end()) throw source_error("Package '" + name + "' not found in AUR");
        requests.emplace_back(it->second, aur_rpc::origin() + "/" + it->second + ".git");
    }
    return fetcher.checkout_many(requests, dest, max_jobs);
}

bool is_official_package(const std::string& pkgname) {
    try {
        auto pkg = alpm::get_sync_package(pkgname);
        return pkg.has_value();
    } catch (...) {
        return false;
    }
}

bool is_aur_package(const std::string& pkgname) {
    try {
        fetch(pkgname);
        return true;
    } catch (...) {
        return false;
    }
}

void search_aur(const std::string& query, unsigned int limit, bool json_mode) {
    auto results = search(query);

    if (results.empty()) {
        if (json_mode) {
            json j;
            j["query"] = query;
            j["results"] = json::array();
            std::cout << json_output::serialize(j) << "\n";
        } else {
            std::cout << "No results found for '" << query << "'\n";
        }
        return;
    }

    // JSON mode: output structured data and skip interactive picker
    if (json_mode) {
        json j;
        j["query"] = query;
        j["results"] = json_output::aur_search_results_to_json(results);
        std::cout << json_output::serialize(j) << "\n";
        return;
    }

    // Check if we're in TTY mode
    bool is_tty = isatty(STDOUT_FILENO) != 0;

    if (is_tty && !results.empty()) {
        // Interactive picker
        std::cout << "\n==> Searching AUR for '" << query << "':\n";
        std::cout << "     Type a number to select, or Esc to cancel\n\n";

        unsigned int count = std::min(limit, static_cast<unsigned int>(results.size()));
        for (unsigned int i = 0; i < count; ++i) {
            auto desc = results[i].desc.value_or("No description");
            if (desc.size() > 60) desc = desc.substr(0, 57) + "...";
            std::cout << "  " << (i + 1) << ". " << results[i].name
                      << " — " << desc << " (votes: " << results[i].numvotes
                      << ", pop: " << results[i].popularity
                      << ", rel: " << results[i].relevance_score << ")\n";
        }

        std::cout << "\nSelect: ";
        std::string input;
        std::getline(std::cin, input);

        try {
            const size_t idx = std::stoul(input) - 1;
            if (idx < count) {
                auto& pkg = results[idx];
                std::cout << "\n==> Selected: " << pkg.name << "\n";
                std::cout << "     PKGBUILD will be downloaded.\n";
                std::cout << "     To build: pacmkr --aur " << pkg.name << "\n";
            } else {
                std::cout << "Invalid selection.\n";
            }
        } catch (...) {
            std::cout << "No package selected.\n";
        }
    } else {
        // List mode
        std::cout << "\n" << results.size() << " result(s) for '" << query << "':\n\n";
        unsigned int count = std::min(limit, static_cast<unsigned int>(results.size()));
        for (unsigned int i = 0; i < count; ++i) {
            auto desc = results[i].desc.value_or("No description");
            if (desc.size() > 60) desc = desc.substr(0, 57) + "...";
            std::cout << "  " << (i + 1) << ". " << results[i].name
                      << " — " << desc << " (votes: " << results[i].numvotes
                      << ", pop: " << results[i].popularity
                      << ", rel: " << results[i].relevance_score << ")\n";
        }
        std::cout << "\nTo build a package: pacmkr --aur <package-name>\n";
    }
}

void hybrid_sync_search(const std::string& query, unsigned int limit, bool json_mode) {
    auto repo_results = alpm::search_sync(query);

    // Query AUR
    std::vector<AurPackage> aur_results;
    try {
        aur_results = search(query);
    } catch (...) {
        // AUR query failed — still show repo results
    }

    // JSON mode: output structured data
    if (json_mode) {
        json j = json_output::hybrid_search_to_json(repo_results, aur_results);
        j["query"] = query;
        std::cout << json_output::serialize(j) << "\n";
        return;
    }

    // Display combined results
    bool has_repo = !repo_results.empty();
    bool has_aur = !aur_results.empty();

    if (!has_repo && !has_aur) {
        std::cout << "No results found for '" << query << "'\n";
        return;
    }

    unsigned int aur_count = std::min(limit, static_cast<unsigned int>(aur_results.size()));

    if (has_repo) {
        for (const auto& pkg : repo_results) {
            std::cout << pkg.origin_db << "/" << pkg.name << " " << pkg.version << "\n"
                      << "    " << pkg.desc << "\n";
        }
    }

    if (has_aur) {
        if (has_repo) std::cout << "\n";
        std::cout << "==> AUR results:\n";
        for (unsigned int i = 0; i < aur_count; ++i) {
            auto desc = aur_results[i].desc.value_or("No description");
            if (desc.size() > 60) desc = desc.substr(0, 57) + "...";
            std::cout << "  aur/" << aur_results[i].name
                      << " — " << desc << " (votes: " << aur_results[i].numvotes
                      << ", pop: " << aur_results[i].popularity
                      << ", rel: " << aur_results[i].relevance_score << ")\n";
        }
    }
}

void hybrid_sync_info(const std::string& pkgname, bool json_mode) {
    // JSON mode
    if (json_mode) {
        json j;
        j["name"] = pkgname;
        auto repo_pkg = alpm::get_sync_package(pkgname);
        if (repo_pkg) {
            j["source"] = "repository";
            j["package"] = json_output::alpm_package_to_json(*repo_pkg);
            std::cout << json_output::serialize(j) << "\n";
            return;
        }
        // Try AUR
        try {
            auto info = fetch(pkgname);
            j["source"] = "aur";
            j["package"] = json_output::aur_package_info_to_json(info);
            std::cout << json_output::serialize(j) << "\n";
            return;
        } catch (const source_error&) {
            j["source"] = "not_found";
            j["error"] = "package not found in repos or AUR";
            std::cout << json_output::serialize(j) << "\n";
            std::cerr << "error: package '" << pkgname << "' not found in repos or AUR\n";
        }
        return;
    }

    // Text mode
    if (auto pkg = alpm::get_sync_package(pkgname)) {
        std::cout << "Repository      : " << pkg->origin_db << "\n"
                  << "Name            : " << pkg->name << "\n"
                  << "Version         : " << pkg->version << "\n"
                  << "Description     : " << pkg->desc << "\n"
                  << "Architecture    : " << pkg->arch << "\n"
                  << "URL             : " << pkg->url << "\n";
        return;
    }

    // Try AUR
    try {
        auto info = fetch(pkgname);
        std::cout << "     Name          : " << info.name << "\n";
        std::cout << "     Description   : " << (info.desc.value_or("N/A")) << "\n";
        std::cout << "     URL           : " << (info.url.value_or("N/A")) << "\n";
        std::cout << "     License       : ";
        for (size_t i = 0; i < info.license.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << info.license[i];
        }
        std::cout << "\n";
        std::cout << "     Dependencies  : ";
        for (size_t i = 0; i < info.depends.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << info.depends[i];
        }
        std::cout << "\n";
        std::cout << "     Make Deps     : ";
        for (size_t i = 0; i < info.makedepends.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << info.makedepends[i];
        }
        std::cout << "\n";
        std::cout << "     Check Deps    : ";
        for (size_t i = 0; i < info.checkdepends.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << info.checkdepends[i];
        }
        std::cout << "\n";
        std::cout << "     AUR Package   : " << info.name << "\n";
    } catch (const source_error& e) {
        std::cerr << "error: package '" << pkgname << "' not found in repos or AUR\n";
    }
}

} // namespace pacmkr::aur
