#include "alfs/core/Config.hpp"
#include "alfs/parser/BookFetcher.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/BookRefs.hpp"
#include "alfs/tui/RevisionPicker.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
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
/// @brief Book names in `[books]` revision order.
constexpr std::array<std::string_view, 5> kRevisionBooks = {"LFS", "MLFS", "BLFS", "GLFS", "SLFS"};
/// @brief Book sources in `[books]` revision order.
constexpr std::array<core::BookSource, 5> kRevisionSources = {
    core::BookSource::LFS, core::BookSource::MLFS, core::BookSource::BLFS, core::BookSource::GLFS,
    core::BookSource::SLFS};

/// @brief Returns what an empty pin means for a book.
/// @param book Book index.
/// @return `multilib branch` for MLFS, otherwise `configured branch`.
/// @throws None.
std::string empty_revision_text(std::size_t book)
{
    return book == 1 ? "multilib branch" : "configured branch";
}

/// @brief Returns the checkout directory and branch of a book.
/// @param config Configuration.
/// @param book Book index.
/// @return Repository settings.
/// @throws std::out_of_range If the index is not a book.
parser::BookRepoSpec revision_repo(const core::DistroConfig &config, std::size_t book)
{
    return parser::BookFetcher::default_repos(config).at(book);
}

/// @brief Resolves a pin, treating a Git that cannot start as "not found".
/// @param dir Checkout directory.
/// @param value Pin.
/// @return The commit, or nothing.
/// @throws None.
std::optional<parser::RevisionRef> try_resolve(const std::string &dir, std::string_view value)
{
    try
    {
        return parser::resolve_book_revision(dir, value);
    }
    catch (const std::runtime_error &)
    {
        return std::nullopt;
    }
}

/// @brief Names a revision list kind for its dialog title.
/// @param kind Listed kind.
/// @return `BRANCHES`, `TAGS`, or `COMMITS`.
/// @throws None.
std::string kind_title(parser::RevisionRefKind kind)
{
    switch (kind)
    {
    case parser::RevisionRefKind::Branch:
        return "BRANCHES";
    case parser::RevisionRefKind::Tag:
        return "TAGS";
    case parser::RevisionRefKind::Commit:
        return "COMMITS";
    }
    return {};
}
} // namespace

/// @brief Creates a `[books]` revision row that opens the revision picker on Enter.
///
/// @param book Book index in LFS, MLFS, BLFS, GLFS, SLFS order.
/// @return Focusable row showing the pin and how it resolves.
/// @throws None.
Component ConfigMenu::Session::make_revision_row(std::size_t book)
{
    auto setting = std::make_shared<ValueSetting>(
        ValueSetting{.label = std::string(kRevisionBooks.at(book)) + " revision",
                     .value = &book_revisions_.at(book),
                     .empty_text = empty_revision_text(book),
                     .status = [this, book] { return revision_row_status(book); }});
    const Component row =
        Renderer([setting](bool focused) { return render_value_row(*setting, focused); });
    return CatchEvent(row,
                      [this, book, row](const Event &event)
                      {
                          if (event != Event::Return)
                          {
                              return false;
                          }
                          open_revision_picker(book, row);
                          return true;
                      });
}

/// @brief Returns the cached resolution of a book's pin, computing it on first use.
///
/// @details Git is asked only when the pin changed or after a fetch, so the
/// menu starts without reading any checkout.
///
/// @param book Book index.
/// @return Status text; empty for an empty pin.
/// @throws None.
std::string ConfigMenu::Session::revision_row_status(std::size_t book)
{
    const std::string &pin = book_revisions_.at(book);
    if (pin.empty())
    {
        return {};
    }
    if (!revision_status_ready_.at(book) || revision_status_pin_.at(book) != pin)
    {
        try
        {
            revision_status_.at(book) =
                parser::describe_pin_status(revision_repo(config_, book).target_dir, pin);
        }
        catch (const std::runtime_error &error)
        {
            revision_status_.at(book) = std::string("⚠ ") + error.what();
        }
        revision_status_pin_.at(book) = pin;
        revision_status_ready_.at(book) = true;
    }
    return revision_status_.at(book);
}

/// @brief Reads a book's refs and opens the revision type list.
///
/// @param book Book index.
/// @param trigger Row that gets the focus back when the picker closes.
/// @throws None.
void ConfigMenu::Session::open_revision_picker(std::size_t book, const Component &trigger)
{
    revision_book_ = book;
    revision_trigger_ = trigger;
    revision_message_.clear();
    revision_policy_ = parser::make_book_policy(kRevisionSources.at(book));
    try
    {
        revision_catalog_ = read_revision_catalog(revision_repo(config_, book).target_dir);
    }
    catch (const std::runtime_error &error)
    {
        revision_catalog_ = {};
        revision_message_ = error.what();
    }
    show_revision_types(false);
}

