#pragma once

#include "alfs/runner/SourceFetch.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace alfs::runner::detail
{
/// @brief Formats a byte count with binary units, such as `1.50 MiB`.
/// @param bytes Size.
/// @return Text with B, KiB, MiB, GiB, or TiB.
/// @throws None.
[[nodiscard]] std::string format_byte_size(std::uintmax_t bytes);

/// @brief The `[FETCH]` lines of one source download of a build.
///
/// @details On a terminal a single line is redrawn with the percentage and the
/// batch counter `(done/total)`; otherwise a start line and, every five seconds,
/// a progress line are printed. The counter grows only when a file passed its
/// checks, so a retried or rejected download is never counted twice. All
/// output is serialized through the batch's mutex.
class DownloadProgress
{
public:
    /// @brief Prepares the display of one file.
    /// @param label Name shown in the lines, such as `gcc-14.2.0.tar.xz (gcc)`.
    /// @param filename File name used in periodic lines.
    /// @param output_mutex Mutex shared by the batch's downloads.
    /// @param completed Counter of finished files of the batch.
    /// @param total Number of files in the batch.
    /// @throws None.
    DownloadProgress(std::string label, std::string filename, std::mutex &output_mutex,
                     std::atomic_size_t &completed, std::size_t total);

    /// @brief Gives fetch_source_file() hooks that draw into this display.
    /// @return Hooks bound to this object, which must outlive the fetch.
    /// @throws None.
    [[nodiscard]] SourceFetchHooks hooks();

private:
    void start();
    void progress(long long total, long long now);
    void finish(bool usable, std::uintmax_t size);
    void log(const std::string &line);
    void render(long long total, long long now, bool force);
    void log_periodically(long long total, long long now);
    void end_line_locked();

    std::string label_;
    std::string filename_;
    std::mutex &output_mutex_;
    std::atomic_size_t &completed_;
    std::size_t total_;
    bool is_tty_;
    bool line_open_ = false;
    int last_percent_ = -1;
    long long last_now_ = -1;
    std::chrono::steady_clock::time_point last_render_{};
    std::chrono::steady_clock::time_point last_log_{};
};
} // namespace alfs::runner::detail
