#include "pacmkr/core/bm25_search.h"

#include <cassert>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>
#include <fstream>
#include <unistd.h>

int main() {
    using namespace pacmkr::bm25;

    // Exercise the public functions from another translation unit.
    const std::string text = "Foo-bar_baz 42";
    const auto tokens = tokenize(text);
    assert((tokens == std::vector<std::string_view>{"Foo", "bar", "baz", "42"}));
    assert(tokenize("").empty());
    assert(tokenize("---").empty());
    assert(score("", "terminal") == 0.0);
    assert(score("terminal", "") == 0.0);
    assert(score("!!!", "terminal") == 0.0);
    assert(score("terminal", "TERMINAL") == score("terminal", "terminal"));
    assert(score("terminal", "terminal") > score("termnal", "terminal"));
    assert(score_fields("terminal", "terminal", "") >
           score_fields("terminal", "unrelated", "terminal"));
    // Repeated tokens in both fields must preserve their separate term
    // frequencies when the index merges sorted token views.
    const auto repeated = score_fields("echo", "echo echo echo", "echo echo other");
    const auto expected_repeated = std::log1p(0.5 / 1.5) *
        (2.0 * (3.0 * 2.5 / 4.5) + 2.0 * 2.5 / 3.5);
    assert(std::abs(repeated - expected_repeated) < 1e-12);

    // Repeated terms previously accessed destroyed temporary map keys.
    const std::string long_word(128, 'a');
    const auto value = score(long_word, long_word + " " + long_word);
    assert(std::isfinite(value) && value > 0.0);

    const std::vector<std::pair<std::string, std::string>> items = {
        {"terminal", "Command line emulator"},
        {"termnal", "Typo example"},
        {"unrelated", "Image viewer"},
    };
    assert(search("terminal", items, 0).empty());
    assert(search("", items).empty());
    assert(search("terminal", {}).empty());
    const auto results = search("terminal", items, 1);
    assert(results.size() == 1 && results.front().label == "terminal");

    // Every distinct word must match, including words split across fields.
    assert(score_fields("terminal emulator", "terminal", "Image viewer") == 0.0);
    assert(score_fields("terminal emulator", "terminal", "Fast emulator") > 0.0);
    assert(score_fields("termnal emulatr", "terminal", "Fast emulator") > 0.0);
    assert(score_fields("qt", "at", "") == 0.0);
    assert(score("terminal terminal", "terminal") == score("terminal", "terminal"));

    const std::vector<std::pair<std::string, std::string>> corpus = {
        {"verbose", "terminal with many extra unrelated words to describe its features"},
        {"concise", "terminal"},
        {"rare", "terminal graphics"},
        {"other", "terminal viewer"},
    };
    const auto ranked = search("terminal", corpus);
    assert(ranked.front().label == "concise");
    for (const auto& hit : ranked) assert(hit.label == corpus[hit.index].first);
    // Rare terms contribute more than terms present in every document.
    const auto common_score = search("terminal", corpus).back().score;
    assert(search("graphics", corpus).front().score > common_score);

    const auto tied = search("tool", {{"zeta", "tool"}, {"alpha", "tool"}});
    assert(tied.front().label == "alpha");
    const auto duplicates = search("tool", {{"same", "tool"}, {"same", "tool"}});
    assert(duplicates.size() == 2 && duplicates[0].index == 0 && duplicates[1].index == 1);

    const auto index_path = std::filesystem::temp_directory_path() /
        ("pacmkr-index-test-" + std::to_string(getpid()));
    const Index prepared{corpus};
    const auto signature = Index::fingerprint(corpus);
    assert(prepared.save(index_path, signature));
    const auto loaded = Index::load(index_path, signature);
    assert(loaded);
    for (const auto* query : {"terminal", "termnal", "terminal graphics", "graphics", "---"}) {
        const auto expected = prepared.search(query);
        const auto actual = loaded->search(query);
        assert(expected.size() == actual.size());
        for (std::size_t i = 0; i < actual.size(); ++i) {
            assert(expected[i].label == actual[i].label);
            assert(expected[i].index == actual[i].index);
            assert(expected[i].score == actual[i].score);
        }
    }
    assert(!Index::load(index_path, signature + 1));
    // A damaged/truncated binary index must fall back to rebuilding, even
    // when its header still contains the correct corpus fingerprint.
    const auto read_index = [&] {
        std::ifstream input(index_path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto bytes = read_index();
    const auto write_index = [&](const std::string& value) {
        std::ofstream output(index_path, std::ios::binary | std::ios::trunc);
        output.write(value.data(), static_cast<std::streamsize>(value.size()));
    };
    auto damaged = bytes;
    damaged[damaged.size() / 2] ^= 1;
    write_index(damaged);
    assert(!Index::load(index_path, signature));
    for (const auto length : {std::size_t{0}, std::size_t{16}, bytes.size() / 2, bytes.size() - 1}) {
        write_index(bytes.substr(0, length));
        assert(!Index::load(index_path, signature));
    }
    write_index(bytes + "trailing data");
    assert(!Index::load(index_path, signature));
    write_index(bytes);
    assert(Index::load(index_path, signature));
    // Structurally invalid files with a valid checksum still cannot control
    // allocation sizes. Counts are bounded by the actual remaining bytes.
    auto invalid_counts = bytes;
    const std::size_t count_offset = std::string_view("PACMKR-BM25-2\n").size() + 8;
    for (std::size_t i = 0; i < 4; ++i) invalid_counts[count_offset + i] = static_cast<char>(0xff);
    const auto seal = [](std::string& value) {
        std::uint64_t hash = 14695981039346656037ULL;
        for (std::size_t i = 0; i < value.size() - 8; ++i) {
            hash ^= static_cast<unsigned char>(value[i]);
            hash *= 1099511628211ULL;
        }
        for (unsigned int i = 0; i < 8; ++i)
            value[value.size() - 8 + i] = static_cast<char>((hash >> (8 * i)) & 0xff);
    };
    seal(invalid_counts);
    write_index(invalid_counts);
    assert(!Index::load(index_path, signature));
    write_index(bytes);
    auto changed = corpus;
    changed[0].second += " changed";
    assert(Index::fingerprint(changed) != signature);
    assert(!Index::load(index_path, Index::fingerprint(changed)));
    std::ofstream(index_path, std::ios::trunc) << "PACMKR-BM25-1\n" << signature << "\n2 999999999\n";
    assert(!Index::load(index_path, signature));
    std::ofstream(index_path, std::ios::trunc) << "unknown version\n";
    assert(!Index::load(index_path, signature));
    assert(Index{std::span<const Index::Item>{}}.save(index_path, 0));
    assert(Index::load(index_path, 0)->search("anything").empty());
    std::filesystem::remove(index_path);
    // Even a verbose exact name must outrank a shorter fuzzy match.
    assert(search("terminal-emulator", {{"terminal-emulator-git", ""},
        {"terminal-emulator", "terminal emulator terminal emulator"}}).front().label == "terminal-emulator");

    // Compare the bounded typo matcher against ordinary edit distance.
    const auto distance = [](const std::string& a, const std::string& b) {
        std::vector<std::size_t> row(b.size() + 1);
        for (std::size_t j = 0; j <= b.size(); ++j) row[j] = j;
        for (std::size_t i = 1; i <= a.size(); ++i) {
            auto diagonal = row[0];
            row[0] = i;
            for (std::size_t j = 1; j <= b.size(); ++j) {
                const auto previous = row[j];
                row[j] = std::min({row[j] + 1, row[j - 1] + 1,
                    diagonal + (a[i - 1] != b[j - 1])});
                diagonal = previous;
            }
        }
        return row.back();
    };
    for (unsigned int bits = 0; bits < 256; ++bits) {
        std::string term;
        for (unsigned int i = 0; i < 8; ++i) term += (bits & (1U << i)) ? 'a' : 'b';
        for (const auto& query : {std::string("aaaa"), std::string("aaaabbbb")}) {
            if (term.find(query) != std::string::npos) continue;
            const auto budget = query.size() >= 8 ? 2U : 1U;
            assert((score(query, term) > 0.0) == (distance(query, term) <= budget));
        }
    }
    std::cout << "All search tests passed.\n";
}