/// @brief Fills the shared choice dialog with the revision type list and shows it.
///
/// @param keep_selection Whether the highlighted row stays (after a fetch).
/// @throws None.
void ConfigMenu::Session::show_revision_types(bool keep_selection)
{
    const std::size_t book = revision_book_;
    revision_types_ = revision_type_entries(revision_catalog_, *revision_policy_,
                                            empty_revision_text(book), book == 1 ? "multilib" : "");
    selection_modal_title_ = std::string(kRevisionBooks.at(book)) + " BOOK REVISION";
    if (revision_fetching_ || !revision_message_.empty())
    {
        selection_modal_title_ += " - " + revision_message_;
    }
    selection_modal_entries_ = format_revision_types(revision_types_);
    const int last = static_cast<int>(revision_types_.size()) - 1;
    selected_selection_modal_entry_ =
        keep_selection ? std::clamp(selected_selection_modal_entry_, 0, last)
                       : initial_revision_type(revision_types_, book_revisions_.at(book));
    selection_modal_trigger_ = revision_trigger_;
    selection_modal_apply_ = [this](int index)
    {
        apply_revision_type(index);
    };
    show_selection_modal_ = true;
    revision_types_open_ = true;
    selection_modal_events_->TakeFocus();
}

/// @brief Runs the picked entry of the revision type list.
///
/// @param index Picked row.
/// @throws None.
void ConfigMenu::Session::apply_revision_type(int index)
{
    if (index < 0 || std::cmp_greater_equal(index, revision_types_.size()))
    {
        return;
    }
    const RevisionTypeEntry entry = revision_types_.at(static_cast<std::size_t>(index));
    if (entry.action == RevisionAction::Fetch)
    {
        start_revision_fetch();
        return;
    }
    if (entry.action == RevisionAction::Pin && !store_revision(entry.value))
    {
        show_revision_types(true);
        return;
    }
    close_selection_modal();
    switch (entry.action)
    {
    case RevisionAction::ConfiguredBranch:
        store_revision("");
        break;
    case RevisionAction::Branches:
        open_revision_list(parser::RevisionRefKind::Branch);
        break;
    case RevisionAction::Tags:
        open_revision_list(parser::RevisionRefKind::Tag);
        break;
    case RevisionAction::Commits:
        open_revision_list(parser::RevisionRefKind::Commit);
        break;
    case RevisionAction::Custom:
        open_revision_custom();
        break;
    case RevisionAction::Pin:
    case RevisionAction::Fetch:
        break;
    }
}

/// @brief Stores a pin of the open book after checking that it resolves in the checkout.
///
/// @param value Pin; empty follows the configured branch.
/// @return True when stored; otherwise `revision_message_` says why.
/// @throws None.
bool ConfigMenu::Session::store_revision(const std::string &value)
{
    const std::size_t book = revision_book_;
    if (!value.empty() && !try_resolve(revision_repo(config_, book).target_dir, value))
    {
        revision_message_ = "'" + value + "' is not in the local checkout; run fetch";
        return false;
    }
    book_revisions_.at(book) = value;
    revision_status_ready_.at(book) = false;
    return true;
}

/// @brief Opens the text dialog for a typed pin, checked and previewed against the checkout.
///
/// @throws None.
void ConfigMenu::Session::open_revision_custom()
{
    const std::size_t book = revision_book_;
    const std::string name(kRevisionBooks.at(book));
    const std::string dir = revision_repo(config_, book).target_dir;
    const ValueValidator syntax = book_revision_validator();
    auto setting = std::make_shared<ValueSetting>(ValueSetting{
        .label = name + " revision",
        .title = name + " BOOK REVISION",
        .value = &book_revisions_.at(book),
        .empty_text = empty_revision_text(book),
        .hint = "Commit hash, tag, or branch of the local " + name +
                " checkout; 'fetch' checks it out.",
        .validate =
            [dir, syntax](std::string_view value)
        {
            if (std::string error = syntax(value); !error.empty())
            {
                return error;
            }
            return try_resolve(dir, value) ? std::string()
                                           : std::string("Not found in the local checkout; run "
                                                         "fetch");
        },
        .on_change = [this, book] { revision_status_ready_.at(book) = false; },
        .preview =
            [dir](std::string_view value)
        {
            const std::optional<parser::RevisionRef> commit = try_resolve(dir, value);
            return commit ? "→ " + parser::describe_revision(*commit) : std::string();
        }});
    open_text_modal(setting, revision_trigger_);
}

