#include "pacmkr/build/build.h"
#include "pacmkr/build/chroot.h"
#include "pacmkr/build/checkpoint.h"
#include "pacmkr/build/provenance.h"
#include "pacmkr/backend/alpm.h"
#include "pacmkr/core/error.h"
#include <set>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace {
const auto parent = getpid();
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
[ ! -f "$PACMKR_CHROOT_CONTROL/sign.fail" ] || exit 9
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
    auto custom_recipe = pkgbuild::Pkgbuild::parse_content(read(custom / "Recipe"));
    custom_recipe.source_path = custom / "Recipe";
    const auto invocation = build::chroot::prepare(custom_options, {},
        custom_recipe, custom / "cache/log", {});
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
    fs::remove_all(root);
    std::cout << "Chroot argv, staged dependencies, host isolation, resume and signing regressions passed\n";
}
