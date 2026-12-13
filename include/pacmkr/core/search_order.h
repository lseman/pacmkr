#pragma once

namespace pacmkr {
/// Explicit metric sorts retain exact-name priority; relevance is the default.
enum class SearchOrder { Relevance, Votes, Updated, Popular };
}
