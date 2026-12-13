#include <cassert>
#include <iostream>
#include <string>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <sys/wait.h>

#include "pacmkr/core/optimize.h"

namespace {

void test_native_tool_lookup() {
    const auto child = fork();
    assert(child >= 0);
    if (child == 0) {
        namespace fs = std::filesystem;
        char pattern[] = "/tmp/pacmkr-tool-lookup-XXXXXX";
        const auto directory = mkdtemp(pattern);
        assert(directory);
        const fs::path base{directory};
        const auto original_directory = fs::current_path();
        fs::current_path(base);
        auto executable = [](const fs::path& path) {
            std::ofstream(path) << "#!/bin/sh\nexit 0\n";
            fs::permissions(path, fs::perms::owner_all);
        };
        auto long_directory = base;
        for (int i = 0; i < 3; ++i) long_directory /= std::string(100, 'a' + i);
        fs::create_directories(long_directory);
        executable(long_directory / "lookup-probe");
        const std::string old_path = std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin";
        const auto long_search = long_directory.string() + ":" + old_path;
        assert(setenv("PATH", long_search.c_str(), 1) == 0);
        assert(pacmkr::optimize::find_tool("lookup-probe") == (long_directory / "lookup-probe").string());

        const auto first = base / "first", second = base / "second";
        fs::create_directories(first / "lookup-probe"); // A directory is not a tool.
        fs::create_directories(second);
        executable(second / "lookup-probe");
        const auto search = first.string() + ":" + second.string();
        assert(setenv("PATH", search.c_str(), 1) == 0); // No which in this PATH.
        assert(pacmkr::optimize::find_tool("lookup-probe") == (second / "lookup-probe").string());
        fs::remove(first / "lookup-probe");
        std::ofstream(first / "lookup-probe") << "not executable";
        assert(pacmkr::optimize::find_tool("lookup-probe") == (second / "lookup-probe").string());
        executable(first / "lookup-probe");
        assert(pacmkr::optimize::find_tool("lookup-probe") == (first / "lookup-probe").string());
        fs::create_symlink(second / "lookup-probe", first / "symlink-probe");
        assert(pacmkr::optimize::find_tool("symlink-probe") == (first / "symlink-probe").string());
        fs::create_symlink(base / "absent", first / "missing-probe");
        assert(!pacmkr::optimize::find_tool("missing-probe"));
        executable(base / "local-probe");
        for (const auto& value : {std::string{}, ":" + second.string(), second.string() + ":"}) {
            assert(setenv("PATH", value.c_str(), 1) == 0);
            assert(pacmkr::optimize::find_tool("local-probe") == "./local-probe");
        }
        assert(pacmkr::optimize::find_tool((long_directory / "lookup-probe").string()) ==
               (long_directory / "lookup-probe").string());
        assert(!pacmkr::optimize::find_tool(""));
        assert(!pacmkr::optimize::find_tool(std::string("local-probe\0hidden", 18)));
        executable(base / "literal tool");
        assert(setenv("PATH", "", 1) == 0);
        assert(pacmkr::optimize::find_tool("literal tool") == "./literal tool");
        assert(unsetenv("PATH") == 0);
        const auto shell = pacmkr::optimize::find_tool("sh");
        assert(shell && fs::is_regular_file(*shell));
        fs::current_path(original_directory);
        fs::remove_all(base);
        _exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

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
    test_native_tool_lookup();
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
