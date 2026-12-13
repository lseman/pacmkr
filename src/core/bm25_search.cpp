#include "pacmkr/core/bm25_search.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/file_io.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <limits>

namespace pacmkr::bm25 {

static void tokenize_into(std::string_view text, std::vector<std::string_view>& tokens) {
    tokens.clear();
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
}

std::vector<std::string_view> tokenize(std::string_view text) {
    std::vector<std::string_view> tokens;
    tokenize_into(text, tokens);
    return tokens;
}

namespace {

// Fixed-width little-endian encoding avoids formatted integer parsing on CLI
// startup and is independent of the host ABI. Never read unaligned integers.
void append_integer(std::string& bytes, std::uint64_t value, unsigned int width) {
    for (unsigned int i = 0; i < width; ++i) bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
}

constexpr std::string_view kMagic = "PACMKR-BM25-3\n";

// Word-at-a-time hash with four independent lanes: integrity checking a
// multi-megabyte index must not cost more than decoding it.
std::uint64_t fast_hash(std::string_view bytes, std::uint64_t seed = 14695981039346656037ULL) {
    constexpr std::uint64_t k = 0x9E3779B97F4A7C15ULL;
    const auto mix = [](std::uint64_t h, std::uint64_t w) {
        h ^= w * 0xC2B2AE3D27D4EB4FULL;
        h = (h << 31) | (h >> 33);
        return h * k;
    };
    const auto load = [](const char* p) {
        std::uint64_t w{};
        for (unsigned int i = 0; i < 8; ++i) w |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
        return w;
    };
    std::uint64_t lanes[4] = {seed, seed ^ k, seed + k, seed - k};
    const char* p = bytes.data();
    std::size_t size = bytes.size();
    while (size >= 32) {
        for (unsigned int lane = 0; lane < 4; ++lane) lanes[lane] = mix(lanes[lane], load(p + 8 * lane));
        p += 32; size -= 32;
    }
    std::uint64_t hash = lanes[0] ^ ((lanes[1] << 7) | (lanes[1] >> 57)) ^
                         ((lanes[2] << 13) | (lanes[2] >> 51)) ^ ((lanes[3] << 29) | (lanes[3] >> 35));
    while (size >= 8) { hash = mix(hash, load(p)); p += 8; size -= 8; }
    std::uint64_t tail{};
    for (std::size_t i = 0; i < size; ++i) tail |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    hash = mix(hash, tail ^ (static_cast<std::uint64_t>(bytes.size()) << 56));
    hash ^= hash >> 33; hash *= 0xFF51AFD7ED558CCDULL; hash ^= hash >> 33;
    return hash;
}

std::uint64_t checksum(std::string_view bytes) { return fast_hash(bytes); }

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
    bool view(std::string_view& value) {
        std::uint64_t size{};
        if (!integer(size, 4) || size > bytes.size()) return false;
        value = bytes.substr(0, static_cast<std::size_t>(size));
        bytes.remove_prefix(static_cast<std::size_t>(size));
        return true;
    }
};

std::string lowercase(std::string_view text) {
    std::string result(text);
    for (auto& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

struct EditRows {
    std::vector<std::size_t> previous, current;
};

// A narrow edit-distance band bounds typo work to O(word length * budget).
bool within_edits(std::string_view a, std::string_view b, std::size_t budget, EditRows& rows) {
    if (a.size() > b.size() + budget || b.size() > a.size() + budget) return false;
    const auto unreachable = budget + 1;
    auto& previous = rows.previous;
    auto& current = rows.current;
    previous.assign(b.size() + 1, unreachable);
    current.assign(b.size() + 1, unreachable);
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

double match_quality(std::string_view query, std::string_view term, EditRows& rows) {
    if (query == term) return 1.0;
    if (term.starts_with(query)) return 0.8;
    if (query.size() >= 3 && term.find(query) != std::string_view::npos) return 0.6;
    if (query.size() < 4) return 0.0;
    const std::size_t budget = query.size() >= 8 ? 2 : 1;
    return within_edits(query, term, budget, rows) ? 0.4 : 0.0;
}

double field_weight(unsigned int frequency, double length, double average) {
    if (frequency == 0) return 0.0;
    constexpr double k1 = 1.5, b = 0.75;
    const double tf = frequency;
    return tf * (k1 + 1.0) / (tf + k1 * (1.0 - b + b * length / std::max(1.0, average)));
}
} // namespace

struct Index::Data {
    // Flat, contiguous storage: loading is a validated decode with a handful
    // of allocations rather than one heap node per term, label and posting.
    struct Document {
        std::uint32_t label_offset{}, label_size{};
        unsigned int name_length{}, description_length{};
    };
    struct Posting {
        std::uint32_t document{};
        unsigned int name_frequency{}, description_frequency{};
    };
    struct Term {
        std::uint32_t text_offset{}, text_size{};
        std::uint32_t posting_begin{}, posting_end{};
    };
    std::string labels;
    std::vector<Document> documents;
    std::string term_text;
    std::vector<Term> terms; // sorted by text
    std::vector<Posting> postings;
    double average_name{}, average_description{};

    std::string_view label(std::size_t i) const {
        return std::string_view(labels).substr(documents[i].label_offset, documents[i].label_size);
    }
    std::string_view text(const Term& term) const {
        return std::string_view(term_text).substr(term.text_offset, term.text_size);
    }
    const Term* find(std::string_view text_value) const {
        const auto it = std::lower_bound(terms.begin(), terms.end(), text_value,
            [&](const Term& term, std::string_view value) { return text(term) < value; });
        return it != terms.end() && text(*it) == text_value ? &*it : nullptr;
    }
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

namespace {
bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
    });
}
} // namespace

Index::Index(std::span<const Item> items) {
    auto data = std::make_shared<Data>();
    data->documents.reserve(items.size());
    // Lowercase every field into one arena sized up front so the borrowed
    // token views stay valid; terms are then interned without copies.
    std::size_t arena_size{}, label_size{};
    for (const auto& [label, description] : items) {
        arena_size += label.size() + description.size();
        label_size += label.size();
    }
    std::string arena;
    arena.reserve(arena_size);
    data->labels.reserve(label_size);
    std::unordered_map<std::string_view, std::uint32_t> ids;
    ids.reserve(items.size() * 2);
    std::vector<std::vector<Data::Posting>> postings;
    std::vector<std::string_view> names, descriptions;
    for (const auto& [label, description] : items) {
        const auto index = static_cast<std::uint32_t>(data->documents.size());
        Data::Document doc{static_cast<std::uint32_t>(data->labels.size()), static_cast<std::uint32_t>(label.size())};
        data->labels += label;
        const auto lower = [&](const std::string& text) {
            const auto start = arena.size();
            for (unsigned char c : text) arena.push_back(static_cast<char>(std::tolower(c)));
            return std::string_view(arena).substr(start, text.size());
        };
        const auto normalized_label = lower(label);
        const auto normalized_description = lower(description);
        tokenize_into(normalized_label, names);
        tokenize_into(normalized_description, descriptions);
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
            const auto [it, inserted] = ids.try_emplace(term, static_cast<std::uint32_t>(postings.size()));
            if (inserted) postings.emplace_back();
            postings[it->second].push_back({index, name_frequency, description_frequency});
        }
        data->documents.push_back(doc);
    }
    std::vector<std::pair<std::string_view, std::uint32_t>> sorted(ids.begin(), ids.end());
    std::sort(sorted.begin(), sorted.end());
    std::size_t text_size{}, posting_count{};
    for (const auto& [term, id] : sorted) { text_size += term.size(); posting_count += postings[id].size(); }
    data->term_text.reserve(text_size);
    data->postings.reserve(posting_count);
    data->terms.reserve(sorted.size());
    for (const auto& [term, id] : sorted) {
        const auto& list = postings[id];
        data->terms.push_back({static_cast<std::uint32_t>(data->term_text.size()), static_cast<std::uint32_t>(term.size()),
                               static_cast<std::uint32_t>(data->postings.size()),
                               static_cast<std::uint32_t>(data->postings.size() + list.size())});
        data->term_text += term;
        data->postings.insert(data->postings.end(), list.begin(), list.end());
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
    EditRows edit_rows; // Query-owned scratch; immutable indexes remain safe to share.
    for (const auto query_term : terms) {
        std::ranges::fill(names, 0.0);
        std::ranges::fill(descriptions, 0.0);
        const auto* literal = data_->find(query_term);
        const std::size_t df = literal ? literal->posting_end - literal->posting_begin : 1;
        const auto frequency = static_cast<double>(std::max<std::size_t>(1, df));
        const auto idf = std::log1p((static_cast<double>(count) - frequency + 0.5) / (frequency + 0.5));
        for (const auto& term : data_->terms) {
            const auto quality = match_quality(query_term, data_->text(term), edit_rows);
            if (quality == 0.0) continue;
            for (auto p = term.posting_begin; p < term.posting_end; ++p) {
                const auto& posting = data_->postings[p];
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
    struct Candidate { double score; std::size_t index; bool exact; };
    std::vector<Candidate> candidates;
    for (std::size_t i = 0; i < count; ++i)
        if (matched[i] == terms.size()) candidates.push_back({scores[i], i, iequals(data_->label(i), normalized)});
    const auto better = [&](const Candidate& a, const Candidate& b) {
        if (a.exact != b.exact) return a.exact;
        if (a.score != b.score) return a.score > b.score;
        if (const auto la = data_->label(a.index), lb = data_->label(b.index); la != lb) return la < lb;
        return a.index < b.index;
    };
    const auto keep = std::min(candidates.size(), static_cast<std::size_t>(limit));
    std::partial_sort(candidates.begin(), candidates.begin() + keep, candidates.end(), better);
    std::vector<RankedResult> results;
    results.reserve(keep);
    for (std::size_t i = 0; i < keep; ++i)
        results.push_back({std::string(data_->label(candidates[i].index)), candidates[i].score, candidates[i].index});
    return results;
}

std::uint64_t Index::fingerprint(std::span<const Item> items) {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto& item : items) {
        for (const auto* field : {&item.first, &item.second}) {
            value = fast_hash(*field, value);
            value ^= field->size() + 0xff; value *= 1099511628211ULL;
        }
    }
    return value;
}

bool Index::save(const std::filesystem::path& path, std::uint64_t signature) const {
    if (data_->documents.size() > std::numeric_limits<std::uint32_t>::max() ||
        data_->terms.size() > std::numeric_limits<std::uint32_t>::max()) return false;
    std::string bytes{kMagic};
    append_integer(bytes, signature, 8);
    append_integer(bytes, data_->documents.size(), 4);
    append_integer(bytes, data_->terms.size(), 4);
    for (std::size_t i = 0; i < data_->documents.size(); ++i) {
        const auto& doc = data_->documents[i];
        append_integer(bytes, doc.label_size, 4);
        bytes += data_->label(i);
        append_integer(bytes, doc.name_length, 4);
        append_integer(bytes, doc.description_length, 4);
    }
    for (const auto& term : data_->terms) {
        append_integer(bytes, term.text_size, 4);
        bytes += data_->text(term);
        append_integer(bytes, term.posting_end - term.posting_begin, 4);
        for (auto p = term.posting_begin; p < term.posting_end; ++p) {
            const auto& posting = data_->postings[p];
            append_integer(bytes, posting.document, 4);
            append_integer(bytes, posting.name_frequency, 4);
            append_integer(bytes, posting.description_frequency, 4);
        }
    }
    append_integer(bytes, checksum(bytes), 8);
    if (bytes.size() > 128 * 1024 * 1024) return false;
    try { atomic_file::write_private(path, bytes); return true; }
    catch (const std::exception&) { return false; }
}

std::optional<Index> Index::load(const std::filesystem::path& path, std::uint64_t signature) {
    auto loaded = load_any(path);
    if (!loaded || loaded->second != signature) return std::nullopt;
    return std::move(loaded->first);
}

std::optional<std::pair<Index, std::uint64_t>> Index::load_any(const std::filesystem::path& path) {
    auto snapshot = file_io::read_regular_file(path, 128 * 1024 * 1024);
    if (!snapshot || snapshot->size() < kMagic.size() + 24) return std::nullopt;
    const auto& contents = *snapshot;
    if (!contents.starts_with(kMagic)) return std::nullopt;
    Reader trailer{std::string_view(contents).substr(contents.size() - 8)};
    std::uint64_t digest{};
    if (!trailer.integer(digest, 8) || checksum(std::string_view(contents).substr(0, contents.size() - 8)) != digest)
        return std::nullopt;
    Reader reader{std::string_view(contents).substr(kMagic.size(), contents.size() - kMagic.size() - 8)};
    std::uint64_t stored{}, documents{}, terms{};
    if (!reader.integer(stored, 8) || !reader.integer(documents, 4) ||
        !reader.integer(terms, 4) || documents > reader.bytes.size() / 12 || terms > reader.bytes.size() / 8)
        return std::nullopt;
    // Count variable storage before decoding. Geometric vector/string growth
    // otherwise retains spare capacity and briefly holds two posting arrays.
    // Every skip is bounded by remaining serialized bytes, not trusted counts.
    auto layout = reader;
    std::size_t label_bytes = 0, term_bytes = 0, posting_count = 0;
    for (std::size_t i = 0; i < documents; ++i) {
        std::string_view label;
        std::uint64_t lengths{};
        if (!layout.view(label) || !layout.integer(lengths, 8)) return std::nullopt;
        label_bytes += label.size();
    }
    for (std::size_t i = 0; i < terms; ++i) {
        std::string_view term;
        std::uint64_t count{};
        if (!layout.view(term) || !layout.integer(count, 4) || count > documents ||
            count > layout.bytes.size() / 12) return std::nullopt;
        term_bytes += term.size();
        posting_count += static_cast<std::size_t>(count);
        layout.bytes.remove_prefix(static_cast<std::size_t>(count) * 12);
    }
    if (!layout.bytes.empty()) return std::nullopt;
    auto data = std::make_shared<Data>();
    data->labels.reserve(label_bytes);
    data->term_text.reserve(term_bytes);
    data->postings.reserve(posting_count);
    data->documents.reserve(static_cast<std::size_t>(documents));
    for (std::size_t i = 0; i < documents; ++i) {
        Data::Document doc;
        std::string_view label;
        if (!reader.view(label) || !reader.integer(doc.name_length) || !reader.integer(doc.description_length))
            return std::nullopt;
        doc.label_offset = static_cast<std::uint32_t>(data->labels.size());
        doc.label_size = static_cast<std::uint32_t>(label.size());
        data->labels += label;
        data->documents.push_back(doc);
    }
    data->terms.reserve(static_cast<std::size_t>(terms));
    for (std::size_t i = 0; i < terms; ++i) {
        std::string_view term;
        std::uint64_t count{};
        if (!reader.view(term) || !reader.integer(count, 4) || term.empty() || count > documents ||
            count > reader.bytes.size() / 12 ||
            (!data->terms.empty() && data->text(data->terms.back()) >= term)) return std::nullopt;
        const auto begin = static_cast<std::uint32_t>(data->postings.size());
        data->terms.push_back({static_cast<std::uint32_t>(data->term_text.size()), static_cast<std::uint32_t>(term.size()),
                               begin, static_cast<std::uint32_t>(begin + count)});
        data->term_text += term;
        for (std::size_t j = 0; j < count; ++j) {
            Data::Posting p;
            std::uint64_t document{};
            if (!reader.integer(document, 4) || document >= documents) return std::nullopt;
            p.document = static_cast<std::uint32_t>(document);
            if (!reader.integer(p.name_frequency) || !reader.integer(p.description_frequency) ||
                (p.name_frequency == 0 && p.description_frequency == 0) ||
                (j > 0 && p.document <= data->postings.back().document)) return std::nullopt;
            const auto& doc = data->documents[p.document];
            if (p.name_frequency > doc.name_length || p.description_frequency > doc.description_length) return std::nullopt;
            data->postings.push_back(p);
        }
    }
    if (!reader.bytes.empty()) return std::nullopt;
    data->statistics();
    return std::pair{Index{std::move(data)}, stored};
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
