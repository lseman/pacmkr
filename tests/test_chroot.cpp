#include "pacmkr/build/build.h"
#include "pacmkr/build/chroot.h"
#include "pacmkr/build/checkpoint.h"
#include "pacmkr/build/provenance.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include <json.hpp>
#include <set>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/resource.h>
#include <csignal>
#include <cerrno>
#include <sys/stat.h>
#include <string_view>

namespace fs = std::filesystem;
namespace {
const auto parent = getpid();
pid_t output_fault_owner{};
int output_fault_descriptor = -1;
bool output_fault_seen{}, output_fault_configuration{}, output_fault_partial{}, output_fault_partial_written{};
struct OutputFailure {
    explicit OutputFailure(bool configuration = false, bool partial = false) {
        assert(output_fault_owner == 0);
        output_fault_owner = getpid();
        output_fault_descriptor = -1;
        output_fault_seen = output_fault_partial_written = false;
        output_fault_configuration = configuration;
        output_fault_partial = partial;
    }
    ~OutputFailure() { output_fault_owner = 0; }
};
unsigned int installs{};
std::vector<std::string> installed;
std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
void write(const fs::path& path, const std::string& text) { std::ofstream(path) << text; }
template<class F> void fails(F action, const std::string& message) {
    try { action(); }
    catch (const std::exception& e) {
        if (std::string(e.what()).find(message) == std::string::npos) std::cerr << e.what() << '\n';
        assert(std::string(e.what()).find(message) != std::string::npos);
        return;
    }
    assert(false && "expected chroot failure");
}
int command(std::vector<std::string> arguments) {
    const auto child = fork(); assert(child >= 0);
    if (child == 0) {
        std::vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        execvp(argv.front(), argv.data()); _exit(127);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
}
extern "C" ssize_t __real_write(int, const void*, std::size_t);
extern "C" int __real_close(int);
extern "C" ssize_t __wrap_write(int descriptor, const void* data, std::size_t size) {
    if (getpid() == output_fault_owner && output_fault_descriptor < 0 && size &&
        (output_fault_configuration ? std::string_view(static_cast<const char*>(data), size).starts_with("source /etc/makepkg.conf\n") :
            static_cast<const char*>(data)[0] == '{')) {
        struct stat status{};
        if (fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode))
            output_fault_descriptor = descriptor;
    }
    if (getpid() == output_fault_owner && descriptor == output_fault_descriptor && output_fault_partial) {
        if (!output_fault_partial_written) {
            output_fault_partial_written = true;
            return __real_write(descriptor, data, size < 8 ? size : 8);
        }
        output_fault_seen = true;
        errno = EIO;
        return -1;
    }
    return __real_write(descriptor, data, size);
}
extern "C" int __wrap_close(int descriptor) {
    if (getpid() == output_fault_owner && descriptor == output_fault_descriptor) {
        output_fault_descriptor = -1;
        if (output_fault_partial) return __real_close(descriptor);
        output_fault_seen = true;
        (void)__real_close(descriptor);
        errno = EIO;
        return -1;
    }
    return __real_close(descriptor);
}
namespace pacmkr::alpm {
bool uses_system_root() { return false; }
void reload() { assert(getpid() == parent); }
std::string build_environment_snapshot() { assert(getpid() == parent); return "/fixture\n/database\n"; }
int install_sync_packages(const std::vector<std::string>&, const std::vector<std::string>&, bool) {
    assert(false && "chroot dependencies must never be installed on the host"); return 1;
}
int install_files(const std::vector<std::string>& paths, bool, const std::set<std::string>&) {
    assert(getpid() == parent); ++installs; installed = paths; return 0;
}
Package load_package_file(const std::string& path) {
    assert(getpid() == parent);
    Package result;
    const auto filename = fs::path(path).filename().string();
    result.name = filename.substr(0, filename.find("-1-1-any"));
    result.version = "1-1"; result.arch = "any";
    return result;
}
}
int main() {
    if (getuid() == 0 || geteuid() == 0) return 77;
    using namespace pacmkr;
    char pattern[] = "/tmp/pacmkr-chroot-XXXXXX";
    const auto temporary = mkdtemp(pattern); assert(temporary);
    const fs::path root = temporary, tools = root / "tools", control = root / "control", output = root / "output";
    fs::create_directories(tools); fs::create_directory(control); fs::create_directory(output);
    const auto clean = root / "clean root's copy";
    fs::create_directories(clean / "root/etc");
    write(clean / "root/.arch-chroot", "v6\n");
    write(clean / "root/etc/makepkg.conf", "CARCH='x86_64'\n");
    write(clean / "root/etc/pacman.conf", "[options]\n");
    write(tools / "sudo", "#!/bin/sh\n[ \"$1\" = -v ] || exit 97\nexit 0\n");
    write(tools / "makepkg", "#!/bin/sh\n: > \"$PACMKR_CHROOT_CONTROL/host-makepkg\"\nexit 99\n");
    write(tools / "makechrootpkg", R"SH(#!/bin/bash
set -eu
source PKGBUILD
base=${pkgbase:-${pkgname[0]}}
printf '%s\0' "$@" > "$PACMKR_CHROOT_CONTROL/$base.args"
printf 'build\n' >> "$PACMKR_CHROOT_CONTROL/$base.builds"
[ ! -f "$PACMKR_CHROOT_CONTROL/$base.fail" ] || exit 7
if [[ $base = consumer ]]; then
    case "$*" in *'-I '*'dep-a-1-1-any.pkg.tar.xz'*'-I '*'dep-b-1-1-any.pkg.tar.xz'*) ;; *) exit 91;; esac
fi
mkdir "$PKGDEST/metadata"
for name in "${pkgname[@]}"; do
    printf 'pkgname = %s\npkgbase = %s\npkgver = 1-1\narch = any\n' "$name" "$base" > "$PKGDEST/metadata/.PKGINFO"
    bsdtar -cJf "$PKGDEST/$name-1-1-any.pkg.tar.xz" -C "$PKGDEST/metadata" .PKGINFO
done
rm -r "$PKGDEST/metadata"
)SH");
    write(tools / "gpg", R"SH(#!/bin/sh
printf '%s\0' "$@" > "$PACMKR_CHROOT_CONTROL/gpg.args"
while [ "$#" -gt 0 ]; do
    if [ "$1" = --output ]; then output=$2; shift; fi
    shift
done
if [ -f "$PACMKR_CHROOT_CONTROL/sign.fail" ]; then
    printf 'partial signature\n' > "$output"
    exit 9
fi
[ ! -f "$PACMKR_CHROOT_CONTROL/sign.missing" ] || exit 0
if [ -f "$PACMKR_CHROOT_CONTROL/sign.empty" ]; then : > "$output"; exit 0; fi
printf 'fixture signature\n' > "$output"
)SH");
    for (const auto& item : fs::directory_iterator(tools)) fs::permissions(item.path(), fs::perms::owner_all);
    const std::string original_path = std::getenv("PATH") ? std::getenv("PATH") : "";
    setenv("PATH", (tools.string() + ':' + original_path).c_str(), 1);
    setenv("PACMKR_CHROOT_CONTROL", control.c_str(), 1);
    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
    setenv("XDG_STATE_HOME", (root / "state").c_str(), 1);
    const auto dependency = root / "dependency dir 'one", consumer = root / "consumer";
    fs::create_directory(dependency); fs::create_directory(consumer);
    write(dependency / "PKGBUILD", "pkgbase=dep\npkgname=('dep-a' 'dep-b')\npkgver=1\npkgrel=1\narch=('any')\npackage_dep-a() { :; }\npackage_dep-b() { :; }\n");
    write(consumer / "PKGBUILD", "pkgname=consumer\npkgver=1\npkgrel=1\narch=('any')\ndepends=('dep-a' 'dep-b')\npackage() { :; }\n");
    const std::map<std::string, std::vector<std::string>> edges{{"dep-a", {}}, {"dep-b", {"dep-a"}}, {"consumer", {"dep-b"}}};
    const std::map<std::string, std::string> directories{{"dep-a", dependency.string()}, {"dep-b", dependency.string()}, {"consumer", consumer.string()}};
    cli::Cli options;
    options.chroot = clean; options.syncdeps = true;
    options.mflags = {"-j2"};
    options.lto = options.mold = options.graphite = options.polly = cli::OptMode::Disabled;
    options.extra_env = {"PKGDEST=" + output.string(), "LITERAL=a'quoted value; $(false)"};
    options.checkpoint = root / "checkpoint.json";
    write(control / "consumer.fail", "");
    assert(build::run_build_plan(edges, directories, options, {}, 2, {"consumer"}) == 7);
    assert(installs == 0 && read(control / "dep.builds") == "build\n");
    fs::remove(control / "consumer.fail");
    auto saved = build::checkpoint::read(options.checkpoint);
    assert(build::run_build_plan(saved.plan.dependencies, saved.plan.directories, saved.options, saved.config, 2, saved.plan.build_only) == 0);
    assert(installs == 0 && read(control / "dep.builds") == "build\n");
    assert(read(control / "consumer.builds") == "build\nbuild\n");
    assert(!fs::exists(control / "host-makepkg"));
    const auto arguments = read(control / "dep.args");
    assert(arguments.find(clean.string()) != std::string::npos);
    assert(arguments.find("-c\0-T\0", 0, 6) != std::string::npos);
    assert(arguments.find("/startdir/PKGBUILD") != std::string::npos);
    assert(arguments.find("/pacmkr/chroot-makepkg.conf") != std::string::npos);
    const auto root_config = read(clean / "root/etc/makepkg.conf");
    write(clean / "root/etc/makepkg.conf", root_config + "# changed\n");
    fails([&] { build::checkpoint::Session session(saved.plan, saved.options, saved.config); }, "configuration, tools or environment changed");
    write(clean / "root/etc/makepkg.conf", root_config);

    options.checkpoint.clear(); options.install = true; options.sign = true; options.key = "test key's name";
    assert(build::run_build_plan(edges, directories, options, {}, 2) == 0);
    assert(installs == 1 && installed.size() == 3);
    for (const auto& path : installed) assert(fs::is_regular_file(path + ".sig"));
    assert(read(control / "gpg.args").find(*options.key) != std::string::npos);
    write(control / "sign.fail", "");
    assert(build::run_build_plan(edges, directories, options, {}, 2) != 0 && installs == 1);
    fs::remove(control / "sign.fail");

    // Publication must not follow stale temporary aliases or replace a good
    // archive when a real copy fails part way through.
    build::chroot::Invocation publication;
    publication.products = root / "publication-products";
    publication.destination = root / "publication";
    publication.manifest = root / "publication.json";
    publication.recipe = dependency / "PKGBUILD";
    publication.base = "dep";
    publication.names = {"dep-a"};
    fs::create_directory(publication.products);
    fs::create_directory(publication.destination);
    const std::string archive_name = "dep-a-1-1-any.pkg.tar.xz";
    const auto source_archive = publication.products / archive_name;
    fs::copy_file(output / archive_name, source_archive);
    fs::permissions(source_archive, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
    const auto published = publication.destination / archive_name;
    const auto predictable = published.string() + ".pacmkr-tmp-" + std::to_string(getpid());
    const auto untouched = root / "untouched-publication-target";
    write(untouched, "retain this file\n");
    fs::create_symlink(untouched, predictable);
    auto publication_options = options;
    publication_options.sign = false;
    build::chroot::publish(publication, publication_options);
    assert(fs::is_symlink(predictable) && !fs::is_symlink(published));
    assert(read(untouched) == "retain this file\n");
    assert(read(published) == read(source_archive));
    assert(fs::status(published).permissions() == fs::status(source_archive).permissions());
    const auto previous_manifest = read(publication.manifest);
    const auto previous_archive = read(published);
    const auto replacement_metadata = root / "replacement-metadata";
    fs::create_directory(replacement_metadata);
    write(replacement_metadata / ".PKGINFO", "pkgname = dep-a\npkgbase = dep\npkgver = 1-1\narch = any\npkgdesc = replacement archive\n");
    assert(command({"bsdtar", "-cJf", source_archive.string(), "-C", replacement_metadata.string(), ".PKGINFO"}) == 0);
    assert(read(source_archive) != previous_archive && fs::file_size(source_archive) > 16);
    const auto previous_signature = published.string() + ".sig";
    write(previous_signature, "retain previous signature\n");
    const auto assert_unpublished = [&] {
        assert(read(published) == previous_archive);
        assert(read(publication.manifest) == previous_manifest);
        assert(read(previous_signature) == "retain previous signature\n");
    };
    const auto replacement_info = read(replacement_metadata / ".PKGINFO");
    for (const auto& [key, value] : {std::pair{"pkgname", "dep-a"}, std::pair{"pkgbase", "dep"},
                                   std::pair{"pkgver", "1-1"}, std::pair{"arch", "any"}}) {
        for (const bool identical : {false, true}) {
            write(replacement_metadata / ".PKGINFO", std::string(key) + " = " +
                (identical ? value : "different") + '\n' + replacement_info);
            assert(command({"bsdtar", "-cJf", source_archive.string(), "-C", replacement_metadata.string(), ".PKGINFO"}) == 0);
            fails([&] { build::chroot::publish(publication, publication_options); }, "duplicate identity field in devtools output");
            assert_unpublished();
        }
    }
    for (const auto* field : {"pkgver = ", "pkgdesc = "}) {
        auto binary_info = replacement_info;
        const auto position = binary_info.find(field);
        assert(position != std::string::npos);
        binary_info.insert(position + std::string_view(field).size(), 1, '\0');
        write(replacement_metadata / ".PKGINFO", binary_info);
        assert(command({"bsdtar", "-cJf", source_archive.string(), "-C", replacement_metadata.string(), ".PKGINFO"}) == 0);
        fails([&] { build::chroot::publish(publication, publication_options); }, "NUL byte in devtools package metadata");
        assert_unpublished();
    }
    write(replacement_metadata / ".PKGINFO", replacement_info + "depend = alpha\ndepend = beta\n");
    assert(command({"bsdtar", "-cJf", source_archive.string(), "-C", replacement_metadata.string(), ".PKGINFO"}) == 0);
    publication.names.push_back("dep-b");
    fails([&] { build::chroot::publish(publication, publication_options); }, "missing devtools output for dep-b");
    assert_unpublished();
    publication.names.pop_back();
    const auto extra_archive = publication.products / "zz-extra.pkg.tar.xz";
    fs::copy_file(source_archive, extra_archive);
    fails([&] { build::chroot::publish(publication, publication_options); }, "does not match the requested package base");
    assert_unpublished();
    write(extra_archive, "corrupt archive\n");
    fails([&] { build::chroot::publish(publication, publication_options); }, "cannot read chroot archive metadata");
    assert_unpublished();
    fs::remove(extra_archive);
    fs::remove(previous_signature);
    rlimit previous_limit{};
    assert(getrlimit(RLIMIT_FSIZE, &previous_limit) == 0 && previous_limit.rlim_max >= 16);
    struct sigaction ignore{}, previous_signal{};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    assert(sigaction(SIGXFSZ, &ignore, &previous_signal) == 0);
    auto limited = previous_limit;
    limited.rlim_cur = 16;
    assert(setrlimit(RLIMIT_FSIZE, &limited) == 0);
    fails([&] { build::chroot::publish(publication, publication_options); }, "cannot copy file");
    assert(setrlimit(RLIMIT_FSIZE, &previous_limit) == 0);
    assert(sigaction(SIGXFSZ, &previous_signal, nullptr) == 0);
    assert(read(published) == previous_archive);
    assert(read(publication.manifest) == previous_manifest);
    for (const auto& item : fs::directory_iterator(publication.destination))
        assert(item.path() == published || item.path() == predictable);

    {
        OutputFailure failure;
        fails([&] { build::chroot::publish(publication, publication_options); }, "cannot close private file");
        assert(output_fault_seen);
    }
    assert(read(publication.manifest) == previous_manifest);
    for (const auto& item : fs::directory_iterator(root)) {
        assert(!item.path().filename().string().starts_with("publication.json.tmp-"));
        assert(!item.path().filename().string().starts_with(".pacmkr-tmp-"));
    }
    publication_options.chroot_manifest = publication.manifest;
    // Archive replacement precedes manifest publication. An old manifest must
    // therefore reject the new bytes until the complete retry succeeds.
    fails([&] { (void)build::chroot::archives(publication_options, publication.recipe); }, "archive or signature changed");
    const auto manifest_alias = publication.manifest.string() + ".tmp-" + std::to_string(getpid());
    fs::create_symlink(untouched, manifest_alias);
    build::chroot::publish(publication, publication_options);
    assert(fs::is_symlink(manifest_alias) && !fs::is_symlink(publication.manifest));
    assert(read(untouched) == "retain this file\n");
    assert(read(publication.manifest) != previous_manifest);
    const auto manifest_permissions = fs::status(publication.manifest).permissions();
    assert((manifest_permissions & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    assert(build::chroot::archives(publication_options, publication.recipe) == std::vector<std::string>{published.string()});
    const auto valid_manifest = read(publication.manifest);
    auto invalid_manifest_options = publication_options;
    invalid_manifest_options.chroot_manifest = publication.manifest.string() + std::string(1, '\0') + "suffix";
    fails([&] { (void)build::chroot::archives(invalid_manifest_options, publication.recipe); }, "cannot read complete chroot result manifest");
    const auto invalid_manifest = root / "invalid-manifest.json";
    invalid_manifest_options.chroot_manifest = invalid_manifest;
    std::ofstream(invalid_manifest) << valid_manifest;
    fs::resize_file(invalid_manifest, 1024 * 1024 + 1);
    fails([&] { (void)build::chroot::archives(invalid_manifest_options, publication.recipe); }, "cannot read complete chroot result manifest");
    fs::remove(invalid_manifest);
    assert(mkfifo(invalid_manifest.c_str(), 0600) == 0);
    fails([&] { (void)build::chroot::archives(invalid_manifest_options, publication.recipe); }, "cannot read complete chroot result manifest");
    fs::remove(invalid_manifest);
    fs::create_directory(invalid_manifest);
    fails([&] { (void)build::chroot::archives(invalid_manifest_options, publication.recipe); }, "cannot read complete chroot result manifest");
    fs::remove(invalid_manifest);
    const auto output_parent_alias = root / "output-parent-alias";
    fs::create_directory_symlink(published.parent_path(), output_parent_alias);
    for (const auto& duplicate_path : {published, published.parent_path() / "." / published.filename(),
                                      output_parent_alias / published.filename()}) {
        auto duplicate_manifest = nlohmann::json::parse(valid_manifest);
        auto duplicate = duplicate_manifest["archives"].front();
        duplicate["path"] = duplicate_path.string();
        duplicate_manifest["archives"].push_back(std::move(duplicate));
        std::ofstream(invalid_manifest) << duplicate_manifest;
        fails([&] { (void)build::chroot::archives(invalid_manifest_options, publication.recipe); }, "duplicate archive in chroot result manifest");
    }
    std::ofstream(invalid_manifest) << valid_manifest;
    assert(build::chroot::archives(invalid_manifest_options, publication.recipe) == std::vector<std::string>{published.string()});
    fs::remove(invalid_manifest);
    assert(read(publication.manifest) == valid_manifest);
    for (const auto& item : fs::directory_iterator(root)) {
        assert(!item.path().filename().string().starts_with("publication.json.tmp-") || item.path() == manifest_alias);
        assert(!item.path().filename().string().starts_with(".pacmkr-tmp-"));
    }

    publication_options.sign = true;
    build::chroot::publish(publication, publication_options);
    const auto signed_manifest = read(publication.manifest);
    const auto signed_archive = read(published);
    const auto signature = published.string() + ".sig";
    assert(read(signature) == "fixture signature\n");
    write(replacement_metadata / ".PKGINFO", "pkgname = dep-a\npkgbase = dep\npkgver = 1-1\narch = any\npkgdesc = signing replacement\n");
    assert(command({"bsdtar", "-cJf", source_archive.string(), "-C", replacement_metadata.string(), ".PKGINFO"}) == 0);
    assert(read(source_archive) != signed_archive);
    for (const auto& mode : {"sign.fail", "sign.empty", "sign.missing"}) {
        write(control / mode, "");
        fails([&] { build::chroot::publish(publication, publication_options); },
            std::string_view(mode) == "sign.fail" ? "could not sign chroot archive" : "missing or unsafe chroot signature");
        fs::remove(control / mode);
        assert(read(signature) == "fixture signature\n");
        assert(read(published) == signed_archive);
        assert(read(publication.manifest) == signed_manifest);
        assert(build::chroot::archives(publication_options, publication.recipe) == std::vector<std::string>{published.string()});
        for (const auto& item : fs::directory_iterator(publication.destination))
            assert(item.path() == published || item.path() == predictable || item.path() == signature);
    }
    fs::remove(signature);
    fs::create_symlink(untouched, signature);
    build::chroot::publish(publication, publication_options);
    assert(!fs::is_symlink(signature) && read(signature) == "fixture signature\n");
    assert(read(untouched) == "retain this file\n");
    assert(build::chroot::archives(publication_options, publication.recipe) == std::vector<std::string>{published.string()});

    // A valid destination must not become too long merely because staging
    // adds its own suffix. Leave exactly four bytes for the final .sig name.
    const auto name_limit = pathconf(publication.destination.c_str(), _PC_NAME_MAX);
    const std::string archive_suffix = "-1-1-any.pkg.tar.xz";
    assert(name_limit > static_cast<long>(archive_suffix.size() + 4));
    const auto long_name = std::string(static_cast<std::size_t>(name_limit) - archive_suffix.size() - 4, 'a') + archive_suffix;
    const auto long_source = publication.products / long_name;
    const auto long_published = publication.destination / long_name;
    fs::rename(source_archive, long_source);
    build::chroot::publish(publication, publication_options);
    assert(read(long_published) == read(long_source));
    assert(read(long_published.string() + ".sig") == "fixture signature\n");
    assert(build::chroot::archives(publication_options, publication.recipe) == std::vector<std::string>{long_published.string()});
    for (const auto& item : fs::directory_iterator(publication.destination))
        assert(!item.path().filename().string().starts_with(".pacmkr-stage-"));

    // Configuration creation retains its exclusive-create contract while failed
    // writes and close errors remove only the newly created file.
    auto configuration_recipe = pkgbuild::Pkgbuild::parse_content(read(dependency / "PKGBUILD"));
    configuration_recipe.source_path = dependency / "PKGBUILD";
    for (const bool partial : {false, true}) {
        const auto configuration_log = root / (partial ? "configuration-write-failure" : "configuration-close-failure");
        fs::create_directory(configuration_log);
        const auto configuration_file = configuration_log / "chroot-makepkg.conf";
        {
            OutputFailure failure{true, partial};
            fails([&] { (void)build::chroot::prepare(publication_options, {}, configuration_recipe, configuration_log, {}); },
                partial ? "cannot write chroot configuration" : "cannot close chroot configuration");
            assert(output_fault_seen);
        }
        assert(!fs::exists(configuration_file));
        fs::remove_all(configuration_log / "chroot-products");
        (void)build::chroot::prepare(publication_options, {}, configuration_recipe, configuration_log, {});
        const auto complete_configuration = read(configuration_file);
        assert(complete_configuration.starts_with("source /etc/makepkg.conf\n"));
        assert(complete_configuration.ends_with("source /pacmkr/source-hook.sh\n"));
        assert((fs::status(configuration_file).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
        fs::remove_all(configuration_log / "chroot-products");
        fails([&] { (void)build::chroot::prepare(publication_options, {}, configuration_recipe, configuration_log, {}); }, "cannot create chroot configuration");
        assert(read(configuration_file) == complete_configuration);
        fs::remove(configuration_file);
        fs::create_symlink(untouched, configuration_file);
        fs::remove_all(configuration_log / "chroot-products");
        fails([&] { (void)build::chroot::prepare(publication_options, {}, configuration_recipe, configuration_log, {}); }, "cannot create chroot configuration");
        assert(fs::is_symlink(configuration_file) && read(untouched) == "retain this file\n");
    }

    // Custom recipe staging retains local inputs regardless of their suffix,
    // and never recursively copies the directory containing its own outputs.
    const auto custom = root / "custom";
    fs::create_directory(custom);
    write(custom / "Recipe", "pkgname=custom\npkgver=1\npkgrel=1\narch=('any')\npackage() { :; }\n");
    write(custom / "input.log", "local source\n");
    write(custom / "input.pkg.tar.xz", "local archive\n");
    fs::create_directories(custom / "cache/log");
    auto custom_options = options;
    custom_options.chroot_manifest = root / "custom-result.json";
    const auto navigation_target = root / "navigation-target";
    fs::create_directories(navigation_target / "nested");
    const auto navigation_link = root / "navigation-link";
    fs::create_directory_symlink(navigation_target / "nested", navigation_link);
    fs::copy(clean, navigation_target / "clean", fs::copy_options::recursive);
    custom_options.chroot = navigation_link / ".." / "clean";
    custom_options.extra_env = {"PKGDEST=" + (navigation_link / ".." / "output").string(),
        "SRCDEST=" + (navigation_link / ".." / "sources").string()};
    auto custom_recipe = pkgbuild::Pkgbuild::parse_content(read(custom / "Recipe"));
    custom_recipe.source_path = custom / "Recipe";
    const auto invocation = build::chroot::prepare(custom_options, {},
        custom_recipe, custom / "cache/log", {});
    assert(invocation.destination == navigation_target / "output");
    assert(fs::is_directory(navigation_target / "output"));
    assert(invocation.environment.at("SRCDEST") == (navigation_target / "sources").string());
    assert(fs::is_directory(navigation_target / "sources") && !fs::exists(root / "sources"));
    assert(std::find(invocation.command.begin(), invocation.command.end(), (navigation_target / "clean").string()) != invocation.command.end());
    assert(read(invocation.directory / "input.log") == "local source\n");
    assert(read(invocation.directory / "input.pkg.tar.xz") == "local archive\n");
    assert(!fs::exists(invocation.directory / "cache"));
    // libmakepkg declares its hook list readonly before sourcing --config.
    const auto hook = root / "hook.sh", sources = root / "sources";
    build::provenance::write_hook(hook);
    assert(command({"bash", "-c", "declare -a buildenv_functions=(); readonly -a buildenv_functions; "
        "prepare_buildenv() { :; }; get_all_sources_for_arch() { local -n target=$1; target=(); }; "
        "pkgname=(fixture); INFAKEROOT=0; PACMKR_SOURCE_RECEIPT=$2; source \"$1\"; prepare_buildenv", "-", hook.string(), sources.string()}) == 0);
    assert(read(sources.string() + ".start").find("PACMKR-SOURCES-1") == 0);
    assert(command({"bash", "-c", "declare -a buildenv_functions=(); readonly -a buildenv_functions; "
        "prepare_buildenv() { return 37; }; get_all_sources_for_arch() { local -n target=$1; target=(); }; "
        "pkgname=(fixture); INFAKEROOT=0; PACMKR_SOURCE_RECEIPT=$2; source \"$1\"; prepare_buildenv", "-", hook.string(), sources.string()}) == 37);
    const auto capture_log = root / "hook-snapshots";
    fs::create_directory(capture_log);
    const auto capture_prefix = capture_log / "sources";
    const std::string capture_script = R"SH(
buildenv_functions=()
pkgname=(dep-a)
srcdir=/unused
PACMKR_SOURCE_RECEIPT=$2
mode=$3
if [[ $mode = rename-failure ]]; then mv() { return 29; }; fi
if [[ $mode = temporary-failure ]]; then mktemp() { return 27; }; fi
if [[ $mode = noclobber-success ]]; then set -C; fi
if [[ $mode = alias-success ]]; then
    phase=start
    [[ $4 != 1 ]] || phase=end
    ln -s -- "$5" "$PACMKR_SOURCE_RECEIPT.$phase.$BASHPID" || exit $?
fi
get_all_sources_for_arch() {
    [[ $mode != enumeration-failure ]] || return 19
    local -n target=$1
    target=('git+https://example.org/source.git#branch=main')
}
get_protocol() { printf git; [[ $mode != protocol-failure ]]; }
get_url() { [[ $mode = url-empty ]] || printf '%s' "$1"; [[ $mode != url-failure ]]; }
get_uri_fragment() { printf branch=main; [[ $mode != fragment-failure ]]; }
get_filename() {
    case $mode in
        filename-failure) return 31;;
        filename-empty) return 0;;
        filename-dot) printf .;;
        filename-parent) printf ..;;
        *) printf source;;
    esac
}
git() {
    [[ $mode != git-failure ]] || return 23
    printf '%040d\n' 1
}
source "$1"
if [[ $mode = success ]]; then
    INFAKEROOT=0; buildenv_pacmkr_sources || exit $?
    INFAKEROOT=1; buildenv_pacmkr_sources
