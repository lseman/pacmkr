cmake_minimum_required(VERSION 3.20)
project(pacmkr VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

string(TOUPPER "${CMAKE_BUILD_TYPE}" PACMKR_BUILD_TYPE_UPPER)
set(PACMKR_EFFECTIVE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
if(PACMKR_BUILD_TYPE_UPPER AND DEFINED CMAKE_CXX_FLAGS_${PACMKR_BUILD_TYPE_UPPER})
    string(APPEND PACMKR_EFFECTIVE_CXX_FLAGS
        " ${CMAKE_CXX_FLAGS_${PACMKR_BUILD_TYPE_UPPER}}")
endif()
string(STRIP "${PACMKR_EFFECTIVE_CXX_FLAGS}" PACMKR_EFFECTIVE_CXX_FLAGS)
configure_file(src/app/build_info.h.in generated/pacmkr/build_info.h @ONLY)

# ─── Options ─────────────────────────────────────────────────────────
option(PACMKR_BUILD_TESTS "Build tests" OFF)
option(PACMKR_USE_OPENSSL "Use OpenSSL for HTTPS (cpp-httplib)" ON)
option(PACMKR_STRICT_WARNINGS "Treat compiler warnings as errors" OFF)
option(PACMKR_ENABLE_SANITIZERS "Enable AddressSanitizer and UBSan" OFF)

add_library(pacmkr_project_options INTERFACE)
target_compile_features(pacmkr_project_options INTERFACE cxx_std_23)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(pacmkr_project_options INTERFACE
        -Wall -Wextra -Wpedantic)
    if(PACMKR_STRICT_WARNINGS)
        target_compile_options(pacmkr_project_options INTERFACE -Werror)
    endif()
    if(PACMKR_ENABLE_SANITIZERS)
        target_compile_options(pacmkr_project_options INTERFACE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(pacmkr_project_options INTERFACE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
    endif()
endif()

# ─── Dependencies ────────────────────────────────────────────────────
add_library(third_party INTERFACE)
target_include_directories(third_party SYSTEM INTERFACE third_party)

if(PACMKR_USE_OPENSSL)
    find_package(OpenSSL REQUIRED)
    target_compile_definitions(third_party INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(third_party INTERFACE OpenSSL::SSL OpenSSL::Crypto)
endif()

# ─── Main binary ─────────────────────────────────────────────────────
# Everything except the entry point. The executable and the tests link these
# objects, so each source compiles once however many targets use it.
set(PACMKR_SOURCES
    src/app/operations.cpp
    src/app/terminal.cpp
    src/app/json_output.cpp
    src/backend/alpm.cpp
    src/backend/aur.cpp
    src/backend/aur_rpc.cpp
    src/backend/aur_git.cpp
    src/backend/aur_review.cpp
    src/backend/aur_cache.cpp
    src/backend/deps.cpp
    src/backend/resolver.cpp
    src/backend/devel.cpp
    src/backend/dep_graph.cpp
    src/backend/hybrid_search.cpp
    src/backend/remove.cpp
    src/build/build.cpp
    src/build/artifact_cache.cpp
    src/build/provenance.cpp
    src/build/checkpoint.cpp
    src/build/chroot.cpp
    src/build/scheduler.cpp
    src/build/pgp.cpp
    src/build/pkgbuild.cpp
    src/build/source.cpp
    src/core/config.cpp
    src/core/disk.cpp
    src/core/bm25_search.cpp
    src/core/file_io.cpp
    src/core/maintainer_watch.cpp
    src/core/fuzzy_search.cpp
    src/core/optimize.cpp
    src/core/package.cpp
    src/core/checksum.cpp
    src/core/atomic_file.cpp
    src/core/pacman_config.cpp
    src/app/cli.cpp
)

add_library(pacmkr_core STATIC ${PACMKR_SOURCES})
add_executable(pacmkr src/app/main.cpp)

add_executable(pacmkr-repo
    src/repo/main.cpp
    src/backend/local_repo.cpp
    src/core/optimize.cpp
    src/core/atomic_file.cpp
)
target_include_directories(pacmkr-repo PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(pacmkr_core PUBLIC third_party pacmkr_project_options)
target_link_libraries(pacmkr PRIVATE pacmkr_core)
target_link_libraries(pacmkr-repo PRIVATE pacmkr_project_options)
target_include_directories(pacmkr_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)

# Preserve the domain layout in IDE project views.
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR}/src PREFIX "Source" FILES
    ${PACMKR_SOURCES} src/app/main.cpp
)

if(CMAKE_SYSTEM_NAME MATCHES "Linux")
    find_library(ALPM_LIBRARY NAMES alpm REQUIRED)
    find_package(ZLIB REQUIRED)
    target_link_libraries(pacmkr_core PUBLIC ${ALPM_LIBRARY} ZLIB::ZLIB pthread)
endif()

# ─── Tests ───────────────────────────────────────────────────────────
if(PACMKR_BUILD_TESTS)
    enable_testing()

    # Tests keep assertions in every build type. A test may define its own
    # stand-ins for core functions: the linker then leaves out the real object.
    function(pacmkr_add_test name)
        add_executable(test_${name} tests/test_${name}.cpp ${ARGN})
        target_compile_options(test_${name} PRIVATE -UNDEBUG)
        target_link_libraries(test_${name} PRIVATE pacmkr_core)
        add_test(NAME ${name} COMMAND test_${name})
    endfunction()

    foreach(name IN ITEMS
            alpm_integration aur_cache aur_catalog aur_git aur_review aur_rpc aur_search bm25 build_pipeline
            checkpoint chroot cli cli_integration deps devel devel_build devel_cancel hybrid_search
            maintainer_watch optimize package_policy pkgbuild process provider_cli resolver
            scheduler source terminal)
        pacmkr_add_test(${name})
    endforeach()
    pacmkr_add_test(local_repo src/backend/local_repo.cpp)
    target_link_options(test_aur_git PRIVATE "LINKER:--wrap=fork" "LINKER:--wrap=_Znwm" "LINKER:--wrap=mkdir")
    target_link_options(test_aur_cache PRIVATE "LINKER:--wrap=fgetc")
    target_link_options(test_devel PRIVATE "LINKER:--wrap=getdelim")
    target_link_options(test_pkgbuild PRIVATE "LINKER:--wrap=read" "LINKER:--wrap=waitpid")
    target_link_options(test_local_repo PRIVATE "LINKER:--wrap=flock" "LINKER:--wrap=getdelim")
    target_link_options(test_build_pipeline PRIVATE "LINKER:--wrap=write" "LINKER:--wrap=close")
    target_link_options(test_checkpoint PRIVATE "LINKER:--wrap=fsync" "LINKER:--wrap=close" "LINKER:--wrap=flock" "LINKER:--wrap=read")
    target_link_options(test_chroot PRIVATE "LINKER:--wrap=write" "LINKER:--wrap=close")
    target_link_options(test_bm25 PRIVATE "LINKER:--wrap=read" "LINKER:--wrap=write" "LINKER:--wrap=close")
    set_tests_properties(local_repo PROPERTIES TIMEOUT 45)

    # These drive the real executable.
    foreach(name IN ITEMS cli_integration package_policy provider_cli)
        target_compile_definitions(test_${name} PRIVATE PACMKR_TEST_EXECUTABLE="$<TARGET_FILE:pacmkr>")
        add_dependencies(test_${name} pacmkr)
    endforeach()

    set_tests_properties(aur_cache aur_rpc aur_catalog resolver devel devel_cancel PROPERTIES TIMEOUT 60)
    set_tests_properties(provider_cli PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
    set_tests_properties(checkpoint chroot PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    set_tests_properties(devel_build PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
    set_tests_properties(bm25 scheduler cli_integration package_policy process pkgbuild PROPERTIES TIMEOUT 45)

    add_executable(benchmark_search EXCLUDE_FROM_ALL tests/benchmark_search.cpp)
    target_link_libraries(benchmark_search PRIVATE pacmkr_core)

    add_executable(benchmark_index_load EXCLUDE_FROM_ALL tests/benchmark_index_load.cpp)
    target_link_libraries(benchmark_index_load PRIVATE pacmkr_core)

    add_executable(benchmark_dep_graph EXCLUDE_FROM_ALL tests/benchmark_dep_graph.cpp)
    target_link_libraries(benchmark_dep_graph PRIVATE pacmkr_core)

    add_executable(benchmark_resolver EXCLUDE_FROM_ALL tests/benchmark_resolver.cpp)
    target_link_libraries(benchmark_resolver PRIVATE pacmkr_core)

    add_executable(benchmark_tool_lookup EXCLUDE_FROM_ALL tests/benchmark_tool_lookup.cpp)
    target_link_libraries(benchmark_tool_lookup PRIVATE pacmkr_core)

    add_executable(benchmark_hash EXCLUDE_FROM_ALL tests/benchmark_hash.cpp)
    target_link_libraries(benchmark_hash PRIVATE pacmkr_core)
    add_executable(benchmark_hybrid_search EXCLUDE_FROM_ALL tests/benchmark_hybrid_search.cpp)
    target_link_libraries(benchmark_hybrid_search PRIVATE pacmkr_core)
endif()

# ─── Install ─────────────────────────────────────────────────────────
install(TARGETS pacmkr pacmkr-repo RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR})

# ─── Man pages ───────────────────────────────────────────────────────
install(FILES doc/pacmkr.1 doc/pacmkr-repo.1
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)

# ─── Shell completions ───────────────────────────────────────────────
# Honor the distro-standard locations; overridable from the cache.
set(PACMKR_BASHCOMPLETION_DIR "${CMAKE_INSTALL_DATADIR}/bash-completion/completions"
    CACHE PATH "Install directory for bash completions")
set(PACMKR_ZSHCOMPLETION_DIR "${CMAKE_INSTALL_DATADIR}/zsh/site-functions"
    CACHE PATH "Install directory for zsh completions")
set(PACMKR_FISHCOMPLETION_DIR "${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d"
    CACHE PATH "Install directory for fish completions")

install(FILES completions/pacmkr.bash
    DESTINATION ${PACMKR_BASHCOMPLETION_DIR} RENAME pacmkr)
install(FILES completions/pacmkr-repo.bash
    DESTINATION ${PACMKR_BASHCOMPLETION_DIR} RENAME pacmkr-repo)
install(FILES completions/pacmkr.zsh
    DESTINATION ${PACMKR_ZSHCOMPLETION_DIR} RENAME _pacmkr)
install(FILES completions/pacmkr-repo.zsh
    DESTINATION ${PACMKR_ZSHCOMPLETION_DIR} RENAME _pacmkr-repo)
install(FILES completions/pacmkr.fish completions/pacmkr-repo.fish
    DESTINATION ${PACMKR_FISHCOMPLETION_DIR})
