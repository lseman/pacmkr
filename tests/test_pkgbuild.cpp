#include <cassert>
#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <sstream>
#include <optional>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstdlib>
#include "pacmkr/build/pkgbuild.h"
#include "pacmkr/core/error.h"

namespace {
enum class CaptureReadFault { None, Interrupted, ErrorAfterData };
CaptureReadFault capture_read_fault{};
pid_t capture_fault_owner{};
bool capture_saw_data{}, capture_wait_fault{};

struct CaptureFailure {
    explicit CaptureFailure(CaptureReadFault read_fault, bool wait_fault = false) {
        assert(capture_fault_owner == 0);
        capture_fault_owner = getpid();
        capture_read_fault = read_fault;
        capture_saw_data = false;
        capture_wait_fault = wait_fault;
    }
    ~CaptureFailure() {
        capture_fault_owner = 0;
        capture_read_fault = CaptureReadFault::None;
        capture_wait_fault = false;
    }
};
}

// Linker wrappers inject errors only into the owning test process's capture
// pipes. Child commands and C++ file reads retain their real syscall behavior.
extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" pid_t __real_waitpid(pid_t, int*, int);
extern "C" ssize_t __wrap_read(int descriptor, void* buffer, size_t size) {
    struct stat status{};
    const bool eligible = capture_read_fault != CaptureReadFault::None && getpid() == capture_fault_owner &&
        descriptor > STDERR_FILENO && fstat(descriptor, &status) == 0 && S_ISFIFO(status.st_mode);
    if (eligible && (capture_read_fault == CaptureReadFault::Interrupted || capture_saw_data)) {
        errno = capture_read_fault == CaptureReadFault::Interrupted ? EINTR : EIO;
        capture_read_fault = CaptureReadFault::None;
        return -1;
    }
    const auto count = __real_read(descriptor, buffer, size);
    if (eligible && count > 0) capture_saw_data = true;
    return count;
}
extern "C" pid_t __wrap_waitpid(pid_t child, int* status, int options) {
    const auto result = __real_waitpid(child, status, options);
    if (capture_wait_fault && getpid() == capture_fault_owner && result == child) {
        capture_wait_fault = false;
        errno = ECHILD; // Already reaped: the caller cannot trust an exit status.
        return -1;
    }
    return result;
}

// Inline PKGBUILD parser for testing (mirrors pkgbuild.cpp)

