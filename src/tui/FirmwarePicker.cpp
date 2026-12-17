#include "alfs/tui/FirmwarePicker.hpp"

#include "alfs/tui/ValueSetting.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>

namespace alfs::tui
{
std::vector<FirmwarePickEntry> firmware_pick_entries(runner::FirmwareRepo repo,
                                                     const FirmwareRefState &state)
{
    std::vector<FirmwarePickEntry> entries;
    std::string newest = "Newest release (default): looked up at each build";
    if (state.refs)
    {
        const auto releases = runner::firmware_releases(repo, *state.refs);
        if (!releases.empty())
            newest += ", now " + releases.front().name;
    }
    entries.push_back({FirmwarePickAction::Store, "", newest});
    if (state.loading)
        entries.push_back({FirmwarePickAction::None, "",
                           "Listing releases from " +
                               std::string(runner::firmware_repo_url(repo)) + "..."});
    else if (!state.error.empty())
        entries.push_back({FirmwarePickAction::Retry, "", "List again (" + state.error + ")"});
    if (state.refs)
    {
        const auto releases = runner::firmware_releases(repo, *state.refs);
        std::size_t width = 0;
        for (const runner::FirmwareRef &ref : *state.refs)
            width = std::max(width, ref.name.size());
        const auto padded = [width](const std::string &name)
        { return name + std::string(width - name.size() + 2, ' '); };
        for (const runner::FirmwareRef &release : releases)
            entries.push_back(
                {FirmwarePickAction::Store, release.name, padded(release.name) + "release"});
        for (const runner::FirmwareRef &ref : *state.refs)
        {
            if (!ref.tag)
                entries.push_back({FirmwarePickAction::Store, ref.name,
                                   padded(ref.name) + "branch: its newest commit at each build"});
        }
    }
    entries.push_back({FirmwarePickAction::Custom, "", std::string(kCustomChoiceLabel)});
    return entries;
}

int initial_firmware_pick(const std::vector<FirmwarePickEntry> &entries, std::string_view current)
{
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        if (entries[index].action == FirmwarePickAction::Store && entries[index].value == current)
            return static_cast<int>(index);
    }
    return entries.empty() ? 0 : static_cast<int>(entries.size()) - 1;
}

std::string firmware_revision_status(runner::FirmwareRepo repo, const FirmwareRefState &state,
                                     std::string_view current)
{
    if (!state.refs)
        return {};
    if (current.empty())
    {
        const auto releases = runner::firmware_releases(repo, *state.refs);
        return releases.empty() ? std::string() : "→ " + releases.front().name;
    }
    for (const runner::FirmwareRef &ref : *state.refs)
    {
        if (ref.name == current)
            return ref.tag ? "tag" : "branch";
    }
    if (current.size() == 40 &&
        std::ranges::all_of(current, [](unsigned char ch) { return std::isxdigit(ch) != 0; }))
        return "commit";
    return "⚠ not in the repository";
}
} // namespace alfs::tui
