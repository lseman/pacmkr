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
set(PACMKR_SOURCES
    src/app/main.cpp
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
    src/core/maintainer_watch.cpp
    src/core/fuzzy_search.cpp
    src/core/optimize.cpp
    src/core/package.cpp
    src/core/pacman_config.cpp
    src/app/cli.cpp
)

add_executable(pacmkr ${PACMKR_SOURCES})

add_executable(pacmkr-repo
    src/repo/main.cpp
    src/backend/local_repo.cpp
    src/core/optimize.cpp
)
target_include_directories(pacmkr-repo PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(pacmkr PRIVATE third_party pacmkr_project_options)
target_link_libraries(pacmkr-repo PRIVATE pacmkr_project_options)
target_include_directories(pacmkr PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)

# Preserve the domain layout in IDE project views.
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR}/src PREFIX "Source" FILES
    ${PACMKR_SOURCES}
)

if(CMAKE_SYSTEM_NAME MATCHES "Linux")
    find_library(ALPM_LIBRARY NAMES alpm REQUIRED)
    target_include_directories(pacmkr PRIVATE /usr/include)
    find_package(ZLIB REQUIRED)
    target_link_libraries(pacmkr PRIVATE ${ALPM_LIBRARY} ZLIB::ZLIB pthread)
endif()

