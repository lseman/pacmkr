#include "pacmkr/core/process.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/package.h"
#include "pacmkr/core/checksum.h"
#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/file_io.h"
#include "pacmkr/backend/devel.h"
#include "pacmkr/build/artifact_cache.h"
#include "pacmkr/build/provenance.h"
#include <json.hpp>
#include <cassert>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <sys/resource.h>
#include <sys/stat.h>

int main() {
    namespace fs = std::filesystem;
    using namespace pacmkr;
    char pattern[] = "/tmp/pacmkr-pipe-io-XXXXXX";
    const auto temporary = mkdtemp(pattern);
    assert(temporary);
    const fs::path root = temporary;
    std::string payload = "closed";
    payload.push_back('\0');
    payload += "streams\n";
    const auto atomic_directory = root / "atomic-name-limit";
    fs::create_directory(atomic_directory);
    const auto name_limit = pathconf(atomic_directory.c_str(), _PC_NAME_MAX);
    assert(name_limit > 0);
    const auto maximum_name = atomic_directory / std::string(static_cast<std::size_t>(name_limit), 'a');
    for (const auto& contents : {payload, payload + "replacement"}) {
        atomic_file::write_private(maximum_name, contents);
        std::ifstream saved(maximum_name, std::ios::binary);
        assert(std::string(std::istreambuf_iterator<char>{saved}, {}) == contents);
        assert((fs::status(maximum_name).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
        for (const auto& item : fs::directory_iterator(atomic_directory))
            assert(item.path() == maximum_name);
    }
    std::ofstream(root / "input", std::ios::binary).write(payload.data(), static_cast<std::streamsize>(payload.size()));
    assert(file_io::read_regular_file(root / "input", payload.size()) == payload);
    assert(!file_io::read_regular_file(root / "input", payload.size() - 1));
    assert(!file_io::read_regular_file(root / "missing-input", payload.size()));
    std::ofstream(root / "empty-input").close();
    const auto empty_input = file_io::read_regular_file(root / "empty-input", 0);
    assert(empty_input && empty_input->empty());
    fs::create_symlink(root / "input", root / "input-alias");
    assert(file_io::read_regular_file(root / "input-alias", payload.size()) == payload);
    const auto text_hash = build::artifact_cache::sha256_text(payload);
    assert(text_hash == "c27cfe3ac7faff04002cd5acc73833cc3b634aecc86f630593e864177e2b3dd3");
    assert(build::artifact_cache::sha256_file(root / "input") == text_hash);
    const auto unusual_path = root / "input line\nbreak\\quoted";
    std::ofstream(unusual_path, std::ios::binary).write(payload.data(), static_cast<std::streamsize>(payload.size()));
    assert(build::artifact_cache::sha256_file(unusual_path) == text_hash);
    assert(checksum::sha256_file(unusual_path) == text_hash);
    assert(checksum::sha256_text(payload) == text_hash);
    pkgbuild::Pkgbuild recipe;
    recipe.pkgname = {"fixture"};
    recipe.source_path = unusual_path;
    package::Package built{"fixture", "1-1", "any", {}};
    built.write_buildinfo(recipe, root, "fixture", 1, root, {}, {}, {});
    std::ifstream buildinfo(root / ".BUILDINFO");
    std::string line;
    bool found_digest = false;
    while (std::getline(buildinfo, line)) {
        if (!line.starts_with("pkgbuild_sha256sum = ")) continue;
        assert(line == "pkgbuild_sha256sum = " + text_hash);
        found_digest = true;
    }
    assert(found_digest);
    buildinfo.close();
    auto read_buildinfo = [](const fs::path& directory) {
        std::ifstream file(directory / ".BUILDINFO", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>{file}, {});
    };
    const auto complete_buildinfo = read_buildinfo(root);
    auto unreadable_recipe = recipe;
    unreadable_recipe.source_path = root / "missing-recipe";
    const auto fresh_pkgdir = root / "fresh-package";
    fs::create_directories(fresh_pkgdir);
    for (const auto& directory : {root, fresh_pkgdir}) {
        bool rejected = false;
        try { built.write_buildinfo(unreadable_recipe, directory, "fixture", 1, root, {}, {}, {}); }
        catch (const package_error&) { rejected = true; }
        assert(rejected);
    }
    assert(read_buildinfo(root) == complete_buildinfo);
    assert(!fs::exists(fresh_pkgdir / ".BUILDINFO"));
    for (const bool build_metadata : {false, true}) {
        const auto directory = root / (build_metadata ? "short-buildinfo" : "short-pkginfo");
        fs::create_directories(directory);
        const auto writer = fork();
        assert(writer >= 0);
        if (writer == 0) {
            rlimit limit{};
            assert(getrlimit(RLIMIT_FSIZE, &limit) == 0 && limit.rlim_max >= 16);
            limit.rlim_cur = 16;
            assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
            assert(std::signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
            bool rejected = false;
            try {
                if (build_metadata) built.write_buildinfo(recipe, directory, "fixture", 1, root, {}, {}, {});
                else built.write_pkginfo(recipe, directory, "fixture", 1);
            } catch (const package_error&) { rejected = true; }
            assert(rejected);
            _exit(0);
        }
        process::Child owned{writer};
        assert(owned.wait().value_or(1) == 0);
        const auto metadata = directory / (build_metadata ? ".BUILDINFO" : ".PKGINFO");
        assert(fs::file_size(metadata) == 16); // A real partial file write occurred.
        if (build_metadata) built.write_buildinfo(recipe, directory, "fixture", 1, root, {}, {}, {});
        else built.write_pkginfo(recipe, directory, "fixture", 1);
        assert(fs::file_size(metadata) > 16);
    }



    std::string large(65537, '\0');
    for (std::size_t index = 0; index < large.size(); ++index)
        large[index] = static_cast<char>(index % 256);
    const std::vector<std::pair<std::string, std::string>> vectors = {
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {std::string(1000000, 'a'), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"},
        {large, "2deb0bd2129a9d3aed91e3cff58b3993752be549642890a3e853ec1065f9b617"}
    };
    for (const auto& [data, expected] : vectors) {
        std::ofstream(root / "vector", std::ios::binary).write(data.data(), static_cast<std::streamsize>(data.size()));
        assert(build::artifact_cache::sha256_text(data) == expected);
        assert(build::artifact_cache::sha256_file(root / "vector") == expected);
    }
    assert(mkfifo((root / "hash-fifo").c_str(), 0600) == 0);
    fs::create_symlink(root / "hash-fifo", root / "hash-fifo-link");
    for (const auto& invalid : {root / "missing", root, root / "hash-fifo", root / "hash-fifo-link", fs::path{"/dev/null"},
             fs::path{(root / "input").string() + std::string("\0hidden", 7)}}) {
        bool rejected = false;
        try { (void)build::artifact_cache::sha256_file(invalid); }
        catch (const package_error&) { rejected = true; }
        assert(rejected);
    }
    std::ofstream(root / ".PKGINFO") << "pkgname = fixture\npkgver = 1-1\narch = any\n";
    const auto archive = root / "fixture.pkg.tar";
    const auto packer = fork();
    assert(packer >= 0);
    if (packer == 0) {
        execlp("bsdtar", "bsdtar", "-cf", archive.c_str(), "-C", root.c_str(), ".PKGINFO", static_cast<char*>(nullptr));
        _exit(127);
    }
    process::Child packed{packer};
    assert(packed.wait().value_or(1) == 0);
    const auto archive_hash = build::artifact_cache::sha256_file(archive);
    const std::string commit(40, 'a');
    for (const auto* phase : {"sources.start", "sources.end"}) {
        std::ofstream output(root / phase, std::ios::binary);
        for (const auto& field : std::vector<std::string>{"PACMKR-SOURCES-1", "package", "fixture", "source",
                "https://example.org/source.git", "HEAD", commit, "complete"}) {
            output.write(field.data(), static_cast<std::streamsize>(field.size()));
            output.put('\0');
        }
    }
    const auto receipt_file = archive.string() + ".pacmkr-sources.json";
    const auto snapshot = file_io::read_regular_file(root / "sources.end", 1024 * 1024);
    assert(snapshot);
    // Every truncated capture, including a missing final NUL, is untrusted.
    for (std::size_t size = 0; size < snapshot->size(); ++size) {
        std::ofstream(root / "sources.end", std::ios::binary).write(snapshot->data(), static_cast<std::streamsize>(size));
        std::ofstream(receipt_file) << "stale receipt";
        assert(!build::provenance::publish(root, {archive.string()}));
        assert(!fs::exists(receipt_file));
    }
    std::ofstream(root / "sources.end", std::ios::binary) << *snapshot << 'x';
    assert(!build::provenance::publish(root, {archive.string()}));
    fs::remove(root / "sources.end");
    assert(mkfifo((root / "sources.end").c_str(), 0600) == 0);
    assert(!build::provenance::publish(root, {archive.string()}));
    fs::remove(root / "sources.end");
    std::ofstream(root / "sources.end", std::ios::binary) << *snapshot;
    const auto predictable_receipt = receipt_file + ".tmp-" + std::to_string(getpid());
    const auto untouched_receipt_target = root / "untouched-receipt-target";
    std::ofstream(untouched_receipt_target) << "retain receipt target\n";
    fs::create_symlink(untouched_receipt_target, predictable_receipt);
    assert(build::provenance::publish(root, {archive.string()}));
    assert(fs::is_symlink(predictable_receipt) && !fs::is_symlink(receipt_file));
    const auto original_receipt = file_io::read_regular_file(receipt_file, 1024 * 1024);
    assert(original_receipt);
    const auto invalid_archive = archive.string() + std::string(1, '\0') + "suffix";
    for (const auto& invalid : {invalid_archive, std::string{}, (root / "missing-archive").string(), root.string()}) {
        assert(!build::provenance::publish(root, {archive.string(), invalid}));
        assert(build::artifact_cache::sha256_file(archive) == archive_hash);
        assert(file_io::read_regular_file(receipt_file, 1024 * 1024) == original_receipt);
    }
    const auto receipt_alias = root / "receipt-alias";
    fs::create_directory_symlink(root, receipt_alias);
    for (const auto& overlapping : {receipt_file, (receipt_alias / fs::path(receipt_file).filename()).string()}) {
        for (const bool reverse : {false, true}) {
            assert(!build::provenance::publish(root, reverse ?
                std::vector<std::string>{overlapping, archive.string()} :
                std::vector<std::string>{archive.string(), overlapping}));
            assert(build::artifact_cache::sha256_file(archive) == archive_hash);
            assert(file_io::read_regular_file(receipt_file, 1024 * 1024) == original_receipt);
        }
    }
    const auto original_archive = file_io::read_regular_file(archive, 1024 * 1024);
    assert(original_archive);
    const auto bad_metadata_directory = root / "bad-archive-metadata";
    fs::create_directory(bad_metadata_directory);
    const std::string package_header = "pkgname = fixture\npkgver = 1-1\narch = any\n";
    const std::vector<std::string> bad_metadata = {
        package_header + "pkgname = different\n", package_header + "pkgname = fixture\n",
        package_header + "pkgdesc = " + std::string(1, '\0') + "binary\n",
        "pkgname = \npkgver = 1-1\narch = any\n",
        "pkgname = unlisted\npkgver = 1-1\narch = any\n"
    };
    const auto pack_metadata = [&](const fs::path& output, const std::string& metadata) {
        std::ofstream(bad_metadata_directory / ".PKGINFO", std::ios::binary) << metadata;
        const auto repacker = fork();
        assert(repacker >= 0);
        if (repacker == 0) {
            execlp("bsdtar", "bsdtar", "-cf", output.c_str(), "-C", bad_metadata_directory.c_str(), ".PKGINFO", static_cast<char*>(nullptr));
            _exit(127);
        }
        process::Child repacked{repacker};
        assert(repacked.wait().value_or(1) == 0);
    };
    assert(!build::provenance::publish(root, {}));
    assert(file_io::read_regular_file(receipt_file, 1024 * 1024) == original_receipt);
    for (const auto& metadata : bad_metadata) {
        pack_metadata(archive, metadata);
        std::ofstream(receipt_file) << *original_receipt;
        assert(!build::provenance::publish(root, {archive.string()}));
        assert(!fs::exists(receipt_file));
    }
    std::ofstream(archive, std::ios::binary) << *original_archive;
    assert(build::provenance::publish(root, {archive.string()}));
    assert(file_io::read_regular_file(receipt_file, 1024 * 1024) == original_receipt);
    const auto debug_archive = root / "fixture-debug.pkg.tar";
    pack_metadata(debug_archive, "pkgname = fixture-debug\npkgver = 1-1\narch = any\n");
    for (const bool reverse : {false, true}) {
        assert(build::provenance::publish(root, reverse ?
            std::vector<std::string>{debug_archive.string(), archive.string()} :
            std::vector<std::string>{archive.string(), debug_archive.string()}));
        assert(file_io::read_regular_file(receipt_file, 1024 * 1024) == original_receipt);
        assert(!fs::exists(debug_archive.string() + ".pacmkr-sources.json"));
    }
    const auto write_capture = [&](const std::vector<devel::Revision>& revisions) {
        std::vector<std::string> fields{"PACMKR-SOURCES-1", "package", "fixture"};
        for (const auto& revision : revisions)
            fields.insert(fields.end(), {"source", revision.source.url, revision.source.ref, revision.commit});
        fields.push_back("complete");
        for (const auto* phase : {"sources.start", "sources.end"}) {
            std::ofstream output(root / phase, std::ios::binary);
            for (const auto& field : fields) {
                output.write(field.data(), static_cast<std::streamsize>(field.size()));
                output.put('\0');
            }
        }
    };
    const devel::Revision captured{{"https://example.org/source.git", "HEAD"}, commit};
    auto different = captured;
    different.commit = std::string(40, 'b');
    for (const auto& invalid_revisions : {
            std::vector<devel::Revision>{{{"file:///tmp/repo", "HEAD"}, commit}},
            std::vector<devel::Revision>{{{captured.source.url, "refs/heads/*"}, commit}},
            std::vector<devel::Revision>{{captured.source, "invalid"}},
            std::vector<devel::Revision>{captured, different}}) {
        write_capture(invalid_revisions);
        assert(!build::provenance::publish(root, {archive.string()}));
        assert(!fs::exists(receipt_file));
    }
    write_capture({captured, captured});
    assert(build::provenance::publish(root, {archive.string()}));
    for (const auto* phase : {"sources.start", "sources.end"})
        std::ofstream(root / phase, std::ios::binary) << *snapshot;
    assert(build::provenance::publish(root, {archive.string()}));
    assert(file_io::read_regular_file(receipt_file, 1024 * 1024) == original_receipt);
    {
        std::ifstream target(untouched_receipt_target);
        assert(std::string(std::istreambuf_iterator<char>{target}, {}) == "retain receipt target\n");
    }
    for (const mode_t mask : {0022, 0077}) {
        const auto child = fork();
        assert(child >= 0);
        if (child == 0) {
            umask(mask);
            assert(build::provenance::publish(root, {archive.string()}));
            assert(fs::status(receipt_file).permissions() == static_cast<fs::perms>(0666 & ~mask));
            _exit(0);
        }
        process::Child writer{child};
        assert(writer.wait().value_or(1) == 0);
    }
    for (const auto& item : fs::directory_iterator(root))
        assert(!item.path().filename().string().starts_with(".pacmkr-receipt-"));
    for (int mask = 0; mask < 8; ++mask) {
        const auto child = fork();
        assert(child >= 0);
        if (child == 0) {
            for (int descriptor = 0; descriptor <= STDERR_FILENO; ++descriptor)
                if (mask & (1 << descriptor)) close(descriptor);
            assert(file_io::read_regular_file(root / "input", payload.size()) == payload);
            {
                int descriptors[2];
                assert(process::pipe_cloexec(descriptors) == 0);
                process::FileDescriptor reader{descriptors[0]}, writer{descriptors[1]};
                for (const auto descriptor : descriptors) {
                    const auto flags = fcntl(descriptor, F_GETFD);
                    assert(descriptor > STDERR_FILENO && flags >= 0 && (flags & FD_CLOEXEC));
                }
                for (int descriptor = 0; descriptor <= STDERR_FILENO; ++descriptor)
                    if (mask & (1 << descriptor)) assert(fcntl(descriptor, F_GETFD) == -1 && errno == EBADF);
                const char sent = 'x';
                char received{};
                assert(write(writer.get(), &sent, 1) == 1 && read(reader.get(), &received, 1) == 1 && received == sent);
            }
            assert(build::artifact_cache::sha256_file(root / "input") == text_hash);
            assert(build::artifact_cache::sha256_text(payload) == text_hash);
            assert(build::provenance::publish(root, {archive.string()}));
            _exit(0);
        }
        process::Child checked{child};
        const auto status = checked.wait().value_or(1);
        if (status != 0) std::cerr << "closed-stdio mask " << mask << " failed with status " << status << '\n';
        assert(status == 0);
    }
    nlohmann::json receipt;
    std::ifstream(archive.string() + ".pacmkr-sources.json") >> receipt;
    assert(receipt["name"] == "fixture" && receipt["sha256"] == archive_hash);
    assert(receipt["sources"].size() == 1 && receipt["sources"][0]["commit"] == commit);
    const auto tracking_check = fork();
    assert(tracking_check >= 0);
    if (tracking_check == 0) {
        const auto state = root / "isolated-tracking";
        assert(setenv("XDG_STATE_HOME", state.c_str(), 1) == 0);
        const devel::Revision previous{{"https://example.org/previous.git", "HEAD"}, std::string(40, 'c')};
        const auto source = receipt.at("sources").at(0);
        auto conflict = source;
        conflict["commit"] = std::string(40, 'b');
        const std::vector<nlohmann::json> invalid_sources = {
            nullptr, nlohmann::json::object(), nlohmann::json::array(),
            nlohmann::json{{"unexpected", source}},
            nlohmann::json::array({source, conflict})
        };
        const auto receipt_path = archive.string() + ".pacmkr-sources.json";
        for (const bool fifo : {false, true}) {
            devel::record({{"fixture", {previous}}, {"unrelated-git", {previous}}});
            fs::remove(receipt_path);
            if (fifo) assert(mkfifo(receipt_path.c_str(), 0600) == 0);
            else {
                std::ofstream(receipt_path) << receipt.dump();
                fs::resize_file(receipt_path, 1024 * 1024 + 1);
            }
            build::provenance::installed({archive.string()});
            assert(!devel::has_tracking("fixture") && devel::has_tracking("unrelated-git"));
            fs::remove(receipt_path);
        }
        for (const auto& sources : invalid_sources) {
            devel::record({{"fixture", {previous}}, {"unrelated-git", {previous}}});
            auto invalid = receipt;
            invalid["sources"] = sources;
            std::ofstream(receipt_path) << invalid.dump();
            build::provenance::installed({archive.string()});
            assert(!devel::has_tracking("fixture"));
            assert(devel::has_tracking("unrelated-git"));
        }
        for (const bool duplicate : {false, true}) {
            devel::record({{"fixture", {previous}}});
            auto valid = receipt;
            if (duplicate) valid["sources"].push_back(source);
            std::ofstream(receipt_path) << valid.dump();
            build::provenance::installed({archive.string()});
            assert((devel::tracked_packages() == std::set<std::string>{"fixture", "unrelated-git"}));
            std::ifstream input(state / "pacmkr/devel");
            const std::string saved(std::istreambuf_iterator<char>{input}, {});
            assert(saved.find("fixture\t" + source.at("url").get<std::string>() + "\tHEAD\t" + commit + "\n") != std::string::npos);
        }
        std::ofstream(receipt_path) << receipt.dump();
        _exit(0);
    }
    process::Child tracking_checked{tracking_check};
    assert(tracking_checked.wait().value_or(1) == 0);


    // Let pipe2 use descriptors 0/1, then make relocation above stdio fail.
    // Both newly created ends must close while the existing stderr survives.
    const auto exhausted = fork();
    assert(exhausted >= 0);
    if (exhausted == 0) {
        close(STDIN_FILENO);
        close(STDOUT_FILENO);
        const rlimit limit{3, 3};
        assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
        int descriptors[2];
        assert(process::pipe_cloexec(descriptors) == -1);
        assert(descriptors[0] == -1 && descriptors[1] == -1);
        assert(fcntl(STDIN_FILENO, F_GETFD) == -1 && errno == EBADF);
        assert(fcntl(STDOUT_FILENO, F_GETFD) == -1 && errno == EBADF);
        assert(fcntl(STDERR_FILENO, F_GETFD) >= 0);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        assert(build::artifact_cache::sha256_text(payload) == text_hash);
#endif
        _exit(0);
    }
    process::Child failure_checked{exhausted};
    assert(failure_checked.wait().value_or(1) == 0);
    const auto tools = root / "tools";
    fs::create_directories(tools);
    const auto mock = tools / "sha256sum";
    std::ofstream(mock) << "#!/bin/sh\nprintf ran > \"$PACMKR_HASH_TEST_MARKER\"\ncat -- \"$PACMKR_HASH_TEST_OUTPUT\"\n"
                          "exit \"${PACMKR_HASH_TEST_STATUS:-0}\"\n";
    fs::permissions(mock, fs::perms::owner_all);
    const std::string old_path = std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin";
    const auto search = tools.string() + ":" + old_path;
    const auto output_path = root / "hash-output";
    assert(setenv("PATH", search.c_str(), 1) == 0);
    assert(setenv("PACMKR_HASH_TEST_OUTPUT", output_path.c_str(), 1) == 0);
    const auto marker = root / "external-hash-was-run";
    assert(setenv("PACMKR_HASH_TEST_MARKER", marker.c_str(), 1) == 0);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    assert(build::artifact_cache::sha256_file(root / "input") == text_hash);
    assert(build::artifact_cache::sha256_text(payload) == text_hash);
    assert(!fs::exists(marker));
    assert(setenv("PATH", "", 1) == 0);
    assert(build::artifact_cache::sha256_file(root / "input") == text_hash);
    assert(build::artifact_cache::sha256_text(payload) == text_hash);
#else
    // The helper receives the already-open file. Replacing its pathname
    // before reading stdin must not switch the bytes being hashed.
    assert(setenv("PACMKR_HASH_TEST_INPUT", (root / "input").c_str(), 1) == 0);
    std::ofstream(mock) << "#!/bin/sh\nprintf replacement > \"$PACMKR_HASH_TEST_INPUT.new\"\n"
                          "mv -f -- \"$PACMKR_HASH_TEST_INPUT.new\" \"$PACMKR_HASH_TEST_INPUT\"\n"
                          "exec /usr/bin/sha256sum \"$@\"\n";
    assert(build::artifact_cache::sha256_file(root / "input") == text_hash);
    std::ofstream(root / "input", std::ios::binary).write(payload.data(), static_cast<std::streamsize>(payload.size()));
    assert(unsetenv("PACMKR_HASH_TEST_INPUT") == 0);
    std::ofstream(mock) << "#!/bin/sh\nprintf ran > \"$PACMKR_HASH_TEST_MARKER\"\ncat -- \"$PACMKR_HASH_TEST_OUTPUT\"\n"
                          "exit \"${PACMKR_HASH_TEST_STATUS:-0}\"\n";
    const std::string digest(64, 'a');
    const auto file_record = digest + " *" + (root / "input").string() + '\0';
    const auto text_record = digest + " *-\n";
    struct Case { std::string output; bool file, text; int status = 0; };
    const std::vector<Case> cases = {
        {file_record, false, false}, {text_record, true, true},
        {digest + " ", false, false},
        {file_record.substr(0, file_record.size() - 1), false, false},
        {file_record + "extra", false, false},
        {text_record.substr(0, text_record.size() - 1), false, false},
        {text_record + text_record, false, false},
        {digest + " *wrong\n", false, false},
        {digest + "  -\n", false, false},
        {std::string(64, 'A') + " *-\n", false, false},
        {file_record, false, false, 1}, {text_record, false, false, 1}
    };
    for (const auto& item : cases) {
        std::ofstream(output_path, std::ios::binary).write(item.output.data(), static_cast<std::streamsize>(item.output.size()));
        assert(setenv("PACMKR_HASH_TEST_STATUS", std::to_string(item.status).c_str(), 1) == 0);
        for (const bool text_input : {false, true}) {
            bool rejected = false;
            std::string result;
            try {
                result = text_input ? build::artifact_cache::sha256_text(payload) :
                                      build::artifact_cache::sha256_file(root / "input");
            } catch (const package_error&) { rejected = true; }
            const bool accepted = text_input ? item.text : item.file;
            assert(rejected != accepted);
            if (accepted) assert(result == digest);
        }
    }
    assert(fs::exists(marker));
#endif
    assert(setenv("PATH", old_path.c_str(), 1) == 0);
    assert(unsetenv("PACMKR_HASH_TEST_MARKER") == 0);
    assert(unsetenv("PACMKR_HASH_TEST_OUTPUT") == 0);
    assert(unsetenv("PACMKR_HASH_TEST_STATUS") == 0);
    fs::remove_all(root);
    std::cout << "Capture pipes, hashing and source receipts work with closed standard streams\n";
}
