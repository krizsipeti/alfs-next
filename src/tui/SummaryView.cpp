#include "alfs/tui/SummaryView.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{

std::vector<std::string> summary_lines(const nlohmann::json &event)
{
    std::vector<std::string> result = {event.value("title", std::string{"Summary"}), ""};
    for (const nlohmann::json &item : event.value("items", nlohmann::json::array()))
    {
        if (item.is_object())
        {
            result.push_back("  " + item.value("label", std::string{}) + ": " +
                             item.value("value", std::string{}));
        }
    }
    const nlohmann::json warnings = event.value("warnings", nlohmann::json::array());
    result.emplace_back("");
    result.push_back("Warnings (" + std::to_string(warnings.size()) + ")");
    std::size_t number = 0;
    for (const nlohmann::json &warning : warnings)
    {
        if (warning.is_string())
        {
            result.push_back("  " + std::to_string(++number) + ". " + warning.get<std::string>());
        }
    }
    return result;
}

std::vector<std::string> wrap_summary_lines(const std::vector<std::string> &lines, int width)
{
    std::vector<std::string> rows;
    for (const std::string &line : lines)
    {
        for (std::string &part : detail::wrap_text_rows(line, width - 1))
        {
            rows.push_back(std::move(part));
        }
    }
    return rows;
}

std::size_t clamp_scroll(std::size_t scroll, std::size_t total, std::size_t shown)
{
    return std::min(scroll, total > shown ? total - shown : 0);
}

std::string scroll_position(std::size_t first, std::size_t shown, std::size_t total)
{
    if (total <= shown)
    {
        return "";
    }
    return "rows " + std::to_string(first + 1) + "-" +
           std::to_string(std::min(total, first + shown)) + " of " + std::to_string(total);
}

} // namespace alfs::tui
