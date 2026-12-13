#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/file_io.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/bm25_search.h"
#include <future>
#include <array>
#include <charconv>
#include <limits>
#include "pacmkr/app/terminal.h"

#include <zlib.h>
#include <map>
#include <json.hpp>
#include <sstream>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <sys/stat.h>
#include <iostream>
#include <sstream>
#include <cctype>
#include <set>
#include <unistd.h>

namespace pacmkr::aur_cache {

namespace {

using json = nlohmann::json;

/// Path to the cache file.
static std::filesystem::path get_cache_path() {
    const char* xdg_cache = std::getenv("XDG_CACHE_HOME");
    std::filesystem::path base;
    if (xdg_cache && std::string(xdg_cache).size() > 0) {
        return std::filesystem::path{xdg_cache} / "pacmkr" / "aur-cache.json";
    } else {
        const char* home = std::getenv("HOME");
        if (!home) return std::filesystem::temp_directory_path() / "pacmkr" / "aur-cache.json";
        base = home;
    }
    return base / ".cache" / "pacmkr" / "aur-cache.json";
}
/// Download and parse the AUR index file (packages.gz).
/// The upstream index contains one package name per line. Also accept the
/// older tab-separated fixture format used by existing caches.
/// Keep names compact; retain metadata only from the legacy tab-separated form.
struct NameIndex {
    std::vector<std::string> names;
    json metadata = json::object();
};

static NameIndex fetch_index() {
    auto res = aur_rpc::download("/packages.gz", std::chrono::seconds(10), std::chrono::seconds(60));
    if (res.status != 200) {
        throw source_error("Failed to fetch AUR index: " + (res.status
            ? "HTTP " + std::to_string(res.status) : res.error.empty() ? "incomplete response" : res.error));
    }

    // Decompress gzipped content
    z_stream strm{};
    strm.avail_in = static_cast<unsigned int>(res.body.size());
    strm.next_in = reinterpret_cast<Bytef*>(res.body.data());

    constexpr int window_bits = 32 + MAX_WBITS; // Auto-detect zlib/gzip headers.
    if (inflateInit2(&strm, window_bits) != Z_OK)
        throw source_error("Failed to initialize gzip decompression");
    struct Inflater {
        z_streamp stream;
        ~Inflater() { inflateEnd(stream); }
    } cleanup{&strm};

    std::string decompressed;
    char buf[65536];
    constexpr std::size_t maximum = 16 * 1024 * 1024;
    for (;;) {
        strm.avail_out = sizeof(buf);
        strm.next_out = reinterpret_cast<Bytef*>(buf);
        const int status = inflate(&strm, Z_NO_FLUSH);
        const auto have = sizeof(buf) - strm.avail_out;
        if (have > maximum - decompressed.size()) throw source_error("AUR names exceed 16 MiB");
        decompressed.append(buf, have);
        if (status == Z_STREAM_END) {
            if (strm.avail_in == 0) break;
            // Gzip permits concatenated members. Consume every member rather
            // than publishing a partial catalog or silently ignoring garbage.
            auto* next = strm.next_in;
            const auto remaining = strm.avail_in;
            if (inflateReset2(&strm, window_bits) != Z_OK)
                throw source_error("Failed to reset gzip decompression");
            strm.next_in = next;
            strm.avail_in = remaining;
        } else if (status != Z_OK) {
            throw source_error("Gzip decompression failed");
        }
    }

    // Parse index lines
    NameIndex result;
    std::istringstream stream(decompressed);
    std::string line;
    while (std::getline(stream, line)) {
        // Skip empty lines and comments
        if (line.empty() || line[0] == '#') continue;

        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const std::string_view row{line};
        const auto end_name = row.find('\t');
        const auto name = row.substr(0, end_name);
        if (name.empty() || name.size() > 4096 || std::any_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isspace(c) || std::iscntrl(c);
            })) throw source_error("invalid AUR catalog name");
        if (result.names.size() >= 1000000) throw source_error("too many AUR names");
        result.names.emplace_back(name);
        if (end_name == std::string_view::npos) continue;

