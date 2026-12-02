#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/bm25_search.h"
#include <future>
#include "pacmkr/app/terminal.h"

#include <zlib.h>
#include <map>
#include <json.hpp>
#include <sstream>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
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
        throw source_error("Failed to fetch AUR index (HTTP " + std::to_string(res.status) + ")");
    }

    // Decompress gzipped content
    z_stream strm{};
    strm.avail_in = static_cast<unsigned int>(res.body.size());
    strm.next_in = reinterpret_cast<Bytef*>(res.body.data());

    // WBIT 31 = auto-detect zlib or gzip format
    if (inflateInit2(&strm, 31 + 16) != Z_OK) {
        throw source_error("Failed to initialize gzip decompression");
    }

    std::string decompressed;
    char buf[65536];
    strm.avail_out = sizeof(buf);
    strm.next_out = reinterpret_cast<Bytef*>(buf);

    for (;;) {
        int ret = inflate(&strm, Z_SYNC_FLUSH);
        size_t have = sizeof(buf) - strm.avail_out;
        decompressed.append(buf, have);
        if (decompressed.size() > 16 * 1024 * 1024) {
            inflateEnd(&strm);
            throw source_error("AUR names exceed 16 MiB");
        }
        if (ret == Z_STREAM_END) break;
        if (ret != Z_OK) {
            inflateEnd(&strm);
            throw source_error("Gzip decompression failed");
        }
        strm.avail_out = sizeof(buf);
        strm.next_out = reinterpret_cast<Bytef*>(buf);
    }
    inflateEnd(&strm);

    // Parse index lines
    NameIndex result;
    std::istringstream stream(decompressed);
    std::string line;
    while (std::getline(stream, line)) {
        // Skip empty lines and comments
        if (line.empty() || line[0] == '#') continue;

        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const auto end_name = line.find('\t');
        result.names.push_back(line.substr(0, end_name));

        // Parse tab-separated fields
        size_t pos = 0;
        std::string name, version;
        unsigned int votes = 0;
        double popularity = 0.0;
        unsigned long long outofdate = 0;

        // Name
        size_t tab = line.find('\t', pos);
        if (tab == std::string::npos) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            continue;
        }
        name = line.substr(pos, tab - pos);
        pos = tab + 1;

        // Version
        tab = line.find('\t', pos);
        if (tab == std::string::npos) continue;
        version = line.substr(pos, tab - pos);
        pos = tab + 1;

        // NumVotes
        tab = line.find('\t', pos);
        if (tab == std::string::npos) continue;
        try { votes = std::stoul(line.substr(pos, tab - pos)); } catch (...) {}
        pos = tab + 1;

        // Popularity
        tab = line.find('\t', pos);
        if (tab == std::string::npos) continue;
        try { popularity = std::stod(line.substr(pos, tab - pos)); } catch (...) {}
        pos = tab + 1;

        // OutOfDate
        tab = line.find('\t', pos);
        if (tab == std::string::npos) continue;
        try { outofdate = std::stoull(line.substr(pos, tab - pos)); } catch (...) {}
        pos = tab + 1;
        // Maintainer (pos to end) — not stored in index cache

        // Build JSON object
        json pkg = json::object();
        pkg["Name"] = name;
        pkg["Version"] = version;
        pkg["NumVotes"] = votes;
        pkg["Popularity"] = popularity;
        pkg["OutOfDate"] = outofdate;
        result.metadata[name] = std::move(pkg);
    }

    return result;
}

