#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

/// @file
/// @brief History of the commands the menu ran (FTXUI-free).
///
/// @details The history lives next to the menu's `distro.toml` in
/// `.alfs-menu/`: `history.jsonl` holds one JSON object per run (oldest
/// first) and `runs/<start>-<command>.log` the run's full output.

namespace alfs::tui
{

/// @brief One command the menu ran.
struct RunRecord
{
    /// @brief Subcommand name (`plan`).
    std::string command;
    /// @brief Arguments after `alfs-builder` (subcommand first), as they were run.
    std::vector<std::string> arguments;
    /// @brief Shell-quoted command line shown to the user.
    std::string command_line;
    /// @brief Unix times in milliseconds.
    std::int64_t started_ms = 0;
    std::int64_t finished_ms = 0;
    /// @brief Exit code, or -1 when a signal ended the run or it never started.
    int exit_code = -1;
    /// @brief Status text (`ok`, `failed (exit 1)`, `stopped (SIGINT)`).
    std::string status;
    /// @brief Whether the run was the `--dry-run` preview the menu starts before `add`/`remove`.
    bool preview = false;
    /// @brief Output file, relative to the history directory; empty when none was written.
    std::string log;
    /// @brief The run's `summary` event, or null.
    nlohmann::json summary;
};

/// @brief Serializes a run record.
/// @param json Receives the object.
/// @param record Record to write.
/// @throws None.
void to_json(nlohmann::json &json, const RunRecord &record);

/// @brief Reads a run record; missing fields keep their defaults.
/// @param json Object to read.
/// @param record Receives the values.
/// @throws nlohmann::json::exception If a field has the wrong type.
void from_json(const nlohmann::json &json, RunRecord &record);

/// @brief Returns the history directory of a menu configuration.
/// @param config_path Path of the menu's `distro.toml`.
/// @return `<directory of config_path>/.alfs-menu`.
/// @throws None.
[[nodiscard]] std::filesystem::path run_history_directory(const std::string &config_path);

/// @brief Loads the recorded runs.
/// @param directory History directory.
/// @return Runs, newest first; unreadable lines are skipped, a missing file gives none.
/// @throws None.
[[nodiscard]] std::vector<RunRecord> load_run_history(const std::filesystem::path &directory);

/// @brief Writes the output of a run to `runs/<started_ms>-<command>.log`.
/// @param directory History directory; created when missing.
/// @param record Run whose start time and command name the file.
/// @param lines Output lines.
/// @return File name relative to @p directory.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
/// @throws std::runtime_error If the log cannot be written.
[[nodiscard]] std::string write_run_log(const std::filesystem::path &directory,
                                        const RunRecord &record,
                                        const std::vector<std::string> &lines);

/// @brief Appends a run to the history and drops the oldest runs (and their logs) beyond a limit.
/// @param directory History directory; created when missing.
/// @param record Run to add.
/// @param keep Number of runs kept.
/// @details The history replaces the old one in one durable step
/// (`core::write_file_atomically`), so a failed write keeps the old file and the logs it
/// names; text that is not UTF-8 is stored with U+FFFD replacements.
/// @throws std::filesystem::filesystem_error If the directory cannot be created.
/// @throws std::runtime_error If the history cannot be written; the old file stays.
void append_run_record(const std::filesystem::path &directory, const RunRecord &record,
                       std::size_t keep = 200);

/// @brief Formats a Unix time in local time.
/// @param unix_ms Unix time in milliseconds.
/// @return `YYYY-MM-DD HH:MM:SS`.
/// @throws None.
[[nodiscard]] std::string format_run_time(std::int64_t unix_ms);

/// @brief Formats a run's duration.
/// @param milliseconds Duration.
/// @return `0.4s`, `12s`, `3m 05s`, or `1h 02m`.
/// @throws None.
[[nodiscard]] std::string format_run_duration(std::int64_t milliseconds);

} // namespace alfs::tui
