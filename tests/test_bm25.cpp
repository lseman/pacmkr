#include "pacmkr/core/bm25_search.h"

#include <cassert>
#include <array>
#include <bit>
#include <random>
#include <set>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>
#include <fstream>
#include <unistd.h>
#include <cstdlib>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>

namespace {
pid_t save_fault_owner{};
int save_fault_output = -1;
bool save_partial{}, save_partial_written{}, save_fault_seen{}, save_cloexec{};
struct SaveFailure {
    explicit SaveFailure(bool partial) {
        assert(save_fault_owner == 0);
        save_fault_owner = getpid();
        save_fault_output = -1;
        save_partial = partial;
        save_partial_written = save_fault_seen = save_cloexec = false;
    }
    ~SaveFailure() { save_fault_owner = 0; }
};
enum class LoadFault { None, Interrupted, Short, PartialError, ErrorNext, PartialEOF, EOFNext, Grow, EndError };
pid_t load_fault_owner{};
int load_fault_output = -1;
LoadFault load_fault{};
bool load_fault_seen{}, load_cloexec{};
const std::filesystem::path* load_fault_path{};
struct LoadFailure {
    LoadFailure(LoadFault fault, const std::filesystem::path& path) {
        assert(load_fault_owner == 0);
        load_fault_owner = getpid();
        load_fault_output = -1;
        load_fault = fault;
        load_fault_seen = load_cloexec = false;
        load_fault_path = &path;
    }
    ~LoadFailure() { load_fault_owner = 0; load_fault_path = nullptr; }
};
}
extern "C" ssize_t __real_read(int, void*, std::size_t);
extern "C" ssize_t __real_write(int, const void*, std::size_t);
extern "C" int __real_close(int);
extern "C" ssize_t __wrap_read(int descriptor, void* data, std::size_t size) {
    if (getpid() == load_fault_owner) {
        struct stat status{};
        if (load_fault_output < 0 && fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode)) {
            load_fault_output = descriptor;
            const auto flags = fcntl(descriptor, F_GETFD);
            load_cloexec = flags >= 0 && (flags & FD_CLOEXEC) != 0;
        }
        if (descriptor == load_fault_output) {
            const auto fault = load_fault;
            load_fault = LoadFault::None;
            if (fault == LoadFault::Interrupted || fault == LoadFault::ErrorNext) {
                load_fault_seen = true;
                errno = fault == LoadFault::Interrupted ? EINTR : EIO;
                return -1;
            }
            if (fault == LoadFault::EOFNext) { load_fault_seen = true; return 0; }
            if (fault == LoadFault::Short || fault == LoadFault::PartialError || fault == LoadFault::PartialEOF) {
                load_fault = fault == LoadFault::PartialError ? LoadFault::ErrorNext :
                    fault == LoadFault::PartialEOF ? LoadFault::EOFNext : LoadFault::None;
                load_fault_seen = fault == LoadFault::Short;
                return __real_read(descriptor, data, std::min(size, std::size_t{17}));
            }
            if (fault == LoadFault::EndError) load_fault = LoadFault::ErrorNext;
            if (fault == LoadFault::Grow) {
                const auto count = __real_read(descriptor, data, size);
                const auto appender = open(load_fault_path->c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
                assert(appender >= 0 && __real_write(appender, "x", 1) == 1 && __real_close(appender) == 0);
                load_fault_seen = true;
                return count;
            }
        }
    }
    return __real_read(descriptor, data, size);
}
extern "C" ssize_t __wrap_write(int descriptor, const void* data, std::size_t size) {
    if (getpid() == save_fault_owner) {
        struct stat status{};
        if (save_fault_output < 0 && fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode)) {
            save_fault_output = descriptor;
            const auto flags = fcntl(descriptor, F_GETFD);
            save_cloexec = flags >= 0 && (flags & FD_CLOEXEC) != 0;
        }
        if (descriptor == save_fault_output && save_partial) {
            if (!save_partial_written) {
                save_partial_written = true;
                return __real_write(descriptor, data, std::min(size, std::size_t{17}));
            }
            save_fault_seen = true;
            errno = EIO;
            return -1;
        }
    }
    return __real_write(descriptor, data, size);
}
extern "C" int __wrap_close(int descriptor) {
    if (getpid() == save_fault_owner && descriptor == save_fault_output) {
        save_fault_output = -1;
        if (!save_partial) {
            save_fault_seen = true;
            (void)__real_close(descriptor);
            errno = EIO;
            return -1;
        }
    }
    return __real_close(descriptor);
}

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

    char pattern[] = "/tmp/pacmkr-index-test-XXXXXX";
    assert(mkdtemp(pattern));
    const std::filesystem::path index_directory = pattern;
    const auto index_path = index_directory / "index";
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
    const auto write_index = [&](const std::string& value) {
        std::ofstream output(index_path, std::ios::binary | std::ios::trunc);
        output.write(value.data(), static_cast<std::streamsize>(value.size()));
    };
    const auto bytes = read_index();
    for (const bool partial : {false, true}) {
        {
            SaveFailure failure{partial};
            assert(!prepared.save(index_path, signature + 7));
            assert(save_fault_seen && save_cloexec);
        }
        assert(read_index() == bytes && Index::load(index_path, signature));
        for (const auto& entry : std::filesystem::directory_iterator(index_directory))
            assert(entry.path() == index_path);
        assert(prepared.save(index_path, signature + 7));
        assert(Index::load(index_path, signature + 7));
        assert(prepared.save(index_path, signature));
    }
    assert((std::filesystem::status(index_path).permissions() &
        (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) == std::filesystem::perms::none);
    for (const auto fault : {LoadFault::Interrupted, LoadFault::Short, LoadFault::PartialError,
            LoadFault::PartialEOF, LoadFault::Grow, LoadFault::EndError}) {
        {
            LoadFailure failure{fault, index_path};
            const auto result = Index::load(index_path, signature);
            assert(result.has_value() == (fault == LoadFault::Interrupted || fault == LoadFault::Short));
            assert(load_fault_seen && load_cloexec);
        }
        write_index(bytes);
        assert(Index::load(index_path, signature));
    }
    assert(!Index::load(std::filesystem::path(index_path.string() + std::string("\0hidden", 7)), signature));
    assert(!Index::load(index_directory, signature));
    const auto fifo = index_directory / "fifo";
    assert(mkfifo(fifo.c_str(), 0600) == 0);
    assert(!Index::load(fifo, signature));
    const auto oversized = index_directory / "oversized";
    std::ofstream(oversized).close();
    std::filesystem::resize_file(oversized, 128 * 1024 * 1024 + 1);
    assert(!Index::load(oversized, signature));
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
    const std::size_t count_offset = std::string_view("PACMKR-BM25-3\n").size() + 8;
    for (std::size_t i = 0; i < 4; ++i) invalid_counts[count_offset + i] = static_cast<char>(0xff);
    const auto seal = [](std::string& value) {
        // Independent, portable version-3 checksum encoder for deliberately
        // malformed but correctly checksummed fixtures. Round-trip the pristine
        // bytes below so a format change cannot silently weaken these tests.
        constexpr std::uint64_t seed = 14695981039346656037ULL, k = 0x9E3779B97F4A7C15ULL;
        const auto mix = [](std::uint64_t h, std::uint64_t word) {
            return std::rotl(h ^ (word * 0xC2B2AE3D27D4EB4FULL), 31) * k;
        };
        const auto payload_size = value.size() - 8;
        const auto word = [&](std::size_t position, std::size_t length) {
            std::uint64_t result = 0;
            for (std::size_t i = 0; i < length; ++i)
                result |= std::uint64_t(static_cast<unsigned char>(value[position + i])) << (8 * i);
            return result;
        };
        std::array<std::uint64_t, 4> lanes{seed, seed ^ k, seed + k, seed - k};
        std::size_t position = 0;
        for (; payload_size - position >= 32; position += 32)
            for (std::size_t lane = 0; lane < lanes.size(); ++lane)
                lanes[lane] = mix(lanes[lane], word(position + 8 * lane, 8));
        auto hash = lanes[0] ^ std::rotl(lanes[1], 7) ^ std::rotl(lanes[2], 13) ^ std::rotl(lanes[3], 29);
        for (; payload_size - position >= 8; position += 8) hash = mix(hash, word(position, 8));
        hash = mix(hash, word(position, payload_size - position) ^ (std::uint64_t(payload_size) << 56));
        hash ^= hash >> 33; hash *= 0xFF51AFD7ED558CCDULL; hash ^= hash >> 33;
        for (unsigned int i = 0; i < 8; ++i)
            value[value.size() - 8 + i] = static_cast<char>((hash >> (8 * i)) & 0xff);
    };
    auto resealed = bytes;
    seal(resealed);
    assert(resealed == bytes);
    seal(invalid_counts);
    write_index(invalid_counts);
    assert(!Index::load(index_path, signature));
    // Oversized label/term/posting declarations and trailing/truncated payloads
    // reach structural validation with valid checksums.
    const auto u32 = [&](std::size_t offset) {
        std::uint32_t value{};
        for (unsigned i = 0; i < 4; ++i)
            value |= std::uint32_t(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
        return value;
    };
    const auto first_document = count_offset + 8;
    auto first_term = first_document;
    for (std::size_t i = 0; i < corpus.size(); ++i) first_term += 12 + u32(first_term);
    for (const auto offset : {first_document, first_term, first_term + 4 + u32(first_term),
                              first_term + 8 + u32(first_term), first_term + 12 + u32(first_term)}) {
        auto malformed = bytes;
        for (unsigned i = 0; i < 4; ++i) malformed[offset + i] = static_cast<char>(0xff);
        seal(malformed);
        write_index(malformed);
        assert(!Index::load(index_path, signature));
    }
    for (const bool truncate : {false, true}) {
        auto malformed = bytes;
        if (truncate) malformed.erase(malformed.size() - 9, 1);
        else malformed.insert(malformed.size() - 8, "extra");
        seal(malformed);
        write_index(malformed);
        assert(!Index::load(index_path, signature));
    }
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
    const auto name_limit = pathconf(index_directory.c_str(), _PC_NAME_MAX);
    assert(name_limit > 0);
    const auto maximum_path = index_directory / std::string(static_cast<std::size_t>(name_limit), 'i');
    assert(prepared.save(maximum_path, signature));
    assert(Index::load(maximum_path, signature));
    std::filesystem::remove_all(index_directory);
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
    // Reference edit distance across a whole varying-width corpus catches
    // stale cells when work rows are reused between different dictionary terms.
    std::mt19937 random{0x504143u};
    const auto word = [&] {
        std::string result;
        const auto length = 1 + random() % 20;
        for (unsigned i = 0; i < length; ++i) result += "abcd"[random() % 4];
        return result;
    };
    std::vector<Index::Item> varied;
    for (unsigned i = 0; i < 400; ++i)
        varied.emplace_back("fixture-" + std::to_string(i), word() + " " + word() + " " + word());
    const Index varied_index{varied};
    for (unsigned i = 0; i < 100; ++i) {
        const auto query = std::string("abcd") + word();
        std::set<std::size_t> expected, actual;
        for (std::size_t document = 0; document < varied.size(); ++document) {
            for (const auto term : tokenize(varied[document].second)) {
                if (term.starts_with(query) || term.find(query) != std::string_view::npos ||
                    distance(query, std::string(term)) <= (query.size() >= 8 ? 2u : 1u))
                    expected.insert(document);
            }
        }
        for (const auto& hit : varied_index.search(query, 400)) actual.insert(hit.index);
        assert(actual == expected);
    }
    std::cout << "All search tests passed.\n";
}