        // Legacy rows: Name, Version, Votes, Popularity, OutOfDate, Maintainer.
        // Statistics may be blank (unknown/zero), but partial numbers, overflow
        // and invalid metadata must not replace an existing healthy catalog.
        std::array<std::string_view, 5> fields{};
        fields[0] = name;
        auto position = end_name + 1;
        for (std::size_t i = 1; i < fields.size(); ++i) {
            const auto tab = row.find('\t', position);
            if (tab == std::string_view::npos) throw source_error("incomplete legacy AUR catalog record");
            fields[i] = row.substr(position, tab - position);
            position = tab + 1;
        }
        const auto number = []<class T>(std::string_view text, T& value) {
            if (text.empty()) return;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
                throw source_error("invalid legacy AUR catalog number");
        };
        unsigned int votes = 0;
        double popularity = 0;
        unsigned long long outofdate = 0;
        number(fields[2], votes);
        number(fields[3], popularity);
        number(fields[4], outofdate);
        json pkg{{"Name", std::string(name)}, {"Version", std::string(fields[1])},
                 {"NumVotes", votes}, {"Popularity", popularity}, {"OutOfDate", outofdate}};
        aur_rpc::validate_metadata(pkg);
        auto key = std::string(name);
        const auto previous = result.metadata.find(key);
        if (previous != result.metadata.end()) {
            if (*previous != pkg) throw source_error("conflicting legacy AUR catalog metadata: " + key);
        } else result.metadata[std::move(key)] = std::move(pkg);
    }

    if (result.names.empty()) throw source_error("AUR search index is empty");
    return result;
}

} // anonymous

// How long an AUR check stays trustworthy for upgrade detection. The real
// build always pulls fresh PKGBUILDs, so this only bounds the staleness of the
// "is an update available" pre-check.
static constexpr auto kCheckTtl = std::chrono::hours(3);
// A term matching too many packages stays that broad far longer than any one
// package stays current.
static constexpr auto kBroadTermTtl = std::chrono::hours(24 * 7);

/// Seconds since the Unix epoch.
static long long now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

static bool timestamp_is_recent(long long timestamp, long long now, std::chrono::seconds ttl) {
    return timestamp <= now && timestamp >= 0 && now - timestamp < ttl.count();
}

// ─── Global state (file-local, accessible to all functions in this file) ──
static std::map<std::string, nlohmann::json> g_aur_data;  // name -> full JSON object
static std::map<std::string, long long> g_checked;        // name -> last-checked unix time
static bool g_initialized{false};
static bool g_loaded_from_disk{false};
static bool g_attempted_search_index{false};
static bool g_search_index_complete{false};
static std::vector<std::string> g_names;
static std::uint64_t g_names_signature{};
static bool g_names_loaded{false};
static std::optional<bm25::Index> g_rank_index;
static std::map<std::string, long long> g_search_checked;
static std::map<std::string, long long> g_search_broad; // term -> refused at
static std::set<std::string> g_search_attempted;

// ─── Helper implementations (defined after global state) ──

static std::uint64_t names_signature(std::string_view text) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto c : text) { hash ^= static_cast<unsigned char>(c); hash *= 1099511628211ULL; }
    return hash;
}
static std::filesystem::path names_path(std::uint64_t signature) {
    return get_cache_path().parent_path() / ("aur-names-" + std::to_string(signature) + ".txt");
}
static void save_names(std::vector<std::string> names) {
    if (names.size() > 1000000) throw source_error("too many AUR names");
    if (!std::is_sorted(names.begin(), names.end())) std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::string text;
    for (const auto& name : names) {
        if (name.empty() || name.size() > 4096 || std::any_of(name.begin(), name.end(), [](unsigned char c) {
            return std::isspace(c) || std::iscntrl(c);
        })) throw source_error("invalid AUR name");
        text += name + '\n';
    }
    if (text.size() > 16 * 1024 * 1024) throw source_error("AUR names exceed 16 MiB");
    const auto signature = names_signature(text);
    const auto destination = names_path(signature);
    try { atomic_file::write_private(destination, text); }
    catch (const std::exception& error) {
        throw source_error("cannot write AUR names: " + std::string(error.what()));
    }
    g_names = std::move(names);
    g_names_signature = signature;
    g_names_loaded = true;
    g_rank_index.reset();
}
static void load_names() {
    if (g_names_loaded || !g_names_signature) return;
    g_names_loaded = true;
    try {
        const auto path = names_path(g_names_signature);
        const auto text = file_io::read_regular_file(path, 16 * 1024 * 1024);
        if (!text || names_signature(*text) != g_names_signature || text->empty() || text->back() != '\n')
            throw source_error("invalid AUR names");
        std::istringstream lines(*text);
        for (std::string name; std::getline(lines, name);) {
            if (g_names.size() >= 1000000 || name.empty() || name.size() > 4096 ||
                std::any_of(name.begin(), name.end(), [](unsigned char c) { return std::isspace(c) || std::iscntrl(c); }) ||
                (!g_names.empty() && g_names.back() >= name)) throw source_error("invalid AUR name order");
            g_names.push_back(std::move(name));
        }
    } catch (const std::exception&) {
        g_names.clear();
        g_names_signature = 0;
        g_search_index_complete = false;
    }
}
static void save_to_disk();