namespace {

bool starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

std::string trim(const std::string& s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string strip_quotes(const std::string& s) {
    auto t = trim(s);
    if (t.size() >= 2 && ((t.front() == '"' && t.back() == '"') ||
                           (t.front() == '\'' && t.back() == '\''))) {
        return t.substr(1, t.size() - 2);
    }
    return t;
}

std::vector<std::string> parse_array(const std::string& s) {
    auto t = trim(s);
    if (t.size() >= 2 && t.front() == '(' && t.back() == ')') {
        t = t.substr(1, t.size() - 2);
    } else {
        return {strip_quotes(t)};
    }

    std::vector<std::string> result;
    std::string current;
    bool in_quote = false;
    char qc = '\0';

    for (char ch : t) {
        if (!in_quote) {
            if (ch == '"' || ch == '\'') {
                in_quote = true;
                qc = ch;
            } else if (std::isspace(static_cast<unsigned char>(ch))) {
                if (!current.empty()) { result.push_back(current); current.clear(); }
            } else {
                current += ch;
            }
        } else if (ch == qc) {
            in_quote = false;
        } else {
            current += ch;
        }
    }
    if (!current.empty()) result.push_back(current);
    return result;
}

bool is_var_assignment(const std::string& line) {
    auto t = trim(line);
    if (t.empty() || t.front() == '#') return false;
    if (t.find("()") != std::string::npos) return false;
    if (starts_with(t, "export ") || starts_with(t, "local ") ||
        starts_with(t, "declare ") || starts_with(t, "if ") ||
        starts_with(t, "for ") || starts_with(t, "while ")) return false;

    auto eq = t.find('=');
    if (eq == std::string::npos) return false;

    auto key = trim(t.substr(0, eq));
    if (key.empty() || key.front() == '(' || key[0] == '_') return false;

    return true;
}

std::pair<std::string, std::string> parse_var(const std::string& line) {
    auto t = trim(line);
    auto eq = t.find('=');
    std::string key = trim(t.substr(0, eq));
    std::string value = trim(t.substr(eq + 1));
    return {key, value};
}

struct Pkgbuild {
    std::vector<std::string> pkgname;
    std::optional<std::string> pkgbase_opt;
    std::string pkgver{"0"}, pkgrel{"1"};
    std::string desc, url;
    std::vector<std::string> license, depends, makedepends, checkdepends, optdepends;
    std::vector<std::string> source;
    std::vector<std::string> sha256sums;

    std::string get_pkgbase() const {
        if (pkgbase_opt.has_value()) return *pkgbase_opt;
        if (!pkgname.empty()) return pkgname[0];
        return "unknown";
    }

    std::string full_version() const {
        if (pkgver == "0" || pkgver.empty()) {
            return get_pkgbase() + "-" + pkgrel;
        }
        return get_pkgbase() + "-" + pkgver + "-" + pkgrel;
    }
};

Pkgbuild parse_content(const std::string& content) {
    Pkgbuild pkg{};
    std::map<std::string, std::string> vars;

    std::istringstream stream(content);
    std::string line;

    while (std::getline(stream, line)) {
        auto t = trim(line);
        if (t.empty() || t.front() == '#') continue;
        if (t.find("()") != std::string::npos && !starts_with(t, "package_")) continue;
        if (!is_var_assignment(t)) continue;

        auto [key, value] = parse_var(t);
        auto it = vars.find(key);
        if (it == vars.end()) {
            vars[key] = value;
        } else {
            it->second += ' ' + value;
        }
    }

    auto get_vec = [&](const std::string& key) -> std::vector<std::string> {
        auto it = vars.find(key);
        if (it == vars.end()) return {};
        auto v = it->second;
        if (v.size() > 0 && v[0] == '(') return parse_array(v);
        return {strip_quotes(v)};
    };

    auto get_str = [&](const std::string& key, const std::string& default_val = "") -> std::string {
        auto it = vars.find(key);
        if (it == vars.end()) return default_val;
        return strip_quotes(it->second);
    };

    auto pb_str = get_str("pkgbase");
    if (!pb_str.empty()) pkg.pkgbase_opt = pb_str;
    pkg.pkgname = get_vec("pkgname");
    pkg.pkgver = get_str("pkgver", "0");
    pkg.pkgrel = get_str("pkgrel", "1");
    pkg.desc = get_str("pkgdesc", "");
    pkg.url = get_str("url", "");
    pkg.license = get_vec("license");
    pkg.depends = get_vec("depends");
    pkg.makedepends = get_vec("makedepends");
    pkg.checkdepends = get_vec("checkdepends");
    pkg.optdepends = get_vec("optdepends");
    pkg.source = get_vec("source");
    pkg.sha256sums = get_vec("sha256sums");

    return pkg;
}

} // anonymous

// ─── Tests ───────────────────────────────────────────────────────────

void test_parse_simple_pkgbuild() {
    std::string content = R"(
pkgname='hello'
pkgver=1.0
pkgrel=1
pkgdesc='A hello world package'
url='https://example.com'
license=('GPL3')
depends=()
makedepends=()
source=("https://example.com/hello-${pkgver}.tar.gz")
sha256sums=('abc123')

build() {
    cd "$srcdir/$pkgname-$pkgver"
    ./configure
    make
}

package() {
    make DESTDIR="$pkgdir" install
}
)";

    auto pkg = parse_content(content);
    assert(pkg.pkgname.size() == 1 && pkg.pkgname[0] == "hello");
    assert(pkg.pkgver == "1.0");
    assert(pkg.pkgrel == "1");
    assert(pkg.desc == "A hello world package");
    assert(pkg.url == "https://example.com");
    assert(pkg.license.size() == 1 && pkg.license[0] == "GPL3");
    assert(pkg.depends.empty());
    assert(pkg.source.size() == 1);
    assert(pkg.sha256sums.size() == 1 && pkg.sha256sums[0] == "abc123");

