#include "pacmkr/core/bm25_search.h"
#include <chrono>
#include <iostream>
#include <iomanip>
#include <sys/resource.h>
#include <vector>
// Offline loader benchmark. Prepare once; measure load in fresh processes via
// benchmark_measure.c so inherited parent RSS does not pollute the result.
int main(int argc, char** argv) {
    if (argc != 3 && argc != 4) return 2;
    if (std::string_view(argv[1]) == "prepare") {
        std::vector<pacmkr::bm25::Index::Item> items;
        for (unsigned i = 0; i < 130000; ++i)
            items.emplace_back("package-" + std::to_string(i),
                "Tools for documents images services category" + std::to_string(i % 137) + " distinct" + std::to_string(i));
        return pacmkr::bm25::Index(items).save(argv[2], 42) ? 0 : 1;
    }
    if (std::string_view(argv[1]) != "load" && std::string_view(argv[1]) != "query") return 2;
    const auto start = std::chrono::steady_clock::now();
    const auto index = pacmkr::bm25::Index::load(argv[2], 42);
    const auto stop = std::chrono::steady_clock::now();
    if (!index) return 1;
    rusage usage{}; getrusage(RUSAGE_SELF, &usage);
    std::cout << std::chrono::duration<double, std::milli>(stop-start).count() << " " << usage.ru_maxrss << "\n";
    const bool measure_queries = std::string_view(argv[1]) == "query";
    if (measure_queries) {
        for (const auto* query : {"package-129999", "documnts", "images services", "distinct125"}) {
            for (unsigned warmup = 0; warmup < 3; ++warmup) (void)index->search(query, 1000);
            for (unsigned repetition = 0; repetition < 15; ++repetition) {
                const auto begin = std::chrono::steady_clock::now();
                const auto hits = index->search(query, 1000);
                const auto elapsed = std::chrono::steady_clock::now() - begin;
                std::cout << query << '\t' << std::chrono::duration<double, std::milli>(elapsed).count()
                          << '\t' << hits.size() << '\t' << (hits.empty() ? "" : hits.front().label) << '\n';
            }
        }
    }
    if (argc == 4)
        for (const auto* query : {"package-129999", "documnts", "images services", "distinct125"})
            for (const auto& hit : index->search(query, 1000))
                std::cout << query << "\t" << hit.index << "\t" << hit.label << "\t" << std::setprecision(17) << hit.score << "\n";
}
