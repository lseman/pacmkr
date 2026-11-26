#pragma once
#include "pacmkr/app/cli.h"
#include "pacmkr/core/config.h"
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace pacmkr::build::checkpoint {
struct Plan {
    std::map<std::string, std::vector<std::string>> dependencies;
    std::map<std::string, std::string> directories;
    std::vector<std::string> build_only;
};
struct Saved {
    Plan plan;
    cli::Cli options;
    config::Config config;
};
// Reads only a private, user-owned regular file. Session subsequently locks
// and rereads it before trusting progress or executing any recipe.
Saved read(const std::filesystem::path& path);

// Owned only by the parent. Worker completions are committed atomically before
// installation; a missing completion is always rebuilt from clean sources.
class Session {
public:
    Session(const Plan& plan, const cli::Cli& options, const config::Config& config);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    bool built(const std::filesystem::path& directory) const;
    std::vector<std::string> archives(const std::filesystem::path& directory) const;
    void record_build(const std::filesystem::path& directory, const std::vector<std::string>& archives);
    bool completed_stage(int stage) const;
    bool complete() const;
    void begin_stage(int stage);
    void begin_sync();
    void end_sync(int status);
    void begin_install(const std::vector<std::string>& archives);
    void end_install(int status);
    void end_stage(int stage);
    void finish(int status);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
