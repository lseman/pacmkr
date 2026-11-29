#include "pacmkr/app/terminal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string_view>
#include <vector>
#include <cctype>
#include <sys/ioctl.h>
#include <unistd.h>

namespace pacmkr::terminal {
namespace {
std::mutex output_mutex;

// Live output cursor state, guarded by output_mutex. Transfer rows end in
// newlines; other live output leaves the cursor on an unfinished line.
bool live_line_open = false;
std::size_t live_transfer_rows = 0;

ColorMode color_mode = ColorMode::Auto;

bool color_enabled() {
    if (color_mode != ColorMode::Auto) return color_mode == ColorMode::Always;
    static const bool enabled = [] {
        const char* no_color = std::getenv("NO_COLOR");
        return !(no_color && *no_color);
    }();
    return enabled && interactive();
}

const char* sgr(const char* code) { return color_enabled() ? code : ""; }
const char* cyan()   { return sgr("\033[1;36m"); }
const char* green()  { return sgr("\033[1;32m"); }
const char* yellow() { return sgr("\033[1;33m"); }
const char* red()    { return sgr("\033[1;31m"); }
const char* dim()    { return sgr("\033[2m"); }
const char* bold()   { return sgr("\033[1m"); }
const char* reset()  { return sgr("\033[0m"); }

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Move off an open live line (clearing it). Call with output_mutex held.
void end_live_line() {
    if (live_transfer_rows) {
        for (std::size_t i = 0; i < live_transfer_rows; ++i)
            std::cout << "\033[1A\r\033[2K";
        live_transfer_rows = 0;
    }
    if (!live_line_open) return;
    std::cout << "\r\033[2K" << std::flush;
    live_line_open = false;
}

std::string pad_to(const std::string& text, std::size_t cells) {
    const auto w = display_width(text);
    return w >= cells ? text : text + std::string(cells - w, ' ');
}

// Per-label state for byte transfers.
struct Transfer {
    double start{0};
    double last_draw{0};
    RateMeter meter;
    std::string row;
};
std::map<std::string, Transfer> transfers;
// All transfer state and cursor movement are guarded by output_mutex.
void draw_transfers() {
    end_live_line();
    for (const auto& [label, transfer] : transfers) {
        if (transfer.row.empty()) continue;
        std::cout << transfer.row << "\n";
        ++live_transfer_rows;
    }
    std::cout << std::flush;
}
}

// ─── Formatting helpers ─────────────────────────────────────────────

bool interactive() {
    const char* term = std::getenv("TERM");
    return isatty(STDOUT_FILENO) != 0 && (!term || std::string_view(term) != "dumb");
}

int width() {
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20) return ws.ws_col;
    return 80;
}

void set_color_mode(ColorMode mode) { color_mode = mode; }
bool colors() { return color_enabled(); }

