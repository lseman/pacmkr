#include "pacmkr/core/maintainer_watch.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <unistd.h>

int main() {
    using namespace pacmkr::maintainer;
    namespace fs = std::filesystem;

    const auto dir = fs::temp_directory_path() / ("pacmkr-maint-test-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    const auto path = dir / "nested" / "maintainers";

    assert(load(path).empty());  // missing file

    Store s{{"foo-git", "alice"}, {"bar", kOrphan}};
    assert(save(path, s));
    assert(load(path) == s);

    assert(!changed_from(s, "foo-git", "alice"));       // unchanged
    assert(!changed_from(s, "unknown", "mallory"));     // first sighting
    assert(changed_from(s, "foo-git", "mallory") == "alice");
    assert(changed_from(s, "foo-git", kOrphan) == "alice");
    assert(changed_from(s, "bar", "mallory") == std::string{kOrphan});  // orphan takeover

    // Malformed lines are ignored.
    { std::ofstream(path, std::ios::app) << "garbage\n\tnoname\nnovalue\t\n"; }
    assert(load(path) == s);

    fs::remove_all(dir);
    return 0;
}
