#include "DownloadProgress.hpp"

#include <algorithm>
#include <array>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <utility>

#include <unistd.h>

namespace alfs::runner::detail
{
std::string format_byte_size(std::uintmax_t bytes)
{
    static constexpr std::array<const char *, 5> kUnits{"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < kUnits.size())
    {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream formatted;
    if (unit == 0)
        formatted << bytes << " " << kUnits.at(unit);
    else
        formatted << std::fixed << std::setprecision(value >= 100.0 ? 1 : 2) << value << " "
                  << kUnits.at(unit);
    return formatted.str();
}

DownloadProgress::DownloadProgress(std::string label, std::string filename,
                                   std::mutex &output_mutex, std::atomic_size_t &completed,
                                   std::size_t total)
    : label_(std::move(label))
    , filename_(std::move(filename))
    , output_mutex_(output_mutex)
    , completed_(completed)
    , total_(total)
    , is_tty_(isatty(STDOUT_FILENO) == 1)
{
}

SourceFetchHooks DownloadProgress::hooks()
{
    SourceFetchHooks hooks;
    hooks.attempt_started = [this](const std::string & /*url*/)
    {
        start();
    };
    hooks.progress = [this](long long total, long long now)
    {
        progress(total, now);
    };
    hooks.attempt_finished = [this](bool usable, std::uintmax_t size)
    {
        finish(usable, size);
    };
    hooks.log = [this](const std::string &line)
    {
        log(line);
    };
    return hooks;
}

void DownloadProgress::start()
{
    last_percent_ = -1;
    last_now_ = -1;
    last_log_ = std::chrono::steady_clock::now();
    if (is_tty_)
    {
        render(0, 0, true);
        return;
    }
    const std::scoped_lock lock(output_mutex_);
    std::cout << "[FETCH] (" << completed_.load(std::memory_order_relaxed) << "/" << total_
              << ") Downloading " << label_ << "...\n"
              << std::flush;
}

void DownloadProgress::progress(long long total, long long now)
{
    log_periodically(total, now);
    render(total, now, false);
}

void DownloadProgress::finish(bool usable, std::uintmax_t size)
{
    const std::scoped_lock lock(output_mutex_);
    if (!usable)
    {
        end_line_locked();
        return;
    }
    const std::size_t done = completed_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (is_tty_)
        std::cout << "\r\033[K";
    line_open_ = false;
    std::cout << "[FETCH] (" << done << "/" << total_ << ") " << label_ << ": 100% ("
              << format_byte_size(size) << ")\n"
              << std::flush;
}

void DownloadProgress::log(const std::string &line)
{
    const std::scoped_lock lock(output_mutex_);
    end_line_locked();
    std::cout << line << '\n' << std::flush;
}

void DownloadProgress::end_line_locked()
{
    if (!line_open_)
        return;
    std::cout << '\n' << std::flush;
    line_open_ = false;
}

void DownloadProgress::render(long long total, long long now, bool force)
{
    if (!is_tty_)
        return;
    const auto time = std::chrono::steady_clock::now();
    int percent = -1;
    if (total > 0)
        percent = static_cast<int>((std::clamp(now, 0LL, total) * 100) / total);
    const bool elapsed = (time - last_render_) >= std::chrono::milliseconds(150);
    if (!force && line_open_ && percent == last_percent_ && (!elapsed || now == last_now_))
        return;

    std::ostringstream line;
    line << "\r\033[K[FETCH] (" << completed_.load(std::memory_order_relaxed) << "/" << total_
         << ") " << label_ << ": ";
    if (percent >= 0)
        line << std::setw(3) << percent << "% ("
             << format_byte_size(static_cast<std::uintmax_t>(std::max(now, 0LL))) << " / "
             << format_byte_size(static_cast<std::uintmax_t>(total)) << ")";
    else if (now > 0)
        line << "--% (" << format_byte_size(static_cast<std::uintmax_t>(now)) << ")";
    else
        line << "  0%";

    const std::scoped_lock lock(output_mutex_);
    std::cout << line.str() << std::flush;
    line_open_ = true;
    last_percent_ = percent;
    last_now_ = now;
    last_render_ = time;
}

void DownloadProgress::log_periodically(long long total, long long now)
{
    const auto time = std::chrono::steady_clock::now();
    if (time - last_log_ < std::chrono::seconds(5))
        return;
    std::ostringstream line;
    line << "[FETCH] " << filename_ << ": ";
    if (total > 0)
    {
        const long long clamped = std::clamp(now, 0LL, total);
        line << std::fixed << std::setprecision(1)
             << static_cast<double>(clamped) * 100.0 / static_cast<double>(total) << "% ("
             << format_byte_size(static_cast<std::uintmax_t>(clamped)) << " / "
             << format_byte_size(static_cast<std::uintmax_t>(total)) << ")";
    }
    else
        line << format_byte_size(static_cast<std::uintmax_t>(std::max(now, 0LL))) << " downloaded";

    const std::scoped_lock lock(output_mutex_);
    if (is_tty_)
        std::cout << "\r\033[K";
    line_open_ = false;
    std::cout << line.str() << '\n' << std::flush;
    last_log_ = time;
}
} // namespace alfs::runner::detail