    std::cout << "  PASSED: parse_simple_pkgbuild\n";
}

void test_parse_array() {
    assert(parse_array("('item1' 'item2')") == std::vector<std::string>{"item1", "item2"});
    assert(parse_array("(\"a\" \"b\" \"c\")") == std::vector<std::string>{"a", "b", "c"});
    assert(parse_array("('linux' 'arm64')") == std::vector<std::string>{"linux", "arm64"});

    std::cout << "  PASSED: parse_array\n";
}

void test_full_version() {
    Pkgbuild pkg;
    pkg.pkgname = {"foo"};
    pkg.pkgver = "1.0";
    pkg.pkgrel = "2";
    assert(pkg.full_version() == "foo-1.0-2");

    // When pkgver is 0 or empty, it's omitted from full_version
    pkg.pkgver = "0";
    assert(pkg.full_version() == "foo-2");

    std::cout << "  PASSED: full_version\n";
}

void test_pkgbase_from_pkgname() {
    Pkgbuild pkg;
    pkg.pkgname = {"my-package"};
    pkg.pkgver = "1.0";
    pkg.pkgrel = "1";
    assert(pkg.get_pkgbase() == "my-package");

    std::cout << "  PASSED: pkgbase_from_pkgname\n";
}

void test_real_parser_multiline_and_functions() {
    const auto parsed = pacmkr::pkgbuild::Pkgbuild::parse_content(R"(
pkgname=('one' 'two')
pkgver=3.2
pkgrel=4
_pkgname=code
source_x86_64=("code_${pkgver}_amd64.deb::https://example.test/code.deb")
sha256sums_x86_64=('arch-checksum')
source=(
  "https://example.test/${pkgname}-${pkgver}.tar.gz"
  'fix.patch'
)
depends=(
  'glibc'
  'zlib'
)
prepare() {
  depends=('must-not-leak')
}
package_one() { :; }
package_two() { :; }
)");
    assert((parsed.pkgname == std::vector<std::string>{"one", "two"}));
    assert((parsed.depends == std::vector<std::string>{"glibc", "zlib"}));
    assert(parsed.variables.at("_pkgname") == "code");
#if defined(__x86_64__)
    assert(parsed.source.size() == 3);
    assert(parsed.source.back().find("code_${pkgver}_amd64.deb") == 0);
    assert(parsed.sha256sums.back() == "arch-checksum");
#else
    assert(parsed.source.size() == 2);
#endif
    assert(parsed.has_function("prepare"));
    assert(parsed.has_function("package_one"));
    assert(parsed.pkgbase() == "one");
}