namespace {
constexpr std::string_view kReset = "\033[0m";

// Byte ranges of `text` containing a query word (2+ characters), merged.
std::vector<std::pair<std::size_t, std::size_t>> match_spans(std::string_view text, std::string_view query) {
    const auto lower = [](std::string_view value) {
        std::string result(value);
        for (auto& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return result;
    };
    const auto haystack = lower(text);
    const auto needle_source = lower(query);
    std::vector<std::pair<std::size_t, std::size_t>> spans;
    for (std::size_t start = 0; start < needle_source.size();) {
        if (!std::isalnum(static_cast<unsigned char>(needle_source[start]))) { ++start; continue; }
        auto end = start;
        while (end < needle_source.size() && std::isalnum(static_cast<unsigned char>(needle_source[end]))) ++end;
        const std::string_view word(needle_source.data() + start, end - start);
        if (word.size() >= 2)
            for (auto at = haystack.find(word); at != std::string::npos; at = haystack.find(word, at + word.size()))
                spans.emplace_back(at, at + word.size());
        start = end;
    }
    std::sort(spans.begin(), spans.end());
    std::vector<std::pair<std::size_t, std::size_t>> merged;
    for (const auto& span : spans) {
        if (!merged.empty() && span.first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, span.second);
        else merged.push_back(span);
    }
    return merged;
}

// `text` in `base` style with query matches emphasized; returns to `base`.
std::string highlight(std::string_view text, std::string_view query, std::string_view base,
                      std::string_view emphasis) {
    std::string out;
    std::size_t at = 0;
    for (const auto& [begin, end] : match_spans(text, query)) {
        out.append(text.substr(at, begin - at));
        out.append(emphasis).append(text.substr(begin, end - begin)).append(kReset);
        if (end < text.size()) out.append(base);
        at = end;
    }
    out.append(text.substr(at));
    return out;
}

bool utf8_continuation(unsigned char c) { return (c & 0xC0) == 0x80; }

// Greedy word wrap by display cells; overlong words are kept whole.
std::vector<std::string> wrap_words(std::string_view text, std::size_t cells) {
    std::vector<std::string> lines;
    std::string line;
    std::size_t line_cells = 0;
    for (std::size_t start = 0; start < text.size();) {
        if (text[start] == ' ' || text[start] == '\t' || text[start] == '\n') { ++start; continue; }
        auto end = start;
        while (end < text.size() && text[end] != ' ' && text[end] != '\t' && text[end] != '\n') ++end;
        const auto word = text.substr(start, end - start);
        std::size_t word_cells = 0;
        for (unsigned char c : word) word_cells += !utf8_continuation(c);
        if (!line.empty() && cells && line_cells + 1 + word_cells > cells) {
            lines.push_back(std::move(line));
            line.clear();
            line_cells = 0;
        }
        if (!line.empty()) { line += ' '; ++line_cells; }
        line += word;
        line_cells += word_cells;
        start = end;
    }
    if (!line.empty()) lines.push_back(std::move(line));
    return lines;
}
} // namespace

std::string format_search_entry(const SearchEntry& entry, std::string_view query, bool color, int width) {
    const auto style = [&](std::string_view code) { return color ? std::string(code) : std::string(); };
    const auto reset_code = style(kReset);
    const bool aur = entry.repository == "aur";
    std::string out;
    std::size_t indent = 4;
    if (entry.number) {
        const auto number = std::to_string(*entry.number);
        const auto cells = std::max(entry.number_width, number.size());
        out += std::string(cells - number.size(), ' ') + style("\033[1;33m") + number + reset_code + ' ';
        indent = std::max<std::size_t>(indent, cells + 1);
    }
    out += style(aur ? "\033[1;34m" : "\033[1;35m") + entry.repository + reset_code;
    out += style("\033[2m") + '/' + reset_code;
    const auto name_style = style("\033[1m");
    if (color) {
        const auto name = highlight(entry.name, query, name_style, "\033[1;36m");
        out += name.starts_with("\033") ? name : name_style + name;
        if (!name.ends_with(kReset)) out += reset_code;
    } else out += entry.name;
    out += ' ' + style("\033[1;32m") + entry.version + reset_code;
    if (entry.votes || entry.popularity) {
        std::ostringstream popularity;
        popularity << std::fixed << std::setprecision(2) << entry.popularity.value_or(0.0);
        out += ' ' + style("\033[33m") + "(+" + std::to_string(entry.votes.value_or(0)) + ' ' +
               popularity.str() + ')' + reset_code;
    }
    if (entry.out_of_date) out += ' ' + style("\033[1;31m") + "[out of date]" + reset_code;
    if (entry.installed) {
        out += ' ' + style("\033[1;36m") +
               (*entry.installed == entry.version ? std::string("[installed]")
                                                  : "[installed: " + *entry.installed + "]") + reset_code;
    }
    out += '\n';
    if (!entry.description.empty()) {
        const std::size_t cells = width > 0 && static_cast<std::size_t>(width) > indent + 20
            ? static_cast<std::size_t>(width) - indent : 0;
        for (const auto& line : wrap_words(entry.description, cells)) {
            out += std::string(indent, ' ');
            out += color ? highlight(line, query, "", "\033[1m") : line;
            out += '\n';
        }
    }
    return out;
}

std::string format_bytes(std::uint64_t bytes) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) { value /= 1024.0; ++unit; }
    std::ostringstream out;
    if (unit == 0) out << bytes << " B";
    else out << std::fixed << std::setprecision(value >= 100 ? 0 : value >= 10 ? 1 : 2)
             << value << ' ' << units[unit];
    return out.str();
}

