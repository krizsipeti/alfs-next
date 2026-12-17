#include "alfs/tui/RunHistory.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::tui
{

namespace
{
/// @brief Name of the history file inside the history directory.
constexpr const char *kHistoryFile = "history.jsonl";

/// @brief Reads every record of the history file, oldest first.
/// @param file History file.
/// @return Records; unreadable lines are skipped.
/// @throws None.
std::vector<RunRecord> read_records(const std::filesystem::path &file)
{
    std::vector<RunRecord> records;
    std::ifstream input(file);
    for (std::string line; std::getline(input, line);)
    {
        try
        {
            records.push_back(nlohmann::json::parse(line).get<RunRecord>());
        }
        catch (const nlohmann::json::exception &)
        {
            continue; // a truncated or foreign line
        }
    }
    return records;
}
} // namespace

void to_json(nlohmann::json &json, const RunRecord &record)
{
    json = {{"command", record.command},
            {"arguments", record.arguments},
            {"command_line", record.command_line},
            {"started_ms", record.started_ms},
            {"finished_ms", record.finished_ms},
            {"exit_code", record.exit_code},
            {"status", record.status},
            {"preview", record.preview},
            {"log", record.log},
            {"summary", record.summary}};
}

void from_json(const nlohmann::json &json, RunRecord &record)
{
    record.command = json.value("command", std::string{});
    record.arguments = json.value("arguments", std::vector<std::string>{});
    record.command_line = json.value("command_line", std::string{});
    record.started_ms = json.value("started_ms", std::int64_t{0});
    record.finished_ms = json.value("finished_ms", std::int64_t{0});
    record.exit_code = json.value("exit_code", -1);
    record.status = json.value("status", std::string{});
    record.preview = json.value("preview", false);
    record.log = json.value("log", std::string{});
    record.summary = json.contains("summary") ? json.at("summary") : nlohmann::json();
}

std::filesystem::path run_history_directory(const std::string &config_path)
{
    return std::filesystem::path(config_path).parent_path() / ".alfs-menu";
}

std::vector<RunRecord> load_run_history(const std::filesystem::path &directory)
{
    std::vector<RunRecord> records = read_records(directory / kHistoryFile);
    std::ranges::reverse(records);
    return records;
}

std::string write_run_log(const std::filesystem::path &directory, const RunRecord &record,
                          const std::vector<std::string> &lines)
{
    std::filesystem::create_directories(directory / "runs");
    const std::string name =
        "runs/" + std::to_string(record.started_ms) + "-" + record.command + ".log";
    std::ofstream output(directory / name);
    output << "$ " << record.command_line << '\n';
    for (const std::string &line : lines)
    {
        output << line << '\n';
    }
    output.close();
    if (!output)
    {
        throw std::runtime_error("Cannot write " + (directory / name).string());
    }
    return name;
}

void append_run_record(const std::filesystem::path &directory, const RunRecord &record,
                       std::size_t keep)
{
    std::filesystem::create_directories(directory);
    const std::filesystem::path file = directory / kHistoryFile;
    std::vector<RunRecord> records = read_records(file);
    records.push_back(record);
    std::vector<RunRecord> dropped_records;
    if (records.size() > keep)
    {
        const auto dropped = static_cast<std::ptrdiff_t>(records.size() - keep);
        dropped_records.assign(records.begin(), records.begin() + dropped);
        records.erase(records.begin(), records.begin() + dropped);
    }
    // The new history replaces the old one only when it was written whole: a
    // full disk keeps the old file instead of truncating it.
    const std::filesystem::path temporary = directory / (std::string(kHistoryFile) + ".tmp");
    {
        std::ofstream output(temporary, std::ios::trunc);
        for (const RunRecord &entry : records)
        {
            // Output of a command may hold bytes that are not UTF-8.
            output << nlohmann::json(entry).dump(-1, ' ', false,
                                                 nlohmann::json::error_handler_t::replace)
                   << '\n';
        }
        output.close();
        if (!output)
        {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            throw std::runtime_error("Cannot write " + temporary.string());
        }
    }
    std::filesystem::rename(temporary, file);
    // Logs of dropped runs go only once the history no longer names them.
    for (const RunRecord &old : dropped_records)
    {
        std::error_code ignored;
        if (!old.log.empty())
        {
            std::filesystem::remove(directory / old.log, ignored);
        }
    }
}

std::string format_run_time(std::int64_t unix_ms)
{
    const auto seconds = static_cast<std::time_t>(unix_ms / 1000);
    std::tm local{};
    localtime_r(&seconds, &local);
    std::string text(20, '\0');
    text.resize(std::strftime(text.data(), text.size(), "%Y-%m-%d %H:%M:%S", &local));
    return text;
}

std::string format_run_duration(std::int64_t milliseconds)
{
    constexpr std::int64_t kMsPerSecond = 1000;
    constexpr std::int64_t kSecondsPerMinute = 60;
    constexpr std::int64_t kSecondsPerHour = 3600;
    milliseconds = std::max<std::int64_t>(0, milliseconds);
    const std::int64_t seconds = milliseconds / kMsPerSecond;
    if (seconds < 10)
    {
        return std::to_string(seconds) + "." + std::to_string(milliseconds % kMsPerSecond / 100) +
               "s";
    }
    if (seconds < kSecondsPerMinute)
    {
        return std::to_string(seconds) + "s";
    }
    const auto two_digits = [](std::int64_t value)
    {
        return (value < 10 ? "0" : "") + std::to_string(value);
    };
    if (seconds < kSecondsPerHour)
    {
        return std::to_string(seconds / kSecondsPerMinute) + "m " +
               two_digits(seconds % kSecondsPerMinute) + "s";
    }
    return std::to_string(seconds / kSecondsPerHour) + "h " +
           two_digits(seconds % kSecondsPerHour / kSecondsPerMinute) + "m";
}

} // namespace alfs::tui
