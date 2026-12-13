#include "pacmkr/backend/devel.h"

#include "pacmkr/backend/aur.h"
#include "pacmkr/backend/aur_rpc.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/cancellation.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <spawn.h>
#include <poll.h>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <cctype>
#include <cstdio>
#include <fcntl.h>
#include <future>
#include <map>
#include <sstream>
#include <string_view>
#include <iostream>
#include <syncstream>

#include <sys/wait.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>

extern char** environ;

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

bool trackable_ref(std::string_view ref) {
    if (ref == "HEAD") return true;
    if (!ref.starts_with("refs/heads/") && !ref.starts_with("refs/tags/")) return false;
    if (ref.ends_with('/') || ref.ends_with('.') || ref.find("..") != ref.npos ||
        ref.find("@{") != ref.npos || ref.find_first_of(" ~^:?*[\\") != ref.npos) return false;
    for (const unsigned char c : ref) if (c < 0x20 || c == 0x7f) return false;
    while (!ref.empty()) {
        const auto slash = ref.find('/');
        const auto part = ref.substr(0, slash);
        if (part.empty() || part.starts_with('.') || part.ends_with(".lock")) return false;
        if (slash == ref.npos) break;
        ref.remove_prefix(slash + 1);
    }
    return true;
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

bool valid_state_name(std::string_view name) {
    return !name.empty() && std::none_of(name.begin(), name.end(), [](unsigned char c) {
        return c < 0x20 || c == 0x7f;
    });
}

bool valid_commit(const std::string& value) {
    return (value.size() == 40 || value.size() == 64) &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isxdigit(c); });
}

