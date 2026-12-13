#include "pacmkr/backend/deps.h"
#include "pacmkr/backend/alpm.h"
#include <alpm.h>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <fstream>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string_view>

namespace {
std::map<std::string, pacmkr::aur::AurPackageInfo> catalog;
std::map<std::string, std::vector<std::string>> providers;
std::set<std::string> native_names;
unsigned info_calls{}, provider_calls{}, comparisons{};
}
namespace pacmkr::aur {
std::vector<AurPackageInfo> fetch_batch(const std::vector<std::string>& names) {
    ++info_calls;
    std::vector<AurPackageInfo> result;
    for (const auto& name : names)
        if (const auto found = catalog.find(name); found != catalog.end()) result.push_back(found->second);
    return result;
}
std::vector<std::string> providers(const std::string& name) {
    ++provider_calls;
    const auto found = ::providers.find(name);
    return found == ::providers.end() ? std::vector<std::string>{} : found->second;
}
}
namespace pacmkr::alpm {
std::optional<std::string> local_satisfier(const std::string& requirement) {
    return native_names.contains(requirement) ? std::optional<std::string>{"installed-" + requirement} : std::nullopt;
}
std::optional<std::string> sync_satisfier(const std::string&) { return {}; }
}
namespace pacmkr::deps {
int compare_versions(const std::string& left, const std::string& right) {
    ++comparisons;
    return alpm_pkg_vercmp(left.c_str(), right.c_str());
}
}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: benchmark_resolver literal|versioned|virtual|split|external|conflicts|self-conflicts|versioned-conflicts root-count\n";
        return 2;
    }
    const std::string kind = argv[1];
    const std::string_view count = argv[2];
    unsigned size{};
    const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), size);
    if (error != std::errc{} || end != count.data() + count.size() || size == 0 || size > 10000 ||
        (kind != "literal" && kind != "versioned" && kind != "virtual" && kind != "split" && kind != "external" &&
         kind != "conflicts" && kind != "self-conflicts" && kind != "versioned-conflicts")) return 2;
    std::vector<std::string> roots;
    for (unsigned i = 0; i < size; ++i) {
        const auto suffix = std::to_string(1000000 + i);
        pacmkr::aur::AurPackageInfo package;
        package.name = package.pkgname = "package-" + suffix;
        package.version = "2-1";
        if (kind == "conflicts") package.conflicts = {"unselected-" + suffix + ">=2"};
        if (kind == "self-conflicts") {
            package.provides = {"capability-" + suffix + "=2"};
            package.conflicts = {"capability-" + suffix + ">=1"};
        }
        if (kind == "versioned-conflicts")
            package.conflicts = {"package-" + std::to_string(1000000 + (i + 1) % size) + ">=3"};
        if (kind == "split") package.pkgname = "split-base-" + std::to_string(1000000 + i / 4);
        if (kind == "external") {
            const auto dependency = "native-" + suffix;
            native_names.insert(dependency);
            package.depends.push_back(dependency);
        }
        if (kind == "virtual") {
            const auto capability = "virtual-" + suffix;
            package.provides = {capability + "=2"};
            providers[capability] = {package.name};
            roots.push_back(capability + ">=1");
        } else roots.push_back(package.name + (kind == "versioned" ? ">=1" : ""));
        catalog.emplace(package.name, std::move(package));
    }
    const auto start = std::chrono::steady_clock::now();
    const auto graph = pacmkr::deps::resolve(roots);
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
    if (graph.nodes.size() != size) throw std::runtime_error("incomplete benchmark graph");
    std::uint64_t fingerprint = 14695981039346656037ULL;
    const auto hash = [&](std::string_view text) {
        for (const unsigned char byte : text) { fingerprint ^= byte; fingerprint *= 1099511628211ULL; }
        fingerprint ^= 0xff;
        fingerprint *= 1099511628211ULL;
    };
    for (const auto& [name, node] : graph.nodes) {
        hash(name); hash(node.info.name); hash(node.info.pkgname); hash(node.info.version);
        for (const auto& provision : node.info.provides) hash(provision);
        for (const auto& conflict : node.info.conflicts) hash(conflict);
        for (const auto& edge : node.aur_deps) hash(edge);
        for (const auto& edge : node.non_aur_deps) {
            hash(edge.name); hash(std::to_string(static_cast<int>(edge.kind))); hash(std::to_string(static_cast<int>(edge.source)));
        }
    }
    for (const auto& dependency : graph.satisfied_deps) {
        hash(dependency.name); hash(std::to_string(static_cast<int>(dependency.kind)));
        hash(std::to_string(static_cast<int>(dependency.source)));
    }
    for (const auto& [expression, name] : graph.targets) { hash(expression); hash(name); }
    for (const auto& [expression, name] : graph.providers) { hash(expression); hash(name); }
    for (const auto& name : graph.build_order) hash(name);
    for (const auto& group : graph.parallel_groups) {
        hash(std::to_string(group.level));
        for (const auto& name : group.packages) hash(name);
    }
    std::uint64_t peak_rss_kib{};
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (!line.starts_with("VmHWM:")) continue;
        std::istringstream(line.substr(6)) >> peak_rss_kib;
        break;
    }
    std::cout << "{\"kind\":\"" << kind << "\",\"roots\":" << size << ",\"resolve_ns\":" << nanoseconds
              << ",\"info_calls\":" << info_calls << ",\"provider_calls\":" << provider_calls
              << ",\"comparisons\":" << comparisons << ",\"peak_rss_kib\":" << peak_rss_kib
              << ",\"fingerprint\":\"" << fingerprint << "\"}\n";
}