static bool load_from_disk() {
    auto path = get_cache_path();
    process::FileDescriptor descriptor(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (descriptor.get() < 0) return false;
    struct stat status{};
    if (::fstat(descriptor.get(), &status) != 0 || !S_ISREG(status.st_mode)) return false;
    auto* stream = ::fdopen(descriptor.get(), "r");
    if (!stream) return false;
    (void)descriptor.release();
    struct Stream {
        std::FILE* file;
        ~Stream() { std::fclose(file); }
    } file{stream};

    try {
        json data = json::parse(file.file);
        // The parser treats a failed read like EOF. Never publish a valid
        // JSON prefix when the underlying stream did not finish cleanly.
        if (std::ferror(file.file)) return false;
        if (!data.is_object() || !data.contains("packages") ||
            (!data["packages"].is_object() && !data["packages"].is_array())) return false;
        // Stage all validated state before publishing it. Broken records must
        // not poison healthy metadata or become fresh negative cache entries.
        std::map<std::string, json> packages;
        const auto timestamps = [&](const char* key) {
            std::map<std::string, long long> values;
            const auto found = data.find(key);
            if (found == data.end() || !found->is_object()) return values;
            for (const auto& [name, value] : found->items()) {
                if (name.empty() || name.size() > 4096) continue;
                if (std::string_view(key) == "checked" && detail::url_encode(name).size() +
                    std::string_view("/rpc?v=5&type=info&arg[]=").size() > aur_rpc::Options{}.max_path_bytes) continue;
                if (value.is_number_unsigned() && value.get<unsigned long long>() <=
                    static_cast<unsigned long long>(std::numeric_limits<long long>::max()))
                    values[name] = static_cast<long long>(value.get<unsigned long long>());
                else if (!value.is_number_unsigned() && value.is_number_integer() && value.get<long long>() >= 0)
                    values[name] = value.get<long long>();
            }
            return values;
        };
        auto checked = timestamps("checked");
        auto search_checked = timestamps("search_checked");
        auto search_broad = timestamps("search_broad");
        std::set<std::string> rejected;
        bool unidentified = false;
        const auto accept = [&](const std::string& name, json& package) {
            try {
                const auto identity = package.find("Name");
                if (rejected.contains(name) || !package.is_object() || identity == package.end() ||
                    !identity->is_string() || identity->get_ref<const std::string&>() != name || name.empty())
                    throw source_error("invalid cached AUR identity");
                // Legacy complete catalogs encoded missing versions as empty
                // strings. They remain name-only records, not verified info.
                const auto version = package.find("Version");
                if (version == package.end()) checked.erase(name);
                else if (version->is_string() && version->get_ref<const std::string&>().empty()) {
                    package.erase(version);
                    checked.erase(name);
                }
                aur_rpc::validate_metadata(package);
                if (!packages.emplace(name, std::move(package)).second)
                    throw source_error("duplicate cached AUR package");
            } catch (const std::exception&) {
                packages.erase(name);
                checked.erase(name);
                rejected.insert(name);
            }
        };
        if (data["packages"].is_object()) {
            for (auto& [name, package] : data["packages"].items()) accept(name, package);
        } else {
            for (auto& package : data["packages"]) {
                const auto name = package.is_object() ? package.find("Name") : package.end();
                if (!package.is_object() || name == package.end() || !name->is_string()) {
                    unidentified = true;
                    continue;
                }
                const auto identity = name->get<std::string>();
                accept(identity, package);
            }
        }
        if (unidentified) checked.clear();
        if (unidentified || !rejected.empty()) search_checked.clear();
        bool complete = data.contains("search_index_complete") && data["search_index_complete"].is_boolean()
            && data["search_index_complete"].get<bool>();
        std::uint64_t signature = 0;
        if (const auto found = data.find("name_index"); found != data.end()) {
            if (found->is_number_unsigned()) signature = found->get<std::uint64_t>();
            if (!signature) complete = false;
        }
        if (!signature && (unidentified || !rejected.empty())) complete = false;
        g_aur_data = std::move(packages);
        g_checked = std::move(checked);
        g_search_checked = std::move(search_checked);
        g_search_broad = std::move(search_broad);
        g_search_index_complete = complete;
        g_names_signature = signature;
        if (g_search_index_complete && !g_names_signature) {
            try {
                std::vector<std::string> names;
                for (const auto& [name, package] : g_aur_data) { (void)package; names.push_back(name); }
                save_names(std::move(names));
                for (auto it = g_aur_data.begin(); it != g_aur_data.end();) {
                    if (!it->second.contains("Description") && it->second.value("Version", std::string{}).empty()) {
                        g_checked.erase(it->first);
                        it = g_aur_data.erase(it);
                    } else ++it;
                }
                save_to_disk();
            } catch (const std::exception& e) {
                std::cerr << "warning: cannot migrate AUR names: " << e.what() << '\n';
            }
        }
        return true;
    } catch (...) {}

    return false;
}
static void save_to_disk() {
    const auto path = get_cache_path();
    json data;
    data["search_index_complete"] = g_search_index_complete;
    if (g_names_signature) data["name_index"] = g_names_signature;
    data["search_checked"] = g_search_checked;
    data["search_broad"] = g_search_broad;
    data["packages"] = json::object();
    for (auto& [name, pkg] : g_aur_data) {
        data["packages"][name] = pkg;
    }
    data["checked"] = json::object();
    for (auto& [name, ts] : g_checked) {
        data["checked"][name] = ts;
    }

    try { atomic_file::write_private(path, data.dump()); }
    catch (const std::exception& error) {
        throw source_error("cannot write AUR cache: " + std::string(error.what()));
    }
}

static bool cache_is_stale() {
    auto path = get_cache_path();
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error) return true;
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error) return true;
    const auto now = std::filesystem::file_time_type::clock::now();
    // Clock rollback cannot make a cache trustworthy indefinitely. Compare
    // timestamps rather than subtracting a potentially extreme file time.
    return modified > now || modified <= now - kCheckTtl;
}

