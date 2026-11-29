#include "pacmkr/app/terminal.h"

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static std::string tty_output(int columns) {
    const int master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0);
    assert(grantpt(master) == 0 && unlockpt(master) == 0);
    const int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    assert(slave >= 0);
    winsize size{};
    size.ws_col = static_cast<unsigned short>(columns);
    size.ws_row = 24;
    assert(ioctl(slave, TIOCSWINSZ, &size) == 0);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(master);
        assert(dup2(slave, STDOUT_FILENO) >= 0);
        close(slave);
        setenv("TERM", "xterm", 1);
        setenv("NO_COLOR", "1", 1);
        using namespace pacmkr::terminal;
        title("System upgrade");
        section("Repository databases");
        transfer("core", 0, 0);
        transfer("extra", 0, 0);
        transfer("extra", 0, 0, true, "up to date");
        transfer("core", 100, 100, true);
        transfer("first", 10, 100);
        transfer("second", 10, 100);
        transfer("second", 100, 100, true);
        transfer("first", 100, 100, true);
        progress("Installing a-very-long-package-name", 50, 1, 2);
        progress("Installing a-very-long-package-name", 100, 1, 2, true);
        transfer("cachyos-extra-v3", 0, 0, true, "up to date");
        transfer("unsigned-repository", 0, 0, true, "no signature");
        transfer("unreachable-repository", 0, 0, true, "failed");
        std::cout.flush();
        _exit(0);
    }
    close(slave);
    std::string result;
    char buffer[4096];
    ssize_t n;
    while ((n = read(master, buffer, sizeof(buffer))) > 0)
        result.append(buffer, static_cast<std::size_t>(n));
    close(master);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return result;
}

