#pragma once
#include <filesystem>
#include <functional>
#include <vector>

namespace pacmkr::build {
/// Run independent jobs in isolated processes. Each child receives its own
/// working directory and a share of the machine's CPU budget. All children
/// are reaped before returning; a failed job prevents new jobs from starting.
/// The parent multiplexes stdout/stderr as bounded lines tagged with the
/// directory name and worker PID. Worker output uses plain terminal formatting.
/// After exit, only a bounded buffered tail is drained before closing output.
/// Call from the main thread, without another active scheduler. SIGINT/SIGTERM
/// stop new jobs and are forwarded to each worker's process group; remaining
/// descendants are killed when the worker exits or after at most one second.
/// A single worker may use the foreground terminal. Returns 128+signal.
int run_jobs(const std::vector<std::filesystem::path>& directories, int max_jobs,
             const std::function<int(const std::filesystem::path&, unsigned int)>& job,
             unsigned int cpu_budget = 0, bool limit_by_cpus = true,
             const std::function<void(const std::filesystem::path&, int)>& completed = {});
}
