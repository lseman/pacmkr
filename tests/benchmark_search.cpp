#include "pacmkr/core/bm25_search.h"

#include <chrono>
#include <ctime>
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <unistd.h>

// Standalone, offline benchmark: compile with -O2 and src/core/bm25_search.cpp.
int main() {
    std::vector<std::pair<std::string, std::string>> items;
    for (unsigned int i = 0; i < 30000; ++i) {
        items.emplace_back("package-" + std::to_string(i),
            "Utilities and libraries for working with documents images and system services");
    }
    items.emplace_back("terminal", "Fast terminal emulator supporting graphics");
    items.emplace_back("terminal-git", "Development version of the terminal emulator");
    items.emplace_back("image-viewer", "Fast image viewer with graphics support");
    const auto construction = std::chrono::steady_clock::now();
    const pacmkr::bm25::Index index{items};
    std::cout << "index construction: " << std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - construction).count() << " ms\n";
    const auto path = std::filesystem::temp_directory_path() / ("pacmkr-benchmark-" + std::to_string(getpid()));
    const auto fingerprint = pacmkr::bm25::Index::fingerprint(items);
    if (!index.save(path, fingerprint)) return 1;
    const auto load_start = std::chrono::steady_clock::now();
    const auto loaded = pacmkr::bm25::Index::load(path, fingerprint);
    if (!loaded) return 1;
    std::cout << "index load: " << std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - load_start).count() << " ms; "
        << std::filesystem::file_size(path) << " bytes\n";
    std::filesystem::remove(path);
    for (const auto* query : {"terminal", "termnal", "terminal emulator", "image viewer"}) {
        for (int i = 0; i < 3; ++i) loaded->search(query, 10);
        const auto begin = std::chrono::steady_clock::now();
        const auto cpu_begin = std::clock();
        std::size_t hits = 0;
        std::string first;
        constexpr int repeats = 15;
        std::vector<double> timings;
        for (int i = 0; i < repeats; ++i) {
            const auto start = std::chrono::steady_clock::now();
            const auto results = loaded->search(query, 10);
            timings.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            hits = results.size();
            if (!results.empty()) first = results.front().label;
        }
        const auto elapsed = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - begin).count() / repeats;
        const auto cpu_elapsed = 1000.0 * static_cast<double>(std::clock() - cpu_begin) /
            CLOCKS_PER_SEC / repeats;
        std::ranges::sort(timings);
        std::cout << query << '\t' << cpu_elapsed << " CPU ms\t" << elapsed
                  << " wall ms\t" << hits << " hits\t" << first << '\n';
        std::cout << "  median " << timings[timings.size() / 2] << " ms; range "
                  << timings.front() << "–" << timings.back() << " ms\n";
    }
}
