#include "pacmkr/backend/deps.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/dep_graph.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/dependency.h"
#include <alpm.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <set>
#include <sstream>

namespace pacmkr::deps {
namespace {
using Package = aur::AurPackageInfo;
using Requirements = std::map<std::string, std::set<std::string>>;
using Bindings = std::map<std::string, std::string>;
dependency::Expression parse(const std::string& text) {
    auto value = dependency::parse(text);
    if (!value) throw dependency_error("invalid dependency expression '" + text + "'");
    return value;
}

bool version_matches(const std::string& version, const alpm_depend_t& requirement) {
    if (requirement.mod == ALPM_DEP_MOD_ANY) return true;
    if (version.empty()) return false;
    const auto order = compare_versions(version, requirement.version);
    switch (requirement.mod) {
        case ALPM_DEP_MOD_EQ: return order == 0;
        case ALPM_DEP_MOD_GE: return order >= 0;
        case ALPM_DEP_MOD_LE: return order <= 0;
        case ALPM_DEP_MOD_GT: return order > 0;
        case ALPM_DEP_MOD_LT: return order < 0;
        default: return false;
    }
}

std::string describe(const std::set<std::string>& expressions) {
    std::string result;
    for (const auto& expression : expressions) {
        if (!result.empty()) result += ", ";
        result += expression;
    }
    return result;
}

bool matches_all(const Package& package, const std::set<std::string>& requirements) {
    return std::all_of(requirements.begin(), requirements.end(),
        [&](const auto& requirement) { return satisfies(package, requirement); });
}

struct Resolver {
    bool make, check, optional;
    const ProviderPolicy& policy;
    std::map<std::string, Package> metadata;
    std::set<std::string> queried;
    std::map<std::string, std::vector<std::string>> candidates;
    std::set<std::string> planned;
    // Resolution precedes mutations. Cache native lookups while constraints
    // propagate, then recheck planned replacement metadata on every use.
    mutable std::map<std::string, std::optional<std::string>> installed_satisfiers, official_satisfiers;

    void fetch(const std::vector<std::string>& names) {
        std::vector<std::string> unknown;
        for (const auto& name : names)
            if (!queried.contains(name)) unknown.push_back(name);
        if (unknown.empty()) return;
        std::sort(unknown.begin(), unknown.end());
        unknown.erase(std::unique(unknown.begin(), unknown.end()), unknown.end());
        try {
            for (auto& info : aur::fetch_batch(unknown)) metadata[info.name] = std::move(info);
        } catch (const source_error& e) {
            throw dependency_error("cannot create a complete dependency plan: " + std::string(e.what()));
        }
        queried.insert(unknown.begin(), unknown.end());
    }

    template<class Function>
    void dependencies(const Package& package, Function visit) const {
        for (const auto& value : package.depends) visit(value, DepKind::Runtime);
        if (make) for (const auto& value : package.makedepends) visit(value, DepKind::Make);
        if (check) for (const auto& value : package.checkdepends) visit(value, DepKind::Check);
        if (optional) for (const auto& value : package.optdepends) {
            // Optional dependency descriptions are not part of the constraint.
            visit(value.substr(0, value.find(": ")), DepKind::Opt);
        }
    }

    bool externally_satisfied(const std::string& requirement, bool local) const {
        auto& cache = local ? installed_satisfiers : official_satisfiers;
        auto found = cache.find(requirement);
        if (found == cache.end()) {
            const auto& lookup = local ? policy.installed : policy.official;
            found = cache.emplace(requirement, lookup ? lookup(requirement) :
                local ? alpm::local_satisfier(requirement) : alpm::sync_satisfier(requirement)).first;
        }
        const auto& package = found->second;
        if (!package) return false;
        if (!planned.contains(*package)) return true;
        const auto replacement = metadata.find(*package);
        return replacement != metadata.end() && satisfies(replacement->second, requirement);
    }

    bool external(const std::set<std::string>& requirements) const {
        return std::all_of(requirements.begin(), requirements.end(),
                   [&](const auto& value) { return externally_satisfied(value, true); }) ||
               std::all_of(requirements.begin(), requirements.end(),
                   [&](const auto& value) { return externally_satisfied(value, false); });
    }