std::string format_pair(std::uint64_t done, std::uint64_t total) {
    // "1.12/3.00 MiB" when both share a unit, otherwise "900 KiB / 3.00 MiB".
    const auto whole = format_bytes(total);
    const auto part = format_bytes(done);
    const auto unit_of = [](const std::string& s) { return s.substr(s.find(' ') + 1); };
    if (unit_of(whole) == unit_of(part)) return part.substr(0, part.find(' ')) + "/" + whole;
    return part + " / " + whole;
}

std::string format_rate(double bytes_per_second) {
    if (!(bytes_per_second > 0)) return "0 B/s";
    return format_bytes(static_cast<std::uint64_t>(bytes_per_second)) + "/s";
}

std::string format_duration(double seconds) {
    if (!(seconds >= 0)) seconds = 0;
    std::ostringstream out;
    if (seconds < 10) {
        out << std::fixed << std::setprecision(1) << seconds << 's';
    } else if (seconds < 60) {
        out << static_cast<int>(seconds) << 's';
    } else if (seconds < 3600) {
        const int total = static_cast<int>(seconds);
        out << total / 60 << "m " << std::setw(2) << std::setfill('0') << total % 60 << 's';
    } else {
        const int total = static_cast<int>(seconds);
        out << total / 3600 << "h " << std::setw(2) << std::setfill('0')
            << (total % 3600) / 60 << 'm';
    }
    return out.str();
}

std::string render_bar(double fraction, int cells) {
    if (cells <= 0) return {};
    if (!(fraction > 0)) fraction = 0;
    if (fraction > 1) fraction = 1;
    static const char* partial[] = {"", "▏", "▎", "▍", "▌", "▋", "▊", "▉"};
    const int eighths = static_cast<int>(std::floor(fraction * cells * 8 + 1e-9));
    const int full = eighths / 8;
    const int rest = eighths % 8;
    std::string bar;
    for (int i = 0; i < full; ++i) bar += "█";
    int used = full;
    if (rest > 0 && used < cells) { bar += partial[rest]; ++used; }
    for (; used < cells; ++used) bar += "░";
    return bar;
}

std::size_t display_width(const std::string& text) {
    std::size_t cells = 0;
    for (unsigned char c : text) if ((c & 0xC0) != 0x80) ++cells;
    return cells;
}

std::string truncate(const std::string& text, std::size_t cells) {
    if (display_width(text) <= cells) return text;
    if (cells == 0) return {};
    std::size_t seen = 0, i = 0;
    for (; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
            if (seen == cells - 1) break;
            ++seen;
        }
    }
    return text.substr(0, i) + "…";
}

void RateMeter::sample(std::uint64_t bytes, double now) {
    if (!primed_) {
        primed_ = true;
        last_time_ = now;
        last_bytes_ = bytes;
        return;
    }
    const double dt = now - last_time_;
    if (dt < 0.2) return;  // too short a window to be meaningful
    const double instant = bytes >= last_bytes_
        ? static_cast<double>(bytes - last_bytes_) / dt : 0.0;
    rate_ = rate_ > 0 ? 0.7 * rate_ + 0.3 * instant : instant;
    last_time_ = now;
    last_bytes_ = bytes;
}

double RateMeter::eta(std::uint64_t remaining) const {
    if (rate_ < 1.0) return -1.0;
    return static_cast<double>(remaining) / rate_;
}

// ─── Messages ───────────────────────────────────────────────────────