/// Incrementally update the cache by fetching only stale packages.
static void incremental_update() {
    // Collect packages that are stale (checked > 3 hours ago or never checked).
    std::vector<std::string> stale_names;
    const long long now = now_unix();
    for (auto& [name, ts] : g_checked) {
        if (!timestamp_is_recent(ts, now, kCheckTtl)) {
            stale_names.push_back(name);
        }
    }

    if (stale_names.empty()) return;  // Everything is fresh.

    // Status goes to stderr so it never mixes into names-only or JSON output.
    std::cerr << "==> Refreshing " << stale_names.size() << " stale AUR package(s)...\n";

    const auto result = aur_rpc::info(stale_names);
    apply_info(result);
    if (!result.failures.empty())
        std::cerr << "warning: AUR refresh incomplete; failed packages retain cached metadata\n";
}

/// Hydrate missing metadata in bounded batches instead of one request per hit.
static void fetch_metadata(const std::vector<bm25::RankedResult>& matches) {
    std::vector<std::string> missing;
    for (const auto& match : matches) {
        const auto cached = g_aur_data.find(match.label);
        if (cached == g_aur_data.end()) { missing.push_back(match.label); continue; }
        const auto version = cached->second.find("Version");
        if (!cached->second.contains("Description") || version == cached->second.end() ||
            !version->is_string() || version->get_ref<const std::string&>().empty()) missing.push_back(match.label);
    }
    if (missing.empty()) return;
    try {
        aur_rpc::Options options;
        options.timeout = std::chrono::seconds(5);
        options.attempts = 1; // Interactive search must not wait through retries.
        apply_info(aur_rpc::info(missing, options));
    } catch (const std::exception& e) {
        std::cerr << "warning: failed to save AUR search metadata: " << e.what() << '\n';
    }
}