/// Simple Arch Linux version comparison.
static int ver_cmp(const std::string& a, const std::string& b) {
    auto lower = [](std::string s) -> std::string {
        std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        return s;
    };

    std::string la = lower(a), lb = lower(b);

    // Arch keyword ordering
    static const char* keywords[] = {"", "pre", "c", "rc", "a", "b", "ssl", "rel"};
    auto kw_pos = [&](const std::string& s) -> int {
        for (int i = 0; i < static_cast<int>(sizeof(keywords)/sizeof(keywords[0])); ++i) {
            if (keywords[i] == s) return i;
        }
        return -1;
    };

    int ai = kw_pos(la), bi = kw_pos(lb);
    if (ai >= 0 && bi >= 0) return (ai < bi ? -1 : (ai > bi ? 1 : 0));
    if (ai >= 0) return -1;
    if (bi >= 0) return 1;

    // Numeric comparison for alpha segments containing digits
    auto a_num = la.find_first_of("0123456789");
    auto b_num = lb.find_first_of("0123456789");
    if (a_num != std::string::npos && b_num != std::string::npos) {
        unsigned long long an = std::stoull(la.substr(a_num));
        unsigned long long bn = std::stoull(lb.substr(b_num));
        if (an != bn) return (an < bn ? -1 : 1);
    }

    return la.compare(lb);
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
    std::filesystem::create_directories(destination.parent_path());
    const auto temporary = destination.string() + ".tmp-" + std::to_string(getpid());
    try {
        std::ofstream output(temporary, std::ios::binary);
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        if (!output) throw source_error("cannot write AUR names");
        output.close();
        std::filesystem::rename(temporary, destination);
    } catch (...) {
        std::error_code error;
        std::filesystem::remove(temporary, error);
        throw;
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
        if (std::filesystem::file_size(path) > 16 * 1024 * 1024) throw source_error("oversized AUR names");
        std::ifstream input(path, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(input), {}};
        if (!input || names_signature(text) != g_names_signature || text.empty() || text.back() != '\n')
            throw source_error("invalid AUR names");
        std::istringstream lines(text);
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
    if (!std::filesystem::exists(path)) return false;

    std::ifstream file(path);
    if (!file) return false;

    try {
        json data = json::parse(file);
        g_search_index_complete = data.value("search_index_complete", false);
        if (data.contains("name_index")) {
            const auto& signature = data["name_index"];
            if (signature.is_number_unsigned() && signature.get<std::uint64_t>() != 0)
                g_names_signature = signature.get<std::uint64_t>();
            else g_search_index_complete = false;
        }
        if (data.contains("search_checked") && data["search_checked"].is_object()) {
            for (const auto& [term, timestamp] : data["search_checked"].items())
                if (timestamp.is_number_integer()) g_search_checked[term] = timestamp.get<long long>();
        }
        if (data.contains("search_broad") && data["search_broad"].is_object()) {
            for (const auto& [term, timestamp] : data["search_broad"].items())
                if (timestamp.is_number_integer()) g_search_broad[term] = timestamp.get<long long>();
        }
        if (data.contains("checked") && data["checked"].is_object()) {
            for (auto& [name, ts] : data["checked"].items()) {
                if (ts.is_number()) g_checked[name] = ts.get<long long>();
            }
        }
        if (data.contains("packages")) {
            if (data["packages"].is_array()) {
                // Old format: array of package objects
                for (auto& pkg : data["packages"]) {
                    if (pkg.contains("Name")) {
                        std::string name = pkg["Name"].get<std::string>();
                        g_aur_data[name] = std::move(pkg);
                    }
                }
            } else if (data["packages"].is_object()) {
                // New format: object keyed by package name
                for (auto& [name, pkg] : data["packages"].items()) {
                    if (pkg.contains("Name")) {
                        g_aur_data[name] = std::move(pkg);
                    }
                }
            }
            if (g_search_index_complete && !g_names_signature) {
                try {
                    std::vector<std::string> names;
                    for (const auto& [name, package] : g_aur_data) { (void)package; names.push_back(name); }
                    save_names(std::move(names));
                    for (auto it = g_aur_data.begin(); it != g_aur_data.end();) {
                        if (!it->second.contains("Description") && it->second.value("Version", std::string{}).empty())
                            it = g_aur_data.erase(it);
                        else ++it;
                    }
                    save_to_disk();
                } catch (const std::exception& e) {
                    std::cerr << "warning: cannot migrate AUR names: " << e.what() << '\n';
                }
            }
            return true;
        }
    } catch (...) {}

    return false;
}
static void save_to_disk() {
    g_rank_index.reset();
    auto path = get_cache_path();
    std::filesystem::create_directories(path.parent_path());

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

    const auto temporary = path.string() + ".tmp-" + std::to_string(getpid());
    try {
        std::ofstream file(temporary, std::ios::trunc);
        file << data.dump();
        file.flush();
        if (!file) throw source_error("cannot write AUR cache");
        file.close();
        std::filesystem::rename(temporary, path);
    } catch (...) {
        std::error_code error;
        std::filesystem::remove(temporary, error);
        throw;
    }
}

static bool cache_is_stale() {
    auto path = get_cache_path();
    if (!std::filesystem::exists(path)) return true;

    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error) return true;
    return std::filesystem::file_time_type::clock::now() - modified > kCheckTtl;
}