void title(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cout << "==> " << text << "\n"; return; }
    end_live_line();
    std::cout << "\n  " << cyan() << "pacmkr" << reset() << dim() << " / " << reset()
              << bold() << truncate(text, static_cast<std::size_t>(std::max(1, width() - 12)))
              << reset() << "\n";
}

void section(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cout << "==> " << text << "\n" << std::flush; return; }
    end_live_line();
    const int available = std::max(1, width() - 5);
    const auto heading = truncate(text, static_cast<std::size_t>(available));
    std::cout << "\n  " << bold() << heading << reset() << "  " << dim();
    const int rule = std::min(60, width() - 1) - 4 - static_cast<int>(display_width(heading));
    for (int i = 0; i < rule; ++i) std::cout << "─";
    std::cout << reset() << "\n" << std::flush;
}

void info(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cout << "==> " << text << "\n" << std::flush; return; }
    end_live_line();
    std::cout << dim() << "   → " << reset() << text << "\n";
}

void success(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cout << "==> " << text << "\n"; return; }
    end_live_line();
    std::cout << green() << "   ✓ " << reset() << text << "\n";
}

void warning(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cerr << "warning: " << text << "\n"; return; }
    end_live_line();
    std::cerr << yellow() << "   ! " << reset() << text << "\n";
}

void error(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cerr << "error: " << text << "\n"; return; }
    end_live_line();
    std::cerr << red() << "   ✗ " << reset() << text << "\n";
}

void detail(const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cout << "    " << text << "\n"; return; }
    end_live_line();
    std::cout << dim() << "     " << text << reset() << "\n";
}

void output(std::string_view text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    end_live_line();
    std::cout.write(text.data(), static_cast<std::streamsize>(text.size()));
    std::cout << std::flush;
}

void kv(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) { std::cout << "    " << key << ": " << value << "\n" << std::flush; return; }
    end_live_line();
    std::cout << "   " << dim() << pad_to(key, 11) << reset() << value << "\n";
}

void step(std::size_t index, std::size_t count, const std::string& text) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (!interactive()) {
        std::cout << "==> [" << index << "/" << count << "] " << text << "\n";
        return;
    }
    end_live_line();
    std::cout << "\n" << cyan() << "  [" << index << "/" << count << "] " << reset()
              << bold() << text << reset() << "\n";
}

// ─── Progress ───────────────────────────────────────────────────────

void progress(const std::string& label, int percent, std::size_t current,
              std::size_t total, bool done, const std::string& suffix) {
    std::lock_guard<std::mutex> lock(output_mutex);
    percent = std::max(0, std::min(100, percent));
    static std::string previous_label;
    static int previous_percent = -1;
    static double previous_draw = 0;
    const bool changed = previous_label != label || percent < previous_percent;
    const double now = now_seconds();
    if (!changed && !done && now - previous_draw < 0.08) return;
    previous_label = label;
    previous_percent = percent;
    previous_draw = now;
    if (!interactive()) {
        if (changed && !done) std::cout << "==> " << label << "\n" << std::flush;
        if (done) std::cout << "   " << label << ": " << (suffix.empty() ? "done" : suffix) << "\n";
        return;
    }
    if (live_transfer_rows) end_live_line();
    if (width() < 60) {
        const std::string summary = (total ? "[" + std::to_string(current) + "/" +
            std::to_string(total) + "] " : "") + label + "  " +
            (done ? (suffix.empty() ? "done" : suffix) : std::to_string(percent) + "%");
        std::cout << "\r\033[2K" << truncate(summary, static_cast<std::size_t>(width() - 1));
        if (done) std::cout << '\n';
        live_line_open = !done;
        std::cout << std::flush;
        return;
    }
    const int label_col = std::min(24, std::max(10, width() / 4));
    std::string detail_text = suffix;
    if (detail_text.empty() && total) {
        std::ostringstream count;
        count << current << "/" << total;
        detail_text = count.str();
    }
    const int fixed = 3 + label_col + 2 + 2 + 5;  // indent, label, gaps, pct
    const int room = width() - fixed - static_cast<int>(display_width(detail_text)) - 3;
    const int bar_cells = std::max(8, std::min(30, room));

    std::cout << "\r\033[2K";
    if (done) {
        std::cout << green() << "   ✓ " << reset() << pad_to(truncate(label, label_col - 2), label_col - 2);
        std::cout << "  " << detail_text << "\n";
        live_line_open = false;
    } else {
        std::cout << "   " << pad_to(truncate(label, label_col), label_col) << "  "
                  << cyan() << render_bar(percent / 100.0, bar_cells) << reset()
                  << " " << std::right << std::setw(3) << percent << "%";
        if (!detail_text.empty()) std::cout << "  " << dim() << detail_text << reset();
        live_line_open = true;
    }
    std::cout << std::flush;
}

