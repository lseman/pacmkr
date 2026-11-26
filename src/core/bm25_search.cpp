#include "pacmkr/core/bm25_search.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <fstream>
#include <limits>
#include <chrono>
#include <unistd.h>

namespace pacmkr::bm25 {

std::vector<std::string_view> tokenize(std::string_view text) {
    std::vector<std::string_view> tokens;
    for (std::size_t start = 0; start < text.size();) {
        if (!std::isalnum(static_cast<unsigned char>(text[start]))) {
            ++start;
            continue;
        }
        auto end = start + 1;
        while (end < text.size() && std::isalnum(static_cast<unsigned char>(text[end]))) ++end;
        tokens.push_back(text.substr(start, end - start));
        start = end;
    }
    return tokens;
}

namespace {

// Fixed-width little-endian encoding avoids formatted integer parsing on CLI
// startup and is independent of the host ABI. Never read unaligned integers.
void append_integer(std::string& bytes, std::uint64_t value, unsigned int width) {
    for (unsigned int i = 0; i < width; ++i) bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
}

bool append_string(std::string& bytes, const std::string& value) {
    if (value.size() > std::numeric_limits<std::uint32_t>::max()) return false;
    append_integer(bytes, value.size(), 4);
    bytes += value;
    return true;
}

std::uint64_t checksum(std::string_view bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char byte : bytes) { hash ^= byte; hash *= 1099511628211ULL; }
    return hash;
}

struct Reader {
    std::string_view bytes;
    bool integer(std::uint64_t& value, unsigned int width) {
        if (bytes.size() < width) return false;
        value = 0;
        for (unsigned int i = 0; i < width; ++i)
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
        bytes.remove_prefix(width);
        return true;
    }
    bool integer(unsigned int& value) {
        std::uint64_t number{};
        if (!integer(number, 4)) return false;
        value = static_cast<unsigned int>(number);
        return true;
    }
    bool string(std::string& value) {
        std::uint64_t size{};
        if (!integer(size, 4) || size > bytes.size()) return false;
        value.assign(bytes.substr(0, static_cast<std::size_t>(size)));
        bytes.remove_prefix(static_cast<std::size_t>(size));
        return true;
    }
};

std::string lowercase(std::string_view text) {
    std::string result(text);
    for (auto& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

// A narrow edit-distance band bounds typo work to O(word length * budget).
bool within_edits(std::string_view a, std::string_view b, std::size_t budget) {
    if (a.size() > b.size() + budget || b.size() > a.size() + budget) return false;
    const auto unreachable = budget + 1;
    std::vector<std::size_t> previous(b.size() + 1, unreachable);
    std::vector<std::size_t> current(b.size() + 1, unreachable);
    for (std::size_t j = 0; j <= std::min(b.size(), budget); ++j) previous[j] = j;
    for (std::size_t i = 1; i <= a.size(); ++i) {
        const auto begin = i > budget ? i - budget : 1;
        const auto end = std::min(b.size(), i + budget);
        current[0] = i <= budget ? i : unreachable;
        if (begin > 1) current[begin - 1] = unreachable;
        auto best = unreachable;
        for (auto j = begin; j <= end; ++j) {
            current[j] = std::min({previous[j] + 1, current[j - 1] + 1,
                                  previous[j - 1] + (a[i - 1] != b[j - 1])});
            best = std::min(best, current[j]);
        }
        if (end < b.size()) current[end + 1] = unreachable;
        if (best > budget) return false;
        previous.swap(current);
    }
    return previous[b.size()] <= budget;
}

double match_quality(std::string_view query, std::string_view term) {
    if (query == term) return 1.0;
    if (term.starts_with(query)) return 0.8;
    if (query.size() >= 3 && term.find(query) != std::string_view::npos) return 0.6;
    if (query.size() < 4) return 0.0;
    const std::size_t budget = query.size() >= 8 ? 2 : 1;
    return within_edits(query, term, budget) ? 0.4 : 0.0;
}

double field_weight(unsigned int frequency, double length, double average) {
    if (frequency == 0) return 0.0;
    constexpr double k1 = 1.5, b = 0.75;
    const double tf = frequency;
    return tf * (k1 + 1.0) / (tf + k1 * (1.0 - b + b * length / std::max(1.0, average)));
}
} // namespace

struct Index::Data {
    struct Document {
        std::string label;
        std::string normalized;
        unsigned int name_length{}, description_length{};
    };
    struct Posting {
        std::size_t document{};
        unsigned int name_frequency{}, description_frequency{};
    };
    std::vector<Document> documents;
    std::unordered_map<std::string, std::vector<Posting>> vocabulary;
    double average_name{}, average_description{};

    void statistics() {
        average_name = average_description = 0.0;
        for (const auto& doc : documents) {
            average_name += doc.name_length;
            average_description += doc.description_length;
        }
        if (!documents.empty()) {
            average_name /= static_cast<double>(documents.size());
            average_description /= static_cast<double>(documents.size());
        }
    }
};

Index::Index(std::span<const Item> items) {
    auto data = std::make_shared<Data>();
    data->documents.reserve(items.size());
    for (const auto& [label, description] : items) {
        const auto index = data->documents.size();
        Data::Document doc{label, lowercase(label)};
        const auto normalized_description = lowercase(description);
        auto names = tokenize(doc.normalized), descriptions = tokenize(normalized_description);
        doc.name_length = static_cast<unsigned int>(names.size());
        doc.description_length = static_cast<unsigned int>(descriptions.size());
        // Sort borrowed token views and merge field counts. The common
        // name-only document needs no per-document hash table or term copies.
        std::sort(names.begin(), names.end());
        std::sort(descriptions.begin(), descriptions.end());
        std::size_t n{}, d{};
        while (n < names.size() || d < descriptions.size()) {
            const auto term = d == descriptions.size() || (n < names.size() && names[n] < descriptions[d])
                ? names[n] : descriptions[d];
            unsigned int name_frequency{}, description_frequency{};
            while (n < names.size() && names[n] == term) { ++n; ++name_frequency; }
            while (d < descriptions.size() && descriptions[d] == term) { ++d; ++description_frequency; }
            data->vocabulary[std::string(term)].push_back({index, name_frequency, description_frequency});
        }
        data->documents.push_back(std::move(doc));
    }
    data->statistics();
    data_ = std::move(data);
}

std::vector<RankedResult> Index::search(std::string_view query, unsigned int limit) const {
    if (limit == 0 || data_->documents.empty()) return {};
    const auto normalized = lowercase(query);
    auto terms = tokenize(normalized);
    if (terms.empty()) return {};
    std::ranges::sort(terms);
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    const auto count = data_->documents.size();
    std::vector<double> scores(count), names(count), descriptions(count);
    std::vector<std::size_t> matched(count);
    for (const auto query_term : terms) {
        std::ranges::fill(names, 0.0);
        std::ranges::fill(descriptions, 0.0);
        const auto literal = data_->vocabulary.find(std::string(query_term));
        const auto df = literal == data_->vocabulary.end() ? 1 : literal->second.size();
        const auto frequency = static_cast<double>(std::max<std::size_t>(1, df));
        const auto idf = std::log1p((static_cast<double>(count) - frequency + 0.5) / (frequency + 0.5));
        for (const auto& [term, postings] : data_->vocabulary) {
            const auto quality = match_quality(query_term, term);
            if (quality == 0.0) continue;
            for (const auto& posting : postings) {
                const auto i = posting.document;
                const auto& doc = data_->documents[i];
                names[i] = std::max(names[i], quality * field_weight(posting.name_frequency, doc.name_length, data_->average_name));
                descriptions[i] = std::max(descriptions[i], quality * field_weight(posting.description_frequency, doc.description_length, data_->average_description));
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (names[i] == 0.0 && descriptions[i] == 0.0) continue;
            ++matched[i];
            scores[i] += idf * (2.0 * names[i] + descriptions[i]);
        }
    }
    std::vector<RankedResult> results;
    for (std::size_t i = 0; i < count; ++i)
        if (matched[i] == terms.size()) results.push_back({data_->documents[i].label, scores[i], i});
    const auto better = [&](const RankedResult& a, const RankedResult& b) {
        const bool a_exact = data_->documents[a.index].normalized == normalized;
        const bool b_exact = data_->documents[b.index].normalized == normalized;
        if (a_exact != b_exact) return a_exact;
        if (a.score != b.score) return a.score > b.score;
        if (a.label != b.label) return a.label < b.label;
        return a.index < b.index;
    };
    const auto keep = std::min(results.size(), static_cast<std::size_t>(limit));
    std::partial_sort(results.begin(), results.begin() + keep, results.end(), better);
    results.resize(keep);
    return results;
}

std::uint64_t Index::fingerprint(std::span<const Item> items) {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto& item : items) {
        for (const auto* field : {&item.first, &item.second}) {
            for (unsigned char c : *field) { value ^= c; value *= 1099511628211ULL; }
            value ^= 0xff; value *= 1099511628211ULL;
        }
    }
    return value;
}

bool Index::save(const std::filesystem::path& path, std::uint64_t signature) const {
    if (data_->documents.size() > std::numeric_limits<std::uint32_t>::max() ||
        data_->vocabulary.size() > std::numeric_limits<std::uint32_t>::max()) return false;
    std::string bytes{"PACMKR-BM25-2\n"};
    append_integer(bytes, signature, 8);
    append_integer(bytes, data_->documents.size(), 4);
    append_integer(bytes, data_->vocabulary.size(), 4);
    for (const auto& doc : data_->documents) {
        if (!append_string(bytes, doc.label)) return false;
        append_integer(bytes, doc.name_length, 4);
        append_integer(bytes, doc.description_length, 4);
    }
    for (const auto& [term, postings] : data_->vocabulary) {
        if (!append_string(bytes, term)) return false;
        append_integer(bytes, postings.size(), 4);
        for (const auto& posting : postings) {
            append_integer(bytes, posting.document, 4);
            append_integer(bytes, posting.name_frequency, 4);
            append_integer(bytes, posting.description_frequency, 4);
        }
    }
    append_integer(bytes, checksum(bytes), 8);
    if (bytes.size() > 128 * 1024 * 1024) return false;
    std::error_code ec;
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    auto temporary = path;
    temporary += ".tmp-" + std::to_string(getpid()) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    {
        std::ofstream out(temporary, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) { std::filesystem::remove(temporary, ec); return false; }
    }
    std::filesystem::rename(temporary, path, ec);
    if (!ec) return true;
    std::filesystem::remove(temporary, ec);
    return false;
}

std::optional<Index> Index::load(const std::filesystem::path& path, std::uint64_t signature) {
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(path, ec);
    constexpr std::string_view magic = "PACMKR-BM25-2\n";
    if (ec || bytes < magic.size() + 24 || bytes > 128 * 1024 * 1024) return std::nullopt;
    std::ifstream input(path, std::ios::binary);
    std::string contents(static_cast<std::size_t>(bytes), '\0');
    if (!input.read(contents.data(), static_cast<std::streamsize>(contents.size()))) return std::nullopt;
    if (!contents.starts_with(magic)) return std::nullopt;
    Reader trailer{std::string_view(contents).substr(contents.size() - 8)};
    std::uint64_t digest{};
    if (!trailer.integer(digest, 8) || checksum(std::string_view(contents).substr(0, contents.size() - 8)) != digest)
        return std::nullopt;
    Reader reader{std::string_view(contents).substr(magic.size(), contents.size() - magic.size() - 8)};
    std::uint64_t stored{}, documents{}, terms{};
    if (!reader.integer(stored, 8) || stored != signature || !reader.integer(documents, 4) ||
        !reader.integer(terms, 4) || documents > reader.bytes.size() / 12 || terms > reader.bytes.size() / 8)
        return std::nullopt;
    auto data = std::make_shared<Data>();
    data->documents.reserve(static_cast<std::size_t>(documents));
    for (std::size_t i = 0; i < documents; ++i) {
        Data::Document doc;
        if (!reader.string(doc.label) || !reader.integer(doc.name_length) || !reader.integer(doc.description_length))
            return std::nullopt;
        doc.normalized = lowercase(doc.label);
        data->documents.push_back(std::move(doc));
    }
    data->vocabulary.reserve(static_cast<std::size_t>(terms));
    std::size_t total_postings{};
    for (std::size_t i = 0; i < terms; ++i) {
        std::string term;
        std::uint64_t count{};
        if (!reader.string(term) || !reader.integer(count, 4) || term.empty() || count > documents ||
            count > reader.bytes.size() / 12 || total_postings + count > bytes / 12 ||
            data->vocabulary.contains(term)) return std::nullopt;
        auto& postings = data->vocabulary[term];
        postings.reserve(static_cast<std::size_t>(count));
        for (std::size_t j = 0; j < count; ++j) {
            Data::Posting p;
            std::uint64_t document{};
            if (!reader.integer(document, 4) || document >= documents) return std::nullopt;
            p.document = static_cast<std::size_t>(document);
            if (!reader.integer(p.name_frequency) || !reader.integer(p.description_frequency) ||
                (p.name_frequency == 0 && p.description_frequency == 0) ||
                (!postings.empty() && p.document <= postings.back().document)) return std::nullopt;
            const auto& doc = data->documents[p.document];
            if (p.name_frequency > doc.name_length || p.description_frequency > doc.description_length) return std::nullopt;
            postings.push_back(p);
        }
        total_postings += count;
    }
    if (!reader.bytes.empty()) return std::nullopt;
    data->statistics();
    return Index{std::move(data)};
}

std::vector<RankedResult> search(std::string_view query,
    const std::vector<std::pair<std::string, std::string>>& items, unsigned int limit) {
    if (limit == 0 || items.empty() || tokenize(query).empty()) return {};
    return Index{items}.search(query, limit);
}

double score_fields(std::string_view query, std::string_view name, std::string_view description) {
    const auto results = search(query, {{std::string(name), std::string(description)}}, 1);
    return results.empty() ? 0.0 : results.front().score;
}

double score(std::string_view query, std::string_view text) {
    return score_fields(query, "", text);
}

} // namespace pacmkr::bm25
