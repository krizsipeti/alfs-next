#include "alfs/core/FirmwareSettings.hpp"
#include "alfs/runner/FirmwareRefs.hpp"
#include "alfs/tui/FirmwarePicker.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Index of a repository in the per-repository arrays.
/// @param repo Repository.
/// @return 0 for linux-firmware, 1 for Intel microcode.
/// @throws None.
std::size_t repo_index(runner::FirmwareRepo repo)
{
    return repo == runner::FirmwareRepo::IntelMicrocode ? 1 : 0;
}

/// @brief Banner of a repository's revision dialogs.
/// @param repo Repository.
/// @return Upper-case title.
/// @throws None.
std::string picker_title(runner::FirmwareRepo repo)
{
    return repo == runner::FirmwareRepo::IntelMicrocode ? "INTEL MICROCODE REVISION"
                                                        : "LINUX-FIRMWARE REVISION";
}
} // namespace

/// @brief Returns the edited revision of a firmware repository.
/// @param repo Repository.
/// @return Session copy of `[firmware].revision` or `intel_microcode_revision`.
/// @throws None.
std::string &ConfigMenu::Session::firmware_revision_value(runner::FirmwareRepo repo)
{
    return repo == runner::FirmwareRepo::IntelMicrocode ? intel_microcode_revision_
                                                        : firmware_revision_;
}

/// @brief Creates a `[firmware]` revision row that opens the revision list on Enter.
///
/// @param repo Repository the row configures.
/// @return Focusable row showing the revision and, once listed, what it resolves to.
/// @throws None.
Component ConfigMenu::Session::make_firmware_row(runner::FirmwareRepo repo)
{
    auto setting = std::make_shared<ValueSetting>(ValueSetting{
        .label = repo == runner::FirmwareRepo::IntelMicrocode ? "Intel microcode revision"
                                                              : "linux-firmware revision",
        .value = &firmware_revision_value(repo),
        .empty_text = "newest release",
        .status = [this, repo]
        {
            return firmware_revision_status(repo, firmware_refs_.at(repo_index(repo)),
                                            firmware_revision_value(repo));
        }});
    const Component row =
        Renderer([setting](bool focused) { return render_value_row(*setting, focused); });
    return CatchEvent(row,
                      [this, repo, row](const Event &event)
                      {
                          if (event != Event::Return)
                          {
                              return false;
                          }
                          open_firmware_picker(repo, row);
                          return true;
                      });
}

/// @brief Opens the revision list of a repository and lists its refs if not done yet.
///
/// @param repo Repository.
/// @param trigger Row that gets the focus back when the list closes.
/// @throws None.
void ConfigMenu::Session::open_firmware_picker(runner::FirmwareRepo repo, const Component &trigger)
{
    firmware_picker_repo_ = repo;
    firmware_trigger_ = trigger;
    const FirmwareRefState &state = firmware_refs_.at(repo_index(repo));
    if (!state.refs && !state.loading && state.error.empty())
    {
        start_firmware_listing(repo);
    }
    show_firmware_picker(false);
}

/// @brief Fills the shared choice dialog with the open repository's revision list.
///
/// @param keep_selection Whether the highlighted row stays (after a listing).
/// @throws None.
void ConfigMenu::Session::show_firmware_picker(bool keep_selection)
{
    const runner::FirmwareRepo repo = firmware_picker_repo_;
    firmware_pick_entries_ = firmware_pick_entries(repo, firmware_refs_.at(repo_index(repo)));
    selection_modal_title_ = picker_title(repo);
    selection_modal_entries_.clear();
    for (const FirmwarePickEntry &entry : firmware_pick_entries_)
    {
        selection_modal_entries_.push_back(entry.row);
    }
    const int last = static_cast<int>(firmware_pick_entries_.size()) - 1;
    selected_selection_modal_entry_ =
        keep_selection
            ? std::clamp(selected_selection_modal_entry_, 0, last)
            : initial_firmware_pick(firmware_pick_entries_, firmware_revision_value(repo));
    selection_modal_trigger_ = firmware_trigger_;
    selection_modal_apply_ = [this](int index) { apply_firmware_pick(index); };
    show_selection_modal_ = true;
    firmware_picker_open_ = true;
    selection_modal_events_->TakeFocus();
}

