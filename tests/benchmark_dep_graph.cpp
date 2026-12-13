#include "pacmkr/backend/dep_graph.h"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: benchmark_dep_graph independent|chain|fanout|layered package-count\n";
        return 2;
    }
    const std::string kind = argv[1];
    const std::string_view count = argv[2];
    unsigned size{};
    const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), size);
    if (error != std::errc{} || end != count.data() + count.size() || size == 0 || size > 1000000 ||
        (kind != "independent" && kind != "chain" && kind != "fanout" && kind != "layered")) return 2;
    const auto name = [](unsigned i) { return "package-" + std::to_string(1000000 + i); };
    std::map<std::string, std::vector<std::string>> graph;
    for (unsigned i = 0; i < size; ++i) {
        auto& edges = graph[name(i)];
        if (kind == "chain" && i > 0) edges.push_back(name(i - 1));
        else if (kind == "fanout" && i > 0) edges.push_back(name(0));
        else if (kind == "layered" && i >= size / 2 && size > 1) {
            edges.push_back(name(i % (size / 2)));
            edges.push_back(name(0));
        }
    }
    const auto start = std::chrono::steady_clock::now();
    const auto scheduled = pacmkr::dep_graph::schedule(graph);
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
    std::uint64_t fingerprint = 14695981039346656037ULL;
    const auto hash = [&](std::string_view text) {
        for (const unsigned char byte : text) { fingerprint ^= byte; fingerprint *= 1099511628211ULL; }
        fingerprint ^= 0xff;
        fingerprint *= 1099511628211ULL;
    };
    for (const auto& item : scheduled.order) hash(item);
    for (const auto& stage : scheduled.stages) {
        hash(std::to_string(stage.level));
        for (const auto& item : stage.packages) hash(item);
    }
    std::cout << "{\"kind\":\"" << kind << "\",\"packages\":" << size
              << ",\"schedule_ns\":" << nanoseconds << ",\"fingerprint\":\"" << fingerprint << "\"}\n";
}