void test_file_parser_uses_bash_semantics() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("pacmkr-pkgbuild-test-" + std::to_string(getpid()));
    std::filesystem::create_directories(directory);
    const auto path = directory / "PKGBUILD";
    {
        std::ofstream output(path);
        output << R"PKGBUILD(
_base=runtime
pkgname=("${_base}" "${_base}-docs")
pkgver="$(printf 2.4)"
pkgrel=$((1 + 1))
pkgdesc="${_base} package"
arch=('x86_64')
depends=('glibc')
if [[ $CARCH == x86_64 ]]; then depends+=('zlib>=1'); fi
source=("archive-${pkgver}.tar.gz")
source_x86_64=("binary-${CARCH}")
sha256sums=('SKIP')
sha256sums_x86_64=('SKIP')
build() { :; }
package_runtime() { :; }
package_runtime-docs() { :; }
pkgver() { printf '5.7.r3.gabc123'; }
)PKGBUILD";
    }

    const auto parsed = pacmkr::pkgbuild::Pkgbuild::parse(path);
    assert((parsed.pkgname == std::vector<std::string>{"runtime", "runtime-docs"}));
    assert(parsed.pkgver == "2.4");
    assert(parsed.pkgrel == "2");
    assert(parsed.desc == "runtime package");
    assert((parsed.depends == std::vector<std::string>{"glibc", "zlib>=1"}));
    assert((parsed.source == std::vector<std::string>{
        "archive-2.4.tar.gz", "binary-x86_64"}));
    assert(parsed.has_function("build"));
    assert(parsed.has_function("package_runtime-docs"));
    assert(parsed.packages.size() == 2);
    std::filesystem::create_directories(directory / "src");
    auto versioned = parsed;
    versioned.update_version(directory / "src");
    assert(versioned.pkgver == "5.7.r3.gabc123");
    assert(versioned.full_version() == "runtime-5.7.r3.gabc123-2");
    auto epoched = versioned;
    epoched.epoch = "2";
    assert(epoched.version() == "2:5.7.r3.gabc123-2");
    assert(epoched.full_version() == "runtime-2:5.7.r3.gabc123-2");
    // Exercise both evaluators' private FD 3 channels when any combination
    // of caller standard streams is closed.
    for (int mask = 1; mask < 8; ++mask) {
        const auto child = fork();
        assert(child >= 0);
        if (child == 0) {
            for (int descriptor = 0; descriptor <= STDERR_FILENO; ++descriptor)
                if (mask & (1 << descriptor)) close(descriptor);
            auto captured = pacmkr::pkgbuild::Pkgbuild::parse(path);
            assert(captured.pkgname == parsed.pkgname && captured.source == parsed.source);
            captured.update_version(directory / "src");
            assert(captured.pkgver == versioned.pkgver);
            _exit(0);
        }
        int status{};
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    {
        CaptureFailure fault{CaptureReadFault::Interrupted};
        const auto interrupted = pacmkr::pkgbuild::Pkgbuild::parse(path);
        assert(capture_read_fault == CaptureReadFault::None);
        assert(interrupted.pkgname == parsed.pkgname && interrupted.source == parsed.source);
    }
    {
        auto interrupted = parsed;
        CaptureFailure fault{CaptureReadFault::Interrupted};
        interrupted.update_version(directory / "src");
        assert(capture_read_fault == CaptureReadFault::None && interrupted.pkgver == versioned.pkgver);
    }
    for (const auto mode : {CaptureReadFault::ErrorAfterData, CaptureReadFault::None}) {
        {
            CaptureFailure fault{mode, mode == CaptureReadFault::None};
            bool rejected = false;
            try { (void)pacmkr::pkgbuild::Pkgbuild::parse(path); }
            catch (const pacmkr::pkgbuild_error&) { rejected = true; }
            assert(rejected && capture_read_fault == CaptureReadFault::None && !capture_wait_fault);
        }
        {
            auto failed = parsed;
            CaptureFailure fault{mode, mode == CaptureReadFault::None};
            bool rejected = false;
            try { failed.update_version(directory / "src"); }
            catch (const pacmkr::pkgbuild_error&) { rejected = true; }
            assert(rejected && capture_read_fault == CaptureReadFault::None && !capture_wait_fault);
            assert(failed.pkgver == parsed.pkgver);
        }
    }

    const auto metadata_path = directory / "package-metadata";
    {
        std::ofstream metadata(metadata_path, std::ios::binary);
        const auto record = [&](const std::string& type, const std::string& name,
                                const std::string& value) {
            metadata.write(type.data(), static_cast<std::streamsize>(type.size()));
            metadata.put('\0');
            metadata.write(name.data(), static_cast<std::streamsize>(name.size()));
            metadata.put('\0');
            metadata.write(value.data(), static_cast<std::streamsize>(value.size()));
            metadata.put('\0');
        };
        record("S", "pkgdesc", "documentation split");
        record("S", "install", "runtime-docs.install");
        record("Z", "depends", "");
        record("A", "depends", "runtime=5.7.r3.gabc123");
    }
    versioned.merge_function_metadata(metadata_path);
    assert(versioned.desc == "documentation split");
    assert(versioned.install == "runtime-docs.install");
    assert((versioned.depends ==
            std::vector<std::string>{"runtime=5.7.r3.gabc123"}));
    assert((versioned.pkgname == std::vector<std::string>{"runtime", "runtime-docs"}));

    const auto encoded_fields = [](std::initializer_list<std::string_view> fields) {
        std::string data;
        for (const auto field : fields) { data.append(field); data.push_back('\0'); }
        return data;
    };
    const auto prefix = encoded_fields({"S", "pkgdesc", "updated description"});
    const auto following = encoded_fields({"A", "depends", "new-runtime>=1"});
    for (std::size_t length = 1; length < following.size(); ++length) {
        const auto truncated = prefix + following.substr(0, length);
        std::ofstream(metadata_path, std::ios::binary).write(truncated.data(), static_cast<std::streamsize>(truncated.size()));
        auto unchanged = versioned;
        bool rejected = false;
        try { unchanged.merge_function_metadata(metadata_path); }
        catch (const pacmkr::pkgbuild_error&) { rejected = true; }
        assert(rejected);
        assert(unchanged.desc == versioned.desc && unchanged.depends == versioned.depends &&
               unchanged.pkgname == versioned.pkgname && unchanged.variables == versioned.variables);
    }
    for (const bool complete_record : {false, true}) {
        const auto valid = prefix + (complete_record ? following : std::string{});
        std::ofstream(metadata_path, std::ios::binary).write(valid.data(), static_cast<std::streamsize>(valid.size()));
        auto accepted = versioned;
        accepted.merge_function_metadata(metadata_path);
        assert(accepted.desc == "updated description");
        assert(accepted.depends == (complete_record ? std::vector<std::string>{"new-runtime>=1"} : versioned.depends));
    }

    std::filesystem::remove_all(directory);
}

