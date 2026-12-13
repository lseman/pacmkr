#include "pacmkr/core/file_io.h"
#include "pacmkr/core/process.h"

#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>

namespace pacmkr::file_io {
std::optional<std::string> read_regular_file(const std::filesystem::path& path, std::size_t max_bytes) {
    if (path.empty() || path.native().find('\0') != std::string::npos) return std::nullopt;
    process::FileDescriptor input{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    struct stat status{};
    if (input.get() < 0 || fstat(input.get(), &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0)
        return std::nullopt;
    const auto bytes = static_cast<std::uintmax_t>(status.st_size);
    if (bytes > max_bytes) return std::nullopt;
    std::string contents(static_cast<std::size_t>(bytes), '\0');
    for (std::size_t offset = 0; offset < contents.size();) {
        const auto count = process::read_retry(input.get(), contents.data() + offset, contents.size() - offset);
        if (count <= 0) return std::nullopt;
        offset += static_cast<std::size_t>(count);
    }
    char trailing{};
    if (process::read_retry(input.get(), &trailing, 1) != 0) return std::nullopt;
    return contents;
}
}
