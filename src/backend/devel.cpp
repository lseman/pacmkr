#include "pacmkr/backend/devel.h"

#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <cctype>
#include <fstream>
#include <fcntl.h>
#include <future>
#include <map>
#include <sstream>
#include <iostream>

#include <httplib.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/file.h>

namespace pacmkr::devel {

namespace {

constexpr size_t kMaxParallel = 8;

std::string trim(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool safe_url(const std::string& url) {
    if (url.empty() || url.front() == '-') return false;
    if (url.find("://") == std::string::npos) return false;
    for (const char c : url) {
        if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f) return false;
    }
    return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0 ||
           url.rfind("git://", 0) == 0 || url.rfind("ssh://", 0) == 0;
}

std::filesystem::path state_path() {
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg)
        return std::filesystem::path{xdg} / "pacmkr" / "devel";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path{home} / ".local" / "state" / "pacmkr" / "devel";
    return std::filesystem::temp_directory_path() / "pacmkr-devel";
}

/// key = "<package>\t<url>\t<ref>" -> head object id
using State = std::map<std::string, std::string>;

bool valid_commit(const std::string& value) {
    return (value.size() == 40 || value.size() == 64) &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isxdigit(c); });
}

State load_state() {
    State state;
    std::ifstream in(state_path());
    std::string line;
    // Legacy observations were not proof of a built/installed revision.
    if (!std::getline(in, line) || line != "PACMKR-DEVEL-2") return state;
    while (std::getline(in, line)) {
        const auto last = line.rfind('\t');
        if (last == std::string::npos || last + 1 >= line.size()) continue;
        if (valid_commit(line.substr(last + 1)))
            state[line.substr(0, last)] = line.substr(last + 1);
    }
    return state;
}

void save_state(const State& state) {
    const auto path = state_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    auto tmp = path;
    tmp += ".tmp." + std::to_string(::getpid());
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) throw source_error("cannot write development-package state");
        out << "PACMKR-DEVEL-2\n";
        for (const auto& [key, head] : state) out << key << '\t' << head << '\n';
        out.flush();
        if (!out) throw source_error("cannot flush development-package state");
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp);
        throw source_error("cannot replace development-package state");
    }
}

/// Run `git ls-remote` with a hard timeout and a restricted protocol set.
std::optional<std::string> ls_remote(const GitSource& src) {
    int fds[2];
    if (pipe(fds) != 0) return std::nullopt;
    const pid_t child = fork();
    if (child < 0) { close(fds[0]); close(fds[1]); return std::nullopt; }
    if (child == 0) {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]); close(fds[1]);
        const int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, STDERR_FILENO); close(null); }
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        setenv("GIT_ALLOW_PROTOCOL", "https:http:git:ssh", 1);
        setenv("GIT_SSH_COMMAND", "ssh -o BatchMode=yes", 1);
        execlp("timeout", "timeout", "20", "git", "ls-remote", "--", src.url.c_str(),
               src.ref.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    close(fds[1]);
    std::string out;
    char buf[1024];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR)) {
        if (n > 0) out.append(buf, static_cast<size_t>(n));
        if (out.size() > (1u << 20)) break;
    }
    close(fds[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return std::nullopt;
    return parse_ls_remote_head(out);
}

std::optional<std::string> fetch_srcinfo(const std::string& name) {
    const auto info = aur_rpc::info({name});
    if (!info.failures.empty() || info.packages.empty()) return {};
    const auto base = info.packages.front().at("PackageBase").get<std::string>();
    httplib::Client cli(aur_rpc::origin());
    cli.set_connection_timeout(std::chrono::seconds(5));
    cli.set_read_timeout(std::chrono::seconds(15));
    auto res = cli.Get("/cgit/aur.git/plain/.SRCINFO?h=" + detail::url_encode(base));
    if (!res || res->status != 200) return std::nullopt;
    return res->body;
}

struct Heads {
    std::string package;
    std::map<std::string, std::string> by_key;  // state key -> head
    bool complete{true};
};

Heads query(const std::string& name, const State& state) {
    Heads heads{name, {}, true};
    std::vector<GitSource> sources;
    const auto prefix = name + "\t";
    for (const auto& [key, commit] : state) {
        (void)commit;
        if (!key.starts_with(prefix)) continue;
        const auto separator = key.find('\t', prefix.size());
        if (separator != std::string::npos)
            sources.push_back({key.substr(prefix.size(), separator - prefix.size()), key.substr(separator + 1)});
    }
    if (sources.empty()) {
        const auto srcinfo = fetch_srcinfo(name);
        if (!srcinfo) { heads.complete = false; return heads; }
        sources = parse_git_sources(*srcinfo);
    }
    for (const auto& src : sources) {
        const auto head = ls_remote(src);
        if (!head) { heads.complete = false; continue; }
        heads.by_key[name + "\t" + src.url + "\t" + src.ref] = *head;
    }
    return heads;
}

std::vector<Heads> query_all(const std::vector<std::string>& names, const State& state) {
    std::vector<Heads> all;
    for (size_t i = 0; i < names.size(); i += kMaxParallel) {
        std::vector<std::future<Heads>> batch;
        for (size_t j = i; j < std::min(names.size(), i + kMaxParallel); ++j)
            batch.push_back(std::async(std::launch::async, [&, name = names[j]] { return query(name, state); }));
        for (auto& f : batch) all.push_back(f.get());
    }
    return all;
}

}  // namespace