State load_state(bool fail_on_io_error = false) {
    State state;
    const auto unreadable = [&]() -> State {
        if (fail_on_io_error) throw source_error("cannot read development-package state before recording");
        return {};
    };
    std::set<std::string> conflicting_packages;
    process::FileDescriptor input{open(state_path().c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    struct stat status{};
    if (input.get() < 0) return errno == ENOENT ? State{} : unreadable();
    if (fstat(input.get(), &status) != 0 || !S_ISREG(status.st_mode)) return unreadable();
    auto* file = fdopen(input.get(), "r");
    if (!file) return unreadable();
    (void)input.release();
    struct Lines {
        std::FILE* file;
        char* buffer{};
        std::size_t capacity{};
        ~Lines() { std::free(buffer); std::fclose(file); }
        bool next(std::string& line) {
            const auto count = ::getdelim(&buffer, &capacity, '\n', file);
            if (count < 0) return false;
            line.assign(buffer, static_cast<std::size_t>(count));
            if (!line.empty() && line.back() == '\n') line.pop_back();
            return true;
        }
    } in{file};
    std::string line;
    // Legacy observations were not proof of a built/installed revision.
    if (!in.next(line)) return std::ferror(file) || !std::feof(file) ? unreadable() : State{};
    if (line != "PACMKR-DEVEL-2") return std::ferror(file) ? unreadable() : State{};
    while (in.next(line)) {
        const auto last = line.rfind('\t');
        if (last == std::string::npos || last + 1 >= line.size()) continue;
        const auto first = line.find('\t');
        const auto second = line.find('\t', first + 1);
        if (!valid_state_name(std::string_view(line).substr(0, first)) || second == std::string::npos || second >= last ||
            line.find('\t', second + 1) != last)
            continue;
        Revision revision{{line.substr(first + 1, second - first - 1), line.substr(second + 1, last - second - 1)},
                          line.substr(last + 1)};
        if (!valid_revision(revision)) continue;
        const auto name = line.substr(0, first);
        if (conflicting_packages.contains(name)) continue;
        const auto [entry, inserted] = state.emplace(line.substr(0, last), revision.commit);
        if (!inserted && entry->second != revision.commit) {
            // Partial tracking would hide other sources from discovery. Once
            // a source has conflicting built revisions, distrust this package.
            conflicting_packages.insert(name);
            const auto prefix = name + "\t";
            for (auto it = state.lower_bound(prefix); it != state.end() && it->first.starts_with(prefix);)
                it = state.erase(it);
        }
    }
    // A valid prefix followed by a read failure is not installed-build proof.
    if (std::ferror(file) || !std::feof(file)) return unreadable();
    return state;
}

void save_state(const State& state) {
    std::ostringstream output;
    output << "PACMKR-DEVEL-2\n";
    for (const auto& [key, head] : state) output << key << '\t' << head << '\n';
    if (!output) throw source_error("cannot prepare development-package state");
    try { atomic_file::write_private(state_path(), std::move(output).str()); }
    catch (const std::exception& error) {
        throw source_error("cannot write development-package state: " + std::string(error.what()));
    }
}

/// Run `git ls-remote` with a hard timeout and a restricted protocol set.
std::optional<std::string> ls_remote(const GitSource& src, const process::SignalCancellation& cancellation) {
    int fds[2];
    if (process::pipe_cloexec(fds) != 0) return std::nullopt;
    process::FileDescriptor read_end{fds[0]}, write_end{fds[1]};
    std::vector<std::string> environment;
    for (char** entry = environ; *entry; ++entry) {
        const std::string_view value{*entry};
        if (!value.starts_with("GIT_TERMINAL_PROMPT=") &&
            !value.starts_with("GIT_ALLOW_PROTOCOL=") && !value.starts_with("GIT_SSH_COMMAND="))
            environment.emplace_back(value);
    }
    environment.insert(environment.end(), {"GIT_TERMINAL_PROMPT=0",
        "GIT_ALLOW_PROTOCOL=https:http:git:ssh", "GIT_SSH_COMMAND=ssh -o BatchMode=yes"});
    std::vector<char*> envp;
    for (auto& value : environment) envp.push_back(value.data());
    envp.push_back(nullptr);
    std::vector<std::string> arguments{"git", "ls-remote", "--", src.url, src.ref};
    if (src.ref.starts_with("refs/tags/")) arguments.push_back(src.ref + "^{}");
    std::vector<char*> argv;
    for (auto& value : arguments) argv.push_back(value.data());
    argv.push_back(nullptr);
    struct Actions {
        posix_spawn_file_actions_t value;
        bool initialized{false};
        ~Actions() { if (initialized) posix_spawn_file_actions_destroy(&value); }
    };
    Actions cleanup{};
    if (posix_spawn_file_actions_init(&cleanup.value) != 0) return std::nullopt;
    cleanup.initialized = true;
    auto* action = &cleanup.value;
    if (posix_spawn_file_actions_adddup2(action, write_end.get(), STDOUT_FILENO) != 0 ||
        posix_spawn_file_actions_addclose(action, read_end.get()) != 0 ||
        posix_spawn_file_actions_addclose(action, write_end.get()) != 0 ||
        posix_spawn_file_actions_addopen(action, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0)
        return std::nullopt;
    struct Attributes {
        posix_spawnattr_t value;
        bool initialized{false};
        ~Attributes() { if (initialized) posix_spawnattr_destroy(&value); }
    } attributes{};
    if (posix_spawnattr_init(&attributes.value) != 0) return std::nullopt;
    attributes.initialized = true;
    if (posix_spawnattr_setpgroup(&attributes.value, 0) != 0 ||
        posix_spawnattr_setflags(&attributes.value, POSIX_SPAWN_SETPGROUP) != 0)
        return std::nullopt;
    pid_t child;
    if (posix_spawnp(&child, "git", action, &attributes.value, argv.data(), envp.data()) != 0)
        return std::nullopt;
    process::Child process{child};
    write_end.reset();
    // Keep the leader unreaped until its entire group has been killed; this
    // prevents a reused PID/PGID from being targeted during cleanup.
    struct Group {
        pid_t pid;
        ~Group() { if (pid > 0) kill(-pid, SIGKILL); }
    } group{child};
    const auto started = std::chrono::steady_clock::now();
    auto kill_deadline = started + std::chrono::seconds(21);
    bool failed = false, terminating = false;
    std::string out;
    const auto consume = [&] {
        char buf[4096];
        const auto n = read(read_end.get(), buf, sizeof buf);
        if (n > 0) {
            if (out.size() + static_cast<size_t>(n) > (1u << 20)) return false;
            out.append(buf, static_cast<size_t>(n));
        } else if (n == 0) read_end.reset();
        else if (errno != EINTR && errno != EAGAIN) return false;
        return true;
    };
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (!terminating && (cancellation.signal() || now - started >= std::chrono::seconds(20))) {
            failed = terminating = true;
            kill(-child, cancellation.signal() ? cancellation.signal() : SIGTERM);
            kill_deadline = now + std::chrono::seconds(1);
        }
        if (terminating && now >= kill_deadline) kill(-child, SIGKILL);
        pollfd output{read_end.get(), POLLIN, 0};
        const auto ready = poll(&output, 1, 25);
        if (ready < 0 && errno != EINTR) { failed = true; break; }
        if (ready > 0 && output.revents && !consume()) { failed = true; break; }
        siginfo_t status{};
        if (waitid(P_PID, static_cast<id_t>(child), &status, WEXITED | WNOHANG | WNOWAIT) < 0) {
            if (errno == EINTR) continue;
            failed = true;
            break;
        }
        if (status.si_pid == child) {
            kill(-child, SIGKILL); // descendants must not hold the output open
            if (read_end.get() >= 0) {
                const auto flags = fcntl(read_end.get(), F_GETFL);
                if (flags < 0 || fcntl(read_end.get(), F_SETFL, flags | O_NONBLOCK) < 0) failed = true;
                else {
                    for (;;) {
                        pollfd remaining{read_end.get(), POLLIN, 0};
                        if (read_end.get() < 0 || poll(&remaining, 1, 0) <= 0 || !remaining.revents) break;
                        if (!consume()) { failed = true; break; }
                    }
                }
            }
            break;
        }
    }
    kill(-child, SIGKILL);
    group.pid = 0; // group cleanup finished before reaping the leader
    read_end.reset();
    if (process.wait().value_or(128) != 0 || failed || cancellation.signal()) return std::nullopt;
    return parse_ls_remote_head(out, src.ref);
}

std::optional<std::string> fetch_srcinfo(const std::string& base) {
    auto response = aur_rpc::download("/cgit/aur.git/plain/.SRCINFO?h=" + detail::url_encode(base),
                                      std::chrono::seconds(5), std::chrono::seconds(15));
    if (response.status != 200) {
        std::osyncstream(std::cerr) << "warning: cannot fetch AUR recipe metadata for " << base << ": "
                  << (response.status ? "HTTP " + std::to_string(response.status)
                                      : response.error.empty() ? "incomplete response" : response.error) << '\n';
        return std::nullopt;
    }
    return std::move(response.body);
}

struct Heads {
    std::string package;
    std::map<std::string, std::string> by_key;  // state key -> head
    bool complete{true};
    std::vector<GitSource> sources;
};

Heads known_sources(const std::string& name, const State& state) {
    Heads heads{name, {}, true, {}};
    std::vector<GitSource> sources;
    const auto prefix = name + "\t";
    for (auto entry = state.lower_bound(prefix);
         entry != state.end() && entry->first.starts_with(prefix); ++entry) {
        const auto& key = entry->first;
        const auto separator = key.find('\t', prefix.size());
        if (separator != std::string::npos)
            sources.push_back({key.substr(prefix.size(), separator - prefix.size()), key.substr(separator + 1)});
    }
    heads.sources = std::move(sources);
    return heads;
}

// Workers claim new work as soon as they finish; result slots have one writer.
// Futures join before the borrowed function and index counter leave scope.
template<class Function>
void parallel_checks(size_t count, Function function) {
    std::atomic<size_t> next{};
    std::vector<std::future<void>> workers;
    for (size_t i = 0; i < std::min(count, kMaxParallel); ++i)
        workers.push_back(std::async(std::launch::async, [&] {
            for (;;) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= count) return;
                function(index);
            }
        }));
    for (auto& worker : workers) worker.get();
}

