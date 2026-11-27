#include "pacmkr/backend/aur_git.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"
#include "pacmkr/app/terminal.h"
#include "pacmkr/build/scheduler.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace pacmkr::aur_git {
namespace {
struct TemporaryCheckout {
    std::filesystem::path path;
    ~TemporaryCheckout() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

int git(std::vector<std::string> args) {
    args.insert(args.begin(), "git");
    const auto child = fork();
    if (child < 0) throw source_error("Cannot start git");
    if (child == 0) {
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        execvp("git", argv.data());
        _exit(127);
    }
    process::Child process{child};
    return process.wait().value_or(128);
}
}

std::filesystem::path Fetcher::checkout(const std::string& base,
                                        const std::filesystem::path& destination,
                                        const std::string& url) {
    return checkout_impl(base, destination, url, {});
}

std::filesystem::path Fetcher::checkout_impl(const std::string& base,
                                        const std::filesystem::path& destination,
                                        const std::string& url, const std::filesystem::path& staging) {
    namespace fs = std::filesystem;
    if (base.empty() || base.front() == '-' || base.front() == '.' ||
        !std::all_of(base.begin(), base.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '@' || c == '.' || c == '_' || c == '+' || c == '-';
        })) throw source_error("Invalid AUR package base: " + base);
    const auto directory = fs::absolute(destination / base).lexically_normal();
    const auto pkgbuild = directory / "PKGBUILD";
    if (fetched_.contains(directory)) return fetched_.at(directory);
    fs::create_directories(directory.parent_path());
    // An empty directory holds nothing to preserve and can be cloned into.
    if (fs::exists(directory) && !(fs::is_directory(directory) && fs::is_empty(directory))) {
        if (!fs::is_directory(directory / ".git"))
            throw source_error("Existing path is not an AUR Git repository: " + directory.string());
        terminal::info("Updating " + base);
        if (git({"-C", directory.string(), "remote", "set-url", "origin", url}) != 0 ||
            git({"-C", directory.string(), "fetch", "--quiet", "--no-tags", "origin", "HEAD"}) != 0)
            throw source_error("Failed to fetch AUR package: " + base);
        if (git({"-C", directory.string(), "merge", "--ff-only", "--quiet", "FETCH_HEAD"}) != 0)
            throw source_error("Cannot fast-forward " + base + "; local files were preserved");
    } else {
        terminal::info("Cloning " + base);
        // A failed clone never leaves a half-populated package checkout.
        auto temporary = staging.empty() ? directory : staging / base;
        temporary += ".clone-" + std::to_string(getpid());
        if (fs::exists(temporary)) throw source_error("Clone path already exists: " + temporary.string());
        const TemporaryCheckout cleanup{temporary};
        if (git({"clone", "--quiet", "--single-branch", "--no-tags", "--", url, temporary.string()}) != 0)
            throw source_error("Failed to clone AUR package: " + base);
        if (!fs::is_regular_file(temporary / "PKGBUILD"))
            throw source_error("No PKGBUILD in AUR package: " + base);
        fs::rename(temporary, directory);
    }
    if (!fs::is_regular_file(pkgbuild)) throw source_error("No PKGBUILD in AUR package: " + base);
    fetched_.emplace(directory, pkgbuild);
    return pkgbuild;
}

std::vector<std::filesystem::path> Fetcher::checkout_many(
    const std::vector<std::pair<std::string, std::string>>& requests,
    const std::filesystem::path& destination, int max_jobs) {
    namespace fs = std::filesystem;
    std::map<fs::path, std::pair<std::string, std::string>> unique;
    std::vector<fs::path> jobs, result;
    const auto parent = fs::absolute(destination).lexically_normal();
    for (const auto& [base, url] : requests) {
        // Validate in the parent, before creating paths or spawning workers.
        if (base.empty() || base.front() == '-' || base.front() == '.' ||
            !std::all_of(base.begin(), base.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '@' || c == '.' || c == '_' || c == '+' || c == '-';
            })) throw source_error("Invalid AUR package base: " + base);
        const auto directory = parent / base;
        result.push_back(directory / "PKGBUILD");
        if (fetched_.contains(directory)) continue;
        const auto [entry, inserted] = unique.emplace(directory, std::pair{base, url});
        if (!inserted && entry->second.second != url)
            throw source_error("Conflicting origins for AUR package base: " + base);
        if (inserted) jobs.push_back(directory);
    }
    if (jobs.empty()) return result;
    // Workers need existing working directories, separate from clone targets.
    fs::create_directories(parent);
    auto staging = parent / (".fetch-" + std::to_string(getpid()));
    if (!fs::create_directory(staging)) throw source_error("AUR fetch staging path already exists");
    const TemporaryCheckout cleanup{staging};
    std::vector<fs::path> worker_directories;
    for (const auto& target : jobs) {
        const auto directory = staging / target.filename();
        fs::create_directory(directory);
        worker_directories.push_back(directory);
    }
    const auto status = build::run_jobs(worker_directories, max_jobs, [&](const auto& directory, unsigned int) {
        const auto& request = unique.at(parent / directory.filename());
        (void)checkout_impl(request.first, parent, request.second, directory);
        return 0;
    }, 0, false); // Fetches are I/O-bound; CPU count does not cap connections.
    if (status == 128 + SIGINT || status == 128 + SIGTERM) throw cancelled_error(status);
    if (status != 0) throw source_error("AUR package fetch failed; no recipes were evaluated");
    for (const auto& directory : jobs) fetched_[directory] = directory / "PKGBUILD";
    return result;
}
}
