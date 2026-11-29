#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pacmkr::terminal {

/// True when stdout is a terminal (styled, in-place output). Otherwise output
/// is plain "==> text" lines suitable for logs and pipes.
bool interactive();
/// Terminal width in columns (80 when unknown).
int width();

/// Color policy: Auto follows NO_COLOR and whether stdout is a terminal.
enum class ColorMode { Auto, Always, Never };
void set_color_mode(ColorMode mode);
/// Whether styled output is currently enabled.
bool colors();

// ─── Pure formatting helpers (no I/O) ───────────────────────────────

/// "812 B", "12.3 KiB", "4.07 GiB".
std::string format_bytes(std::uint64_t bytes);
/// "1.12/3.00 MiB" (shared unit) or "900 KiB / 3.00 MiB".
std::string format_pair(std::uint64_t done, std::uint64_t total);
/// "4.2 MiB/s".
std::string format_rate(double bytes_per_second);
/// "0.4s", "42s", "3m 05s", "1h 02m".
std::string format_duration(double seconds);
/// Smooth progress bar of exactly `cells` terminal cells, using eighth blocks.
/// The fraction is clamped to [0, 1]. Uncolored.
std::string render_bar(double fraction, int cells);
/// Number of terminal cells a UTF-8 string occupies (one per code point).
std::size_t display_width(const std::string& text);
/// Shorten to `cells` cells, ending in an ellipsis when truncated.
std::string truncate(const std::string& text, std::size_t cells);

/// Exponentially smoothed transfer-rate estimator.
class RateMeter {
public:
    /// Record that `bytes` have been transferred in total at `now_seconds`.
    void sample(std::uint64_t bytes, double now_seconds);
    /// Smoothed bytes/second (0 until enough data).
    double rate() const { return rate_; }
    /// Seconds until `remaining` bytes arrive at the current rate (<0 unknown).
    double eta(std::uint64_t remaining) const;

private:
    double rate_{0.0};
    double last_time_{0.0};
    std::uint64_t last_bytes_{0};
    bool primed_{false};
};

// ─── Package search results ────────────────────────────────────────

struct SearchEntry {
    std::string repository;                  // "core", "extra", "aur", ...
    std::string name;
    std::string version;
    std::string description;
    std::optional<unsigned int> votes;       // AUR only
    std::optional<double> popularity;        // AUR only
    bool out_of_date{false};
    std::optional<std::string> installed;    // installed version, when installed
    std::optional<std::size_t> number;       // selection number in menus
    std::size_t number_width{0};             // cells reserved for numbers
};

/// pacman-style two-line entry: "repo/name version (+votes pop) [installed]"
/// and an indented description wrapped to `width` cells (0 disables
/// wrapping). With `color`, query words are highlighted in the name and
/// description. Always ends with a newline. Pure; performs no I/O.
std::string format_search_entry(const SearchEntry& entry, std::string_view query,
                                bool color, int width);

// ─── Messages ───────────────────────────────────────────────────────

void title(const std::string& text);
void section(const std::string& text);
void info(const std::string& text);
void success(const std::string& text);
void warning(const std::string& text);
void error(const std::string& text);
/// Indented, dimmed continuation line.
void detail(const std::string& text);
/// Stream tool output, clearing any live progress line first.
void output(std::string_view text);
/// Aligned "key  value" line.
void kv(const std::string& key, const std::string& value);
/// "[2/5] text" step marker.
void step(std::size_t index, std::size_t count, const std::string& text);

// ─── Progress ───────────────────────────────────────────────────────

/// Percent-based bar (package install phases etc.).
void progress(const std::string& label, int percent, std::size_t current = 0,
              std::size_t total = 0, bool done = false,
              const std::string& suffix = {});

/// Byte-based transfer bar with speed, size and ETA. `total` may be 0 when
/// unknown. Call with finished=true exactly once per label; `status` replaces
/// the summary text (e.g. "up to date"). Concurrent transfers are safe: each
/// active label has its own live progress row.
void transfer(const std::string& label, std::uint64_t downloaded, std::uint64_t total,
              bool finished = false, const std::string& status = {});

/// A single live status line with a spinner and elapsed time, for long
/// operations such as builds. Not thread-safe; use from one thread.
class LiveStatus {
public:
    explicit LiveStatus(std::string label);
    ~LiveStatus();
    LiveStatus(const LiveStatus&) = delete;
    LiveStatus& operator=(const LiveStatus&) = delete;

    /// Update phase and the most recent output snippet; redraws (throttled).
    void tick(const std::string& phase, const std::string& snippet = {});
    /// Replace the live line with a final ✓/✗ line. Idempotent.
    void finish(bool ok, const std::string& text);
    double elapsed_seconds() const;

private:
    std::string label_;
    std::chrono::steady_clock::time_point start_;
    std::chrono::steady_clock::time_point last_draw_{};
    std::size_t frame_{0};
    bool finished_{false};
};

} // namespace pacmkr::terminal