void transfer(const std::string& label, std::uint64_t downloaded, std::uint64_t total,
              bool finished, const std::string& status) {
    std::lock_guard<std::mutex> lock(output_mutex);
    const double now = now_seconds();
    auto [entry, started] = transfers.try_emplace(label);
    auto& t = entry->second;
    if (started) {
        t.start = now;
        if (!interactive() && !finished)
            std::cout << "==> Downloading " << label
                      << (total ? " (" + format_bytes(total) + ")" : "") << "\n" << std::flush;
    }
    t.meter.sample(downloaded, now);

    const double elapsed = std::max(0.001, now - t.start);

    if (finished) {
        std::string summary = status;
        if (summary.empty() && downloaded == 0) summary = "done";
        if (summary.empty()) {
            summary = format_bytes(downloaded) + " in " + format_duration(elapsed);
            if (downloaded > 0 && elapsed >= 0.2)
                summary += "  " + format_rate(static_cast<double>(downloaded) / elapsed);
        }
        transfers.erase(label);
        if (!interactive()) { std::cout << "   " << label << ": " << summary << "\n"; return; }
        // A completed background transfer must start on its own line too.
        end_live_line();
        const bool failed = status == "failed";
        const bool current = status == "up to date";
        const bool unsigned_repo = status == "no signature";
        const int room = std::max(1, width() - 8);
        const int result_room = std::max(1, room - std::min(26, std::max(8, width() / 4)));
        const auto result = truncate(summary, static_cast<std::size_t>(result_room));
        const int label_col = std::max(1, std::min(26, room - static_cast<int>(display_width(result))));
        std::cout << (failed ? red() : unsigned_repo ? yellow() : current ? dim() : green())
                  << (failed ? "   ✗ " : unsigned_repo ? "   ! " : current ? "   · " : "   ✓ ") << reset()
                  << pad_to(truncate(label, static_cast<std::size_t>(label_col)), label_col) << "  "
                  << (current ? dim() : unsigned_repo ? yellow() : "")
                  << result << reset() << "\n";
        draw_transfers();
        return;
    }

    if (!interactive()) return;
    if (now - t.last_draw < 0.05) return;                  // throttle redraws
    t.last_draw = now;

    std::ostringstream row;
    if (width() < 60) {
        const std::string summary = label + "  " + (total ? format_pair(downloaded, total) : format_bytes(downloaded));
        t.row = truncate(summary, static_cast<std::size_t>(width() - 1));
        draw_transfers();
        return;
    }

    const int label_col = std::min(24, std::max(10, width() / 4));
    const double fraction = total ? static_cast<double>(downloaded) / static_cast<double>(total) : 0.0;
    const int percent = static_cast<int>(std::floor(std::min(1.0, fraction) * 100));

    // Show nothing for the rate until the meter has a real window to measure.
    const double rate = t.meter.rate() > 0 ? t.meter.rate()
                      : (elapsed >= 0.5 ? static_cast<double>(downloaded) / elapsed : 0.0);
    std::string sizes = total ? format_pair(downloaded, total) : format_bytes(downloaded);
    std::string speed = rate > 0 ? format_rate(rate) : "";
    const double eta = (total && rate > 0) ? t.meter.eta(total > downloaded ? total - downloaded : 0) : -1.0;
    std::string eta_text = eta >= 0 ? "ETA " + format_duration(eta) : "";

    auto tail = [&](bool with_eta, bool with_sizes) {
        std::string s;
        if (with_sizes) s += "  " + sizes;
        if (!speed.empty()) s += "  " + speed;
        if (with_eta && !eta_text.empty()) s += "  " + eta_text;
        return s;
    };
    // Bar width is decided from the widest tail so it does not jitter as the
    // numbers change; optional columns are dropped on narrow terminals.
    constexpr int kWidestTail = 36;
    bool with_eta = true, with_sizes = true;
    const int fixed = 3 + label_col + 2 + 1 + (total ? 5 : 0);
    auto bar_room = [&] { return width() - fixed - (with_sizes ? kWidestTail : 22) + (with_eta ? 0 : 10) - 1; };
    if (bar_room() < 10) with_eta = false;
    if (bar_room() < 10) with_sizes = false;
    const int bar_cells = std::max(6, std::min(32, bar_room()));

    row << "   " << pad_to(truncate(label, label_col), label_col) << "  ";
    if (total) {
        row << cyan() << render_bar(fraction, bar_cells) << reset() << " "
                  << std::right << std::setw(3) << percent << "%";
    } else {
        // Unknown size: bouncing marker.
        const int pos = static_cast<int>(elapsed * 12) % (bar_cells * 2 - 2 > 0 ? bar_cells * 2 - 2 : 1);
        const int idx = pos < bar_cells ? pos : (bar_cells * 2 - 2 - pos);
        std::string bar;
        for (int i = 0; i < bar_cells; ++i) bar += (i == idx ? "█" : "░");
        row << cyan() << bar << reset();
    }
    row << dim() << tail(with_eta, with_sizes) << reset();
    t.row = row.str();
    draw_transfers();
}

