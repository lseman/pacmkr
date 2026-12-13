#include "pacmkr/backend/devel.h"

#include <cassert>
#include <csignal>
#include <httplib.h>
#include <json.hpp>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include <cstdio>
#include <fcntl.h>
#include "pacmkr/core/error.h"

namespace {
bool fail_state_read{};
bool state_read_error{};
}

extern "C" ssize_t __real_getdelim(char**, std::size_t*, int, std::FILE*);
extern "C" ssize_t __wrap_getdelim(char** line, std::size_t* capacity, int delimiter, std::FILE* file) {
    if (fail_state_read) {
        fail_state_read = false;
        const auto descriptor = fileno(file);
        const auto flags = fcntl(descriptor, F_GETFD);
        assert(flags >= 0 && (flags & FD_CLOEXEC));
        assert(setvbuf(file, nullptr, _IOFBF, 4096) == 0);
        const auto count = __real_getdelim(line, capacity, delimiter, file);
        assert(count > 0);
        const auto unreadable = open("/dev/null", O_WRONLY | O_CLOEXEC);
        assert(unreadable >= 0 && dup2(unreadable, descriptor) == descriptor);
        close(unreadable);
        return count;
    }
    const auto count = __real_getdelim(line, capacity, delimiter, file);
    if (count < 0 && std::ferror(file)) state_read_error = true;
    return count;
}

