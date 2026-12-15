#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

namespace
{
/// @brief Renders a yellow section heading of the page.
/// @param title Heading text.
/// @return Heading row.
/// @throws None.
Element user_heading(std::string_view title)
{
    return text("  *** " + std::string(title) + " ***") | color(Color::Yellow) | bold;
}

/// @brief Renders a dim explanation line of the page.
/// @param line Text.
/// @return Note row.
/// @throws None.
Element user_note(std::string_view line)
{
    return paragraph("  " + std::string(line)) | dim;
}
} // namespace

/// @brief Creates the root password row and the user rows from the loaded accounts.
///
/// @throws None.
void ConfigMenu::Session::build_user_controls()
{
    root_password_row_ = make_value_setting(
        {.label = "Root password",
         .title = "ROOT PASSWORD",
         .value = &root_password_hash_,
         .empty_text = "unchanged",
         .hint = "Typed twice and stored as a SHA-512 hash in [system].root_password_hash. "
                 "Empty keeps root without a password.",
         .secret = true});
    for (const core::UserAccount &account : config_.accounts.users)
    {
        user_edits_.push_back(std::make_unique<UserEdit>(user_edit_from(account)));
    }
    user_rows_container_ = Container::Vertical({});
    const ButtonOption option = mc_selector_option();
    add_user_button_ = Button("  [+] Add user", [this] { add_user(); }, option);
    rebuild_user_rows(-1);
}

/// @brief Rebuilds the rows of every user, keeping the old ones alive until the next rebuild.
///
/// @param focus_user Index of the user whose name row gets the focus; -1 keeps the focus.
/// @throws None.
void ConfigMenu::Session::rebuild_user_rows(int focus_user)
{
    retired_user_rows_.clear();
    for (Components &group : user_row_groups_)
    {
        retired_user_rows_.insert(retired_user_rows_.end(), group.begin(), group.end());
    }
    user_row_groups_.clear();
    user_rows_container_->DetachAllChildren();
    for (std::size_t index = 0; index < user_edits_.size(); ++index)
    {
        UserEdit &edit = *user_edits_[index];
        const ButtonOption remove_option = mc_selector_option();
        Components group = {
            make_value_setting({.label = "Login name",
                                .title = "USER NAME",
                                .value = &edit.name,
                                .hint = "Created with useradd -m; the first user is also the "
                                        "default of the <username> book placeholder.",
                                .validate = account_name_validator()}),
            make_value_setting(
                {.label = "Groups",
                 .title = "SUPPLEMENTARY GROUPS",
                 .value = &edit.groups,
                 .empty_text = "none",
                 .choices = {{"wheel", "Administrators"}, {"wheel, audio, video", "Desktop user"}},
                 .hint = "Comma separated. Groups missing on the target are "
                         "skipped with a warning.",
                 .validate = group_list_validator()}),
            make_value_setting({.label = "Shell",
                                .title = "LOGIN SHELL",
                                .value = &edit.shell,
                                .choices = {{"/bin/bash", "Bash (LFS)"}, {"/bin/sh", "POSIX sh"}},
                                .hint = "Absolute path of the login shell on the target.",
                                .validate = login_shell_validator()}),
            make_value_setting({.label = "Password",
                                .title = "PASSWORD OF " + edit.name,
                                .value = &edit.password_hash,
                                .empty_text = "locked",
                                .hint = "Typed twice and stored as a SHA-512 hash. Empty leaves "
                                        "the account without a password (locked).",
                                .secret = true}),
            make_value_setting({.label = "Sudo",
                                .title = "SUDO ACCESS",
                                .value = &edit.sudo,
                                .choices = {{"none", "No sudo rule"},
                                            {"password", "sudo asks for the user's password"},
                                            {"nopasswd", "sudo never asks (NOPASSWD)"}},
                                .allow_custom = false,
                                .hint = "Written to /etc/sudoers.d/<user>; select blfs:sudo."}),
            make_value_setting({.label = "Expire password",
                                .title = "EXPIRE PASSWORD",
                                .value = &edit.expire_password,
                                .choices = {{"no", "Keep the password"},
                                            {"yes", "Change it at the first login (chage -d 0)"}},
                                .allow_custom = false}),
            Button("  [-] Remove this user", [this, index] { remove_user(index); }, remove_option)};
        for (const Component &row : group)
        {
            user_rows_container_->Add(row);
        }
        user_row_groups_.push_back(std::move(group));
    }
    user_rows_container_->Add(add_user_button_);
    if (focus_user >= 0 && std::cmp_less(focus_user, user_row_groups_.size()))
    {
        user_row_groups_[static_cast<std::size_t>(focus_user)].front()->TakeFocus();
    }
    else if (focus_user >= 0)
    {
        add_user_button_->TakeFocus();
    }
}