bool is_git_package(const std::string& name) {
    return name.size() > 4 && name.compare(name.size() - 4, 4, "-git") == 0;
}

std::vector<GitSource> parse_git_sources(const std::string& srcinfo) {
    std::vector<GitSource> result;
    std::istringstream in(srcinfo);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.rfind("source", 0) != 0) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key = trim(line.substr(0, eq));
        // "source" or "source_<arch>" only.
        if (key != "source" && key.rfind("source_", 0) != 0) continue;
        std::string value = trim(line.substr(eq + 1));

        if (const auto alias = value.find("::"); alias != std::string::npos &&
            value.find("://") > alias) value = value.substr(alias + 2);
        if (value.starts_with("git+")) value.erase(0, 4);
        else if (!value.starts_with("git://")) continue;

        std::string fragment;
        if (const auto hash = value.find('#'); hash != std::string::npos) {
            fragment = value.substr(hash + 1);
            value.resize(hash);
        }
        if (const auto query = value.find('?'); query != std::string::npos) value.resize(query);
        if (!safe_url(value)) continue;

        GitSource src{value, "HEAD"};
        bool pinned = false;
        if (!fragment.empty()) {
            const auto eq2 = fragment.find('=');
            const auto kind = fragment.substr(0, eq2);
            const auto arg = eq2 == std::string::npos ? std::string{} : fragment.substr(eq2 + 1);
            if (arg.empty() || arg.front() == '-') pinned = true;
            else if (kind == "branch") src.ref = "refs/heads/" + arg;
            else if (kind == "tag") src.ref = "refs/tags/" + arg;
            else pinned = true;  // commit= and anything unknown
        }
        if (pinned) continue;
        if (std::find(result.begin(), result.end(), src) == result.end()) result.push_back(src);
    }
    return result;
}

std::optional<std::string> parse_ls_remote_head(const std::string& output) {
    std::istringstream in(output);
    std::string line;
    while (std::getline(in, line)) {
        const auto tab = line.find_first_of("\t ");
        const auto id = line.substr(0, tab);
        if (valid_commit(id)) return id;
    }
    return std::nullopt;
}

std::vector<std::string> find_updates(const std::vector<std::string>& candidates) {
    std::vector<std::string> updated;
    if (candidates.empty()) return updated;

    const auto state = load_state();
    for (const auto& heads : query_all(candidates, state)) {
        bool changed = false;
        for (const auto& [key, head] : heads.by_key) {
            const auto it = state.find(key);
            if (it == state.end()) {
                changed = true; // Unknown is not evidence of an installed build.
            } else if (it->second != head) {
                changed = true;     // keep the old head until record() after a build
            }
        }
        if (!heads.complete) std::cerr << "warning: incomplete upstream revision check for " << heads.package << "\n";
        if (changed) updated.push_back(heads.package);
    }
    return updated;
}

bool has_tracking(const std::string& name) {
    const auto state = load_state();
    const auto it = state.lower_bound(name + "\t");
    return it != state.end() && it->first.starts_with(name + "\t");
}

bool valid_revision(const Revision& revision) {
    return safe_url(revision.source.url) && valid_commit(revision.commit) &&
        revision.source.ref.find_first_of("\t\r\n") == std::string::npos &&
        (revision.source.ref == "HEAD" || revision.source.ref.starts_with("refs/heads/") ||
         revision.source.ref.starts_with("refs/tags/"));
}

std::set<std::string> tracked_packages() {
    std::set<std::string> names;
    for (const auto& [key, commit] : load_state()) {
        (void)commit;
        if (const auto separator = key.find('\t'); separator != std::string::npos)
            names.insert(key.substr(0, separator));
    }
    return names;
}

void record(const std::vector<BuiltPackage>& packages) {
    if (packages.empty()) return;
    std::filesystem::create_directories(state_path().parent_path());
    const auto lock_path = state_path().string() + ".lock";
    process::FileDescriptor lock{open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)};
    if (lock.get() < 0) throw source_error("cannot lock development-package state");
    int locked;
    do { locked = flock(lock.get(), LOCK_EX); } while (locked < 0 && errno == EINTR);
    if (locked < 0) throw source_error("cannot acquire development-package state lock");
    auto state = load_state();
    const auto original = state;
    for (const auto& package : packages) {
        if (package.name.empty() || package.name.find_first_of("\t\r\n") != std::string::npos)
            throw source_error("invalid built-package revision record");
        for (const auto& revision : package.revisions)
            if (!valid_revision(revision))
                throw source_error("invalid captured source revision");
        const auto prefix = package.name + "\t";
        for (auto it = state.lower_bound(prefix); it != state.end() && it->first.starts_with(prefix);)
            it = state.erase(it);
        for (const auto& revision : package.revisions)
            state[prefix + revision.source.url + "\t" + revision.source.ref] = revision.commit;
    }
    if (state != original) save_state(state);
}

}  // namespace pacmkr::devel
