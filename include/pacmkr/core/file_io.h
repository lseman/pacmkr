#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace pacmkr::file_io {
/// Read one bounded regular-file snapshot using a close-on-exec descriptor.
/// Invalid paths, nonregular/oversized files, failed reads, premature EOF, or
/// trailing bytes return nullopt. Allocation failures may propagate; empty
/// regular files are valid.
std::optional<std::string> read_regular_file(const std::filesystem::path& path, std::size_t max_bytes);
}