int main() {
    using namespace pacmkr::terminal;

    assert(format_bytes(0) == "0 B");
    assert(format_bytes(812) == "812 B");
    assert(format_bytes(1024) == "1.00 KiB");
    assert(format_bytes(1536) == "1.50 KiB");
    assert(format_bytes(12 * 1024 * 1024 + 300 * 1024) == "12.3 MiB");
    assert(format_bytes(5ULL << 30) == "5.00 GiB");
    assert(format_pair(1152 * 1024, 3 * 1024 * 1024) == "1.12/3.00 MiB");
    assert(format_pair(900 * 1024, 3 * 1024 * 1024) == "900 KiB / 3.00 MiB");
    assert(format_rate(0) == "0 B/s");
    assert(format_rate(2.5 * 1024 * 1024) == "2.50 MiB/s");

    assert(format_duration(0.42) == "0.4s");
    assert(format_duration(42) == "42s");
    assert(format_duration(185) == "3m 05s");
    assert(format_duration(3720) == "1h 02m");
    assert(format_duration(-5) == "0.0s");

    assert(render_bar(0, 4) == "░░░░");
    assert(render_bar(1, 4) == "████");
    assert(render_bar(0.5, 4) == "██░░");
    assert(render_bar(0.625, 4) == "██▌░");
    assert(render_bar(2.0, 3) == "███");
    assert(render_bar(-1.0, 3) == "░░░");
    assert(display_width(render_bar(0.37, 10)) == 10);
    assert(render_bar(0.5, 0).empty());

    assert(display_width("héllo→") == 6);
    assert(pacmkr::terminal::truncate("abcdef", 6) == "abcdef");
    assert(pacmkr::terminal::truncate("abcdef", 4) == "abc…");
    assert(pacmkr::terminal::truncate("héllo wörld", 5) == "héll…");
    assert(pacmkr::terminal::truncate("abc", 0).empty());

    RateMeter meter;
    assert(meter.eta(100) < 0);
    meter.sample(0, 0.0);
    meter.sample(1000, 1.0);
    assert(std::abs(meter.rate() - 1000.0) < 1e-6);
    assert(std::abs(meter.eta(5000) - 5.0) < 1e-6);
    meter.sample(1100, 1.05);  // window too short: ignored
    assert(std::abs(meter.rate() - 1000.0) < 1e-6);
    meter.sample(3000, 2.0);   // 2000 B/s instantaneous, smoothed
    assert(meter.rate() > 1000.0 && meter.rate() < 2000.0);

    // A completed background download must clear the foreground live line.
    const auto tty = tty_output(80);
    assert(tty.find("\r\033[2K   ✓ second") != std::string::npos);
    assert(tty.find("pacmkr / System upgrade") != std::string::npos);
    assert(tty.find("· cachyos-extra-v3") != std::string::npos);
    assert(tty.find("! unsigned-repository") != std::string::npos);
    assert(tty.find("✗ unreachable-repository") != std::string::npos);
    // Both active downloads are drawn together before either completes.
    const auto extra_row = tty.find("extra");
    const auto extra_done = tty.find("· extra");
    assert(extra_row != std::string::npos && extra_row < extra_done);
    assert(tty.find("░", extra_row) < extra_done);
    const auto second_bar = tty.find("second");
    const auto second_done = tty.find("✓ second");
    assert(second_bar != std::string::npos && second_bar < second_done);
    assert(tty.find("░", second_bar) < second_done);
    assert(tty.find("\033[1A") != std::string::npos);
    const auto narrow = tty_output(32);
    assert(narrow.find("░") == std::string::npos);
    assert(narrow.find("Installing") != std::string::npos);
    // Completed rows and headings must fit without wrapping on narrow terminals.
    for (std::istringstream lines(narrow); lines;) {
        std::string line;
        std::getline(lines, line);
        if (line.starts_with("   · ") || line.starts_with("   ! ") ||
            line.starts_with("   ✗ ") || line.starts_with("  ")) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.find('\033') == std::string::npos)
                assert(display_width(line) < 32);
        }
    }

    // Redirected output reports starts and results without animation codes.
    setenv("TERM", "dumb", 1);
    std::ostringstream captured;
    auto* original = std::cout.rdbuf(captured.rdbuf());
    transfer("archive", 0, 1024);
    transfer("archive", 512, 1024);
    transfer("archive", 1024, 1024, true);
    progress("Installing fixture", 0, 1, 1);
    progress("Installing fixture", 100, 1, 1, true);
    output("compiler output\n");
    std::cout.rdbuf(original);
    const auto plain = captured.str();
    assert(plain.find("==> Downloading archive (1.00 KiB)\n") != std::string::npos);
    assert(plain.find("archive: 1.00 KiB") != std::string::npos);
    assert(plain.find("==> Installing fixture\n") != std::string::npos);
    assert(plain.find("Installing fixture: done\n") != std::string::npos);
    assert(plain.find("compiler output\n") != std::string::npos);
    assert(plain.find('\033') == std::string::npos);
    assert(plain.find('\r') == std::string::npos);
    // Search entries: pacman-compatible plain layout, wrapping and colors.
    {
        pacmkr::terminal::SearchEntry entry;
        entry.repository = "extra";
        entry.name = "firefox";
        entry.version = "161.0-1";
        entry.description = "Fast, Private & Safe Web Browser";
        entry.installed = "160.0-1";
        assert(pacmkr::terminal::format_search_entry(entry, "firefox", false, 0) ==
               "extra/firefox 161.0-1 [installed: 160.0-1]\n    Fast, Private & Safe Web Browser\n");
        entry.installed = entry.version;
        entry.description.clear();
        assert(pacmkr::terminal::format_search_entry(entry, "", false, 0) == "extra/firefox 161.0-1 [installed]\n");

        pacmkr::terminal::SearchEntry aur;
        aur.repository = "aur";
        aur.name = "firefox-sync";
        aur.version = "1-1";
        aur.votes = 12;
        aur.popularity = 0.5;
        aur.out_of_date = true;
        aur.number = 3;
        aur.number_width = 2;
        aur.description = "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda";
        const auto wrapped = pacmkr::terminal::format_search_entry(aur, "sync", false, 30);
        assert(wrapped.starts_with(" 3 aur/firefox-sync 1-1 (+12 0.50) [out of date]\n"));
        for (std::size_t start = wrapped.find('\n') + 1; start < wrapped.size();) {
            const auto end = wrapped.find('\n', start);
            assert(wrapped.compare(start, 4, "    ") == 0);
            assert(end - start <= 30 || wrapped.substr(start, end - start).find(' ', 4) == std::string::npos);
            start = end + 1;
        }
        const auto colored = pacmkr::terminal::format_search_entry(aur, "SYNC", true, 0);
        assert(colored.find("\033[1;36msync\033[0m") != std::string::npos); // case-insensitive match
        assert(colored.find("\033[1;34maur") != std::string::npos);
        assert(colored.find("\033[1;31m[out of date]") != std::string::npos);
        assert(colored.find("\033[1m\033[0m") == std::string::npos); // no empty styled runs
    }
    return 0;
}