else
    INFAKEROOT=$4; buildenv_pacmkr_sources
fi
)SH";
    const std::vector<std::string> captured_archives{(output / archive_name).string()};
    for (const auto* mode : {"git-failure", "enumeration-failure", "rename-failure", "temporary-failure",
            "protocol-failure", "url-failure", "fragment-failure", "filename-failure",
            "url-empty", "filename-empty", "filename-dot", "filename-parent"}) {
        for (const auto* phase : {"0", "1"}) {
            assert(command({"bash", "-c", capture_script, "-", hook.string(), capture_prefix.string(), "success"}) == 0);
            assert(build::provenance::publish(capture_log, captured_archives));
            const auto receipt = captured_archives.front() + ".pacmkr-sources.json";
            assert(fs::exists(receipt));
            assert(command({"bash", "-c", capture_script, "-", hook.string(), capture_prefix.string(), mode, phase}) != 0);
            assert(!fs::exists(capture_prefix.string() + (std::string_view(phase) == "0" ? ".start" : ".end")));
            assert(!build::provenance::publish(capture_log, captured_archives));
            assert(!fs::exists(receipt));
            for (const auto& item : fs::directory_iterator(capture_log))
                assert(item.path() == capture_prefix.string() + ".start" || item.path() == capture_prefix.string() + ".end");
        }
    }
    for (const auto* phase : {"0", "1"}) {
        assert(command({"bash", "-c", capture_script, "-", hook.string(), capture_prefix.string(), "alias-success", phase, untouched.string()}) == 0);
        assert(read(untouched) == "retain this file\n");
        const auto snapshot = capture_prefix.string() + (std::string_view(phase) == "0" ? ".start" : ".end");
        assert(!fs::is_symlink(snapshot));
        assert((fs::status(snapshot).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
        unsigned aliases{};
        for (const auto& item : fs::directory_iterator(capture_log)) {
            if (item.is_symlink()) {
                assert(fs::read_symlink(item.path()) == untouched);
                ++aliases;
                fs::remove(item.path());
            } else assert(item.path() == capture_prefix.string() + ".start" || item.path() == capture_prefix.string() + ".end");
        }
        assert(aliases == 1);
    }
    assert(build::provenance::publish(capture_log, captured_archives));
    assert(command({"bash", "-c", capture_script, "-", hook.string(), capture_prefix.string(), "noclobber-success", "0"}) == 0);
    for (const bool partial : {false, true}) {
        {
            OutputFailure failure{false, partial};
            assert(!build::provenance::publish(capture_log, captured_archives));
            assert(output_fault_seen);
        }
        assert(!fs::exists(captured_archives.front() + ".pacmkr-sources.json"));
        for (const auto& item : fs::directory_iterator(output))
            assert(!item.path().filename().string().starts_with(".pacmkr-receipt-"));
        assert(build::provenance::publish(capture_log, captured_archives));
    }
    fs::remove_all(root);
    std::cout << "Chroot argv, staged dependencies, host isolation, resume and signing regressions passed\n";
}
