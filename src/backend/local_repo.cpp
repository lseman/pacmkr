#include "pacmkr/backend/local_repo.h"
#include "pacmkr/core/optimize.h"
#include "pacmkr/core/process.h"
#include "pacmkr/core/atomic_file.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <stdexcept>
#include <system_error>

namespace pacmkr::local_repo {
namespace {
using Registry = std::map<std::string, std::filesystem::path>;

std::filesystem::path registry_path() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"))
        return std::filesystem::path{xdg} / "pacmkr" / "repositories";
    if (const char* home = std::getenv("HOME"))
        return std::filesystem::path{home} / ".config" / "pacmkr" / "repositories";
    throw std::runtime_error("HOME and XDG_CONFIG_HOME are not set");
}

class RegistryLock {
public:
    RegistryLock() {
        auto path = registry_path();
        std::filesystem::create_directories(path.parent_path());
        path += ".lock";
        descriptor_ = process::FileDescriptor{open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600)};
        if (descriptor_.get() < 0)
            throw std::system_error(errno, std::generic_category(), "cannot open repository registry lock");
        struct stat status{};
        if (fstat(descriptor_.get(), &status) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot inspect repository registry lock");
        if (!S_ISREG(status.st_mode)) throw std::runtime_error("repository registry lock must be a regular file");
        if (descriptor_.get() <= STDERR_FILENO) {
            int moved;
            do { moved = fcntl(descriptor_.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1); }
            while (moved < 0 && errno == EINTR);
            if (moved < 0)
                throw std::system_error(errno, std::generic_category(), "cannot move repository registry lock descriptor");
            descriptor_ = process::FileDescriptor{moved};
        }
        while (flock(descriptor_.get(), LOCK_EX) < 0) {
            if (errno != EINTR)
                throw std::system_error(errno, std::generic_category(), "cannot lock repository registry");
        }
    }
private:
    process::FileDescriptor descriptor_;
};

bool valid_name(const std::string& name) {
    return !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_' || c == '.';
    });
}

bool valid_package_name(const std::string& name) {
    return !name.empty() && name.front() != '-' && name.front() != '.' &&
        std::all_of(name.begin(), name.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '@' || c == '+' || c == '_' || c == '.' || c == '-';
        });
}

bool valid_directory(const std::string& directory) {
    return !directory.empty() && directory.find('\n') == std::string::npos &&
           directory.find('\0') == std::string::npos;
}

std::filesystem::path normalized_path(const std::filesystem::path& path) {
    const auto absolute = std::filesystem::absolute(path);
    if (std::find(absolute.begin(), absolute.end(), std::filesystem::path{".."}) != absolute.end())
        return (std::filesystem::weakly_canonical(absolute.parent_path()) / absolute.filename()).lexically_normal();
    return absolute.lexically_normal();
}

Registry load() {
    Registry repos;
    const auto path = registry_path();
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory ||
        (!error && status.type() == std::filesystem::file_type::not_found)) return repos;
    if (error) throw std::runtime_error("cannot read repository registry: " + path.string());
    process::FileDescriptor input{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    if (input.get() < 0) throw std::runtime_error("cannot open repository registry: " + path.string());
    struct stat opened{};
    if (fstat(input.get(), &opened) != 0 || !S_ISREG(opened.st_mode))
        throw std::runtime_error("cannot read repository registry: " + path.string());
    auto* file = fdopen(input.get(), "r");
    if (!file) throw std::runtime_error("cannot open repository registry stream: " + path.string());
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
    std::size_t line_number = 0;
    while (in.next(line)) {
        ++line_number;
        if (line.empty()) continue;
        const auto tab = line.find('\t');
        if (tab == std::string::npos || !valid_name(line.substr(0, tab)) ||
            !valid_directory(line.substr(tab + 1)) ||
            !repos.emplace(line.substr(0, tab), line.substr(tab + 1)).second)
            throw std::runtime_error("invalid repository registry record at line " +
                                     std::to_string(line_number) + ": " + path.string());
    }
    if (std::ferror(file) || !std::feof(file))
        throw std::runtime_error("cannot finish reading repository registry: " + path.string());
    return repos;
}