std::vector<Heads> query_all(const std::vector<std::string>& names, const State& state) {
    std::vector<Heads> all(names.size());
    std::vector<std::string> unknown;
    for (size_t i = 0; i < names.size(); ++i) {
        all[i] = known_sources(names[i], state);
        if (all[i].sources.empty()) unknown.push_back(names[i]);
    }
    if (!unknown.empty()) {
        // The shared RPC client bounds/deduplicates metadata requests. Failed
        // batches do not suppress successful packages from other batches.
        const auto metadata = aur_rpc::info(unknown);
        for (const auto& failure : metadata.failures)
            std::cerr << "warning: AUR development metadata unavailable: " << failure.message << '\n';
        std::map<std::string, std::string> bases;
        for (const auto& package : metadata.packages)
            bases.emplace(package.at("Name").get<std::string>(),
                          package.at("PackageBase").get<std::string>());
        std::map<std::string, std::vector<size_t>> members;
        for (size_t i = 0; i < all.size(); ++i) {
            if (!all[i].sources.empty()) continue;
            const auto base = bases.find(all[i].package);
            if (base == bases.end()) all[i].complete = false;
            else members[base->second].push_back(i);
        }
        // Distinct bases own disjoint result slots; only the parent mutates
        // the grouping map, before workers start.
        std::vector<std::pair<std::string, std::vector<size_t>>> downloads(members.begin(), members.end());
        parallel_checks(downloads.size(), [&](size_t i) {
            const auto& [base, indices] = downloads[i];
            const auto srcinfo = fetch_srcinfo(base);
            const auto sources = srcinfo ? parse_git_sources(*srcinfo) : std::vector<GitSource>{};
            for (const auto index : indices) {
                all[index].complete = srcinfo.has_value();
                all[index].sources = sources;
            }
        });
    }
    using Key = std::pair<std::string, std::string>;
    std::map<Key, size_t> positions;
    std::vector<GitSource> unique;
    for (const auto& package : all)
        for (const auto& source : package.sources)
            if (positions.emplace(Key{source.url, source.ref}, unique.size()).second)
                unique.push_back(source);
    std::vector<std::optional<std::string>> heads(unique.size());
    // Metadata uses no subprocesses. Scope signal handling to the Git phase;
    // interrupting an HTTP-only phase retains the caller's normal handlers.
    process::SignalCancellation cancellation;
    parallel_checks(unique.size(), [&](size_t i) {
        if (!cancellation.signal()) heads[i] = ls_remote(unique[i], cancellation);
    });
    if (const auto signal = cancellation.signal()) throw cancelled_error(128 + signal);
    for (auto& package : all) {
        for (const auto& source : package.sources) {
            const auto& head = heads[positions.at({source.url, source.ref})];
            if (!head) { package.complete = false; continue; }
            package.by_key[package.package + "\t" + source.url + "\t" + source.ref] = *head;
        }
        package.sources.clear();
    }
    if (const auto signal = cancellation.signal()) throw cancelled_error(128 + signal);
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
        if (!trackable_ref(src.ref)) continue;
        if (std::find(result.begin(), result.end(), src) == result.end()) result.push_back(src);
    }
    return result;
}