// One successful token search supplies candidates for an AND query even when
// its words are nonadjacent. Prefer specific terms; try at most three when
// the server rejects a broad term. Ranking still applies the complete query.
static void discover_descriptions(const std::string& query) {
    std::vector<std::string> terms;
    for (const auto term : bm25::tokenize(query)) terms.emplace_back(term);
    for (auto& term : terms)
        for (auto& character : term)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    std::sort(terms.begin(), terms.end(), [](const auto& a, const auto& b) {
        return a.size() != b.size() ? a.size() > b.size() : a < b;
    });
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    const auto within = [](const std::map<std::string, long long>& times, const std::string& term,
                           std::chrono::seconds ttl) {
        const auto found = times.find(term);
        if (found == times.end()) return false;
        return timestamp_is_recent(found->second, now_unix(), ttl);
    };
    const auto persist = [] {
        try { save_to_disk(); }
        catch (const std::exception& e) {
            std::cerr << "warning: cannot save AUR search metadata: " << e.what() << '\n';
        }
    };
    unsigned int attempts = 0;
    for (const auto& term : terms) {
        if (term.size() < 2 || term.size() > 128) continue;
        if (within(g_search_broad, term, kBroadTermTtl)) continue;
        if (within(g_search_checked, term, kCheckTtl)) return;
        if (!g_search_attempted.insert(term).second) continue;
        try {
            aur_rpc::Options options;
            options.timeout = std::chrono::seconds(5);
            options.attempts = 1;
            const auto data = aur_rpc::get("/rpc?v=5&type=search&by=name-desc&arg=" +
                                            detail::url_encode(term), options);
            if (data.value("type", std::string{}) == "error" ||
                !data.contains("results") || !data["results"].is_array() || data["results"].size() > 5000)
                throw source_error("invalid or overly broad search response");
            for (const auto& package : data["results"]) {
                if (!package.is_object() || !package.contains("Name") || !package["Name"].is_string() ||
                    !package.contains("Description") ||
                    (!package["Description"].is_null() && !package["Description"].is_string()))
                    throw source_error("invalid search package metadata");
            }
            for (const auto& package : data["results"]) {
                const auto name = package["Name"].get<std::string>();
                if (name.empty()) continue;
                // Search objects have fewer fields than info objects. Preserve
                // previously hydrated dependency metadata when refreshing them.
                auto& cached = g_aur_data[name];
                if (!cached.is_object()) cached = json::object();
                cached.update(package);
            }
            if (!data["results"].empty()) g_rank_index.reset();
            g_search_checked[term] = now_unix();
            persist();
            return;
        } catch (const aur_rpc::too_broad_error&) {
            // Reported once; later searches skip the request entirely.
            g_search_broad[term] = now_unix();
            persist();
            std::cerr << "warning: '" << term << "' is too broad for AUR description search; "
                      << "using package names and cached descriptions\n";
        } catch (const std::exception& e) {
            std::cerr << "warning: AUR description search unavailable for '" << term
                      << "': " << e.what() << "; using cached results\n";
        }
        if (++attempts == 3) break;
    }
}

// ─── Public API ──────────────────────────────────────────────────────

void init(bool force_refresh, InitMode mode) {
    if (g_initialized) return;

    // Load from disk first
    g_loaded_from_disk = load_from_disk();

    if (force_refresh) {
        // Full refresh: download AUR index (fast, single request).
        try {
            auto response = fetch_index();
            save_names(std::move(response.names));
            g_aur_data.clear();
            g_checked.clear();
            for (auto& [name, package] : response.metadata.items()) g_aur_data[name] = std::move(package);
            g_search_checked.clear();
            g_search_broad.clear();
            g_search_attempted.clear();
            g_search_index_complete = !g_names.empty();
            save_to_disk();
        } catch (const source_error& e) {
            std::cerr << "warning: failed to refresh AUR index: " << e.what() << "\n";
            if (!g_loaded_from_disk) {
                std::cerr << "warning: no cached data available\n";
            }
        }
    } else if (mode == InitMode::RefreshStale) {
        // Incremental update: only fetch stale packages via RPC.
        incremental_update();
    }

    g_initialized = true;
}

void shutdown() {
    g_aur_data.clear();
    g_names.clear();
    g_names_signature = 0;
    g_names_loaded = false;
    g_checked.clear();
    g_search_checked.clear();
    g_search_broad.clear();
    g_search_attempted.clear();
    g_rank_index.reset();
    g_initialized = g_loaded_from_disk = g_attempted_search_index = g_search_index_complete = false;
}