void test_recipe_path_selection() {
    const auto child = fork();
    assert(child >= 0);
    if (child == 0) {
        const auto directory = std::filesystem::temp_directory_path() /
            ("pacmkr-recipe-path-" + std::to_string(getpid()));
        const auto shadow_directory = directory / "shadow";
        std::filesystem::create_directories(shadow_directory);
        std::filesystem::create_directories(directory / "src");
        const auto marker = directory / "shadow-was-sourced";
        const auto* old_path = std::getenv("PATH");
        const auto search_path = shadow_directory.string() + ":" + (old_path ? old_path : "/usr/bin:/bin");
        assert(setenv("PATH", search_path.c_str(), 1) == 0);
        for (const auto* filename : {"PKGBUILD", "-recipe", "recipe with spaces"}) {
            const auto path = directory / filename;
            std::ofstream(path) << "pkgname=(intended)\npkgver=1\npkgrel=2\n"
                                   "pkgver() { printf '4.2'; }\n";
            std::ofstream(shadow_directory / filename)
                << "printf shadow > \"$startdir/shadow-was-sourced\"\n"
                   "pkgname=(shadow)\npkgver=9\npkgrel=9\n"
                   "pkgver() { printf '9.9'; }\n";
            auto metadata = pacmkr::pkgbuild::Pkgbuild::parse(path);
            assert(!std::filesystem::exists(marker));
            assert(metadata.pkgbase() == "intended" && metadata.version() == "1-2");
            assert(metadata.source_path == path);
            metadata.update_version(directory / "src");
            assert(!std::filesystem::exists(marker));
            assert(metadata.version() == "4.2-2");
        }
        std::filesystem::remove_all(directory);
        _exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void test_pkgver_output_validation() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("pacmkr-pkgver-validation-" + std::to_string(getpid()));
    std::filesystem::create_directories(directory / "src");
    const auto path = directory / "PKGBUILD";
    const std::vector<std::pair<std::string, std::optional<std::string>>> cases = {
        {"1.2.r3.gabc123", "1.2.r3.gabc123"},
        {"2+git_4~rc1\n\n", "2+git_4~rc1"},
        {"", std::nullopt}, {"\n\n", std::nullopt},
        {"1:2", std::nullopt}, {"1-2", std::nullopt}, {"1/2", std::nullopt},
        {" 1", std::nullopt}, {"1 ", std::nullopt}, {"1 2", std::nullopt},
        {"\t1", std::nullopt}, {"1\r\n", std::nullopt}, {"1\v", std::nullopt},
        {"1\f", std::nullopt}, {"1\n2", std::nullopt},
        {std::string("1\xc3\xa9"), std::nullopt},
        {std::string("1\xff"), std::nullopt},
        {std::string("1\0hidden", 8), std::nullopt}
    };
    for (const auto& [output, expected] : cases) {
        std::string encoded;
        constexpr char hex[] = "0123456789abcdef";
        for (const unsigned char byte : output) {
            encoded += "\\x";
            encoded += hex[byte >> 4];
            encoded += hex[byte & 15];
        }
        std::ofstream(path) << "pkgname=(version-validation)\npkgver=1.0\npkgrel=1\n"
                              "pkgver() { printf '%b' '" << encoded << "'; }\n";
        auto metadata = pacmkr::pkgbuild::Pkgbuild::parse(path);
        bool rejected = false;
        try { metadata.update_version(directory / "src"); }
        catch (const pacmkr::pkgbuild_error&) { rejected = true; }
        assert(rejected == !expected.has_value());
        assert(metadata.pkgver == expected.value_or("1.0"));
        assert(metadata.variables.at("pkgver") == metadata.pkgver);
    }
    // Source-time stdout belongs to the caller, not to the version result.
    // A numeric prefix previously produced a different but syntactically valid
    // version, while ordinary diagnostic text caused validation to fail.
    for (const auto* logging : {"printf '9.9'", "printf 'source diagnostic\\n'"}) {
        std::ofstream(path) << "pkgname=(version-validation)\npkgver=1.0\npkgrel=1\n"
                            << logging << "\npkgver() { printf '3.4'; }\n";
        auto metadata = pacmkr::pkgbuild::Pkgbuild::parse(path);
        metadata.update_version(directory / "src");
        assert(metadata.pkgver == "3.4" && metadata.variables.at("pkgver") == "3.4");
    }
    std::filesystem::remove_all(directory);
}

void test_evaluated_scalar_presence() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("pacmkr-scalar-presence-" + std::to_string(getpid()));
    std::filesystem::create_directories(directory);
    const auto path = directory / "PKGBUILD";
    const std::string content = R"PKGBUILD(
pkgname=(actual-name)
pkgver=1
pkgrel=2
_custom=inspection-value
pkgbase=stale-base
epoch=8
pkgdesc=stale-description
url=https://stale.example
install=stale.install
changelog=stale.changelog
unset pkgbase epoch pkgdesc url install changelog
)PKGBUILD";
    std::ofstream(path) << content;
    const auto evaluated = pacmkr::pkgbuild::Pkgbuild::parse(path);
    assert(evaluated.pkgbase() == "actual-name");
    assert(!evaluated.pkgbase_opt && !evaluated.epoch);
    assert(evaluated.version() == "1-2");
    assert(evaluated.desc.empty() && evaluated.url.empty() &&
           evaluated.install.empty() && evaluated.changelog.empty());
    for (const auto* name : {"pkgbase", "epoch", "pkgdesc", "url", "install", "changelog"})
        assert(!evaluated.variables.contains(name));
    assert(evaluated.variables.at("_custom") == "inspection-value");
    assert(evaluated.raw_content == content);
    // Empty optional scalars have the same fallback as omitted ones.
    std::ofstream(path) << content << "pkgbase=''\nepoch=''\n";
    const auto empty = pacmkr::pkgbuild::Pkgbuild::parse(path);
    assert(empty.pkgbase() == "actual-name" && !empty.pkgbase_opt && !empty.epoch);
    assert(empty.version() == "1-2");
    // Both typed fields and the variable view must reflect executed assignments.
    std::ofstream(path) << content << "pkgbase=\"$(printf evaluated-base)\"\nepoch=$((2 + 1))\n";
    const auto assigned = pacmkr::pkgbuild::Pkgbuild::parse(path);
    assert(assigned.pkgbase() == "evaluated-base" && assigned.version() == "3:1-2");
    assert(assigned.variables.at("pkgbase") == "evaluated-base");
    assert(assigned.variables.at("epoch") == "3");
    std::filesystem::remove_all(directory);
}