// ─── LiveStatus ─────────────────────────────────────────────────────

LiveStatus::LiveStatus(std::string label)
    : label_(std::move(label)), start_(std::chrono::steady_clock::now()) {}

LiveStatus::~LiveStatus() {
    if (finished_) return;
    std::lock_guard<std::mutex> lock(output_mutex);
    end_live_line();
}

double LiveStatus::elapsed_seconds() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
}

void LiveStatus::tick(const std::string& phase, const std::string& snippet) {
    if (!interactive() || finished_) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_draw_ < std::chrono::milliseconds(80)) return;
    last_draw_ = now;

    static const char* frames[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
    std::lock_guard<std::mutex> lock(output_mutex);
    const int w = width();
    const std::string clock = format_duration(elapsed_seconds());
    std::string head = pad_to(truncate(label_, 28), 0) + "  " + phase;
    const int used = 5 + static_cast<int>(display_width(head)) + 2 + static_cast<int>(display_width(clock));
    std::string tail;
    if (!snippet.empty() && w - used > 14) tail = "  " + truncate(snippet, static_cast<std::size_t>(w - used - 3));

    std::cout << "\r\033[2K   " << cyan() << frames[frame_++ % 10] << reset() << " "
              << bold() << truncate(label_, 28) << reset() << "  " << phase
              << "  " << dim() << clock << tail << reset() << std::flush;
    live_line_open = true;
}

void LiveStatus::finish(bool ok, const std::string& text) {
    if (finished_) return;
    finished_ = true;
    std::lock_guard<std::mutex> lock(output_mutex);
    const std::string clock = format_duration(elapsed_seconds());
    if (!interactive()) {
        (ok ? std::cout : std::cerr) << "==> " << text << " (" << clock << ")\n";
        return;
    }
    end_live_line();
    (ok ? std::cout : std::cerr) << (ok ? green() : red()) << (ok ? "   ✓ " : "   ✗ ") << reset()
                                 << text << "  " << dim() << clock << reset() << "\n" << std::flush;
}

} // namespace pacmkr::terminal
