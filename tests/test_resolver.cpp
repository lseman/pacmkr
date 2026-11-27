#include "pacmkr/backend/alpm.h"
#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/aur_cache.h"
#include "pacmkr/backend/deps.h"
#include "pacmkr/core/error.h"

#include <httplib.h>
#include <alpm.h>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <thread>
#include <mutex>
#include <sys/wait.h>
#include <unistd.h>

namespace {
std::vector<pacmkr::alpm::Package> foreign;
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
int vercmp(const std::string& a, const std::string& b) { return alpm_pkg_vercmp(a.c_str(), b.c_str()); }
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
        for (std::size_t i = 0; i < request.get_param_value_count("arg[]"); ++i)
            if (request.get_param_value("arg[]", i) == "pkg150") contains_last = true;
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

    // A late version requirement replaces an exact-name candidate. Its
    // abandoned dependency subtree must not remain in the final build plan.
    scenario({package("app", "1", {"aux>=1", "level1"}), package("level1", "1", {"level2"}),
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

    auto conflicting = package("first", "1", {}, {"one=2"});
    conflicting["Conflicts"] = {"two>=2"};
    scenario({package("app", "1", {"one>=2", "two>=2"}), conflicting,
              package("second", "1", {}, {"two=2"})},
             {{"one", {"first"}}, {"two", {"second"}}});
    fails_with([&] { (void)deps::resolve({"app"}); }, "choose compatible providers");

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

    // Mixed upgrade checks keep only failed packages' stale metadata.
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
    assert(aur_cache::checked_recently("pkg0") && !aur_cache::checked_recently("pkg150"));
    assert(aur_cache::get("pkg150")->at("Version") == "9-1");

    // Recently checked answers are trusted unless a refresh was requested.
    fail_last = false;
    (void)deps::detect_out_of_date(); // Mark every package as checked.
    const auto checked = info_requests.load();
    (void)deps::detect_out_of_date_async().get();
    assert(info_requests == checked);
    (void)deps::detect_out_of_date_async(true).get();
    assert(info_requests > checked);
    aur_cache::shutdown();
    server.stop();
    serving.join();
    std::filesystem::remove_all(directory);
    std::cout << "Production resolver and cache failure regressions passed.\n";
}