/// @brief Opens the branch, tag, or commit list of the open book.
///
/// @param kind Listed kind.
/// @throws None.
void ConfigMenu::Session::open_revision_list(parser::RevisionRefKind kind)
{
    revision_list_ = RevisionList{};
    revision_list_.kind = kind;
    load_revision_refs();
    rebuild_revision_list(revision_list_, *revision_policy_);
    selected_revision_row_ = 0;
    show_revision_list_ = true;
    revision_filter_input_->TakeFocus();
}

/// @brief Fills the open list's entries from the catalog, or reads the commits up to its limit.
///
/// @throws None.
void ConfigMenu::Session::load_revision_refs()
{
    switch (revision_list_.kind)
    {
    case parser::RevisionRefKind::Branch:
        revision_list_.refs = revision_catalog_.branches;
        return;
    case parser::RevisionRefKind::Tag:
        revision_list_.refs = revision_catalog_.tags;
        return;
    case parser::RevisionRefKind::Commit:
        break;
    }
    const parser::BookRepoSpec repo = revision_repo(config_, revision_book_);
    try
    {
        revision_list_.refs =
            parser::list_commits(repo.target_dir, repo.branch, revision_list_.limit);
    }
    catch (const std::runtime_error &error)
    {
        revision_list_.refs.clear();
        revision_message_ = error.what();
    }
}

/// @brief Runs the highlighted row of the revision list.
///
/// @throws None.
void ConfigMenu::Session::apply_revision_row()
{
    if (selected_revision_row_ < 0 ||
        std::cmp_greater_equal(selected_revision_row_, revision_list_.actions.size()))
    {
        return;
    }
    const RevisionListRow row =
        revision_list_.actions.at(static_cast<std::size_t>(selected_revision_row_));
    switch (row.kind)
    {
    case RevisionRowKind::Ref:
        if (store_revision(
                revision_pin_value(revision_list_.kind, revision_list_.shown.at(row.index))))
        {
            close_revision_list(false);
        }
        return;
    case RevisionRowKind::ShowMore:
        revision_list_.limit += parser::kRevisionPageSize;
        if (revision_list_.kind == parser::RevisionRefKind::Commit)
        {
            load_revision_refs();
        }
        break;
    case RevisionRowKind::ShowAll:
        revision_list_.show_all = true;
        break;
    case RevisionRowKind::None:
        return;
    }
    rebuild_revision_list(revision_list_, *revision_policy_);
}

/// @brief Closes the revision list.
///
/// @param back_to_types Whether the type list opens again (Esc) instead of the row getting focus.
/// @throws None.
void ConfigMenu::Session::close_revision_list(bool back_to_types)
{
    show_revision_list_ = false;
    if (back_to_types)
    {
        show_revision_types(false);
    }
    else if (revision_trigger_)
    {
        revision_trigger_->TakeFocus();
    }
}

/// @brief Handles every key while the revision list is open.
///
/// @details Arrows and page keys move the highlight, Enter picks, Esc goes
/// back to the type list, F5 fetches, and other keys edit the filter.
///
/// @param event Key event.
/// @return True: the dialog consumes every key.
/// @throws None.
bool ConfigMenu::Session::handle_revision_list(const Event &event)
{
    if (event == Event::Escape)
    {
        close_revision_list(true);
        return true;
    }
    if (event == Event::Return)
    {
        apply_revision_row();
        return true;
    }
    if (event == Event::F5)
    {
        start_revision_fetch();
        return true;
    }
    if (move_revision_selection(event) || event == Event::F10 || event == Event::Tab ||
        event == Event::TabReverse)
    {
        return true;
    }
    const std::string before = revision_list_.filter;
    if (!revision_filter_input_->Focused())
    {
        revision_filter_input_->TakeFocus();
    }
    revision_filter_input_->OnEvent(event);
    if (revision_list_.filter != before)
    {
        rebuild_revision_list(revision_list_, *revision_policy_);
        selected_revision_row_ = 0;
    }
    return true;
}

/// @brief Moves the revision list highlight for arrow and page keys.
///
/// @param event Key event.
/// @return True when the key moved the highlight.
/// @throws None.
bool ConfigMenu::Session::move_revision_selection(const Event &event)
{
    constexpr int kPageRows = 10;
    int step = 0;
    if (event == Event::ArrowUp)
    {
        step = -1;
    }
    else if (event == Event::ArrowDown)
    {
        step = 1;
    }
    else if (event == Event::PageUp)
    {
        step = -kPageRows;
    }
    else if (event == Event::PageDown)
    {
        step = kPageRows;
    }
    else
    {
        return false;
    }
    const int last = std::max(0, static_cast<int>(revision_list_.rows.size()) - 1);
    selected_revision_row_ = std::clamp(selected_revision_row_ + step, 0, last);
    return true;
}