std::vector<std::string> get_all_names() {
    load_names();
    std::vector<std::string> names = g_names;
    names.reserve(names.size() + g_aur_data.size());
    for (auto& [name, _] : g_aur_data) {
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::erase_if(names, [](const auto& name) { return g_checked.contains(name) && !g_aur_data.contains(name); });
    return names;
}

std::optional<nlohmann::json> get(const std::string& name) {
    auto it = g_aur_data.find(name);
    if (it != g_aur_data.end()) return it->second;
    return std::nullopt;
}

// Provided names from AUR metadata without version constraints or sonames.
static std::vector<std::string> provided_names(const json& pkg) {
    std::vector<std::string> names;
    const auto provides = pkg.find("Provides");
    if (provides == pkg.end() || !provides->is_array()) return names;
    for (const auto& entry : *provides) {
        if (!entry.is_string()) continue;
        auto name = entry.get<std::string>();
        name = name.substr(0, name.find_first_of("=<>"));
        if (name.empty() || name.find(".so") != std::string::npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return std::isspace(c) || std::iscntrl(c); }))
            continue;
        names.push_back(std::move(name));
    }
    return names;
}

static unsigned long long timestamp(const json& package, const char* field) {
    const auto value = package.find(field);
    if (value == package.end()) return 0;
    if (value->is_number_unsigned()) return value->get<unsigned long long>();
    if (value->is_number_integer() && value->get<long long>() > 0)
        return static_cast<unsigned long long>(value->get<long long>());
    return 0;
}

// Metadata documents and the signature binding a persisted index to them,
// the name catalog generation and negative info answers.
static std::pair<std::vector<bm25::Index::Item>, std::uint64_t> rank_inputs() {
    std::vector<bm25::Index::Item> name_items;
    name_items.reserve(g_aur_data.size());
    for (const auto& [name, pkg] : g_aur_data) {
        const auto description = pkg.find("Description");
        // Provided names are indexed with the description so that searching
        // for a capability ("java-runtime") finds its implementations.
        auto text = description != pkg.end() && description->is_string() ? description->get<std::string>() : "";
        for (const auto& provided : provided_names(pkg)) (text += ' ') += provided;
        name_items.emplace_back(name, std::move(text));
    }
    std::string excluded;
    for (const auto& [name, timestamp] : g_checked) {
        (void)timestamp;
        if (!g_aur_data.contains(name)) excluded += name + '\n';
    }
    const auto signature = bm25::Index::fingerprint(name_items) ^ g_names_signature ^ names_signature(excluded);
    return {std::move(name_items), signature};
}
static std::filesystem::path rank_index_path() {
    return get_cache_path().parent_path() / "aur-search.index";
}