    std::pair<Requirements, std::set<std::string>> collect(
        const std::vector<std::string>& roots, const Bindings& bindings) const {
        Requirements required;
        std::set<std::string> reached;
        std::vector<std::string> pending = roots;
        while (!pending.empty()) {
            auto expression = std::move(pending.back());
            pending.pop_back();
            const auto name = parse_dep_spec(expression);
            required[name].insert(expression);
            const auto bound = bindings.find(expression);
            if (bound == bindings.end() || bound->second.empty() || !reached.insert(bound->second).second) continue;
            dependencies(metadata.at(bound->second),
                [&](const auto& dependency, DepKind) { pending.push_back(dependency); });
        }
        return {std::move(required), std::move(reached)};
    }

    DepGraph run(const std::vector<std::string>& roots) {
        Bindings bindings, choices = policy.choices;
        std::set<std::string> root_names;
        for (const auto& root : roots) root_names.insert(parse_dep_spec(root));
        std::set<Bindings> visited;
        for (;;) {
            planned = root_names;
            for (const auto& [name, package] : bindings) {
                (void)name;
                if (!package.empty()) planned.insert(package);
            }
            const auto [requirements, reached] = collect(roots, bindings);
            const auto root_providers = [&](const std::set<std::string>& expressions) {
                std::set<std::string> names;
                for (const auto& root : roots) {
                    const auto name = parse_dep_spec(root);
                    if (choices.contains(root)) names.insert(choices.at(root));
                    else if (choices.contains(name)) names.insert(choices.at(name));
                    else if (bindings.contains(root) && !bindings.at(root).empty()) names.insert(bindings.at(root));
                    else names.insert(name);
                }
                std::vector<Package> valid;
                for (const auto& name : names) {
                    const auto package = metadata.find(name);
                    if (package != metadata.end() && matches_all(package->second, expressions)) valid.push_back(package->second);
                }
                return valid;
            };
            std::vector<std::string> direct;
            for (const auto& [name, expressions] : requirements) {
                for (const auto& expression : expressions)
                    if (choices.contains(expression)) direct.push_back(choices.at(expression));
                if (!root_names.contains(name) && !choices.contains(name) &&
                    (!root_providers(expressions).empty() || external(expressions))) continue;
                direct.push_back(choices.contains(name) ? choices.at(name) : name);
            }
            fetch(direct);

            // Discover all candidate names before one batch of full metadata.
            std::vector<std::string> provider_names;
            for (const auto& [name, expressions] : requirements) {
                if (choices.contains(name) || std::all_of(expressions.begin(), expressions.end(), [&](const auto& expression) {
                    return choices.contains(expression) ||
                        (!root_names.contains(name) && external({expression})) ||
                        (metadata.contains(name) && satisfies(metadata.at(name), expression)) ||
                        !root_providers({expression}).empty();
                })) continue;
                if (!candidates.contains(name)) {
                    try { candidates[name] = aur::providers(name); }
                    catch (const source_error& e) {
                        throw dependency_error("cannot query providers for '" + name + "': " + e.what());
                    }
                }
                provider_names.insert(provider_names.end(), candidates.at(name).begin(), candidates.at(name).end());
            }
            fetch(provider_names);

            Bindings next;
            std::vector<std::string> failures;
            struct Ambiguity {
                std::set<std::string> expressions;
                std::vector<Package> packages;
            };
            std::map<std::string, Ambiguity> ambiguous;
            // Prefer one package for the whole constraint group. If none
            // satisfies it, distinct package names may provide distinct
            // versions and coexist. Bind each expression independently.
            const auto select = [&](const std::string& name, const std::set<std::string>& expressions,
                                    const std::string& key, bool probe) {
                auto selected = choices.find(key);
                if (selected == choices.end()) selected = choices.find(name);
                if (selected != choices.end()) {
                    const auto package = metadata.find(selected->second);
                    if (package == metadata.end() || !matches_all(package->second, expressions)) {
                        if (!probe) failures.push_back("selected provider '" + selected->second +
                                                      "' does not satisfy " + describe(expressions));
                        return false;
                    }
                    for (const auto& expression : expressions) next[expression] = selected->second;
                    return true;
                }
                auto valid = root_providers(expressions);
                // A literal root must resolve to its own package when available.
                // Other constraints on the same virtual name may use a
                // differently named provider instead of forcing another version.
                const bool fixed_root = std::any_of(roots.begin(), roots.end(), [&](const auto& root) {
                    return expressions.contains(root) && parse_dep_spec(root) == name &&
                        !choices.contains(root) && !choices.contains(name) && metadata.contains(name);
                });
                if (fixed_root || valid.empty()) {
                    if (!fixed_root && !root_names.contains(name) && external(expressions)) {
                        for (const auto& expression : expressions) next[expression] = "";
                        return true;
                    }
                    if (fixed_root && !matches_all(metadata.at(name), expressions)) {
                        if (!probe) failures.push_back("requested package '" + name + "' at " +
                            metadata.at(name).version + " does not satisfy " + describe(expressions));
                        return false;
                    }
                    if (const auto package = metadata.find(name);
                        package != metadata.end() && matches_all(package->second, expressions)) {
                        for (const auto& expression : expressions) next[expression] = name;
                        return true;
                    }
                }
                if (valid.empty() && candidates.contains(name)) {
                    for (const auto& candidate : candidates.at(name)) {
                        const auto package = metadata.find(candidate);
                        if (package != metadata.end() && matches_all(package->second, expressions))
                            valid.push_back(package->second);
                    }
                }
                if (valid.empty()) {
                    if (!probe) failures.push_back("no package or provider satisfies " + describe(expressions));
                    return false;
                }
                if (valid.size() == 1) {
                    for (const auto& expression : expressions) next[expression] = valid.front().name;
                } else {
                    ambiguous[key] = {expressions, valid};
                    for (const auto& expression : expressions) {
                        const auto previous = bindings.find(expression);
                        if (previous != bindings.end() && std::any_of(valid.begin(), valid.end(),
                            [&](const auto& value) { return value.name == previous->second; }))
                            next[expression] = previous->second;
                    }
                }
                return true;
            };
            for (const auto& [name, expressions] : requirements) {
                const bool specific = std::any_of(expressions.begin(), expressions.end(),
                    [&](const auto& expression) { return expression != name && choices.contains(expression); });
                if (!specific && select(name, expressions, name, true)) continue;
                for (const auto& expression : expressions) (void)select(name, {expression}, expression, false);
            }
            if (next != bindings) {
                if (!visited.insert(next).second)
                    throw dependency_error("provider choices do not converge; select providers with --provider DEP=PACKAGE");
                bindings = std::move(next);
                continue; // Recompute reachability; discard abandoned candidates' constraints.
            }
            if (!failures.empty()) throw dependency_error(failures.front());
            if (!ambiguous.empty()) {
                const auto& [name, ambiguity] = *ambiguous.begin();
                const auto& valid = ambiguity.packages;
                std::string selected;
                if (policy.select) selected = policy.select(describe(ambiguity.expressions), valid);
                else {
                    std::string message = "multiple providers satisfy " + describe(ambiguity.expressions) + ":";
                    for (const auto& candidate : valid) message += " " + candidate.name;
                    throw dependency_error(message + "; select one with --provider " + name + "=PACKAGE");
                }
                if (std::none_of(valid.begin(), valid.end(), [&](const auto& value) { return value.name == selected; }))
                    throw dependency_error("provider selection for '" + name + "' was not a valid candidate");
                choices[name] = selected;
                visited.clear(); // A new explicit decision changes the resolution policy.
                continue;
            }

            DepGraph graph;
            for (const auto& root : roots) graph.targets[root] = bindings.at(root);
            for (const auto& [expression, package] : bindings)
                if (!package.empty()) graph.providers[expression] = package;
            for (const auto& [name, expressions] : requirements) {
                const auto& selected = bindings.at(*expressions.begin());
                if (!selected.empty() && std::all_of(expressions.begin(), expressions.end(),
                    [&](const auto& expression) { return bindings.at(expression) == selected; }))
                    graph.providers[name] = selected;
            }
            for (const auto& name : reached) {
                BuildNode node{name, {}, {}, metadata.at(name)};
                dependencies(node.info, [&](const std::string& expression, DepKind kind) {
                    const auto& selected = bindings.at(expression);
                    if (!selected.empty()) {
                        if (!satisfies(metadata.at(selected), expression))
                            throw dependency_error("provider '" + selected + "' does not satisfy " + expression);
                        node.aur_deps.push_back(selected);
                    } else {
                        const auto local = externally_satisfied(expression, true);
                        const auto& native = local ? installed_satisfiers.at(expression) : official_satisfiers.at(expression);
                        // An installed satisfier being rebuilt in this plan is
                        // an ordering edge, even when the old version suffices.
                        if (native && reached.contains(*native)) node.aur_deps.push_back(*native);
                        else node.non_aur_deps.push_back({expression, kind,
                            local ? DepSource::Installed : DepSource::Official, std::nullopt});
                    }
                });
                std::sort(node.aur_deps.begin(), node.aur_deps.end());
                node.aur_deps.erase(std::unique(node.aur_deps.begin(), node.aur_deps.end()), node.aur_deps.end());
                graph.nodes[name] = std::move(node);
            }
            for (const auto& [name, node] : graph.nodes)
                for (const auto& conflict : node.info.conflicts)
                    for (const auto& [other, candidate] : graph.nodes)
                        if (other != name && satisfies(candidate.info, conflict))
                            throw dependency_error("selected packages '" + name + "' and '" + other +
                                                   "' conflict (" + conflict + "); choose compatible providers");
            std::map<std::string, std::vector<std::string>> edges;
            std::map<std::string, std::string> groups;
            for (const auto& [name, node] : graph.nodes) {
                edges[name] = node.aur_deps;
                groups[name] = node.info.pkgname.empty() ? name : node.info.pkgname;
                for (const auto& dependency : node.non_aur_deps)
                    if (std::none_of(graph.satisfied_deps.begin(), graph.satisfied_deps.end(),
                        [&](const auto& value) { return value.name == dependency.name; }))
                        graph.satisfied_deps.push_back(dependency);
            }
            const auto schedule = dep_graph::schedule_grouped(edges, groups);
            for (const auto& stage : schedule.stages) {
                BuildGroup group{{}, stage.level};
                for (const auto& base : stage.packages)
                    for (const auto& [name, package_base] : groups)
                        if (package_base == base) {
                            graph.build_order.push_back(name);
                            group.packages.push_back(name);
                        }
                graph.parallel_groups.push_back(std::move(group));
            }
            return graph;
        }
    }
};
}

std::string parse_dep_spec(const std::string& spec) { return parse(spec)->name; }

bool satisfies(const Package& package, const std::string& requirement) {
    const auto dependency = parse(requirement);
    if (package.name == dependency->name && version_matches(package.version, *dependency)) return true;
    for (const auto& entry : package.provides) {
        const auto provision = parse(entry);
        if (provision->mod != ALPM_DEP_MOD_ANY && provision->mod != ALPM_DEP_MOD_EQ)
            throw dependency_error("invalid provides expression '" + entry + "' in " + package.name);
        if (std::string(provision->name) != dependency->name) continue;
        if (dependency->mod == ALPM_DEP_MOD_ANY) return true;
        if (provision->version && version_matches(provision->version, *dependency)) return true;
    }
    return false;
}

DepGraph resolve(const std::vector<std::string>& roots, bool make, bool check, bool optional,
                 const ProviderPolicy& policy) {
    for (const auto& [name, package] : policy.choices)
        if (!parse(name) || parse_dep_spec(package) != package)
            throw dependency_error("provider choices require a dependency expression and an unversioned package name");
    return Resolver{make, check, optional, policy, {}, {}, {}, {}, {}, {}}.run(roots);
}
}