void test_evaluated_function_presence() {
    const auto directory = std::filesystem::temp_directory_path() /
        ("pacmkr-function-presence-" + std::to_string(getpid()));
    std::filesystem::create_directories(directory);
    const auto path = directory / "PKGBUILD";
    const std::string content = R"PKGBUILD(
pkgname=(static-version)
pkgver=1
pkgrel=2
if false; then
pkgver() { printf 'must-not-run'; }
package_ghost() { :; }
fi
prepare() { :; }
unset -f prepare
build() { :; }
package() { :; }
eval 'check() { :; }'
custom_helper() { :; }
)PKGBUILD";
    // Inspection remains nonexecuting and can only infer textual functions.
    const auto inspected = pacmkr::pkgbuild::Pkgbuild::parse_content(content);
    assert(inspected.has_function("pkgver"));
    std::ofstream(path) << content;
    auto evaluated = pacmkr::pkgbuild::Pkgbuild::parse(path);
    assert(!evaluated.has_function("pkgver"));
    assert(!evaluated.has_function("prepare"));
    assert(!evaluated.has_function("package_ghost"));
    assert(evaluated.has_function("build"));
    assert(evaluated.has_function("package"));
    assert(evaluated.has_function("check"));
    assert(evaluated.has_function("custom_helper"));
    assert(!evaluated.has_function("emit_scalar"));
    assert(!evaluated.has_function("emit_array"));
    assert(evaluated.packages.empty());
    // A static-version recipe must not run a nonexistent pkgver or require srcdir.
    evaluated.update_version(directory / "absent-srcdir");
    assert(evaluated.version() == "1-2");
    auto copied = evaluated;
    assert(!copied.has_function("pkgver"));
    // An empty evaluated list is authoritative too.
    std::ofstream(path) << "pkgname=(static-version)\npkgver=1\npkgrel=2\n"
                              "pkgver() { :; }\nunset -f pkgver\n";
    auto no_functions = pacmkr::pkgbuild::Pkgbuild::parse(path);
    assert(no_functions.functions.empty());
    assert(!no_functions.has_function("pkgver"));
    no_functions.update_version(directory / "absent-srcdir");
    assert(no_functions.version() == "1-2");
    // Recipes may customize field splitting; function discovery must not use it.
    for (const auto* separator : {":", "$'\\n'", "''"}) {
        std::ofstream(path) << "pkgname=(custom-ifs)\npkgver=1\npkgrel=2\nIFS="
                            << separator << "\npkgver() { printf '3.4'; }\n"
                                            "package_custom-ifs() { :; }\n";
        auto custom_ifs = pacmkr::pkgbuild::Pkgbuild::parse(path);
        assert(custom_ifs.has_function("pkgver"));
        assert(custom_ifs.has_function("package_custom-ifs"));
        assert(custom_ifs.packages.size() == 1 && custom_ifs.packages[0].name == "custom-ifs");
        custom_ifs.update_version(directory);
        assert(custom_ifs.version() == "3.4-2");
    }
    std::filesystem::remove_all(directory);
}