std::optional<std::string> parse_ls_remote_head(const std::string& output, const std::string& ref) {
    std::istringstream in(output);
    std::string line;
    std::optional<std::string> exact;
    const auto peeled = ref.starts_with("refs/tags/") ? ref + "^{}" : std::string{};
    while (std::getline(in, line)) {
        const auto tab = line.find_first_of("\t ");
        const auto id = line.substr(0, tab);
        if (!valid_commit(id)) continue;
        if (ref.empty()) return id;
        if (tab == std::string::npos) continue;
        const auto returned_ref = trim(line.substr(tab + 1));
        if (!peeled.empty() && returned_ref == peeled) return id;
        if (returned_ref == ref) exact = id;
    }
    return exact;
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
    return safe_url(revision.source.url) && valid_commit(revision.commit) && trackable_ref(revision.source.ref);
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
    std::map<std::string, State> updates;
    for (const auto& package : packages) {
        if (!valid_state_name(package.name)) throw source_error("invalid built-package revision record");
        State revisions;
        for (const auto& revision : package.revisions) {
            if (!valid_revision(revision)) throw source_error("invalid captured source revision");
            const auto key = revision.source.url + "\t" + revision.source.ref;
            const auto [entry, inserted] = revisions.emplace(key, revision.commit);
            if (!inserted && entry->second != revision.commit)
                throw source_error("conflicting captured source revisions");
        }
        const auto [entry, inserted] = updates.try_emplace(package.name, std::move(revisions));
        if (!inserted && entry->second != revisions) throw source_error("conflicting captured package revisions");
    }
    std::filesystem::create_directories(state_path().parent_path());
    const auto lock_path = state_path().string() + ".lock";
    process::FileDescriptor lock{open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600)};
    struct stat lock_status{};
    if (lock.get() < 0 || fstat(lock.get(), &lock_status) != 0 || !S_ISREG(lock_status.st_mode))
        throw source_error("cannot open regular development-package state lock");
    int locked;
    do { locked = flock(lock.get(), LOCK_EX); } while (locked < 0 && errno == EINTR);
    if (locked < 0) throw source_error("cannot acquire development-package state lock");
    auto state = load_state(true);
    const auto original = state;
    for (const auto& [name, revisions] : updates) {
        const auto prefix = name + "\t";
        for (auto it = state.lower_bound(prefix); it != state.end() && it->first.starts_with(prefix);)
            it = state.erase(it);
        for (const auto& [key, commit] : revisions) state[prefix + key] = commit;
    }
    if (state != original) save_state(state);
}

}  // namespace pacmkr::devel
