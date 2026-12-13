#pragma once

#include <filesystem>
#include <string_view>

namespace pacmkr::atomic_file {
/// Replace a user-private file only after complete writes and checked close.
/// Uses exclusive mode-0600 staging; callers own read/modify/write locking.
void write_private(const std::filesystem::path& path, std::string_view contents);
}