void test_active_architecture_sources() {
    // Isolate CARCH changes from the rest of the suite and the caller.
    const auto child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(setenv("CARCH", "pacmkr_env_arch", 1) == 0);
        const auto directory = std::filesystem::temp_directory_path() /
            ("pacmkr-architecture-test-" + std::to_string(getpid()));
        std::filesystem::create_directories(directory);
        const auto path = directory / "PKGBUILD";
        const std::vector<std::string> checksums = {
            "md5sums", "sha1sums", "sha224sums", "sha256sums",
            "sha384sums", "sha512sums", "b2sums"};
        const std::vector<std::string> dependency_fields = {
            "depends", "makedepends", "checkdepends", "optdepends",
            "provides", "conflicts", "replaces"};
        auto verify = [](const pacmkr::pkgbuild::Pkgbuild& pkg, const std::string& arch, bool common = true) {
            auto expected = [common](const std::string& base, const std::string& active) {
                return common ? std::vector<std::string>{base, active} : std::vector<std::string>{active};
            };
            assert(pkg.source == expected("common", arch));
            for (const auto* values : {&pkg.depends, &pkg.makedepends, &pkg.checkdepends,
                                      &pkg.optdepends, &pkg.provides, &pkg.conflicts,
                                      &pkg.replaces})
                assert(*values == expected("common-dependency", arch + "-dependency"));
            assert(pkg.options == expected("strip", "!debug"));
            for (const auto* sums : {&pkg.md5sums, &pkg.sha1sums, &pkg.sha224sums,
                                    &pkg.sha256sums, &pkg.sha384sums, &pkg.sha512sums,
                                    &pkg.b2sums})
                assert(*sums == expected("common-sum", arch + "-sum"));
        };
        std::string recipe = "pkgname=(architecture-test)\npkgver=1\npkgrel=1\nsource=(common)\n";
        for (const auto& arch : {"pacmkr_env_arch", "pacmkr_recipe_arch", "pacmkr_unused_arch"}) {
            recipe += "source_" + std::string(arch) + "=('" + arch + "')\n";
            for (const auto& sums : checksums)
                recipe += sums + "_" + arch + "=('" + arch + "-sum')\n";
            for (const auto& field : dependency_fields)
                recipe += field + "_" + arch + "=('" + arch + "-dependency')\n";
            recipe += "options_" + std::string(arch) + "=('!debug')\n";
        }
        for (const auto& sums : checksums) recipe += sums + "=(common-sum)\n";
        for (const auto& field : dependency_fields)
            recipe += field + "=(common-dependency)\n";
        recipe += "options=(strip)\n";
        for (const bool override_arch : {false, true}) {
            const auto content = recipe + (override_arch ? "CARCH='pacmkr_recipe_arch'\n" : "");
            const std::string expected = override_arch ? "pacmkr_recipe_arch" : "pacmkr_env_arch";
            verify(pacmkr::pkgbuild::Pkgbuild::parse_content(content), expected);
            std::ofstream(path) << content;
            auto evaluated = pacmkr::pkgbuild::Pkgbuild::parse(path);
            verify(evaluated, expected);
            assert(evaluated.variables.at("CARCH") == expected);
            // Function metadata retains the evaluated architecture even if the
            // caller's environment subsequently changes.
            assert(setenv("CARCH", "pacmkr_unused_arch", 1) == 0);
            const auto metadata = directory / "metadata";
            {
                std::ofstream output(metadata, std::ios::binary);
                for (const auto& field : {"Z", "source", "", "A", "source", "common",
                                          "Z", "source_pacmkr_env_arch", "",
                                          "A", "source_pacmkr_env_arch", "pacmkr_env_arch",
                                          "Z", "source_pacmkr_recipe_arch", "",
                                          "A", "source_pacmkr_recipe_arch", "pacmkr_recipe_arch"})
                    output << field << '\0';
            }
            evaluated.merge_function_metadata(metadata);
            assert((evaluated.source == std::vector<std::string>{"common", expected}));
            assert(setenv("CARCH", "pacmkr_env_arch", 1) == 0);
        }
        // The evaluated value must win over an unevaluated shell expression.
        std::ofstream(path) << recipe << "CARCH=\"$(printf pacmkr_recipe_arch)\"\n";
        verify(pacmkr::pkgbuild::Pkgbuild::parse(path), "pacmkr_recipe_arch");
        // Without common arrays the initial content parse already contains
        // architecture entries; evaluated arrays must replace that snapshot.
        std::istringstream lines(recipe);
        std::string arch_only, line;
        while (std::getline(lines, line)) {
            if (line.starts_with("source=(") || line.starts_with("options=(")) continue;
            bool common = false;
            for (const auto& name : checksums)
                common = common || line.starts_with(name + "=(");
            for (const auto& name : dependency_fields)
                common = common || line.starts_with(name + "=(");
            if (!common) arch_only += line + "\n";
        }
        verify(pacmkr::pkgbuild::Pkgbuild::parse_content(arch_only), "pacmkr_env_arch", false);
        std::ofstream(path) << arch_only;
        verify(pacmkr::pkgbuild::Pkgbuild::parse(path), "pacmkr_env_arch", false);
        std::filesystem::remove_all(directory);
        _exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main() {
    std::cout << "Running pkgbuild tests...\n";
    test_parse_simple_pkgbuild();
    test_parse_array();
    test_full_version();
    test_pkgbase_from_pkgname();
    test_real_parser_multiline_and_functions();
    test_file_parser_uses_bash_semantics();
    test_active_architecture_sources();
    test_evaluated_function_presence();
    test_evaluated_scalar_presence();
    test_pkgver_output_validation();
    test_recipe_path_selection();
    std::cout << "All pkgbuild tests passed.\n";
    return 0;
}
