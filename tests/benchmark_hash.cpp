#include "pacmkr/build/artifact_cache.h"
#include <json.hpp>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "usage: benchmark_hash text|file bytes repetitions\n";
        return 2;
    }
    const std::string mode = argv[1];
    unsigned size{}, repetitions{};
    auto parse = [](std::string_view text, unsigned& value) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size();
    };
    if ((mode != "text" && mode != "file") || !parse(argv[2], size) ||
        !parse(argv[3], repetitions) || size > 64 * 1024 * 1024 ||
        repetitions == 0 || repetitions > 100000) return 2;
    std::string data(size, '\0');
    for (unsigned index = 0; index < size; ++index) data[index] = static_cast<char>(index % 251);
    char pattern[] = "/tmp/pacmkr-hash-benchmark-XXXXXX";
    const auto directory = mkdtemp(pattern);
    if (!directory) throw std::runtime_error("cannot create benchmark workspace");
    struct Workspace {
        std::filesystem::path path;
        ~Workspace() { std::error_code error; std::filesystem::remove_all(path, error); }
    } workspace{directory};
    const auto input = workspace.path / "input with\nnewline";
    if (mode == "file") {
        std::ofstream file(input, std::ios::binary);
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        file.close();
        if (!file) throw std::runtime_error("cannot write benchmark input");
    }
    const auto hash = [&] {
        return mode == "file" ? pacmkr::build::artifact_cache::sha256_file(input) :
                                pacmkr::build::artifact_cache::sha256_text(data);
    };
    const auto first_start = std::chrono::steady_clock::now();
    const auto expected = hash();
    const auto first_nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - first_start).count();
    std::uint64_t fingerprint = 14695981039346656037ULL;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned iteration = 0; iteration < repetitions; ++iteration) {
        const auto digest = hash();
        if (digest != expected) throw std::runtime_error("hash changed during benchmark");
        for (const unsigned char byte : digest) {
            fingerprint ^= byte;
            fingerprint *= 1099511628211ULL;
        }
    }
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
    std::cout << nlohmann::json{
        {"mode", mode}, {"bytes", size}, {"repetitions", repetitions},
        {"hash_ns", nanoseconds}, {"first_hash_ns", first_nanoseconds}, {"sha256", expected},
        {"fingerprint", std::to_string(fingerprint)}}.dump() << '\n';
}
