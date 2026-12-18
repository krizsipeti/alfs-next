#pragma once

#include "alfs/runner/BuildProgress.hpp"

#include <nlohmann/json.hpp>

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::runner
{

/// @brief Version written as `"v"` in every event; raised only for incompatible changes.
inline constexpr int kEventSchemaVersion = 1;

/// @brief Writes the machine-readable event stream of `alfs-builder --events`.
///
/// @details Each event is one JSON object on one line (JSON Lines), written
/// with a single `write` and never interleaved. Every object carries `"v"`
/// (`kEventSchemaVersion`), `"event"` (its type), and `"time_ms"` (Unix time in
/// milliseconds). The types and fields are documented in the README section
/// "Machine-readable events"; readers ignore unknown types and fields. A
/// stream that is not open drops every event, so commands emit
/// unconditionally. Thread-safe.
class EventStream
{
public:
    EventStream() = default;
    EventStream(const EventStream &) = delete;
    EventStream &operator=(const EventStream &) = delete;
    EventStream(EventStream &&) = delete;
    EventStream &operator=(EventStream &&) = delete;

    /// @brief Closes the stream.
    /// @throws None.
    ~EventStream();

    /// @brief Returns the process-wide stream that `--events` opens.
    /// @return The stream; closed until `main` opens it.
    /// @throws None.
    [[nodiscard]] static EventStream &process();

    /// @brief Opens the stream on an inherited descriptor or a file.
    ///
    /// @details `fd:N` writes to the already open descriptor `N` (a pipe from
    /// the menu); any other text is a file path, created or appended to. While
    /// open, `SIGPIPE` is ignored so a reader that went away only closes the
    /// stream instead of killing the process.
    ///
    /// @param target `fd:N` or a file path.
    /// @throws std::runtime_error If the descriptor is invalid or the file cannot be opened.
    void open(std::string_view target);

    /// @brief Tells whether events are written.
    /// @return True while a target is open.
    /// @throws None.
    [[nodiscard]] bool is_open() const;

    /// @brief Closes the target; later events are dropped.
    /// @throws None.
    void close();

    /// @brief Writes one event after adding `"v"` and `"time_ms"`.
    /// @param event JSON object with at least `"event"`.
    /// @throws None. A failed write closes the stream.
    void emit(nlohmann::json event);

    /// @brief Writes `started`: the subcommand, its full argument vector, and the alfs-next
    ///        version (`core::tool_version()`).
    /// @param command Subcommand name.
    /// @param argv Program and arguments as given.
    /// @throws None.
    void started(std::string_view command, const std::vector<std::string> &argv);

    /// @brief Writes `message`: a line meant for the user.
    /// @param level `info`, `warning`, or `error`.
    /// @param text Message text.
    /// @throws None.
    void message(std::string_view level, std::string_view text);

    /// @brief Writes `step`: the state of one named unit of work.
    /// @param id Stable identifier of the step within the command.
    /// @param label Human-readable name.
    /// @param status `running`, `ok`, `warning`, `failed`, or `skipped`.
    /// @param detail Explanation; may be empty.
    /// @throws None.
    void step(std::string_view id, std::string_view label, std::string_view status,
              std::string_view detail);

    /// @brief Writes `progress`: the `BuildProgress` snapshot of a running build.
    /// @param snapshot Current progress.
    /// @throws None.
    void progress(const ProgressSnapshot &snapshot);

    /// @brief Writes `summary`: the result of a command for the menu to show.
    /// @param title One-line headline, such as `Generated build-plan`.
    /// @param items Label and value pairs in display order.
    /// @param warnings Warnings the user should read; may be empty.
    /// @throws None.
    void summary(std::string_view title,
                 const std::vector<std::pair<std::string, std::string>> &items,
                 const std::vector<std::string> &warnings);

    /// @brief Writes `finished`: the exit code the process is about to return.
    /// @param exit_code Process exit code.
    /// @throws None.
    void finished(int exit_code);

private:
    mutable std::mutex mutex_;
    int fd_ = -1;
    bool owns_fd_ = false;
};

/// @brief Parses one line of an event stream.
/// @param line One line without its newline.
/// @return The event object, or nothing when the line is not a JSON object with a string
///         `"event"`.
/// @throws None.
[[nodiscard]] std::optional<nlohmann::json> parse_event_line(std::string_view line);

} // namespace alfs::runner