/// @brief Overlays the revision list with its filter field and status line.
///
/// @param base_ui Configurator screen without dialogs.
/// @return Screen with the dialog.
/// @throws None.
Element ConfigMenu::Session::render_revision_list(Element base_ui)
{
    const auto terminal_size = Terminal::Size();
    Elements entries;
    entries.reserve(revision_list_.rows.size());
    for (std::size_t index = 0; index < revision_list_.rows.size(); ++index)
    {
        const bool active = std::cmp_equal(index, selected_revision_row_);
        const bool action = revision_list_.actions.at(index).kind != RevisionRowKind::Ref;
        Color foreground = action ? Color::Yellow : kMcLightCyan;
        if (active)
        {
            foreground = Color::Black;
        }
        const Element entry = hbox({text(revision_list_.rows[index]), filler()}) |
                              color(foreground) | bgcolor(active ? kMcCyan : kMcBlue);
        entries.push_back(active ? entry | bold | focus : entry);
    }
    Elements rows = {
        hbox({text(" " + std::string(kRevisionBooks.at(revision_book_)) + " BOOK REVISION - " +
                   kind_title(revision_list_.kind) + " ") |
                  bgcolor(kMcCyan) | color(Color::Black) | bold,
              filler()}),
        separator() | color(kMcBorder) | bgcolor(kMcBlue),
        hbox({text(" Filter: ") | color(Color::Yellow), revision_filter_input_->Render() | flex}) |
            bgcolor(kMcInputRecessed),
        separator() | color(kMcBorder) | bgcolor(kMcBlue),
        vbox(std::move(entries)) | vscroll_indicator | yframe | flex,
        separator() | color(kMcBorder) | bgcolor(kMcBlue)};
    if (!revision_message_.empty())
    {
        rows.push_back(text(" " + revision_message_) |
                       color(revision_fetching_ ? Color::Yellow : Color::GrayLight));
    }
    rows.push_back(text(" Enter Pick  |  Esc Back  |  F5 Fetch now  |  type to filter ") |
                   color(Color::Yellow));
    const Element dialog = vbox(std::move(rows)) | borderStyled(LIGHT, kMcBorder) |
                           bgcolor(kMcBlue) |
                           size(WIDTH, LESS_THAN, std::max(28, terminal_size.dimx - 6)) |
                           size(HEIGHT, LESS_THAN, std::max(9, terminal_size.dimy - 4)) | center;
    return dbox({std::move(base_ui), dialog | clear_under}) | flex;
}

/// @brief Fetches the open book's branches and tags on a background thread.
///
/// @details The dialogs show a busy line until finish_revision_fetch() runs
/// on the UI thread; the checkout itself does not move.
///
/// @throws None.
void ConfigMenu::Session::start_revision_fetch()
{
    if (revision_fetching_)
    {
        return;
    }
    const std::size_t book = revision_book_;
    const std::string dir = revision_repo(config_, book).target_dir;
    revision_fetching_ = true;
    revision_message_ = "Fetching branches and tags from origin...";
    if (show_selection_modal_ && revision_types_open_)
    {
        show_revision_types(true);
    }
    revision_fetch_thread_ = std::jthread(
        [this, book, dir]
        {
            std::string error;
            try
            {
                parser::fetch_book_refs(dir);
            }
            catch (const std::exception &failure)
            {
                error = failure.what();
            }
            screen_.Post([this, book, error] { finish_revision_fetch(book, error); });
            screen_.PostEvent(Event::Custom);
        });
}

/// @brief Refreshes the row statuses and the open dialogs after a fetch (UI thread).
///
/// @param book Book that was fetched.
/// @param error Failure message; empty after a successful fetch.
/// @throws None.
void ConfigMenu::Session::finish_revision_fetch(std::size_t book, const std::string &error)
{
    revision_fetching_ = false;
    revision_status_ready_.fill(false);
    revision_message_ = error.empty() ? "Fetched branches and tags from origin." : error;
    if (book != revision_book_)
    {
        return;
    }
    try
    {
        revision_catalog_ = read_revision_catalog(revision_repo(config_, book).target_dir);
    }
    catch (const std::runtime_error &failure)
    {
        revision_message_ = failure.what();
    }
    if (show_selection_modal_ && revision_types_open_)
    {
        show_revision_types(true);
    }
    if (show_revision_list_)
    {
        load_revision_refs();
        rebuild_revision_list(revision_list_, *revision_policy_);
        const int last = std::max(0, static_cast<int>(revision_list_.rows.size()) - 1);
        selected_revision_row_ = std::clamp(selected_revision_row_, 0, last);
    }
}
} // namespace alfs::tui
