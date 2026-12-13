#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/backend/deps.h"
#include "pacmkr/core/error.h"

#include <httplib.h>
#include <alpm.h>
#include <atomic>
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>
#include <mutex>
#include <set>
#include <sys/wait.h>
#include <sys/resource.h>
#include <csignal>
#include <unistd.h>

namespace {
struct FileSizeLimit {
    rlimit previous{};
    struct sigaction previous_signal{};
    explicit FileSizeLimit(rlim_t bytes) {
        assert(getrlimit(RLIMIT_FSIZE, &previous) == 0 && previous.rlim_max >= bytes);
        struct sigaction ignore{};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        assert(sigaction(SIGXFSZ, &ignore, &previous_signal) == 0);
        auto limited = previous;
        limited.rlim_cur = bytes;
        assert(setrlimit(RLIMIT_FSIZE, &limited) == 0);
    }
    ~FileSizeLimit() {
        assert(setrlimit(RLIMIT_FSIZE, &previous) == 0);
        assert(sigaction(SIGXFSZ, &previous_signal, nullptr) == 0);
    }
};
std::vector<pacmkr::alpm::Package> foreign;
std::atomic<unsigned> version_comparisons{};
std::map<std::string, std::string> local, official;

void test_native_provides(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    const auto root = base / "oracle/root", db = base / "oracle/db", metadata = base / "oracle/metadata";
    fs::create_directories(root);
    fs::create_directories(db);
    fs::create_directories(metadata);
    std::ofstream(metadata / ".PKGINFO") <<
        "pkgname = native-oracle\npkgbase = native-oracle\npkgver = 1:2.3-4\n"
        "pkgdesc = provider contract oracle\nbuilddate = 1\nsize = 0\narch = any\n"
        "provides = virtual=2.1\nprovides = plain\nprovides = native-oracle=9\n";
    const auto archive = base / "oracle/package.pkg.tar";
    const auto pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execlp("bsdtar", "bsdtar", "-cf", archive.c_str(), "-C", metadata.c_str(), ".PKGINFO", static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{};
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    alpm_errno_t error{};
    auto* handle = alpm_initialize(root.c_str(), db.c_str(), &error);
    assert(handle);
    alpm_pkg_t* package{};
    assert(alpm_pkg_load(handle, archive.c_str(), 1, 0, &package) == 0);
    auto* list = alpm_list_add(nullptr, package);
    pacmkr::aur::AurPackageInfo info;
    info.name = "native-oracle";
    info.version = "1:2.3-4";
    info.provides = {"virtual=2.1", "plain", "native-oracle=9"};
    const auto compare = [&](const std::string& expression) {
        const bool expected = alpm_find_satisfier(list, expression.c_str()) != nullptr;
        const bool actual = pacmkr::deps::satisfies(info, expression);
        if (actual != expected) std::cerr << "native provider mismatch: " << expression << "\n";
        assert(actual == expected);
    };
    for (const auto* name : {"native-oracle", "virtual", "plain", "missing"}) {
        compare(name);
        for (const auto* op : {"=", "<", ">", "<=", ">="})
            for (const auto* version : {"0", "1.0", "2", "2.1", "2.1-1", "9", "1:2.3-4", "2:0"})
                compare(std::string(name) + op + version);
    }
    alpm_list_free(list);
    alpm_pkg_free(package);
    alpm_release(handle);
}
}

// Only the package database is stubbed. Exercise the production resolver,
// RPC transport, parsers and on-disk cache against an isolated HTTP fixture.
namespace pacmkr::alpm {
std::optional<std::string> local_satisfier(const std::string& value) {
    return local.contains(value) ? std::optional(local.at(value)) : std::nullopt;
}
std::optional<std::string> sync_satisfier(const std::string& value) {
    return official.contains(value) ? std::optional(official.at(value)) : std::nullopt;
}
std::optional<Package> get_sync_package(const std::string&) { return {}; }
std::vector<Package> search_sync(const std::string&) { return {}; }
std::vector<Package> get_foreign_packages() { return foreign; }
int vercmp(const std::string& a, const std::string& b) {
    ++version_comparisons;
    return alpm_pkg_vercmp(a.c_str(), b.c_str());
}
}

int main() {
    using namespace pacmkr;
    using json = nlohmann::json;
    char pattern[] = "/tmp/pacmkr-resolver-XXXXXX";
    const auto directory = mkdtemp(pattern);
    assert(directory);
    assert(setenv("XDG_CACHE_HOME", directory, 1) == 0);
    assert(setenv("XDG_STATE_HOME", directory, 1) == 0);
    test_native_provides(directory);
    std::mutex fixture_mutex;
    bool catalog_active = false;
    json catalog = json::object();
    std::map<std::string, std::vector<std::string>> provider_catalog;
    httplib::Server server;
    std::atomic<bool> fail_all{}, fail_child{}, fail_last{}, fail_search{};
    std::atomic<unsigned int> info_requests{}, provider_requests{};
    std::vector<std::vector<std::string>> info_batches;
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        std::scoped_lock lock(fixture_mutex);
        if (request.get_param_value("type") == "search") {
            ++provider_requests;
            if (fail_search) { response.status = 400; return; }
            json results = json::array();
            if (catalog_active)
                for (const auto& name : provider_catalog[request.get_param_value("arg")])
                    results.push_back({{"Name", name}, {"PackageBase", "not-a-package"}, {"NumVotes", 0}});
            response.set_content(json{{"type", "search"}, {"results", results}}.dump(), "application/json");
            return;
        }
        ++info_requests;
        const auto first = request.get_param_value("arg[]");
        bool contains_last = false;
        std::vector<std::string> requested;
        for (std::size_t i = 0; i < request.get_param_value_count("arg[]"); ++i) {
            const auto name = request.get_param_value("arg[]", i);
            requested.push_back(name);
            if (name == "pkg150") contains_last = true;
        }
        info_batches.push_back(std::move(requested));
        if (fail_all || (fail_child && first == "child") || (fail_last && contains_last)) {
            response.status = 400; // Permanent HTTP failure must fail without retries.
            return;
        }
        json results = json::array();
        for (std::size_t i = 0; i < request.get_param_value_count("arg[]"); ++i) {
            const auto name = request.get_param_value("arg[]", i);
            if (catalog_active) {
                if (catalog.contains(name)) results.push_back(catalog.at(name));
                continue;
            }
            if (name == "missing") continue;
            json package{{"Name", name}, {"PackageBase", name}, {"Version", "2-1"}, {"Description", "fixture"}};
            if (name == "root") package["Depends"] = json::array({"child"});
            results.push_back(std::move(package));
        }
        response.set_content(json{{"type", "multiinfo"}, {"results", results}}.dump(), "application/json");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    assert(setenv("PACMKR_AUR_ORIGIN", origin.c_str(), 1) == 0);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    const auto must_fail = [&](const auto& action) {
        bool failed = false;
        try { action(); }
        catch (const error&) { failed = true; }
        assert(failed);
    };
    fail_all = true;
    must_fail([&] { (void)deps::resolve({"root"}); });
    assert(provider_requests == 0); // Transport errors are not missing packages.
    fail_all = false;
    fail_child = true;
    must_fail([&] { (void)deps::resolve({"root"}); });
    fail_child = false;
    assert((deps::resolve({"root"}).build_order == std::vector<std::string>{"child", "root"}));
    must_fail([&] { (void)deps::resolve({"missing"}); });
    assert(provider_requests == 1); // Successful negative answers may query providers.

    const auto package = [](std::string name, std::string version = "1-1",
                            std::vector<std::string> depends = {}, std::vector<std::string> provides = {},
                            std::string base = "") {
        return json{{"Name", name}, {"PackageBase", base.empty() ? name : base}, {"Version", version},
                    {"Depends", depends}, {"Provides", provides}};
    };
    const auto scenario = [&](std::vector<json> packages,
                              std::map<std::string, std::vector<std::string>> providers = {}) {
        std::scoped_lock lock(fixture_mutex);
        catalog_active = true;
        catalog = json::object();
        for (const auto& value : packages) catalog[value.at("Name").get<std::string>()] = value;
        provider_catalog = std::move(providers);
        local.clear();
        official.clear();
    };
    const auto fails_with = [&](const auto& action, const std::string& message) {
        bool rejected = false;
        try { action(); }
        catch (const error& e) {
            rejected = true;
            if (std::string(e.what()).find(message) == std::string::npos) std::cerr << e.what() << "\n";
            assert(std::string(e.what()).find(message) != std::string::npos);
        }
        assert(rejected);
    };
    const auto app = package("app", "1", {"virtual>=2"});
    const auto old = package("old", "900", {}, {"virtual=1.9"});
    const auto plain = package("plain", "900", {}, {"virtual"});
    const auto modern = package("modern", "900", {}, {"virtual=2.5"}, "shared-base");
    const auto alternative = package("alternative", "900", {}, {"virtual=3.5"}, "other-base");
    scenario({app, old, plain, modern}, {{"virtual", {"old", "plain", "modern"}}});
    const auto virtual_plan = deps::resolve({"app"});
    assert(virtual_plan.providers.at("virtual") == "modern");
    assert(virtual_plan.nodes.size() == 2 && !virtual_plan.nodes.contains("shared-base"));
    assert(virtual_plan.nodes.at("app").aur_deps == std::vector<std::string>{"modern"});
    assert(virtual_plan.build_order.front() == "modern" && virtual_plan.targets.at("app") == "app");
    scenario({app, old, plain}, {{"virtual", {"old", "plain"}}});
    fails_with([&] { (void)deps::resolve({"app"}); }, "virtual>=2");
    fail_search = true;
    fails_with([&] { (void)deps::resolve({"app"}); }, "cannot query providers");
    fail_search = false;

    scenario({app, modern, alternative, old}, {{"virtual", {"modern", "alternative", "old"}}});
    fails_with([&] { (void)deps::resolve({"app"}); }, "--provider virtual=PACKAGE");
    const auto prior_searches = provider_requests.load();
    assert(deps::resolve({"app", "modern"}).providers.at("virtual") == "modern");
    assert(provider_requests == prior_searches); // The user already requested a valid provider.
    {
        std::scoped_lock lock(fixture_mutex);
        catalog["virtual"] = package("virtual", "2");
    }
    local["virtual>=2"] = "installed-other";
    assert(deps::resolve({"app", "modern"}).providers.at("virtual") == "modern");
    assert(provider_requests == prior_searches);
    local.clear();
    {
        std::scoped_lock lock(fixture_mutex);
        catalog.erase("virtual");
    }
    deps::ProviderPolicy explicit_choice;
    explicit_choice.choices["virtual"] = "alternative";
    const auto searches = provider_requests.load();
    assert(deps::resolve({"app"}, true, true, false, explicit_choice).providers.at("virtual") == "alternative");
    assert(provider_requests == searches); // An explicit selection needs no search request.
    explicit_choice.choices["virtual"] = "old";
    fails_with([&] { (void)deps::resolve({"app"}, true, true, false, explicit_choice); }, "does not satisfy");
    explicit_choice.choices["virtual"] = "absent";
    fails_with([&] { (void)deps::resolve({"app"}, true, true, false, explicit_choice); }, "selected provider");
    unsigned int prompts{};
    deps::ProviderPolicy interactive;
    interactive.select = [&](const std::string& expression, const std::vector<aur::AurPackageInfo>& valid) {
        ++prompts;
        assert(expression == "virtual>=2" && valid.size() == 2);
        return "alternative";
    };
    assert(deps::resolve({"app"}, true, true, false, interactive).providers.at("virtual") == "alternative");
    assert(prompts == 1);
    interactive.select = [](const auto&, const auto&) { return "not-a-candidate"; };
    fails_with([&] { (void)deps::resolve({"app"}, true, true, false, interactive); }, "not a valid candidate");

    // Late constraints narrow an ambiguous dependency without prompting.
    scenario({package("app", "1", {"virtual>=2", "level1"}), package("level1", "1", {"level2"}),
              package("level2", "1", {"virtual<3"}), modern, alternative},
             {{"virtual", {"modern", "alternative"}}});
    interactive.select = [](const auto&, const auto&) -> std::string {
        assert(false && "reachable late constraints should disambiguate without a prompt");
        return {};
    };
    assert(deps::resolve({"app"}, true, true, false, interactive).providers.at("virtual") == "modern");
    scenario({package("left", "1", {"virtual>=3"}), package("right", "1", {"virtual<3"}),
              modern, alternative}, {{"virtual", {"modern", "alternative"}}});
    const auto coexist = deps::resolve({"left", "right"});
    assert(coexist.providers.at("virtual>=3") == "alternative");
    assert(coexist.providers.at("virtual<3") == "modern");
    assert(!coexist.providers.contains("virtual"));
    assert(coexist.nodes.at("left").aur_deps == std::vector<std::string>{"alternative"});
    assert(coexist.nodes.at("right").aur_deps == std::vector<std::string>{"modern"});
    deps::ProviderPolicy separate;
    separate.choices = {{"virtual<3", "modern"}, {"virtual>=3", "alternative"}};
    assert(deps::resolve({"left", "right"}, true, true, false, separate).nodes.size() == 4);
    separate.choices["virtual"] = "alternative"; // A specific choice overrides the default.
    assert(deps::resolve({"left", "right"}, true, true, false, separate).nodes.size() == 4);
    separate.choices.erase("virtual<3");
    fails_with([&] { (void)deps::resolve({"left", "right"}, true, true, false, separate); }, "selected provider");
    auto old_conflicting = modern;
    old_conflicting["Conflicts"] = {"virtual>=3"};
    scenario({package("left", "1", {"virtual>=3"}), package("right", "1", {"virtual<3"}),
              old_conflicting, alternative}, {{"virtual", {"modern", "alternative"}}});
    fails_with([&] { (void)deps::resolve({"left", "right"}); }, "choose compatible providers");

    // A literal root can coexist with another package supplying a newer
    // virtual version; this must not try to install two versions of the root.
    scenario({package("virtual", "1"), package("app", "1", {"virtual>=3"}), alternative},
             {{"virtual", {"alternative"}}});
    const auto literal_root = deps::resolve({"virtual", "app"});
    assert(literal_root.targets.at("virtual") == "virtual");
    assert(literal_root.providers.at("virtual>=3") == "alternative");
    assert(literal_root.nodes.size() == 3);
    const auto before_constrained_roots = provider_requests.load();
    const auto constrained_roots = deps::resolve({"virtual=1", "app>=1", "virtual=1", "alternative>=1"});
    assert(constrained_roots.targets.at("virtual=1") == "virtual");
    assert(constrained_roots.targets.at("app>=1") == "app");
    assert(constrained_roots.targets.at("alternative>=1") == "alternative");
    assert(constrained_roots.providers.at("virtual>=3") == "alternative");
    assert(constrained_roots.nodes.size() == 3 && constrained_roots.build_order.size() == 3);
    assert(constrained_roots.nodes.at("app").aur_deps == std::vector<std::string>{"alternative"});
    assert(provider_requests == before_constrained_roots); // requested provider already suffices
    // The capability index includes hydrated transitive packages, but only
    // requested roots receive root-provider preference. Repeated provisions
    // must not duplicate a candidate or create an ambiguity.
    auto repeated_modern = modern;
    repeated_modern["Provides"].push_back("virtual=2.5");
    scenario({package("app", "1", {"helper", "virtual>=2"}),
              package("helper", "1", {"alternative"}), repeated_modern, alternative});
    const auto before_indexed_roots = provider_requests.load();
    const auto indexed_roots = deps::resolve({"app", "modern"});
    assert(indexed_roots.nodes.size() == 4 && indexed_roots.nodes.contains("alternative"));
    assert(indexed_roots.providers.at("virtual") == "modern");
    assert((indexed_roots.nodes.at("app").aur_deps == std::vector<std::string>{"helper", "modern"}));
    assert(provider_requests == before_indexed_roots);

    // A late version requirement replaces an exact-name candidate. Its
    // abandoned dependency subtree must not remain in the final build plan.
    auto replacing_app = package("app", "1", {"aux>=1", "level1"});
    replacing_app["Conflicts"] = {"legacy"}; // Hydrated but abandoned metadata is not a selected conflict.
    scenario({replacing_app, package("level1", "1", {"level2"}),
              package("level2", "1", {"aux>=2"}), package("aux", "1", {"legacy"}),
              package("aux-new", "2", {"fresh"}, {"aux=2"}), package("legacy"), package("fresh")},
             {{"aux", {"aux-new"}}});
    const auto replaced = deps::resolve({"app"});
    assert(replaced.providers.at("aux") == "aux-new");
    assert(!replaced.nodes.contains("aux") && !replaced.nodes.contains("legacy") && replaced.nodes.contains("fresh"));

    // Group internal split-package cycles only after resolving actual members.
    scenario({app, package("member-a", "1", {"member-b"}, {}, "split-base"),
              package("member-b", "1", {"member-a", "external"}, {"virtual=2"}, "split-base"),
              package("external")}, {{"virtual", {"member-b"}}});
    {
        std::scoped_lock lock(fixture_mutex);
        catalog["app"]["Depends"] = json::array({"member-a", "virtual>=2"});
    }
    const auto split = deps::resolve({"app"});
    assert(split.nodes.size() == 4 && split.parallel_groups.size() == 3);
    assert(split.build_order.front() == "external" && split.build_order.back() == "app");
    assert((split.build_order == std::vector<std::string>{"external", "member-a", "member-b", "app"}));
    assert((split.parallel_groups[1].packages == std::vector<std::string>{"member-a", "member-b"}));
    assert(split.providers.at("virtual") == "member-b");
    const auto root_provider = deps::resolve({"virtual>=2"});
    assert(root_provider.targets.at("virtual>=2") == "member-b");
    assert(!root_provider.nodes.contains("split-base"));
    scenario({app, package("member", "1", {"native>=3"}, {"virtual=2"}, "split-base"), package("native", "2")},
             {{"virtual", {"member"}}});
    fails_with([&] { (void)deps::resolve({"app"}); }, "native>=3");

    auto featureful = package("app");
    featureful["MakeDepends"] = {"maker>=2"};
    featureful["CheckDepends"] = {"checks>=2"};
    featureful["OptDepends"] = {"addon>=2: optional feature"};
    scenario({featureful, package("maker", "2"), package("checks", "1"), package("addon", "2")});
    assert(deps::resolve({"app"}, true, false).nodes.size() == 2);
    assert(deps::resolve({"app"}, false, false, true).nodes.contains("addon"));
    fails_with([&] { (void)deps::resolve({"app"}); }, "checks>=2");
    auto duplicate_native = package("a", "1", {"shared", "native>=2"});
    duplicate_native["MakeDepends"] = {"shared"};
    duplicate_native["CheckDepends"] = {"native>=2"};
    scenario({duplicate_native, package("b", "1", {"native>=2", "shared"})});
    local["shared"] = "installed-shared";
    official["native>=2"] = "repository-native";
    const auto summarized = deps::resolve({"b", "a"});
    assert(summarized.nodes.at("a").non_aur_deps.size() == 4 && summarized.nodes.at("b").non_aur_deps.size() == 2);
    assert(summarized.satisfied_deps.size() == 2);
    assert(summarized.satisfied_deps[0].name == "shared" && summarized.satisfied_deps[0].kind == deps::DepKind::Runtime &&
           summarized.satisfied_deps[0].source == deps::DepSource::Installed);
    assert(summarized.satisfied_deps[1].name == "native>=2" && summarized.satisfied_deps[1].kind == deps::DepKind::Runtime &&
           summarized.satisfied_deps[1].source == deps::DepSource::Official);

    auto conflicting = package("first", "1", {}, {"one=2"});
    conflicting["Conflicts"] = {"two>=2"};
    scenario({package("app", "1", {"one>=2", "two>=2"}), conflicting,
              package("second", "1", {}, {"two=2"})},
             {{"one", {"first"}}, {"two", {"second"}}});
    fails_with([&] { (void)deps::resolve({"app"}); }, "choose compatible providers");

    auto guard = package("guard", "1");
    guard["Conflicts"] = {"capability>=1"};
    scenario({guard, package("unversioned", "900", {}, {"capability"})});
    assert(deps::resolve({"guard", "unversioned"}).nodes.size() == 2);
    guard["Conflicts"] = {"capability"};
    scenario({guard, package("unversioned", "900", {}, {"capability"})});
    fails_with([&] { (void)deps::resolve({"guard", "unversioned"}); }, "selected packages 'guard' and 'unversioned' conflict");
    guard["Conflicts"] = {"capability>=3"};
    scenario({guard, package("versioned", "900", {}, {"capability=2"})});
    assert(deps::resolve({"guard", "versioned"}).nodes.size() == 2);
    guard["Provides"] = {"capability=2"};
    guard["Conflicts"] = {"capability"};
    scenario({guard});
    assert(deps::resolve({"guard"}).nodes.size() == 1); // A package does not conflict with itself.
    guard["Conflicts"] = {"capability>="};
    scenario({guard});
    fails_with([&] { (void)deps::resolve({"guard"}); }, "invalid dependency expression");

    // Installed/repository satisfiers retain the full constraint, but a
    // planned replacement cannot borrow the installed package's old provides.
    scenario({package("app", "1", {"native>=2"})});
    local["native>=2"] = "native-installed";
    const auto installed = deps::resolve({"app"});
    assert(installed.nodes.size() == 1 && installed.nodes.at("app").non_aur_deps[0].source == deps::DepSource::Installed);
    assert(installed.satisfied_deps[0].name == "native>=2");
    local.clear();
    official["native>=2"] = "native-repository";
    assert(deps::resolve({"app"}).nodes.at("app").non_aur_deps[0].source == deps::DepSource::Official);
    // Build-root lookups must be independent of installed host satisfiers.
    scenario({package("app", "1", {"target-only"}), package("target-only")});
    local["target-only"] = "host-only-provider";
    assert(deps::resolve({"app"}).nodes.size() == 1);
    deps::ProviderPolicy target_database;
    target_database.installed = [](const auto&) -> std::optional<std::string> { return {}; };
    target_database.official = [](const auto&) -> std::optional<std::string> { return {}; };
    assert(deps::resolve({"app"}, true, true, false, target_database).nodes.contains("target-only"));
    scenario({package("app", "1", {"virtual<2"}), package("installed", "2", {}, {"virtual=2"})},
             {{"virtual", {"installed"}}});
    local["virtual<2"] = "installed";
    fails_with([&] { (void)deps::resolve({"app", "installed"}); }, "virtual<2");

    scenario({app, package("child", "2", {}, {"virtual=2"}), modern},
             {{"virtual", {"child", "modern"}}});
    fail_child = true;
    fails_with([&] { (void)deps::resolve({"app"}); }, "complete dependency plan");
    fail_child = false;
    scenario({app, package("bad-provider", "2", {}, {"virtual>=2"})},
             {{"virtual", {"bad-provider"}}});
    fails_with([&] { (void)deps::resolve({"app"}); }, "invalid provides");
    scenario({package("bad-literal", "1", {}, {"unused-virtual>=2"})});
    fails_with([&] { (void)deps::resolve({"bad-literal"}); }, "invalid provides");
    for (const auto* expression : {"", "virtual>=", "virtual==2", "virtual>=2<3", "../escape"}) {
        fails_with([&] { (void)deps::satisfies({}, expression); }, "invalid dependency");
    }
    assert(deps::resolve({}).nodes.empty());
    {
        std::scoped_lock lock(fixture_mutex);
        catalog_active = false;
        local.clear();
        official.clear();
    }

    std::vector<std::string> names;
    for (int i = 0; i <= 150; ++i) names.push_back("pkg" + std::to_string(i));
    fail_last = true;
    must_fail([&] { (void)aur::fetch_batch(names); });
    must_fail([&] { (void)deps::resolve(names); });

    // Failed stale refreshes must not earn a fresh check timestamp. Successful
    // negative answers must remove old positive metadata, including on reload.
    std::filesystem::create_directories(aur_cache::cache_path().parent_path());
    json packages;
    for (const auto* name : {"pkg0", "pkg150", "missing"})
        packages[name] = {{"Name", name}, {"PackageBase", name}, {"Version", "9-1"}, {"Description", "old"}};
    std::ofstream(aur_cache::cache_path()) << json{{"packages", packages},
        {"checked", {{"pkg0", 1}, {"pkg150", 1}, {"missing", 1}}}, {"search_index_complete", true}};
    // A failure for the whole refresh leaves all checks stale.
    fail_all = true;
    const auto before_load_only = info_requests.load();
    aur_cache::init(false, aur_cache::InitMode::LoadOnly);
    assert(info_requests == before_load_only);
    assert(aur_cache::get("pkg150")->at("Version") == "9-1");
    assert(!aur_cache::checked_recently("pkg150"));
    aur_cache::shutdown();
    aur_cache::init();
    assert(!aur_cache::checked_recently("pkg0") && !aur_cache::checked_recently("pkg150"));
    assert(aur_cache::get("pkg150")->at("Version") == "9-1");
    aur_cache::shutdown();
    fail_all = false;
    fail_last = false;
    aur_cache::init();
    assert(aur_cache::checked_recently("pkg0") && aur_cache::checked_recently("missing"));
    assert(!aur_cache::get("missing"));
    aur_cache::shutdown();
    aur_cache::init();
    assert(!aur_cache::get("missing") && aur_cache::checked_recently("missing"));

    // Mixed upgrade checks keep only failed packages' stale metadata. AUR
    // descriptions may be null even when version/maintainer metadata is valid.
    packages["pkg150"]["Description"] = nullptr;
    packages["pkg150"]["Maintainer"] = "cached-maintainer";
    aur_cache::shutdown();
    std::ofstream(aur_cache::cache_path()) << json{{"packages", packages}, {"checked", json::object()}};
    aur_cache::init();
    for (const auto& name : names) {
        alpm::Package package;
        package.name = name;
        package.version = "1-1";
        foreign.push_back(std::move(package));
    }
    fail_last = true;
    const auto updates = deps::detect_out_of_date();
    assert(updates.size() == 151); // 150 fresh + one cached fallback.
    const auto fallback = std::find_if(updates.begin(), updates.end(), [](const auto& update) { return update.name == "pkg150"; });
    assert(fallback != updates.end() && fallback->aur_version == "9-1" && fallback->desc.empty());
    assert(fallback->maintainer == "cached-maintainer");
    assert(aur_cache::checked_recently("pkg0") && !aur_cache::checked_recently("pkg150"));
    assert(aur_cache::get("pkg150")->at("Version") == "9-1");

    // One uncertain package among fresh positive/negative answers must query
    // only that package, retain all update results, and preserve reused ages.
    json mixed_cache;
    std::ifstream(aur_cache::cache_path()) >> mixed_cache;
    const auto reused_stamp = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - 60;
    mixed_cache["checked"]["pkg0"] = reused_stamp;
    mixed_cache["checked"]["missing"] = reused_stamp;
    mixed_cache["packages"].erase("missing");
    aur_cache::shutdown();
    std::ofstream(aur_cache::cache_path()) << mixed_cache;
    aur_cache::init();
    alpm::Package absent;
    absent.name = "missing";
    absent.version = "1-1";
    foreign.push_back(absent);
    const auto snapshot = [](const std::vector<deps::OutOfDatePkg>& changes) {
        json result = json::array();
        std::set<std::string> unique;
        for (const auto& change : changes) {
            assert(unique.insert(change.name).second);
            result.push_back({change.name, change.installed_version, change.aur_version, change.desc, change.maintainer,
                              change.previous_maintainer ? json(*change.previous_maintainer) : json(nullptr)});
        }
        return result;
    };
    const auto clear_batches = [&] { std::scoped_lock lock(fixture_mutex); info_batches.clear(); };
    const auto only_requested = [&](const std::string& name) {
        std::scoped_lock lock(fixture_mutex);
        assert((info_batches == std::vector<std::vector<std::string>>{{name}}));
    };
    const auto assert_reused_ages = [&] {
        json persisted;
        std::ifstream(aur_cache::cache_path()) >> persisted;
        assert(persisted["checked"]["pkg0"] == reused_stamp);
        assert(persisted["checked"]["missing"] == reused_stamp);
    };
    clear_batches();
    const auto before_failed_repair = info_requests.load();
    version_comparisons = 0;
    const auto retained = deps::detect_out_of_date(); // pkg150 still fails
    assert(version_comparisons == 151);
    assert(retained.size() == 151 && info_requests == before_failed_repair + 1);
    assert(snapshot(retained) == snapshot(updates));
    only_requested("pkg150");
    assert(!aur_cache::checked_recently("pkg150"));
    assert(aur_cache::get("pkg150")->at("Version") == "9-1");
    assert_reused_ages();
    fail_last = false;
    clear_batches();
    const auto before_repair = info_requests.load();
    version_comparisons = 0;
    const auto repaired = deps::detect_out_of_date();
    assert(version_comparisons == 151);
    assert(repaired.size() == 151 && info_requests == before_repair + 1);
    only_requested("pkg150");
    assert_reused_ages();
    assert(aur_cache::checked_recently("missing") && !aur_cache::get("missing"));

    // Forced refresh can skip the cache prepass and still recover identical
    // output from a failed batch, including its maintainer-change annotations.
    fail_last = true;
    clear_batches();
    const auto before_forced_failure = info_requests.load();
    version_comparisons = 0;
    const auto forced_failure = deps::detect_out_of_date_async(true).get();
    assert(version_comparisons == 151 && info_requests == before_forced_failure + 2);
    assert(snapshot(forced_failure) == snapshot(repaired));
    fail_last = false;

    // Recently checked answers are trusted unless a refresh was requested.
    const auto checked = info_requests.load();
    version_comparisons = 0;
    const auto cached_updates = deps::detect_out_of_date_async().get();
    assert(version_comparisons == 151);
    assert(snapshot(cached_updates) == snapshot(repaired));
    assert(info_requests == checked);
    clear_batches();
    version_comparisons = 0;
    const auto forced_updates = deps::detect_out_of_date_async(true).get();
    assert(version_comparisons == 151);
    assert(snapshot(forced_updates) == snapshot(repaired));
    assert(info_requests == checked + 2);
    {
        std::scoped_lock lock(fixture_mutex);
        std::vector<std::string> queried;
        for (const auto& batch : info_batches) queried.insert(queried.end(), batch.begin(), batch.end());
        auto expected = names;
        expected.push_back("missing");
        std::sort(queried.begin(), queried.end());
        std::sort(expected.begin(), expected.end());
        assert(queried == expected);
    }
    // A partial in-memory record cannot turn a recent positive check into
    // proof of no update; the detector must fetch complete metadata again.
    for (const auto& partial : json::array({
            {{"Name", "pkg0"}, {"Description", nullptr}},
            {{"Name", "pkg0"}, {"Description", nullptr}, {"Version", ""}},
            {{"Name", "pkg0"}, {"Description", nullptr}, {"Version", nullptr}}})) {
        aur_rpc::InfoResult absent_then_discovered;
        absent_then_discovered.checked = {"pkg0"};
        aur_cache::apply_info(absent_then_discovered);
        aur_cache::merge_results(json::array({partial}));
        assert(aur_cache::checked_recently("pkg0"));
        clear_batches();
        const auto before_partial = info_requests.load();
        version_comparisons = 0;
        const auto recovered = deps::detect_out_of_date();
        assert(version_comparisons == 151);
        assert(info_requests == before_partial + 1);
        only_requested("pkg0");
        assert(snapshot(recovered) == snapshot(forced_updates));
        assert(std::any_of(recovered.begin(), recovered.end(), [](const auto& update) {
            return update.name == "pkg0" && update.aur_version == "2-1";
        }));
    }
    // System-upgrade startup loads stale metadata without refreshing unrelated
    // cached names or sending a duplicate request before the explicit refresh.
    json startup_cache;
    std::ifstream(aur_cache::cache_path()) >> startup_cache;
    for (auto& [name, stamp] : startup_cache["checked"].items()) { (void)name; stamp = 1; }
    startup_cache["packages"]["unrelated"] = {{"Name", "unrelated"}, {"Version", "1"}};
    startup_cache["packages"]["missing"] = {{"Name", "missing"}, {"Version", "9"}};
    startup_cache["checked"]["unrelated"] = 1;
    aur_cache::shutdown();
    std::ofstream(aur_cache::cache_path()) << startup_cache;
    const auto before_startup = info_requests.load();
    aur_cache::init(false, aur_cache::InitMode::LoadOnly);
    assert(info_requests == before_startup);
    clear_batches();
    // Force actual partial regular-file writes, independently of staging names.
    // RPC sockets remain usable; successful answers stay available in memory.
    {
        FileSizeLimit limited{16};
        assert(snapshot(deps::detect_out_of_date_async(true).get()) == snapshot(forced_updates));
    }
    assert(info_requests == before_startup + 2);
    assert(aur_cache::checked_recently("pkg0") && aur_cache::checked_recently("missing"));
    assert(!aur_cache::get("missing"));
    json unchanged_disk;
    std::ifstream(aur_cache::cache_path()) >> unchanged_disk;
    assert(unchanged_disk == startup_cache);
    assert(aur_cache::get("unrelated") && !aur_cache::checked_recently("unrelated"));
    aur_cache::shutdown();
    aur_cache::init(false, aur_cache::InitMode::LoadOnly);
    assert(!aur_cache::checked_recently("pkg0") && !aur_cache::checked_recently("missing"));
    assert(aur_cache::get("missing"));
    assert(snapshot(deps::detect_out_of_date_async(true).get()) == snapshot(forced_updates));
    assert(info_requests == before_startup + 4);
    aur_cache::shutdown();
    aur_cache::init(false, aur_cache::InitMode::LoadOnly);
    assert(aur_cache::checked_recently("pkg0") && aur_cache::checked_recently("missing"));
    aur_cache::shutdown();
    server.stop();
    serving.join();
    std::filesystem::remove_all(directory);
    std::cout << "Production resolver and cache failure regressions passed.\n";
}
