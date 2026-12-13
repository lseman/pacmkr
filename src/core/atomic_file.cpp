#include "pacmkr/core/atomic_file.h"
#include "pacmkr/core/process.h"
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

namespace pacmkr::atomic_file {
void write_private(const std::filesystem::path& path, std::string_view contents) {
    if (path.empty() || path.native().find('\0') != std::string::npos)
        throw std::invalid_argument("invalid private-file path");
    std::string temporary;
    bool created = false;
    try {
        if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
        temporary = (path.parent_path() / ".pacmkr-tmp-XXXXXX").string();
        process::FileDescriptor output{mkostemp(temporary.data(), O_CLOEXEC)};
        if (output.get() < 0)
            throw std::system_error(errno, std::generic_category(), "cannot create private temporary file");
        created = true;
        for (std::size_t offset = 0; offset < contents.size();) {
            const auto count = ::write(output.get(), contents.data() + offset, contents.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0)
                throw std::system_error(errno, std::generic_category(), "cannot write private file");
            if (count == 0)
                throw std::system_error(std::make_error_code(std::errc::io_error), "private-file write made no progress");
            offset += static_cast<std::size_t>(count);
        }
        if (::close(output.release()) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot close private file");
        std::filesystem::rename(temporary, path);
    } catch (...) {
        if (created) (void)::unlink(temporary.c_str());
        throw;
    }
}
}