/// @brief Appends a user with an unused name and focuses its name row.
///
/// @throws None.
void ConfigMenu::Session::add_user()
{
    UserEdit edit;
    edit.name = unused_user_name(user_edit_values());
    user_edits_.push_back(std::make_unique<UserEdit>(std::move(edit)));
    retired_user_edits_.clear();
    rebuild_user_rows(static_cast<int>(user_edits_.size()) - 1);
}

/// @brief Removes a user and focuses the next one (or Add user).
///
/// @param index User to remove.
/// @throws None.
void ConfigMenu::Session::remove_user(std::size_t index)
{
    if (index >= user_edits_.size())
    {
        return;
    }
    retired_user_edits_.clear();
    retired_user_edits_.push_back(std::move(user_edits_[index]));
    user_edits_.erase(user_edits_.begin() + static_cast<std::ptrdiff_t>(index));
    rebuild_user_rows(static_cast<int>(std::min(index, user_edits_.size())));
}

/// @brief Returns the edited users.
///
/// @return Copies of the edited values in page order.
/// @throws None.
std::vector<UserEdit> ConfigMenu::Session::user_edit_values() const
{
    std::vector<UserEdit> edits;
    edits.reserve(user_edits_.size());
    for (const std::unique_ptr<UserEdit> &edit : user_edits_)
    {
        edits.push_back(*edit);
    }
    return edits;
}

/// @brief Checks the edited accounts (names unique, valid hashes and groups).
///
/// @return False with config_error_ set when an account is invalid.
/// @throws None.
bool ConfigMenu::Session::validate_account_settings()
{
    std::string error;
    (void)edited_account_settings(root_password_hash_, user_edit_values(), error);
    if (!error.empty())
    {
        config_error_ = error;
        return false;
    }
    return true;
}

/// @brief Copies the validated accounts into the configuration.
///
/// @throws None.
void ConfigMenu::Session::apply_account_settings()
{
    std::string error;
    config_.accounts = edited_account_settings(root_password_hash_, user_edit_values(), error);
}

/// @brief Creates the Users & Passwords page.
///
/// @return Page with the root password, one block of rows per user, and Add user.
/// @throws None.
Component ConfigMenu::Session::make_users_page()
{
    return make_settings_page(
        kUsersSettingsPage, "Users & Passwords", {root_password_row_, user_rows_container_},
        [this]
        {
            Elements rows = {user_heading("Root"), root_password_row_->Render()};
            for (std::size_t index = 0; index < user_row_groups_.size(); ++index)
            {
                rows.push_back(user_heading("User " + std::to_string(index + 1) + ": " +
                                            user_edits_[index]->name));
                for (const Component &row : user_row_groups_[index])
                {
                    rows.push_back(row->Render());
                }
            }
            rows.push_back(user_heading("Users"));
            rows.push_back(add_user_button_->Render());
            rows.push_back(user_note("build applies the accounts after the last package, inside "
                                     "the target (useradd/usermod, chpasswd -e, sudoers.d). Only "
                                     "password hashes are saved in distro.toml."));
            return rows;
        });
}

} // namespace alfs::tui
