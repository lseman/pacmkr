#include "pacmkr/backend/dep_graph.h"

#include "pacmkr/core/error.h"

#include <algorithm>
#include <functional>
#include <queue>
#include <sstream>

namespace pacmkr::dep_graph {

Schedule schedule_grouped(const std::map<std::string, std::vector<std::string>>& dependencies,
                          const std::map<std::string, std::string>& groups) {
    const auto group = [&](const std::string& name) -> const std::string& {
        const auto found = groups.find(name);
        return found == groups.end() ? name : found->second;
    };
    std::map<std::string, std::vector<std::string>> collapsed;
    for (const auto& [name, edges] : dependencies) {
        auto& output = collapsed[group(name)];
        for (const auto& dependency : edges)
            if (dependencies.contains(dependency) && group(name) != group(dependency))
                output.push_back(group(dependency));
    }
    for (auto& [name, edges] : collapsed) {
        (void)name;
        std::ranges::sort(edges);
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    }
    return schedule(collapsed);
}

Schedule schedule(const std::map<std::string, std::vector<std::string>>& dependencies) {
    std::map<std::string, int> in_degree;
    std::map<std::string, std::vector<std::string>> dependents;
    std::map<std::string, int> depth;

    for (const auto& [name, _] : dependencies) {
        in_degree[name] = 0;
        depth[name] = 0;
    }
    for (const auto& [name, package_dependencies] : dependencies) {
        for (const auto& dependency : package_dependencies) {
            if (!dependencies.contains(dependency)) continue;
            ++in_degree[name];
            dependents[dependency].push_back(name);
        }
    }

    std::priority_queue<std::string, std::vector<std::string>, std::greater<>> ready;
    for (const auto& [name, degree] : in_degree) {
        if (degree == 0) ready.push(name);
    }

    Schedule result;
    while (!ready.empty()) {
        auto current = ready.top();
        ready.pop();
        result.order.push_back(current);

        for (const auto& dependent : dependents[current]) {
            depth[dependent] = std::max(depth[dependent], depth[current] + 1);
            if (--in_degree[dependent] == 0) ready.push(dependent);
        }
    }

    if (result.order.size() != dependencies.size()) {
        std::ostringstream message;
        message << "circular dependency among: ";
        bool first = true;
        for (const auto& [name, degree] : in_degree) {
            if (degree == 0) continue;
            if (!first) message << ", ";
            message << name;
            first = false;
        }
        throw dependency_error(message.str());
    }

    std::map<int, std::vector<std::string>> by_depth;
    for (const auto& name : result.order) by_depth[depth[name]].push_back(name);
    for (auto& [level, packages] : by_depth) {
        result.stages.push_back({level, std::move(packages)});
    }
    return result;
}

} // namespace pacmkr::dep_graph
