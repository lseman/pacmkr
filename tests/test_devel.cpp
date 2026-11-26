#include "pacmkr/backend/devel.h"

#include <cassert>
#include <httplib.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>
#include "pacmkr/core/error.h"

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
    assert(parse_ls_remote_head(h + "\tHEAD\n") == h);
    assert(!parse_ls_remote_head(""));
    assert(!parse_ls_remote_head("garbage\n"));
    assert(!parse_ls_remote_head(std::string(41, 'a') + "\tHEAD\n"));
    assert(parse_ls_remote_head(std::string(64, 'b') + "\tHEAD\n") == std::string(64, 'b'));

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
    server.Get("/rpc", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        assert(request.get_param_value("arg[]") == "foo-git");
        response.set_content(R"({"type":"multiinfo","results":[{"Name":"foo-git","PackageBase":"split-base","Version":"1"}]})",
                             "application/json");
    });
    server.Get("/cgit/aur.git/plain/.SRCINFO", [&](const httplib::Request& request, httplib::Response& response) {
        ++requests;
        assert(request.get_param_value("h") == "split-base");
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
    record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, h}}}});
    assert(has_tracking("foo-git") && find_updates(due).empty());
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
    record({{"foo-git", {{{"https://example.org/a.git", "HEAD"}, newer}}}});
    assert(find_updates(due).empty());
    // Old state could contain mere observations rather than built commits.
    std::ofstream(root / "pacmkr/devel") << "foo-git\thttps://example.org/a.git\tHEAD\t" << newer << "\n";
    assert(!has_tracking("foo-git") && find_updates(due) == due);
    server.stop();
    serving.join();
    fs::remove_all(root);
    return 0;
}