/// Incrementally update the cache by fetching only stale packages.
static void incremental_update() {
    // Collect packages that are stale (checked > 3 hours ago or never checked).
    std::vector<std::string> stale_names;
    const long long now = now_unix();
    const long long ttl_seconds =
        std::chrono::duration_cast<std::chrono::seconds>(kCheckTtl).count();
    for (auto& [name, ts] : g_checked) {
        if (now - ts > ttl_seconds) {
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
        if (!g_aur_data.contains(match.label) || !g_aur_data.at(match.label).contains("Description")) missing.push_back(match.label);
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
        const auto age = now_unix() - found->second;
        return age >= 0 && age < ttl.count();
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
            g_rank_index.reset();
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

void init(bool force_refresh) {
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
    } else {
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
    auto bm25_results = g_rank_index->search(query, limit);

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
        sr.outofdate_ts = pkg.contains("OutOfDate") && pkg["OutOfDate"].is_number_unsigned()
            ? pkg["OutOfDate"].get<unsigned long long>() : 0ULL;
        sr.relevance_score = br.score;
        sr.provides = provided_names(pkg);
        results.push_back(sr);
    }

    // Sort based on requested order
    switch (order) {
        case SortOrder::Votes:
            std::sort(results.begin(), results.end(),
                      [&](const SearchResult& a, const SearchResult& b) {
                          if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                          if (a.relevance_score != b.relevance_score)
                              return a.relevance_score > b.relevance_score;
                          if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
                          return a.name < b.name;
                      });
            break;
        case SortOrder::Updated:
            std::sort(results.begin(), results.end(),
                      [&](const SearchResult& a, const SearchResult& b) {
                          if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                          if (a.relevance_score != b.relevance_score)
                              return a.relevance_score > b.relevance_score;
                          if (a.outofdate_ts == 0 && b.outofdate_ts == 0) return a.name < b.name;
                          if (a.outofdate_ts == 0) return false;
                          if (b.outofdate_ts == 0) return true;
                          return a.outofdate_ts > b.outofdate_ts;
                      });
            break;
        case SortOrder::Popular:
            std::sort(results.begin(), results.end(),
                      [&](const SearchResult& a, const SearchResult& b) {
                          if ((a.name == exact_name) != (b.name == exact_name)) return a.name == exact_name;
                          if (a.relevance_score != b.relevance_score)
                              return a.relevance_score > b.relevance_score;
                          if (a.popularity != b.popularity)
                              return a.popularity > b.popularity;
                          if (a.numvotes != b.numvotes) return a.numvotes > b.numvotes;
                          return a.name < b.name;
                      });
            break;
    }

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
    const auto now = now_unix();
    for (const auto& name : result.checked) {
        g_aur_data.erase(name);
        g_checked[name] = now;
    }
    for (const auto& package : result.packages)
        g_aur_data[package.at("Name").get<std::string>()] = package;
    save_to_disk();
    g_loaded_from_disk = true;
}

void merge_results(const nlohmann::json& results) {
    if (!results.is_array()) return;
    for (const auto& pkg : results) {
        const auto name = pkg.value("Name", std::string{});
        if (!name.empty()) g_aur_data[name] = pkg;
    }
    save_to_disk();
    g_loaded_from_disk = true;
}

void note_checked(const std::vector<std::string>& names) {
    const long long now = now_unix();
    for (const auto& name : names) g_checked[name] = now;
    save_to_disk();
}

bool checked_recently(const std::string& name) {
    auto it = g_checked.find(name);
    if (it == g_checked.end()) return false;
    const auto age = std::chrono::seconds(now_unix() - it->second);
    return age >= std::chrono::seconds(0) && age < kCheckTtl;
}

OutOfDateInfo check_ootd(const std::string& pkgname, const std::string& local_version) {
    OutOfDateInfo info{};
    info.is_out_of_date = false;
    info.outofdate_ts = 0;

    auto it = g_aur_data.find(pkgname);
    if (it == g_aur_data.end()) return info;  // Not in AUR

    const auto& pkg = it->second;
    std::string aur_version = pkg.value("Version", "");
    info.aur_version = aur_version;
    info.outofdate_ts = pkg.value("OutOfDate", 0ULL);

    // Extract just the version part (without -rel)
    auto dash_pos = aur_version.find('-');
    if (dash_pos != std::string::npos) {
        aur_version = aur_version.substr(0, dash_pos);
    }

    // Compare versions (Arch Linux style)
    int cmp = ver_cmp(local_version, aur_version);
    info.is_out_of_date = (cmp < 0);  // local < aur means out of date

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
    for (const auto& entry : recursive_directory_iterator(p, directory_options::skip_permission_denied, ec)) {
        if (entry.is_regular_file()) {
            total += entry.file_size(ec);
        }
    }
    return total;
}

} // anonymous

CleanupStats cleanup_sources_and_logs(unsigned int max_age_days) {
    CleanupStats stats{};
    
    const path cache_base = get_cache_path().parent_path();
    
    // Clean AUR source directories
    const path aur_dir = cache_base / "aur";
    if (exists(aur_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(aur_dir)) {
            if (!entry.is_directory()) continue;
            
            unsigned int age = age_in_days(entry.path());
            if (age > max_age_days) {
                stats.bytes_freed += dir_size(entry.path());
                std::error_code ec;
                std::filesystem::remove_all(entry.path(), ec);
                if (!ec) {
                    stats.sources_removed++;
                }
            }
        }
    }
    
    // Clean build log directories
    const path logs_dir = cache_base / "logs";
    if (exists(logs_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(logs_dir)) {
            if (!entry.is_directory()) continue;
            
            unsigned int age = age_in_days(entry.path());
            if (age > max_age_days) {
                stats.bytes_freed += dir_size(entry.path());
                std::error_code ec;
                std::filesystem::remove_all(entry.path(), ec);
                if (!ec) {
                    stats.logs_removed++;
                }
            }
        }
    }
    
    return stats;
}

} // namespace pacmkr::aur_cache
