#include "pacmkr/core/optimize.h"
#include <json.hpp>

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: benchmark_tool_lookup repetitions\n";
        return 2;
    }
    const std::string_view text = argv[1];
    unsigned repetitions{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), repetitions);
    if (error != std::errc{} || end != text.data() + text.size() ||
        repetitions == 0 || repetitions > 100000) return 2;
    const std::array<std::string, 5> names = {
        "gcc", "clang", "mold", "llvm-config", "pacmkr-benchmark-missing-tool"};
    nlohmann::json resolved = nlohmann::json::object();
    for (const auto& name : names) {
        const auto path = pacmkr::optimize::find_tool(name);
        resolved[name] = path ? nlohmann::json(*path) : nlohmann::json(nullptr);
    }
    std::uint64_t fingerprint = 14695981039346656037ULL;
    unsigned found = 0;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned iteration = 0; iteration < repetitions; ++iteration) {
        for (const auto& name : names) {
            const auto path = pacmkr::optimize::find_tool(name);
            if (path) {
                ++found;
                for (const unsigned char byte : *path) {
                    fingerprint ^= byte;
                    fingerprint *= 1099511628211ULL;
                }
            }
            fingerprint ^= path ? 0xff : 0xfe;
            fingerprint *= 1099511628211ULL;
        }
    }
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
    std::cout << nlohmann::json{
        {"repetitions", repetitions}, {"lookups", repetitions * names.size()},
        {"lookup_ns", nanoseconds}, {"found", found},
        {"fingerprint", std::to_string(fingerprint)}, {"resolved", resolved}}.dump() << '\n';
}