std::vector<SearchResult> search(const std::string& query, unsigned int limit, SortOrder order) {
    if (limit == 0 || bm25::tokenize(query).empty()) return {};
    // Decoding the persisted index does not depend on the metadata cache, so
    // overlap it with init(); its fingerprint is validated afterwards.
    std::future<std::optional<std::pair<bm25::Index, std::uint64_t>>> prefetched;
    if (!g_rank_index)
        prefetched = std::async(std::launch::async, [path = rank_index_path()] { return bm25::Index::load_any(path); });
    init(); // no-op when already initialized

    discover_descriptions(query);
    // A valid persisted index already covers the name catalog, so the
    // catalog is read only when the index must be (re)built.
    std::optional<std::uint64_t> tried_signature;
    if (prefetched.valid()) {
        auto loaded = prefetched.get();
        if (!g_rank_index && g_search_index_complete && g_names_signature) {
            tried_signature = rank_inputs().second;
            if (loaded && loaded->second == *tried_signature) g_rank_index = std::move(loaded->first);
        }
    }
    if (!g_rank_index) load_names();

    // A new installation has no checked packages for incremental_update().
    // Bootstrap lazily so ordinary non-search commands do not download the index.
    if (!g_search_index_complete && !g_attempted_search_index) {
        g_attempted_search_index = true;
        try {
            auto index = fetch_index();
            if (index.names.empty()) throw source_error("AUR search index is empty");
            save_names(std::move(index.names));
            for (auto& [name, pkg] : index.metadata.items()) {
                if (!g_aur_data.contains(name)) g_aur_data[name] = std::move(pkg);
            }
            g_search_index_complete = true;
            save_to_disk();
        } catch (const std::exception& e) {
            std::cerr << "warning: AUR search index unavailable: " << e.what() << '\n';
        }
    }

    // Phase 1: rank names and already-cached descriptions without network I/O.
    if (!g_rank_index) {
        auto [name_items, signature] = rank_inputs();
        const auto index_path = rank_index_path();
        if (signature != tried_signature) g_rank_index = bm25::Index::load(index_path, signature);
        if (!g_rank_index) {
            // Merge sorted metadata with the compact catalog only when the
            // persisted index is missing or stale, never on ordinary startup.
            std::vector<bm25::Index::Item> documents;
            documents.reserve(g_names.size() + name_items.size());
            auto metadata = name_items.begin();
            for (const auto& name : g_names) {
                if (g_checked.contains(name) && !g_aur_data.contains(name)) continue;
                while (metadata != name_items.end() && metadata->first < name)
                    documents.push_back(std::move(*metadata++));
                if (metadata != name_items.end() && metadata->first == name)
                    documents.push_back(std::move(*metadata++));
                else documents.emplace_back(name, "");
            }
            while (metadata != name_items.end()) documents.push_back(std::move(*metadata++));
            g_rank_index.emplace(documents);
            g_rank_index->save(index_path, signature);
        }
    }
    auto bm25_results = g_rank_index->search(query, order == SortOrder::Relevance
        ? limit : std::numeric_limits<unsigned int>::max());

    if (bm25_results.empty()) return {};

    fetch_metadata(bm25_results);

    std::string normalized = query;
    for (auto& c : normalized) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string exact_name;
    for (const auto& match : bm25_results) {
        std::string name = match.label;
        for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (name == normalized) { exact_name = match.label; break; }
    }

    // Phase 2: Fetch descriptions for ranked results.
    std::vector<SearchResult> results;
    results.reserve(bm25_results.size());

    const auto unavailable_metadata = json::object();
    for (auto& br : bm25_results) {
        auto it = g_aur_data.find(br.label);
        if (it == g_aur_data.end() && g_checked.contains(br.label)) continue;

        // A catalog name remains useful offline even when its metadata could
        // not be hydrated. Successful negative info answers still remove it.
        const auto& pkg = it == g_aur_data.end() ? unavailable_metadata : it->second;
        SearchResult sr{};
        sr.name = br.label;
        sr.version = pkg.value("Version", std::string{});
        sr.pkgname = pkg.value("Name", br.label);

        if (pkg.contains("Description") && pkg["Description"].is_string())
            sr.desc = pkg["Description"].get<std::string>();

        sr.numvotes = pkg.value("NumVotes", 0u);
        sr.popularity = pkg.contains("Popularity") && pkg["Popularity"].is_number()
                        ? pkg["Popularity"].get<double>() : 0.0;
        sr.outofdate_ts = timestamp(pkg, "OutOfDate");
        sr.last_modified = timestamp(pkg, "LastModified");
        sr.relevance_score = br.score;
        sr.provides = provided_names(pkg);
        results.push_back(sr);
    }

    // Sort based on requested order
    switch (order) {
        case SortOrder::Relevance:
            std::sort(results.begin(), results.end(),
                      [&](const SearchResult& a, const SearchResult& b) {
                          if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                          if (a.relevance_score != b.relevance_score)
                              return a.relevance_score > b.relevance_score;
                          if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
                          return a.name < b.name;
                      });
            break;
        case SortOrder::Votes:
            std::sort(results.begin(), results.end(), [&](const SearchResult& a, const SearchResult& b) {
                if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
                if (a.relevance_score != b.relevance_score) return a.relevance_score > b.relevance_score;
                return a.name < b.name;
            });
            break;
        case SortOrder::Updated:
            std::sort(results.begin(), results.end(),
                      [&](const SearchResult& a, const SearchResult& b) {
                          if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                          if (a.last_modified != b.last_modified) return a.last_modified > b.last_modified;
                          if (a.relevance_score != b.relevance_score) return a.relevance_score > b.relevance_score;
                          return a.name < b.name;
                      });
            break;
        case SortOrder::Popular:
            std::sort(results.begin(), results.end(),
                      [&](const SearchResult& a, const SearchResult& b) {
                          if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                          if (a.popularity != b.popularity) return a.popularity > b.popularity;
                          if (a.relevance_score != b.relevance_score) return a.relevance_score > b.relevance_score;
                          if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
                          return a.name < b.name;
                      });
            break;
    }

    if (results.size() > limit) results.resize(limit);
    return results;
}

bool has(const std::string& name) {
    if (g_aur_data.contains(name)) return true;
    if (g_checked.contains(name)) return false;
    load_names();
    return std::binary_search(g_names.begin(), g_names.end(), name);
}

bool is_fresh() {
    return g_loaded_from_disk && !cache_is_stale();
}