/// @brief Runs the picked row of the revision list.
///
/// @param index Picked row.
/// @throws None.
void ConfigMenu::Session::apply_firmware_pick(int index)
{
    if (index < 0 || std::cmp_greater_equal(index, firmware_pick_entries_.size()))
    {
        return;
    }
    const FirmwarePickEntry entry = firmware_pick_entries_.at(static_cast<std::size_t>(index));
    switch (entry.action)
    {
    case FirmwarePickAction::Store:
        firmware_revision_value(firmware_picker_repo_) = entry.value;
        firmware_picker_open_ = false;
        close_selection_modal();
        return;
    case FirmwarePickAction::Custom:
        firmware_picker_open_ = false;
        close_selection_modal();
        open_firmware_custom();
        return;
    case FirmwarePickAction::Retry:
        start_firmware_listing(firmware_picker_repo_);
        show_firmware_picker(true);
        return;
    case FirmwarePickAction::None:
        return;
    }
}

/// @brief Opens the text dialog for a typed tag, branch, or commit.
///
/// @throws None.
void ConfigMenu::Session::open_firmware_custom()
{
    const runner::FirmwareRepo repo = firmware_picker_repo_;
    auto setting = std::make_shared<ValueSetting>(ValueSetting{
        .label = std::string(runner::firmware_repo_name(repo)) + " revision",
        .title = picker_title(repo),
        .value = &firmware_revision_value(repo),
        .empty_text = "newest release",
        .hint = "Release tag, branch, or commit of " +
                std::string(runner::firmware_repo_url(repo)) + ".",
        .validate =
            [](std::string_view value)
        {
            return core::is_valid_firmware_revision(value)
                       ? std::string()
                       : std::string("Use letters, digits, '.', '_', and '-'.");
        },
        .preview =
            [this, repo](std::string_view value)
        {
            return firmware_revision_status(repo, firmware_refs_.at(repo_index(repo)), value);
        }});
    open_text_modal(setting, firmware_trigger_);
}

/// @brief Lists a repository's branches and tags with `git ls-remote` on a background thread.
///
/// @param repo Repository.
/// @throws None.
void ConfigMenu::Session::start_firmware_listing(runner::FirmwareRepo repo)
{
    FirmwareRefState &state = firmware_refs_.at(repo_index(repo));
    if (state.loading)
    {
        return;
    }
    state.loading = true;
    state.error.clear();
    firmware_listing_threads_.at(repo_index(repo)) = std::jthread(
        [this, repo]
        {
            std::optional<std::vector<runner::FirmwareRef>> refs;
            std::string error;
            try
            {
                refs = runner::list_firmware_refs(repo);
            }
            catch (const std::exception &failure)
            {
                error = failure.what();
            }
            screen_.Post([this, repo, refs = std::move(refs), error]() mutable
                         { finish_firmware_listing(repo, std::move(refs), error); });
            screen_.PostEvent(Event::Custom);
        });
}

/// @brief Stores a listing and refreshes the open revision list (UI thread).
///
/// @param repo Repository that was listed.
/// @param refs Listed refs, or nothing after a failure.
/// @param error Failure message; empty after a successful listing.
/// @throws None.
void ConfigMenu::Session::finish_firmware_listing(
    runner::FirmwareRepo repo, std::optional<std::vector<runner::FirmwareRef>> refs,
    const std::string &error)
{
    FirmwareRefState &state = firmware_refs_.at(repo_index(repo));
    state.loading = false;
    state.error = error;
    if (refs)
    {
        state.refs = std::move(refs);
    }
    if (show_selection_modal_ && firmware_picker_open_ && firmware_picker_repo_ == repo)
    {
        show_firmware_picker(true);
    }
}
} // namespace alfs::tui