void save(const Registry& repos) {
    std::ostringstream output;
    for (const auto& [name, directory] : repos)
        output << name << '\t' << directory.string() << '\n';
    if (!output) throw std::runtime_error("cannot prepare repository registry");
    try { atomic_file::write_private(registry_path(), std::move(output).str()); }
    catch (const std::exception& error) {
        throw std::runtime_error("cannot write repository registry: " + std::string(error.what()));
    }
}

std::string required_tool(const std::string& tool) {
    auto path = optimize::find_tool(tool);
    if (!path) throw std::runtime_error(tool + " is required (install pacman)");
    return *path;
}

int execute(const std::string& path, const std::vector<std::string>& args) {
    std::vector<std::string> command;
    command.reserve(args.size() + 1);
    command.push_back(path);
    command.insert(command.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(command.size() + 1);
    for (auto& argument : command) argv.push_back(argument.data());
    argv.push_back(nullptr);
    const auto pid = fork();
    if (pid < 0) throw std::system_error(errno, std::generic_category(), "cannot start repository tool");
    if (pid == 0) {
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    process::Child child{pid};
    return child.wait().value_or(1);
}

std::filesystem::path database(const std::string& name,
                               const std::filesystem::path& directory) {
    return directory / (name + ".db.tar.gz");
}

void validate_destination(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory) return;
    if (error) throw std::system_error(error, "cannot inspect repository destination");
    if (std::filesystem::is_directory(status))
        throw std::runtime_error("repository destination is a directory: " + path.string());
}

class StagedArchive {
public:
    StagedArchive(const std::filesystem::path& source,
                  const std::optional<std::filesystem::path>& signature,
                  const std::filesystem::path& destination)
        : destination_(destination), destination_signature_(destination.string() + ".sig"),
          directory_((destination.parent_path() / ".pacmkr-repo-XXXXXX").string()) {
        if (!mkdtemp(directory_.data()))
            throw std::system_error(errno, std::generic_category(), "cannot stage repository archive");
        try {
            file_ = directory_ + "/archive";
            std::filesystem::copy_file(source, file_);
            if (signature) {
                signature_ = directory_ + "/signature";
                std::filesystem::copy_file(*signature, signature_);
            }
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~StagedArchive() { cleanup(); }
    StagedArchive(const StagedArchive&) = delete;
    StagedArchive& operator=(const StagedArchive&) = delete;
    void publish() {
        std::filesystem::rename(file_, destination_);
        if (!signature_.empty()) std::filesystem::rename(signature_, destination_signature_);
        else std::filesystem::remove(destination_signature_);
    }
private:
    void cleanup() noexcept {
        if (!file_.empty()) (void)::unlink(file_.c_str());
        if (!signature_.empty()) (void)::unlink(signature_.c_str());
        (void)::rmdir(directory_.c_str());
    }
    std::filesystem::path destination_, destination_signature_;
    std::string directory_, file_, signature_;
};

} // namespace

void print_help() {
    std::cout <<
        "Usage:\n"
        "  pacmkr-repo create <name> <directory>\n"
        "  pacmkr-repo add <name> <package.pkg.tar.zst>...\n"
        "  pacmkr-repo remove <name> <package-name>...\n"
        "  pacmkr-repo list\n"
        "  pacmkr-repo delete <name>\n";
}

int run(const std::vector<std::string>& args) {
    try {
        for (const auto& argument : args)
            if (argument.find('\0') != std::string::npos) throw std::runtime_error("repository argument contains NUL byte");
        if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
            print_help();
            return args.empty() ? 1 : 0;
        }
        const auto& action = args[0];
        std::optional<RegistryLock> registry_lock;
        if (action == "create" || action == "delete") registry_lock.emplace();
        auto repos = load();

        if (action == "list") {
            for (const auto& [name, directory] : repos)
                std::cout << name << "\t" << directory << "\n";
            return 0;
        }
        if (args.size() < 2 || !valid_name(args[1]))
            throw std::runtime_error("a valid repository name is required");
        const auto& name = args[1];

        if (action == "create") {
            if (args.size() != 3) throw std::runtime_error("create requires a directory");
            if (repos.count(name)) throw std::runtime_error("repository already exists: " + name);
            auto directory = std::filesystem::absolute(args[2]);
            if (!valid_directory(directory.string()))
                throw std::runtime_error("repository directory cannot contain newline or NUL bytes");
            directory = normalized_path(directory);
            std::filesystem::create_directories(directory);
            repos[name] = directory;
            save(repos);
            std::cout << "Registered " << name << " at " << directory << "\n";
            return 0;
        }
        auto found = repos.find(name);
        if (found == repos.end()) throw std::runtime_error("unknown repository: " + name);

        if (action == "delete") {
            if (args.size() != 2) throw std::runtime_error("delete accepts only a name");
            repos.erase(found);
            save(repos);
            std::cout << "Unregistered " << name << " (files were preserved)\n";
            return 0;
        }
        if ((action == "add" || action == "remove") && args.size() < 3)
            throw std::runtime_error(action + " requires at least one package");

        if (action == "add") {
            struct Input {
                std::filesystem::path archive;
                std::optional<std::filesystem::path> signature;
            };
            std::vector<Input> sources;
            sources.reserve(args.size() - 2);
            std::map<std::filesystem::path, std::filesystem::path> destinations;
            for (auto it = args.begin() + 2; it != args.end(); ++it) {
                auto source = std::filesystem::absolute(*it);
                if (!std::filesystem::is_regular_file(source))
                    throw std::runtime_error("package file not found: " + source.string());
                source = normalized_path(source);
                if (source.filename().string().find(".pkg.tar.") == std::string::npos)
                    throw std::runtime_error("not an Arch package archive: " + source.string());
                const auto [entry, inserted] = destinations.emplace(source.filename(), source);
                if (!inserted) {
                    if (entry->second != source)
                        throw std::runtime_error("conflicting repository archive filename: " + source.filename().string());
                    continue;
                }
                // Unsigned replacement also owns this path: it removes a
                // stale signature, so no other archive may publish there.
                const auto signature_name = std::filesystem::path{source.filename().string() + ".sig"};
                if (!destinations.emplace(signature_name, source).second)
                    throw std::runtime_error("conflicting repository archive filename: " + signature_name.string());
                auto signature_path = source;
                signature_path += ".sig";
                std::error_code error;
                const auto status = std::filesystem::symlink_status(signature_path, error);
                const bool missing = error == std::errc::no_such_file_or_directory ||
                    (!error && status.type() == std::filesystem::file_type::not_found);
                std::optional<std::filesystem::path> signature;
                if (!missing) {
                    if (error || !std::filesystem::is_regular_file(signature_path, error) || error)
                        throw std::runtime_error("invalid package signature file: " + signature_path.string());
                    signature = std::move(signature_path);
                }
                const auto destination = found->second / source.filename();
                if (source != destination) {
                    validate_destination(destination);
                    validate_destination(destination.string() + ".sig");
                }
                sources.push_back({std::move(source), std::move(signature)});
            }
            const auto tool = required_tool("repo-add");
            std::vector<std::string> tool_args{database(name, found->second).string()};
            tool_args.reserve(sources.size() + 1);
            std::vector<std::unique_ptr<StagedArchive>> staged;
            staged.reserve(sources.size());
            for (const auto& input : sources) {
                const auto& source = input.archive;
                auto destination = found->second / source.filename();
                if (source != destination)
                    staged.push_back(std::make_unique<StagedArchive>(source, input.signature, destination));
                tool_args.push_back(destination.string());
            }
            for (const auto& archive : staged) archive->publish();
            staged.clear();
            return execute(tool, tool_args);
        }
        if (action == "remove") {
            for (auto it = args.begin() + 2; it != args.end(); ++it)
                if (!valid_package_name(*it)) throw std::runtime_error("invalid package name for removal: " + *it);
            std::vector<std::string> tool_args{database(name, found->second).string()};
            tool_args.insert(tool_args.end(), args.begin() + 2, args.end());
            return execute(required_tool("repo-remove"), tool_args);
        }
        throw std::runtime_error("unknown repo action: " + action);
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << "\n";
        return 1;
    }
}

} // namespace pacmkr::local_repo