void apply_info(const aur_rpc::InfoResult& result) {
    if (result.checked.empty()) return;
    g_rank_index.reset();
    const auto now = now_unix();
    for (const auto& name : result.checked) {
        g_aur_data.erase(name);
        g_checked[name] = now;
    }
    for (const auto& package : result.packages)
        g_aur_data[package.at("Name").get<std::string>()] = package;
    try {
        save_to_disk();
        g_loaded_from_disk = true;
    } catch (const std::exception& e) {
        // The remote answer is still usable for this process. Persistence is
        // an optimization; a later process can retry checks absent from disk.
        std::cerr << "warning: cannot save AUR info metadata: " << e.what() << '\n';
    }
}

void merge_results(const nlohmann::json& results) {
    if (!results.is_array()) return;
    g_rank_index.reset();
    for (const auto& pkg : results) {
        const auto name = pkg.value("Name", std::string{});
        if (!name.empty()) g_aur_data[name] = pkg;
    }
    save_to_disk();
    g_loaded_from_disk = true;
}

void note_checked(const std::vector<std::string>& names) {
    if (!names.empty()) g_rank_index.reset(); // new negative answers exclude catalog names
    const long long now = now_unix();
    for (const auto& name : names) g_checked[name] = now;
    save_to_disk();
}

bool checked_recently(const std::string& name) {
    auto it = g_checked.find(name);
    if (it == g_checked.end()) return false;
    return timestamp_is_recent(it->second, now_unix(), kCheckTtl);
}

OutOfDateInfo check_ootd(const std::string& pkgname, const std::string& local_version) {
    OutOfDateInfo info{};
    info.is_out_of_date = false;
    info.outofdate_ts = 0;

    auto it = g_aur_data.find(pkgname);
    if (it == g_aur_data.end()) return info;  // Not in AUR

    const auto& pkg = it->second;
    info.outofdate_ts = timestamp(pkg, "OutOfDate");
    const auto version = pkg.find("Version");
    if (version == pkg.end() || !version->is_string()) return info;
    info.aur_version = version->get<std::string>();
    // An unhydrated catalog name is not evidence of an available version.
    if (info.aur_version.empty()) return info;
    info.is_out_of_date = alpm::vercmp(local_version, info.aur_version) < 0;

    return info;
}

std::filesystem::path cache_path() {
    return get_cache_path();
}

void refresh() {
    shutdown();
    init(true);
}

namespace {

using namespace std::filesystem;

/// Calculate age in days for a file/directory.
static unsigned int age_in_days(const path& p) {
    std::error_code ec;
    const auto modified = last_write_time(p, ec);
    if (ec) return 0;
    // Stay on the filesystem clock: its epoch differs from the system clock's.
    const auto age = file_time_type::clock::now() - modified;
    if (age <= file_time_type::duration::zero()) return 0;
    return static_cast<unsigned int>(std::chrono::duration_cast<std::chrono::days>(age).count());
}

/// Estimate size of a directory recursively.
static std::uint64_t dir_size(const path& p) {
    std::uint64_t total = 0;
    std::error_code ec;
    recursive_directory_iterator it(p, directory_options::skip_permission_denied, ec), end;
    while (!ec && it != end) {
        const auto& entry = *it;
        if (is_regular_file(entry.symlink_status(ec)) && !ec) {
            const auto size = entry.file_size(ec);
            if (!ec) total += size;
        }
        ec.clear();
        it.increment(ec);
    }
    return total;
}

} // anonymous

CleanupStats cleanup_sources_and_logs(unsigned int max_age_days) {
    CleanupStats stats{};
    const path cache_base = get_cache_path().parent_path();
    const auto clean = [&](const path& directory, std::uint64_t& removed) {
        std::error_code ec;
        // Never traverse a replacement symlink to a directory outside this
        // cache, or treat a link's target contents as bytes being reclaimed.
        if (!is_directory(symlink_status(directory, ec)) || ec) return;
        directory_iterator it(directory, directory_options::skip_permission_denied, ec), end;
        while (!ec && it != end) {
            const auto& entry = *it;
            if (is_directory(entry.symlink_status(ec)) && !ec &&
                age_in_days(entry.path()) > max_age_days) {
                const auto bytes = dir_size(entry.path());
                const auto count = remove_all(entry.path(), ec);
                if (!ec && count != 0) {
                    ++removed;
                    stats.bytes_freed += bytes;
                }
            }
            ec.clear();
            it.increment(ec);
        }
    };
    clean(cache_base / "aur", stats.sources_removed);
    clean(cache_base / "logs", stats.logs_removed);
    return stats;
}

} // namespace pacmkr::aur_cache