int main() {
    using namespace pacmkr::devel;
    using V = std::vector<GitSource>;

    assert(is_git_package("foo-git") && !is_git_package("-git") && !is_git_package("foo-bin"));

    const std::string info =
        "pkgbase = foo-git\n"
        "\tsource = git+https://example.org/a.git\n"
        "\tsource = foo::git+https://example.org/b.git#branch=dev\n"
        "\tsource_x86_64 = git+https://example.org/c.git?signed#tag=v1\n"
        "\tsource = git+https://example.org/pinned.git#commit=abcdef\n"
        "\tsource = git+-oProxyCommand=evil\n"
        "\tsource = git+ext::sh -c evil\n"
        "\tsource = https://example.org/file.tar.gz\n"
        "\tsource = git+https://example.org/a.git\n"
        "\tsourcefoo = git+https://example.org/x.git\n";
    const V expected{
        {"https://example.org/a.git", "HEAD"},
        {"https://example.org/b.git", "refs/heads/dev"},
        {"https://example.org/c.git", "refs/tags/v1"},
    };
    assert(parse_git_sources(info) == expected);

    const std::string h(40, 'a');
    for (const auto* ref : {"HEAD", "refs/heads/main", "refs/heads/feature/fix", "refs/tags/v1.2", "refs/heads/a@b"})
        assert(valid_revision({{"https://example.org/a.git", ref}, h}));
    for (const auto* ref : {"refs/heads/", "refs/tags/", "refs/heads/*", "refs/heads/a?b", "refs/heads/a[b",
                           "refs/heads/a b", "refs/heads/a\tb", "refs/heads/a\nb", "refs/heads/a\\b",
                           "refs/heads/a:b", "refs/heads/a~b", "refs/heads/a^b", "refs/heads/a..b",
                           "refs/heads/a@{b", "refs/heads/a/", "refs/heads/a.", "refs/heads/.hidden",
                           "refs/heads/a.lock", "refs/heads/a.lock/b", "refs/heads/a//b"}) {
        assert(!valid_revision({{"https://example.org/a.git", ref}, h}));
        const std::string value = ref;
        if (value.find('\n') != std::string::npos) continue; // SRCINFO has one source per line
        const auto kind = value.starts_with("refs/tags/") ? "tag=" : "branch=";
        assert(parse_git_sources(std::string("source = git+https://example.org/a.git#") + kind +
                                 value.substr(value.find('/', 5) + 1) + "\n").empty());
    }
    assert(parse_ls_remote_head(h + "\tHEAD\n") == h);
    assert(!parse_ls_remote_head(""));
    assert(!parse_ls_remote_head("garbage\n"));
    assert(!parse_ls_remote_head(std::string(41, 'a') + "\tHEAD\n"));
    assert(parse_ls_remote_head(std::string(64, 'b') + "\tHEAD\n") == std::string(64, 'b'));
    const std::string tag_object(40, 'c');
    const auto tagged = tag_object + "\trefs/tags/v1\n" + h + "\trefs/tags/v1^{}\n";
    assert(parse_ls_remote_head(tagged, "refs/tags/v1") == h);
    assert(parse_ls_remote_head(h + "\trefs/tags/v1^{}\n" + tag_object + "\trefs/tags/v1\n", "refs/tags/v1") == h);
    assert(parse_ls_remote_head(h + "\trefs/tags/v1\n", "refs/tags/v1") == h); // lightweight
    assert(parse_ls_remote_head(tag_object + "\trefs/tags/refs/heads/dev\n" + h + "\trefs/heads/dev\n", "refs/heads/dev") == h);
    assert(!parse_ls_remote_head(h + "\trefs/heads/other\n", "refs/heads/dev"));
    assert(!parse_ls_remote_head(h + "\n", "HEAD"));

    namespace fs = std::filesystem;
    char pattern[] = "/tmp/pacmkr-devel-state-XXXXXX";
    const auto directory = mkdtemp(pattern);
    assert(directory);
    const fs::path root = directory;
    fs::create_directory(root / "tools");
    std::ofstream(root / "head") << h;
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\nprintf '%s\\tHEAD\\n' \"$(cat \"$PACMKR_TEST_HEAD\")\"\n";
    fs::permissions(root / "tools/git", fs::perms::owner_all);
    const std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", ((root / "tools").string() + ":" + path).c_str(), 1);
    setenv("PACMKR_TEST_HEAD", (root / "head").c_str(), 1);
    setenv("XDG_STATE_HOME", root.c_str(), 1);
    httplib::Server server;
    std::atomic<unsigned int> requests{};
    std::atomic<unsigned int> rpc_requests{}, srcinfo_requests{};
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        ++rpc_requests;
        auto results = nlohmann::json::array();
        for (size_t i = 0; i < request.get_param_value_count("arg[]"); ++i) {
            const auto name = request.get_param_value("arg[]", i);
            if (name == "rpc-failure-git") { response.status = 400; return; }
            if (name == "missing-git") continue;
            results.push_back({{"Name", name}, {"PackageBase",
                name == "srcinfo-failure-git" ? "failed-base" : "split-base"}, {"Version", "1"}});
        }
        response.set_content(nlohmann::json{{"type", "multiinfo"}, {"results", results}}.dump(),
                             "application/json");
    });
    server.Get("/cgit/aur.git/plain/.SRCINFO", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        ++srcinfo_requests;
        const auto base = request.get_param_value("h");
        if (base == "failed-base") { response.status = 404; return; }
        assert(base == "split-base");
        response.set_content("source = git+https://example.org/a.git\n", "text/plain");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    assert(port > 0);
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    setenv("PACMKR_AUR_ORIGIN", origin.c_str(), 1);
    std::jthread serving([&] { server.listen_after_bind(); });
    struct Stop { httplib::Server& server; ~Stop() { server.stop(); } } stop{server};
    const std::vector<std::string> due{"foo-git"};
    assert(find_updates(due) == due);
    assert(find_updates(due) == due);
    assert(!has_tracking("foo-git") && !fs::exists(root / "pacmkr/devel"));
    // Unknown split members share one batched info request and one recipe
    // download. No observation establishes installed-revision tracking.
    const auto before_rpc = rpc_requests.load(), before_srcinfo = srcinfo_requests.load();
    const std::vector<std::string> unknown_split{"foo-git", "other-git"};
    assert(find_updates(unknown_split) == unknown_split);
    assert(rpc_requests == before_rpc + 1 && srcinfo_requests == before_srcinfo + 1);
    assert(!has_tracking("other-git"));
    // An absent answer and a failed recipe do not hide the healthy member.
    const auto before_mixed_rpc = rpc_requests.load(), before_mixed_srcinfo = srcinfo_requests.load();
    std::ostringstream metadata_warning;
    auto* previous_errors = std::cerr.rdbuf(metadata_warning.rdbuf());
    assert(find_updates({"missing-git", "srcinfo-failure-git", "foo-git"}) == due);
    std::cerr.rdbuf(previous_errors);
    assert(metadata_warning.str().find("HTTP 404") != std::string::npos);
    assert(metadata_warning.str().find("failed-base") != std::string::npos);
    assert(rpc_requests == before_mixed_rpc + 1 && srcinfo_requests == before_mixed_srcinfo + 2);
    // The first 150-name RPC batch fails; a successful later batch must still
    // produce its update, without any recipe downloads for failed metadata.
    std::vector<std::string> partial{"rpc-failure-git"};
    for (unsigned i = 1; i < 150; ++i) partial.push_back("batch-" + std::to_string(i) + "-git");
    partial.push_back("partial-success-git");
    const auto before_partial_rpc = rpc_requests.load(), before_partial_srcinfo = srcinfo_requests.load();
    std::ostringstream partial_warning;
    previous_errors = std::cerr.rdbuf(partial_warning.rdbuf());
    assert(find_updates(partial) == std::vector<std::string>{"partial-success-git"});
    std::cerr.rdbuf(previous_errors);
    assert(partial_warning.str().find("HTTP 400") != std::string::npos);
    assert(rpc_requests == before_partial_rpc + 2 && srcinfo_requests == before_partial_srcinfo + 1);
    assert(!fs::exists(root / "pacmkr/devel"));
    for (const unsigned char control : {0x00, 0x09, 0x0a, 0x0d, 0x1b, 0x7f}) {
        bool invalid_name = false;
        try { record({{"bad" + std::string(1, static_cast<char>(control)) + "name", {}}}); }
        catch (const pacmkr::source_error&) { invalid_name = true; }
        assert(invalid_name && !fs::exists(root / "pacmkr/devel.lock"));
    }
    record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, h}}}});
    assert(has_tracking("foo-git") && find_updates(due).empty());
    const auto state_lock = root / "pacmkr/devel.lock";
    const auto external_lock = root / "external-lock-target";
    std::ofstream(external_lock) << "retain external lock target";
    std::ifstream state_before_lock(root / "pacmkr/devel");
    const std::string original_state(std::istreambuf_iterator<char>{state_before_lock}, {});
    for (const bool fifo : {false, true}) {
        fs::remove(state_lock);
        if (fifo) assert(mkfifo(state_lock.c_str(), 0600) == 0);
        else fs::create_symlink(external_lock, state_lock);
        bool rejected_lock = false;
        try { record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, h}}}}); }
        catch (const pacmkr::source_error&) { rejected_lock = true; }
        assert(rejected_lock);
        assert(fifo ? fs::is_fifo(state_lock) : fs::is_symlink(state_lock));
        std::ifstream input(root / "pacmkr/devel");
        assert(std::string(std::istreambuf_iterator<char>{input}, {}) == original_state);
        std::ifstream target(external_lock);
        assert(std::string(std::istreambuf_iterator<char>{target}, {}) == "retain external lock target");
    }
    fs::remove(state_lock);
    record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, h}}}});
    assert(fs::is_regular_file(state_lock) && !fs::is_symlink(state_lock) && has_tracking("foo-git"));
    const auto before_known_mix_rpc = rpc_requests.load(), before_known_mix_srcinfo = srcinfo_requests.load();
    assert(find_updates({"foo-git", "other-git"}) == std::vector<std::string>{"other-git"});
    assert(rpc_requests == before_known_mix_rpc + 1 && srcinfo_requests == before_known_mix_srcinfo + 1);
    const auto before_empty = requests.load();
    assert(find_updates({}).empty() && requests == before_empty);
    const auto request_count = requests.load();
    const auto newer = std::string(40, 'b');
    std::ofstream(root / "head") << newer;
    assert(find_updates(due) == due);
    assert(requests == request_count); // Known sources need no .SRCINFO/RPC request.
    assert(find_updates(due) == due); // Observations never move installed state.
    bool rejected = false;
    try { record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, "invalid"}}}}); }
    catch (const pacmkr::source_error&) { rejected = true; }
    assert(rejected && find_updates(due) == due);
    const auto recorded_bytes = [&] {
        std::ifstream input(root / "pacmkr/devel");
        return std::string(std::istreambuf_iterator<char>{input}, {});
    };
    const auto before_conflicts = recorded_bytes();
    const Revision old_revision{{"https://example.org/a.git", "HEAD"}, h};
    const Revision new_revision{{"https://example.org/a.git", "HEAD"}, newer};
    for (const bool reverse : {false, true}) {
        const auto& first = reverse ? new_revision : old_revision;
        const auto& second = reverse ? old_revision : new_revision;
        for (const auto& conflicting : {
                std::vector<BuiltPackage>{{"foo-git", {first, second}}},
                std::vector<BuiltPackage>{{"unrelated-new", {old_revision}}, {"foo-git", {first}}, {"foo-git", {second}}},
                std::vector<BuiltPackage>{{"foo-git", reverse ? std::vector<Revision>{old_revision} : std::vector<Revision>{}},
                                          {"foo-git", reverse ? std::vector<Revision>{} : std::vector<Revision>{old_revision}}}}) {
            bool conflict_rejected = false;
            try { record(conflicting); }
            catch (const pacmkr::source_error& error) {
                conflict_rejected = std::string(error.what()).find("conflicting captured") != std::string::npos;
            }
            assert(conflict_rejected && recorded_bytes() == before_conflicts);
            assert(!has_tracking("unrelated-new"));
        }
    }
    record({{"foo-git", {old_revision, old_revision}}, {"foo-git", {old_revision}}});
    assert(recorded_bytes() == before_conflicts);
    record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, newer}}}});
    assert(find_updates(due).empty());
    // One upstream lookup serves all split members, retaining each installed
    // revision independently. Child-only restrictions do not mutate our env.
    setenv("PACMKR_TEST_CALLS", (root / "calls").c_str(), 1);
    setenv("GIT_TERMINAL_PROMPT", "parent-value", 1);
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\n"
        "test \"$GIT_TERMINAL_PROMPT\" = 0 || exit 1\n"
        "test \"$GIT_ALLOW_PROTOCOL\" = https:http:git:ssh || exit 1\n"
        "echo call >> \"$PACMKR_TEST_CALLS\"\n"
        "printf '%s\\t%s\\n' \"$(cat \"$PACMKR_TEST_HEAD\")\" \"$4\"\n";
    record({{"split-git", {{{"https://example.org/a.git", "HEAD"}, h}}}});
    assert(find_updates({"foo-git", "split-git"}) == std::vector<std::string>{"split-git"});
    assert(std::string(std::getenv("GIT_TERMINAL_PROMPT")) == "parent-value");
    {
        std::ifstream calls(root / "calls");
        std::string line;
        unsigned count = 0;
        while (std::getline(calls, line)) ++count;
        assert(count == 1);
    }
    // The same URL with a different ref remains a distinct upstream query.
    record({{"branch-git", {{{"https://example.org/a.git", "refs/heads/dev"}, h}}}});
    std::ofstream(root / "calls", std::ios::trunc).close();
    assert((find_updates({"foo-git", "split-git", "branch-git"}) ==
            std::vector<std::string>{"split-git", "branch-git"}));
    {
        std::ifstream calls(root / "calls");
        std::string line;
        unsigned count = 0;
        while (std::getline(calls, line)) ++count;
        assert(count == 2);
    }
    // The first lookup cannot finish until the ninth has started. A fixed
    // batch of eight would stall and return a failed lookup here.
    setenv("PACMKR_TEST_READY", (root / "ready").c_str(), 1);
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\n"
        "case \"$3\" in\n"
        "  */0.git) i=0; while test ! -f \"$PACMKR_TEST_READY\"; do\n"
        "    i=$((i+1)); test $i -lt 200 || exit 1; sleep 0.01; done;;\n"
        "  */8.git) touch \"$PACMKR_TEST_READY\";;\n"
        "esac\n"
        "printf '%s\\tHEAD\\n' \"$(cat \"$PACMKR_TEST_HEAD\")\"\n";
    std::vector<std::string> rolling;
    for (unsigned i = 0; i < 9; ++i) {
        const auto name = "rolling-" + std::to_string(i) + "-git";
        rolling.push_back(name);
        record({{name, {{{"https://example.org/" + std::to_string(i) + ".git", "HEAD"}, h}}}});
    }
    assert(find_updates(rolling) == rolling);
    // Completion events let us check the actual process concurrency, rather
    // than only the number of worker threads created by the implementation.
    setenv("PACMKR_TEST_EVENTS", (root / "events").c_str(), 1);
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\n"
        "echo + >> \"$PACMKR_TEST_EVENTS\"\n"
        "sleep 0.02\n"
        "printf '%s\\tHEAD\\n' \"$(cat \"$PACMKR_TEST_HEAD\")\"\n"
        "echo - >> \"$PACMKR_TEST_EVENTS\"\n";
    assert(find_updates(rolling) == rolling);
    {
        std::ifstream events(root / "events");
        std::string line;
        int active = 0, peak = 0, started = 0;
        while (std::getline(events, line)) {
            if (line == "+") { ++active; ++started; }
            else { assert(line == "-"); --active; }
            assert(active >= 0 && active <= 8);
            if (active > peak) peak = active;
        }
        assert(active == 0 && started == 9 && peak > 1);
    }
    // Oversized output cannot turn a valid prefix into a successful check.
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\nprintf '%s\\tHEAD\\n' \"$(cat \"$PACMKR_TEST_HEAD\")\"\n"
        "head -c 1100000 /dev/zero\n";
    assert(find_updates({"split-git"}).empty());
    // A failed shared query must not update either package's installed state.
    std::ofstream(root / "tools/git") << "#!/bin/sh\nexit 1\n";
    assert(find_updates({"foo-git", "split-git"}).empty());
    assert(has_tracking("foo-git") && has_tracking("split-git"));
    std::ofstream(root / "tools/git") <<
        "#!/bin/sh\nprintf '%s\\tHEAD\\n' \"$(cat \"$PACMKR_TEST_HEAD\")\"\n";
    // Both signal dispositions are restored, including pre-existing ignores.
    const auto old_int = std::signal(SIGINT, SIG_IGN);
    const auto old_term = std::signal(SIGTERM, SIG_IGN);
    assert(find_updates(due).empty());
    assert(std::signal(SIGINT, old_int) == SIG_IGN);
    assert(std::signal(SIGTERM, old_term) == SIG_IGN);
    // Malformed rows must not establish tracking or suppress fresh metadata
    // discovery. Healthy siblings survive, and checks never rewrite the file.
    const std::string corrupted = "PACMKR-DEVEL-2\nfoo-git\thttps://example.org/a.git\tHEAD\t" + newer +
        "\nother-git\thttps://example.org/a.git\trefs/heads/*\t" + newer +
        "\nunsafe-git\tfile:///tmp/repo\tHEAD\t" + newer +
        "\nextra-git\thttps://example.org/a.git\tHEAD\textra\t" + newer +
        "\nincomplete-git\t" + newer + "\n";
    std::ofstream(root / "pacmkr/devel") << corrupted;
    assert(has_tracking("foo-git"));
    assert(!has_tracking("other-git") && !has_tracking("unsafe-git") && !has_tracking("extra-git") && !has_tracking("incomplete-git"));
    assert(tracked_packages() == std::set<std::string>{"foo-git"});
    for (const unsigned char control : {0x00, 0x1b, 0x7f}) {
        const auto name = "bad" + std::string(1, static_cast<char>(control)) + "name";
        std::ofstream(root / "pacmkr/devel") << corrupted << name << "\thttps://example.org/a.git\tHEAD\t" << newer << '\n';
        assert(!has_tracking(name) && tracked_packages() == std::set<std::string>{"foo-git"});
    }
    std::ofstream(root / "pacmkr/devel") << corrupted;
    fail_state_read = true;
    assert(!has_tracking("foo-git"));
    assert(!fail_state_read && state_read_error);
    assert(has_tracking("foo-git")); // a fresh read still sees the intact file
    fail_state_read = true;
    state_read_error = false;
    bool recording_rejected = false;
    try { record({{"new-git", {{{"https://example.org/a.git", "HEAD"}, newer}}}}); }
    catch (const pacmkr::source_error& error) {
        recording_rejected = std::string(error.what()).find("cannot read development-package state before recording") != std::string::npos;
    }
    assert(recording_rejected && !fail_state_read && state_read_error);
    assert(has_tracking("foo-git") && !has_tracking("new-git"));
    assert(find_updates({"other-git"}) == std::vector<std::string>{"other-git"});
    {
        std::ifstream input(root / "pacmkr/devel");
        const std::string after(std::istreambuf_iterator<char>(input), {});
        assert(after == corrupted);
    }
    // Conflicting duplicate revisions invalidate all sources for that package,
    // independent of row order; identical duplicates remain harmless.
    for (const bool reverse : {false, true}) {
        const auto row = [&](const std::string& ref, const std::string& commit) {
            return "other-git\thttps://example.org/a.git\t" + ref + '\t' + commit + '\n';
        };
        const auto conflict = corrupted +
            "foo-git\thttps://example.org/a.git\tHEAD\t" + newer + '\n' +
            row("refs/heads/before", newer) + row("HEAD", reverse ? newer : h) +
            row("HEAD", reverse ? h : newer) + row("refs/heads/after", newer) + row("HEAD", newer);
        std::ofstream(root / "pacmkr/devel") << conflict;
        assert(has_tracking("foo-git") && !has_tracking("other-git"));
        assert(tracked_packages() == std::set<std::string>{"foo-git"});
        assert(find_updates({"other-git"}) == std::vector<std::string>{"other-git"});
        std::ifstream input(root / "pacmkr/devel");
        assert(std::string(std::istreambuf_iterator<char>{input}, {}) == conflict);
    }
    // Old state could contain mere observations rather than built commits.
    for (const bool fifo : {false, true}) {
        fs::remove(root / "pacmkr/devel");
        if (fifo) assert(mkfifo((root / "pacmkr/devel").c_str(), 0600) == 0);
        else fs::create_directory(root / "pacmkr/devel");
        assert(!has_tracking("foo-git") && tracked_packages().empty());
        fs::remove(root / "pacmkr/devel");
    }
    // A regular symlink still reads valid state, without changing the target.
    std::ofstream(root / "saved-state") << corrupted;
    fs::create_symlink(root / "saved-state", root / "pacmkr/devel");
    assert(has_tracking("foo-git") && tracked_packages() == std::set<std::string>{"foo-git"});
    fs::remove(root / "pacmkr/devel");
    std::ofstream(root / "pacmkr/devel") << "foo-git\thttps://example.org/a.git\tHEAD\t" << newer << "\n";
    assert(!has_tracking("foo-git") && find_updates(due) == due);
    server.stop();
    serving.join();
    fs::remove_all(root);
    return 0;
}
