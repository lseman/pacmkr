#pragma once

#include <filesystem>
#include <string>

namespace pacmkr::checksum {
/// Return a complete lowercase SHA-256 digest; input or hashing errors throw.
/// File inputs must be regular files (regular-file symlinks are accepted).
std::string sha256_file(const std::filesystem::path& path);
std::string sha256_text(const std::string& text);
}