# ─── Tests ───────────────────────────────────────────────────────────
if(PACMKR_BUILD_TESTS)
    enable_testing()

    add_executable(test_aur_rpc tests/test_aur_rpc.cpp src/backend/aur_rpc.cpp)
    add_executable(test_resolver tests/test_resolver.cpp
        src/backend/deps.cpp src/backend/resolver.cpp src/backend/dep_graph.cpp src/backend/aur.cpp
        src/backend/aur_rpc.cpp src/backend/aur_git.cpp src/backend/aur_cache.cpp src/build/scheduler.cpp
        src/core/bm25_search.cpp src/core/fuzzy_search.cpp src/core/maintainer_watch.cpp
        src/app/json_output.cpp src/app/terminal.cpp)
    foreach(test_target test_aur_rpc test_resolver)
        target_include_directories(${test_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_compile_options(${test_target} PRIVATE -UNDEBUG)
        target_link_libraries(${test_target} PRIVATE third_party pacmkr_project_options pthread)
    endforeach()
    target_link_libraries(test_resolver PRIVATE ${ALPM_LIBRARY} ZLIB::ZLIB)
    add_test(NAME aur_rpc COMMAND test_aur_rpc)
    add_test(NAME resolver COMMAND test_resolver)
    set_tests_properties(aur_rpc resolver PROPERTIES TIMEOUT 60)
    add_executable(test_provider_cli tests/test_provider_cli.cpp)
    target_compile_options(test_provider_cli PRIVATE -UNDEBUG)
    target_link_libraries(test_provider_cli PRIVATE third_party pacmkr_project_options pthread)
    target_compile_definitions(test_provider_cli PRIVATE PACMKR_TEST_EXECUTABLE="$<TARGET_FILE:pacmkr>")
    add_dependencies(test_provider_cli pacmkr)
    add_test(NAME provider_cli COMMAND test_provider_cli)
    set_tests_properties(provider_cli PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)

    add_executable(test_aur_git tests/test_aur_git.cpp src/backend/aur_git.cpp src/build/scheduler.cpp src/app/terminal.cpp)
    add_executable(test_scheduler tests/test_scheduler.cpp src/build/scheduler.cpp src/app/terminal.cpp)
    foreach(test_target test_aur_git test_scheduler)
        target_include_directories(${test_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_compile_options(${test_target} PRIVATE -UNDEBUG)
        target_link_libraries(${test_target} PRIVATE pacmkr_project_options)
    endforeach()
    add_test(NAME aur_git COMMAND test_aur_git)
    add_test(NAME scheduler COMMAND test_scheduler)

    add_library(pacmkr_build_test_core STATIC
        src/build/build.cpp src/build/artifact_cache.cpp src/build/scheduler.cpp src/build/pkgbuild.cpp
        src/build/provenance.cpp src/build/checkpoint.cpp src/build/chroot.cpp src/backend/devel.cpp src/backend/aur_rpc.cpp
        src/core/optimize.cpp src/core/pacman_config.cpp src/backend/dep_graph.cpp src/app/terminal.cpp)
    target_include_directories(pacmkr_build_test_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(pacmkr_build_test_core PUBLIC third_party pacmkr_project_options)
    add_executable(test_build_pipeline tests/test_build_pipeline.cpp)
    target_compile_options(test_build_pipeline PRIVATE -UNDEBUG)
    target_link_libraries(test_build_pipeline PRIVATE pacmkr_build_test_core)
    add_test(NAME build_pipeline COMMAND test_build_pipeline)
    add_executable(test_checkpoint tests/test_checkpoint.cpp)
    target_compile_options(test_checkpoint PRIVATE -UNDEBUG)
    target_link_libraries(test_checkpoint PRIVATE pacmkr_build_test_core)
    add_test(NAME checkpoint COMMAND test_checkpoint)
    set_tests_properties(checkpoint PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    add_executable(test_chroot tests/test_chroot.cpp)
    target_compile_options(test_chroot PRIVATE -UNDEBUG)
    target_link_libraries(test_chroot PRIVATE pacmkr_build_test_core)
    add_test(NAME chroot COMMAND test_chroot)
    set_tests_properties(chroot PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    add_executable(test_devel_build tests/test_devel_build.cpp)
    target_compile_options(test_devel_build PRIVATE -UNDEBUG)
    target_link_libraries(test_devel_build PRIVATE pacmkr_build_test_core)
    add_test(NAME devel_build COMMAND test_devel_build)
    set_tests_properties(devel_build PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)

    add_executable(test_bm25 tests/test_bm25.cpp src/core/bm25_search.cpp)
    target_include_directories(test_bm25 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_bm25 PRIVATE -UNDEBUG)
    target_link_libraries(test_bm25 PRIVATE pacmkr_project_options)
    add_test(NAME bm25 COMMAND test_bm25)

    add_executable(test_hybrid_search tests/test_hybrid_search.cpp
        src/backend/hybrid_search.cpp src/core/bm25_search.cpp)
    target_include_directories(test_hybrid_search PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_hybrid_search PRIVATE -UNDEBUG)
    target_link_libraries(test_hybrid_search PRIVATE third_party pacmkr_project_options)
    add_test(NAME hybrid_search COMMAND test_hybrid_search)

    add_executable(test_aur_search tests/test_aur_search.cpp
        src/backend/aur_cache.cpp src/backend/aur_rpc.cpp src/core/bm25_search.cpp src/app/terminal.cpp)
    target_include_directories(test_aur_search PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_aur_search PRIVATE -UNDEBUG)
    target_link_libraries(test_aur_search PRIVATE third_party pacmkr_project_options ZLIB::ZLIB)
    add_test(NAME aur_search COMMAND test_aur_search)

    add_executable(benchmark_search EXCLUDE_FROM_ALL
        tests/benchmark_search.cpp src/core/bm25_search.cpp)
    target_include_directories(benchmark_search PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(benchmark_search PRIVATE pacmkr_project_options)

    add_executable(test_maintainer_watch tests/test_maintainer_watch.cpp src/core/maintainer_watch.cpp)
    target_include_directories(test_maintainer_watch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_maintainer_watch PRIVATE -UNDEBUG)
    target_link_libraries(test_maintainer_watch PRIVATE pacmkr_project_options)
    add_test(NAME maintainer_watch COMMAND test_maintainer_watch)

    add_executable(test_devel tests/test_devel.cpp src/backend/devel.cpp src/backend/aur_rpc.cpp)
    target_include_directories(test_devel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_devel PRIVATE -UNDEBUG)
    target_link_libraries(test_devel PRIVATE third_party pacmkr_project_options)
    add_test(NAME devel COMMAND test_devel)

    add_executable(test_terminal tests/test_terminal.cpp src/app/terminal.cpp)
    target_include_directories(test_terminal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_terminal PRIVATE -UNDEBUG)
    target_link_libraries(test_terminal PRIVATE pacmkr_project_options)
    add_test(NAME terminal COMMAND test_terminal)

    add_executable(test_deps tests/test_deps.cpp src/backend/dep_graph.cpp)
    target_include_directories(test_deps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_executable(test_pkgbuild tests/test_pkgbuild.cpp src/build/pkgbuild.cpp)
    add_executable(test_cli
        tests/test_cli.cpp
        src/app/cli.cpp
        src/app/operations.cpp
        src/core/pacman_config.cpp
    )
    add_executable(test_optimize
        tests/test_optimize.cpp
        src/core/optimize.cpp
    )
    add_executable(test_alpm_integration
        tests/test_alpm_integration.cpp
        src/backend/alpm.cpp
        src/app/terminal.cpp
        src/core/pacman_config.cpp
        src/core/package.cpp
    )
    add_executable(test_source
        tests/test_source.cpp
        src/build/source.cpp
        src/build/pkgbuild.cpp
        src/app/terminal.cpp
    )
    add_executable(test_cli_integration
        tests/test_cli_integration.cpp
        src/backend/alpm.cpp
        src/app/terminal.cpp
        src/core/pacman_config.cpp
        src/core/package.cpp
    )
    add_executable(test_package_policy
        tests/test_package_policy.cpp
        src/core/package.cpp
        src/app/terminal.cpp
    )
    add_executable(test_local_repo
        tests/test_local_repo.cpp
        src/backend/local_repo.cpp
        src/core/optimize.cpp
    )
    add_executable(test_aur_review
        tests/test_aur_review.cpp
        src/backend/aur_review.cpp
        src/app/terminal.cpp
    )
    target_include_directories(test_optimize PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_include_directories(test_pkgbuild PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_include_directories(test_cli PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_include_directories(test_alpm_integration PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_include_directories(test_source PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_include_directories(test_cli_integration PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_cli_integration PRIVATE third_party)
    target_include_directories(test_package_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_package_policy PRIVATE third_party)
    target_compile_definitions(test_package_policy PRIVATE PACMKR_TEST_EXECUTABLE="$<TARGET_FILE:pacmkr>")
    add_dependencies(test_package_policy pacmkr)
    target_include_directories(test_local_repo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_include_directories(test_aur_review PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(test_cli_integration PRIVATE PACMKR_TEST_EXECUTABLE="$<TARGET_FILE:pacmkr>")
    add_dependencies(test_cli_integration pacmkr)
    foreach(test_target test_deps test_pkgbuild test_cli test_optimize test_alpm_integration test_source test_cli_integration test_local_repo test_aur_review test_package_policy)
        target_compile_options(${test_target} PRIVATE -UNDEBUG)
        target_link_libraries(${test_target} PRIVATE pacmkr_project_options)
    endforeach()
    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        target_link_libraries(test_cli PRIVATE ${ALPM_LIBRARY})
        find_library(ALPM_LIBRARY NAMES alpm REQUIRED)
        target_link_libraries(test_alpm_integration PRIVATE ${ALPM_LIBRARY} pthread)
        target_link_libraries(test_cli_integration PRIVATE ${ALPM_LIBRARY} pthread)
        target_link_libraries(test_deps PRIVATE ${ALPM_LIBRARY})
    endif()

    add_test(NAME deps COMMAND test_deps)
    add_test(NAME pkgbuild COMMAND test_pkgbuild)
    add_test(NAME cli COMMAND test_cli)
    add_test(NAME optimize COMMAND test_optimize)
    add_test(NAME alpm_integration COMMAND test_alpm_integration)
    add_test(NAME source COMMAND test_source)
    add_test(NAME cli_integration COMMAND test_cli_integration)
    set_tests_properties(scheduler cli_integration PROPERTIES TIMEOUT 45)
    add_test(NAME package_policy COMMAND test_package_policy)
    set_tests_properties(package_policy PROPERTIES TIMEOUT 45)
    add_test(NAME local_repo COMMAND test_local_repo)
    add_test(NAME aur_review COMMAND test_aur_review)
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
