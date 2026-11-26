#include <cassert>
#include <iostream>
#include <string>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "pacmkr/core/optimize.h"

namespace {

void test_flags_extend_configured_baseline() {
    pacmkr::optimize::OptConfig config;
    config.compiler = pacmkr::cli::Compiler::Gcc;
    config.lto = true;
    config.mold = true;

    auto [cflags, cxxflags, ldflags] = config.apply_flags_to(
        "-march=native -O2", "-march=native -O2", "-Wl,-O1");
    assert(cflags == "-march=native -O2 -flto=auto");
    assert(cxxflags == "-march=native -O2 -flto=auto");
    assert(ldflags == "-Wl,-O1 -flto=auto -fuse-linker-plugin -fuse-ld=mold -Wl,--gdb-index");
}

void test_auto_mode_resolves_to_available_tools() {
    // With a default Cli (all Auto) and tools in PATH, auto-mode enables
    // whatever it can find.  Verify that explicitly Disabled stays disabled.
    pacmkr::cli::Cli cli;
    cli.graphite = pacmkr::cli::OptMode::Disabled;
    cli.polly = pacmkr::cli::OptMode::Disabled;
    cli.lto = pacmkr::cli::OptMode::Disabled;
    cli.mold = pacmkr::cli::OptMode::Disabled;
    auto config = pacmkr::optimize::OptConfig::from_cli(cli);
    assert(!config.graphite);
    assert(!config.polly);
    assert(!config.lto);
    assert(!config.mold);
}

void test_compiler_specific_optimizers() {
    pacmkr::cli::Cli gcc_cli;
    gcc_cli.cc = pacmkr::cli::Compiler::Gcc;
    gcc_cli.graphite = pacmkr::cli::OptMode::Enabled;
    gcc_cli.polly = pacmkr::cli::OptMode::Enabled;
    auto conflicting = pacmkr::optimize::OptConfig::from_cli(gcc_cli);
    assert(!conflicting.graphite && !conflicting.polly);

    pacmkr::cli::Cli clang_cli;
    clang_cli.cc = pacmkr::cli::Compiler::Clang;
    clang_cli.polly = pacmkr::cli::OptMode::Enabled;
    auto clang_config = pacmkr::optimize::OptConfig::from_cli(clang_cli);
    assert(clang_config.polly);
    assert(!clang_config.graphite);
}

} // namespace

int main() {
    test_flags_extend_configured_baseline();
    test_auto_mode_resolves_to_available_tools();
    test_compiler_specific_optimizers();
    {
        namespace fs = std::filesystem;
        char pattern[] = "/tmp/pacmkr-opt-root-XXXXXX";
        const auto directory = mkdtemp(pattern);
        assert(directory);
        const fs::path root = directory;
        fs::create_directories(root / "root/usr/bin");
        // An absolute symlink is rooted in the build image, even though the
        // host /usr/bin/bash exists and is executable.
        fs::create_symlink("/usr/bin/bash", root / "root/usr/bin/gcc");
        pacmkr::cli::Cli options;
        options.chroot = root; options.cc = pacmkr::cli::Compiler::Gcc;
        auto missing = pacmkr::optimize::OptConfig::from_cli(options);
        assert(!missing.graphite && !missing.lto && !missing.mold);
        std::ofstream(root / "root/usr/bin/bash") << "fixture compiler";
        fs::permissions(root / "root/usr/bin/bash", fs::perms::owner_all);
        const auto available = pacmkr::optimize::OptConfig::from_cli(options);
        assert(available.graphite && available.lto && !available.mold);
        fs::remove_all(root);
    }
    std::cout << "All optimization tests passed.\n";
}
