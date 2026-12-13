#include "alfs/tui/ConfigMenu.hpp"
#include "alfs/tui/PackageBrowserState.hpp"
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace alfs::tui
{
    namespace
    {
        const ftxui::Color kMcBlue = ftxui::Color::RGB(24, 68, 156);
        const ftxui::Color kMcCyan = ftxui::Color::RGB(0, 170, 170);
        const ftxui::Color kMcActiveTab = ftxui::Color::RGB(0, 115, 115);
        const ftxui::Color kMcBorder = ftxui::Color::RGB(135, 215, 255);
        const ftxui::Color kMcInput = ftxui::Color::RGB(16, 48, 116);
        const ftxui::Color kMcInputRecessed = ftxui::Color::RGB(14, 42, 102);
        const ftxui::Color kMcLightCyan = ftxui::Color::RGB(175, 238, 255);
        const ftxui::Decorator kMcPanelBackground = ftxui::bgcolor(kMcBlue);
        const ftxui::Decorator kMcFrame =
            ftxui::borderStyled(ftxui::LIGHT, kMcBorder);

        /// @brief Formats an SBU estimate with one decimal place.
        ///
        /// @param estimate Estimated Standard Build Units.
        /// @return One-decimal SBU estimate.
        /// @throws None.
        std::string format_sbu_estimate(double estimate)
        {
            std::ostringstream output;
            output << std::fixed << std::setprecision(1) << estimate;
            return output.str();
        }

        /// @brief Formats a megabyte estimate using MB or GB display units.
        ///
        /// @param estimate_mb Disk-space estimate in megabytes.
        /// @return One-decimal MB or two-decimal GB representation.
        /// @throws None.
        std::string format_disk_estimate(double estimate_mb)
        {
            std::ostringstream output;
            if (estimate_mb >= 1024.0)
            {
                output << std::fixed << std::setprecision(2)
                       << estimate_mb / 1024.0 << " GB";
            }
            else
            {
                output << std::fixed << std::setprecision(1)
                       << estimate_mb << " MB";
            }
            return output.str();
        }

        /// @brief Describes how one dependency reference relates to the current selection.
        struct DependencyStatus
        {
            /// @brief Four-character marker such as `[X] `, `[D] `, `[ ] `, or `[?] `.
            std::string marker;
            /// @brief Resolved node ID, or the raw reference when unresolved.
            std::string label;
            /// @brief Display colour that matches the package list styling.
            ftxui::Color color = ftxui::Color::White;
        };

        /// @brief Resolves a dependency reference and classifies its selection state.
        ///
        /// @param browser Current package selection and dependency-closure state.
        /// @param reference Raw dependency reference from the book.
        /// @param source Package that declares the dependency.
        /// @return Marker, resolved label, and colour for the inspector.
        /// @throws None.
        DependencyStatus classify_dependency(
            const PackageBrowserState &browser,
            const std::string &reference,
            const core::PackageNode &source)
        {
            const core::PackageNode *dependency =
                browser.resolve_package_reference(reference, &source);
            if (dependency == nullptr)
                return {"[?] ", reference + " (not buildable here)", ftxui::Color::GrayLight};
            const std::string label =
                dependency->node_id +
                (dependency->name.empty() ? std::string() : "  " + dependency->name);
            if (browser.is_base_package(*dependency))
                return {"[B] ", label, ftxui::Color::White};
            if (browser.is_explicitly_selected(dependency->node_id))
                return {"[X] ", label, ftxui::Color::Yellow};
            if (browser.is_implied(dependency->node_id))
                return {"[D] ", label, ftxui::Color::CyanLight};
            return {"[ ] ", label, kMcLightCyan};
        }

        /// @brief Builds readable package metadata and dependency details for the info overlay.
        ///
        /// @param browser Current package selection and dependency-closure state.
        /// @param package Package whose symbol and source details are displayed.
        /// @return Scrollable lines describing the package and its dependencies.
        /// @throws None.
        std::vector<std::string> format_package_info_lines(
            const PackageBrowserState &browser,
            const core::PackageNode &package)
        {
            std::vector<std::string> lines = {
                PackageBrowserState::package_title(package),
                "Node ID: " + package.node_id,
                "Menu path: " +
                    (PackageBrowserState::package_path(package).empty()
                         ? std::string("(root)")
                         : PackageBrowserState::package_path(package))};
            switch (package.context)
            {
            case core::ExecContext::HostCrossUser:
                lines.push_back("Execution context: HostCrossUser");
                break;
            case core::ExecContext::ChrootRoot:
                lines.push_back("Execution context: ChrootRoot");
                break;
            case core::ExecContext::ChrootUnprivileged:
                lines.push_back("Execution context: ChrootUnprivileged");
                break;
            }
            lines.push_back(
                "Estimated build time: " +
                format_sbu_estimate(package.estimated_sbu) + " SBU");
            lines.push_back(
                "Estimated disk space: " +
                format_disk_estimate(package.estimated_disk_mb));

            if (browser.is_base_package(package))
                lines.push_back("Selection: [BASE] included by profile");
            else if (browser.is_explicitly_selected(package.node_id))
                lines.push_back("Selection: [X] explicitly selected");
            else if (browser.is_implied(package.node_id))
                lines.push_back("Selection: [DEP] dependency");
            else
                lines.push_back("Selection: [ ] not selected");

            lines.push_back("Dependency chains from selected packages:");
            const auto paths = browser.dependency_paths_to(package.node_id);
            if (paths.empty())
            {
                lines.push_back("  (none)");
            }
            else
            {
                for (const std::vector<std::string> &path : paths)
                {
                    std::string chain;
                    for (const std::string &node_id : path)
                    {
                        if (!chain.empty())
                            chain += " -> ";
                        chain += node_id;
                    }
                    lines.push_back("  " + chain);
                }
            }

            /// @brief Appends one direct-dependency category to the package details.
            ///
            /// @param label Category heading.
            /// @param dependencies Direct dependency references to display.
            /// @return None.
            /// @throws None.
            const auto append_dependency_group =
                [&](std::string_view label,
                    const std::vector<std::string> &dependencies,
                    bool show_when_empty)
            {
                if (dependencies.empty() && !show_when_empty)
                    return;
                lines.push_back(std::string(label) + ":");
                if (dependencies.empty())
                {
                    lines.push_back("  (none)");
                    return;
                }
                for (const std::string &dependency : dependencies)
                {
                    const DependencyStatus status =
                        classify_dependency(browser, dependency, package);
                    lines.push_back("  " + status.marker + status.label);
                }
            };
            lines.push_back(
                "Legend: [X] selected  [D] pulled in  [B] base  [ ] not selected  [?] unresolved");
            append_dependency_group("Required", package.dependencies.required, true);
            append_dependency_group(
                "Recommended", package.dependencies.recommended, true);
            append_dependency_group("Optional", package.dependencies.optional, true);
            append_dependency_group(
                "Runtime (install afterwards), required",
                package.dependencies.runtime_required, false);
            append_dependency_group(
                "Runtime (install afterwards), recommended",
                package.dependencies.runtime_recommended, false);
            append_dependency_group(
                "Runtime (install afterwards), optional",
                package.dependencies.runtime_optional, false);

            lines.push_back("Sources and patches:");
            if (package.artifacts.empty())
            {
                lines.push_back("  (none)");
            }
            else
            {
                for (const core::SourceArtifact &artifact : package.artifacts)
                {
                    lines.push_back(
                        std::string(artifact.is_patch ? "  Patch: " : "  Source: ") +
                        artifact.filename);
                    lines.push_back(
                        "    URL: " +
                        (artifact.url.empty() ? std::string("(none)") : artifact.url));
                }
            }
            return lines;
        }

        /// @brief Builds the details of one member of a grouped package.
        ///
        /// @param browser Current package selection state.
        /// @param group Grouped package node.
        /// @param member_index Member position within the group.
        /// @return Lines for the inspector or the details overlay.
        /// @throws None.
        std::vector<std::string> format_member_info_lines(
            const PackageBrowserState &browser,
            const core::PackageNode &group,
            std::size_t group_package_index,
            std::size_t member_index)
        {
            const std::vector<core::GroupMember> &members =
                browser.members_of(group_package_index);
            if (member_index >= members.size())
                return {};
            const core::GroupMember &member = members[member_index];
            std::vector<std::string> lines = {
                member.label,
                "Part of: " + PackageBrowserState::package_title(group) + " (" +
                    group.node_id + ")",
                "Selection ID: " + group.node_id + core::kGroupMemberSeparator + member.name,
                "Build order: " + std::to_string(member_index + 1) + " of " +
                    std::to_string(members.size()) + " in the group"};
            if (browser.is_member_selected(group, member))
                lines.push_back("Selection: [X] selected");
            else if (browser.is_implied(group.node_id))
                lines.push_back("Selection: [DEP] whole group is a dependency");
            else
                lines.push_back("Selection: [ ] not selected");
            if (member.artifact_index >= 0 &&
                static_cast<std::size_t>(member.artifact_index) < group.artifacts.size())
            {
                const core::SourceArtifact &artifact =
                    group.artifacts[static_cast<std::size_t>(member.artifact_index)];
                lines.push_back("Source: " + artifact.filename);
                if (!artifact.url.empty())
                    lines.push_back("URL: " + artifact.url);
                if (!artifact.checksum.empty())
                    lines.push_back(
                        (artifact.hash_algo.empty() ? std::string("Checksum")
                                                    : artifact.hash_algo) +
                        ": " + artifact.checksum);
            }
            lines.push_back(
                "Shares the build recipe and dependencies of the group; the estimates "
                "below are for the whole group (" +
                format_sbu_estimate(group.estimated_sbu) + " SBU, " +
                format_disk_estimate(group.estimated_disk_mb) + ").");
            lines.push_back("Group dependencies (required):");
            if (group.dependencies.required.empty())
                lines.push_back("  (none)");
            for (const std::string &dependency : group.dependencies.required)
                lines.push_back("  - " + dependency);
            return lines;
        }

        /// @brief Renders package entries with distinct styles for implied dependencies.
        ///
        /// @param state FTXUI state and display label for the package entry.
        /// @return A styled menu row.
        /// @throws None.
        ftxui::Element mc_menu_entry(const ftxui::EntryState &state)
        {
            using namespace ftxui;
            const bool directory =
                state.label.starts_with("[+]") ||
                state.label.starts_with("[..]") ||
                state.label.ends_with("/") ||
                state.label.ends_with("--->") ||
                state.label.starts_with("[BASE]");
            const bool checked =
                state.label.starts_with("[X]") ||
                state.label.starts_with("[*]");
            const bool dependency = state.label.starts_with("[DEP]");
            // "[~]": folder or grouped package with only some packages selected.
            const bool partial = state.label.starts_with("[~]");
            Color foreground = directory  ? Color::White
                              : checked    ? Color::Yellow
                              : partial    ? Color::Yellow
                              : dependency ? Color::CyanLight
                                           : kMcLightCyan;
            Color background = kMcBlue;
            if (state.active)
            {
                foreground = Color::Black;
                background = state.focused ? kMcCyan : kMcLightCyan;
            }

            Element entry = hbox({text(state.label), filler()}) |
                            color(foreground) | bgcolor(background) | xflex;
            if (state.active || directory || checked || dependency)
                entry |= bold;
            if (dependency && !state.active)
                entry |= dim;
            return entry;
        }

        /// @brief Renders a book tab with its numeric navigation shortcut emphasized.
        ///
        /// @param state FTXUI state and label for the tab being rendered.
        /// @return A styled tab element with the shortcut key highlighted.
        /// @throws None.
        ftxui::Element mc_book_tab(const ftxui::EntryState &state)
        {
            using namespace ftxui;
            Element label = hbox({
                text(state.label.substr(0, 1)) | color(Color::Yellow) | bold,
                text(state.label.substr(1))});
            if (state.focused)
                return hbox({text("["), label, text("]")}) |
                       bgcolor(kMcBlue) | color(Color::Yellow) | bold;
            if (state.active)
                return hbox({text("*"), label, text("*")}) |
                       bgcolor(kMcActiveTab) | color(Color::White) | bold;
            return hbox({text(" "), label, text(" ")}) |
                   bgcolor(kMcCyan) | color(Color::Black);
        }

        /// @brief Renders one compact blfs-tool-style scroll indicator row.
        ///
        /// The returned row always renders exactly one terminal line so that the
        /// package list keeps a stable height above and below the visible window.
        ///
        /// @param active Whether entries are hidden beyond this edge of the list.
        /// @param arrows Arrow run rendered when entries are hidden (for example a run of `▲` or `▼` triangles).
        /// @return Yellow bold arrow row, or an empty dim placeholder row.
        /// @throws None.
        ftxui::Element render_scroll_indicator(
            bool active,
            std::string_view arrows)
        {
            using namespace ftxui;
            if (!active)
                return text("  ") | dim;
            return text("  " + std::string(arrows)) | color(Color::Yellow) | bold;
        }

        /// @brief Returns the short book name shown in the package browser header.
        ///
        /// @param book_index Zero-based book tab index.
        /// @return Upper-case book name (`LFS`, `MLFS`, `BLFS`, `GLFS`, `SLFS`, or `CUSTOM`).
        /// @throws None.
        std::string book_display_name(int book_index)
        {
            const std::array<std::string, 6> book_names = {
                "LFS", "MLFS", "BLFS", "GLFS", "SLFS", "CUSTOM"};
            if (book_index < 0 || book_index >= static_cast<int>(book_names.size()))
                return "UNKNOWN";
            return book_names[static_cast<std::size_t>(book_index)];
        }

        /// @brief Wraps text into rows of at most @p width columns.
        ///
        /// @details Breaks at spaces; words longer than a row (URLs,
        /// checksums) are split so nothing is cut off and no horizontal
        /// scrolling is ever needed. Continuation rows keep the leading
        /// indentation of the original line.
        ///
        /// @param line Text to wrap (UTF-8 is treated byte-wise only for
        ///        ASCII-sized splitting of overlong words).
        /// @param width Maximum row width; values below 8 are raised to 8.
        /// @return At least one row.
        /// @throws None.
        std::vector<std::string> wrap_text_rows(std::string_view line, int width)
        {
            const std::size_t limit = static_cast<std::size_t>(std::max(8, width));
            const std::size_t indent_size = std::min(
                line.find_first_not_of(' ') == std::string_view::npos
                    ? std::size_t{0}
                    : line.find_first_not_of(' '),
                limit / 2);
            const std::string indent(indent_size, ' ');
            std::vector<std::string> rows;
            std::string row(line.substr(0, indent_size));
            std::size_t position = indent_size;
            const auto flush = [&]
            {
                rows.push_back(row);
                row = indent;
            };
            while (position < line.size())
            {
                std::size_t word_end = line.find(' ', position);
                if (word_end == std::string_view::npos)
                    word_end = line.size();
                std::string_view word = line.substr(position, word_end - position);
                position = word_end + 1;
                if (word.empty())
                    continue;
                const bool row_has_text = row.size() > indent.size();
                if (row_has_text && row.size() + 1 + word.size() > limit)
                    flush();
                if (row.size() > indent.size())
                    row += ' ';
                while (row.size() + word.size() > limit)
                {
                    const std::size_t take = limit - row.size();
                    row.append(word.substr(0, take));
                    word.remove_prefix(take);
                    flush();
                }
                row.append(word);
            }
            if (row.size() > indent.size() || rows.empty())
                rows.push_back(row);
            return rows;
        }

        /// @brief Renders wrapped text as a column of rows (see wrap_text_rows()).
        /// @param line Text to show.
        /// @param width Maximum row width.
        /// @return vbox of text rows.
        /// @throws None.
        ftxui::Element wrapped_text(std::string_view line, int width)
        {
            ftxui::Elements rows;
            for (const std::string &row : wrap_text_rows(line, width))
                rows.push_back(ftxui::text(row));
            return ftxui::vbox(std::move(rows));
        }

        /// @brief Renders a compact key-hint bar (`Key Action` pairs, keys highlighted).
        ///
        /// @param hints Ordered key and action pairs for the current context.
        /// @return One-line element; text beyond the terminal width is clipped.
        /// @throws None.
        ftxui::Element render_key_hints(
            const std::vector<std::pair<std::string, std::string>> &hints)
        {
            using namespace ftxui;
            // Show only the hints that fit completely (the list is ordered by
            // importance) instead of letting FTXUI squeeze every label.
            const int available_width = std::max(10, Terminal::Size().dimx - 2);
            int used_width = 0;
            Elements parts;
            for (const auto &[key, action] : hints)
            {
                const int width = static_cast<int>(key.size() + action.size()) + 3;
                if (used_width + width > available_width)
                    break;
                used_width += width;
                parts.push_back(text(" " + key) | color(Color::Yellow) | bold);
                parts.push_back(text(" " + action + " ") | color(Color::White));
            }
            parts.push_back(filler());
            return hbox(std::move(parts)) | kMcPanelBackground | xflex;
        }

        ftxui::InputOption mc_input_option()
        {
            ftxui::InputOption option;
            option.transform = [](ftxui::InputState state)
            {
                state.element |= ftxui::color(
                    state.focused ? ftxui::Color::Yellow : ftxui::Color::CyanLight);
                state.element |= ftxui::bgcolor(
                    state.focused ? kMcBlue : kMcInputRecessed);
                if (state.focused)
                    state.element |= ftxui::bold;
                return state.element;
            };
            return option;
        }

        /// @brief Styles a compact selector row as an interactive Midnight Commander entry.
        ///
        /// @return Button options using the configurator's focused and idle colors.
        /// @throws None.
        ftxui::ButtonOption mc_selector_option()
        {
            ftxui::ButtonOption option = ftxui::ButtonOption::Simple();
            option.transform = [](const ftxui::EntryState &state)
            {
                using namespace ftxui;
                Element entry = hbox({text(state.label), filler()});
                entry |= color(state.focused ? Color::Black : Color::White);
                entry |= bgcolor(state.focused ? kMcCyan : kMcBlue);
                if (state.focused)
                    entry |= bold;
                return entry;
            };
            return option;
        }

        /// @brief Styles checkbox states without highlighting unfocused checked labels.
        ///
        /// @return Checkbox options using the focused and idle Midnight Commander colors.
        /// @throws None.
        ftxui::CheckboxOption mc_checkbox_option()
        {
            ftxui::CheckboxOption option;
            option.transform = [](const ftxui::EntryState &state)
            {
                using namespace ftxui;
                Element entry = hbox({
                    text(state.state ? "  [X] " : "  [ ] "),
                    text(state.label),
                    filler()});
                entry |= color(state.focused ? Color::Black : Color::White);
                entry |= bgcolor(state.focused ? kMcCyan : kMcBlue);
                if (state.focused)
                    entry |= bold;
                return entry;
            };
            return option;
        }

        ftxui::ButtonOption mc_action_button_option()
        {
            ftxui::ButtonOption option;
            option.transform = [](const ftxui::EntryState &state)
            {
                using namespace ftxui;
                Element button = text(" " + state.label + " ");
                if (state.focused)
                    return button | bgcolor(kMcCyan) | color(Color::Black) | bold;
                return button | bgcolor(kMcInput) | color(Color::White);
            };
            return option;
        }
    } // namespace

    /// @brief Runs the interactive package and distribution configuration interface.
    ///
    /// @param config Configuration edited by the user.
    /// @param available_packages Parsed packages available for selection.
    /// @return True when the user confirms the configuration.
    /// @throws None.
    bool ConfigMenu::run(
        core::DistroConfig &config,
        const std::vector<core::PackageNode> &available_packages)
    {
        using namespace ftxui;
        auto screen = ScreenInteractive::Fullscreen();
        bool saved = false;
        // The inspector follows the terminal width (shown from 100 columns)
        // until the user toggles it with `i`/F9; from then on the choice sticks.
        bool show_info_pane = true;
        bool info_pane_auto = true;
        const auto info_pane_visible = [&]
        {
            return info_pane_auto ? Terminal::Size().dimx >= 100 : show_info_pane;
        };
        // Wrapped row count of the full-screen package details view.
        std::size_t symbol_info_row_count = 0;
        // Inspector pane scrolling state (rows), reset when the focus moves.
        int inspector_scroll = 0;
        int inspector_max_scroll = 0;
        std::string inspector_scroll_key;
        Box inspector_view_box{};
        bool show_symbol_info = false;
        bool show_search_modal = false;
        bool show_quit_confirm = false;
        std::vector<std::string> symbol_info_lines;
        std::size_t symbol_info_scroll = 0;
        std::string distro_name = config.name;
        std::string target_arch = config.target_arch;
        std::string jobs_text = std::to_string(config.jobs);
        std::string cache_dir = config.cache_dir;
        std::string source_cache_dir = config.source_cache_dir;
        std::string image_output = config.image_output;
        std::string image_size = config.image_size;
        std::string image_kernel_cmdline = config.image_kernel_cmdline;
        bool image_generate_initramfs = config.image_generate_initramfs;
        const core::OptimizationFlags initial_optimization =
            config.effective_optimization_flags();
        std::string optimization_cflags = initial_optimization.cflags;
        std::string optimization_cxxflags = initial_optimization.cxxflags;
        std::string optimization_ldflags = initial_optimization.ldflags;
        std::string optimization_rustflags = initial_optimization.rustflags;
        std::string hostname = config.hostname;
        std::string timezone = config.timezone;
        std::string locale = config.locale;
        std::string keymap = config.keymap;
        std::string paper_size = config.paper_size;
        std::string kernel_config = config.kernel_config;
        std::string root_device = config.root_device;
        std::string root_fstype = config.root_fstype;
        std::string network_device = config.network_device;
        std::string ip_address = config.ip_address;
        std::string gateway = config.gateway;
        std::string dns_server = config.dns_server;
        std::string domain_name = config.domain_name;
        std::string config_error;
        bool show_selection_modal = false;
        std::string selection_modal_title;
        std::vector<std::string> selection_modal_entries;
        int selected_selection_modal_entry = 0;
        Component selection_modal_trigger;
        std::function<void(int)> selection_modal_apply;

        const ProfileComponents initial_profile = decompose_profile(config.profile);
        const std::vector<std::string> base_system_values = {"lfs", "mlfs"};
        const std::vector<std::string> base_system_labels = {
            "LFS (64-bit)", "MLFS (multilib)"};
        const std::vector<std::string> base_system_descriptions = {
            "Single-library 64-bit base system",
            "Multilib base system for 32-bit compatibility"};
        const std::vector<std::string> book_focus_values = {
            "base", "blfs", "glfs", "slfs"};
        const std::vector<std::string> book_focus_labels = {
            "Base Only", "BLFS (Beyond LFS)",
            "GLFS (Gaming LFS - requires MLFS)", "SLFS (Supplemental LFS)"};
        const std::vector<std::string> book_focus_descriptions = {
            "Build only the selected LFS or MLFS base",
            "Add the Beyond Linux From Scratch book",
            "Gaming-focused book; requires the MLFS base",
            "Add the Supplemental Linux From Scratch book"};
        const std::vector<std::string> init_systems = {"systemd", "sysv"};
        const std::vector<std::string> init_system_descriptions = {
            "System and service manager", "Classic SysV init scripts"};
        const std::vector<std::string> mta_values = {
            "postfix", "sendmail", "exim", ""};
        const std::vector<std::string> optimization_preset_labels = {
            "none", "safe (-O2)", "native (-O3 -march=native)", "custom"};
        const std::vector<std::string> optimization_preset_values = {
            "none", "safe", "native", "custom"};
        const std::vector<std::string> optimization_preset_descriptions = {
            "Keep upstream default compiler flags",
            "Conservative -O2 optimization",
            "Optimize for the current host processor",
            "Edit CFLAGS, CXXFLAGS, LDFLAGS, and RUSTFLAGS below"};
        const std::vector<std::string> test_level_values = {
            "none", "critical", "all"};
        const std::vector<std::string> test_level_labels = {
            "none", "critical (toolchain)", "all"};
        const std::vector<std::string> test_level_descriptions = {
            "Skip package test suites",
            "Test core LFS/MLFS toolchain packages",
            "Run every package test suite"};
        const std::vector<std::string> package_formats = {
            "none", "tar.zst", "deb", "pacman"};
        const std::vector<std::string> package_format_descriptions = {
            "Do not create binary packages",
            "Compressed tar package archives",
            "Debian packages",
            "Pacman packages"};
        const std::vector<std::string> track_methods = {"auto", "overlay", "snapshot"};
        const std::vector<std::string> track_method_descriptions = {
            "Overlay capture when supported, snapshots otherwise",
            "Capture each package's writes in an overlay (bubblewrap 0.10+)",
            "Compare rootfs snapshots before and after each package"};
        const std::vector<std::string> mta_labels = {
            "postfix", "sendmail", "exim", "none"};
        const std::vector<std::string> mta_descriptions = {
            "Postfix mail transfer agent",
            "Sendmail mail transfer agent",
            "Exim mail transfer agent",
            "Do not select a mail transfer agent"};
        const std::vector<std::string> image_formats = {"raw", "qcow2"};
        const std::vector<std::string> image_format_descriptions = {
            "Raw disk image", "QEMU copy-on-write image"};
        const std::vector<std::string> image_boot_modes = {
            "hybrid", "uefi", "bios"};
        const std::vector<std::string> image_boot_descriptions = {
            "UEFI and legacy BIOS boot", "UEFI boot only", "Legacy BIOS boot only"};

        /// @brief Finds the zero-based choice index or uses the first option as fallback.
        ///
        /// @param choices Ordered canonical choice values.
        /// @param selected Currently configured value.
        /// @return Matching choice index, or zero when no match exists.
        /// @throws None.
        const auto find_choice_index = [](
            const std::vector<std::string> &choices,
            std::string_view selected)
        {
            const auto found = std::find(choices.begin(), choices.end(), selected);
            return found == choices.end()
                       ? 0
                       : static_cast<int>(std::distance(choices.begin(), found));
        };
        int selected_base_system =
            find_choice_index(base_system_values, initial_profile.base_system);
        int selected_book_focus =
            find_choice_index(book_focus_values, initial_profile.book_focus);
        int selected_init_system = config.init_system == "sysv" ? 1 : 0;
        int selected_mta = find_choice_index(mta_values, config.mta);
        int selected_optimization_preset = find_choice_index(
            optimization_preset_values, config.optimize_preset);
        int selected_test_level = find_choice_index(test_level_values, config.test_level);
        int selected_package_format = find_choice_index(package_formats, config.package_format);
        int selected_track_method = find_choice_index(track_methods, config.track_method);
        int image_format_index = find_choice_index(image_formats, config.image_format);
        int image_boot_mode_index = find_choice_index(image_boot_modes, config.image_boot_mode);

        /// @brief Returns a selector's fixed-width row text for the current choice.
        ///
        /// @param label Setting name shown before the value.
        /// @param value Human-readable selected option.
        /// @return Compact single-line selector content.
        /// @throws None.
        auto format_selector_row = [](std::string_view label, std::string_view value)
        {
            std::ostringstream row;
            row << "  " << std::left << std::setw(24)
                << (std::string(label) + ":")
                << "[ " << value << "  ---> ]";
            return row.str();
        };

        /// @brief Restores focus to the setting row after a selection dialog closes.
        ///
        /// @return None.
        /// @throws None.
        auto close_selection_modal = [&]
        {
            show_selection_modal = false;
            selection_modal_apply = {};
            const Component trigger = selection_modal_trigger;
            selection_modal_trigger = nullptr;
            if (trigger)
                trigger->TakeFocus();
        };

        MenuOption selection_modal_menu_option = MenuOption::Vertical();
        selection_modal_menu_option.focused_entry =
            &selected_selection_modal_entry;
        selection_modal_menu_option.entries_option.transform = mc_menu_entry;
        /// @brief Applies the active modal choice when the menu receives Enter.
        ///
        /// @return None.
        /// @throws None.
        selection_modal_menu_option.on_enter = [&]
        {
            const std::function<void(int)> apply = selection_modal_apply;
            if (apply)
                apply(selected_selection_modal_entry);
        };
        auto selection_modal_menu = Menu(
            &selection_modal_entries,
            &selected_selection_modal_entry,
            selection_modal_menu_option);
        /// @brief Applies a modal choice with Space while preserving normal Menu events.
        ///
        /// @param event Keyboard event received by the modal menu.
        /// @return True only when Space is consumed for selection.
        /// @throws None.
        auto selection_modal_events = CatchEvent(
            selection_modal_menu,
            [&](Event event)
            {
                if (event != Event::Character(' '))
                    return false;
                const std::function<void(int)> apply = selection_modal_apply;
                if (apply)
                    apply(selected_selection_modal_entry);
                return true;
            });

        /// @brief Creates a focusable setting row that opens a described choice dialog.
        ///
        /// @param title Banner text shown in the modal dialog.
        /// @param label Setting name rendered in the page.
        /// @param values Canonical setting values corresponding to the choices.
        /// @param display_values Human-readable values for the selector and menu.
        /// @param descriptions Short explanations paired with each menu choice.
        /// @param selected Current choice index, updated only after confirmation.
        /// @param row_text Mutable displayed label for the selector button.
        /// @param on_selected Side effects to run after a choice is confirmed.
        /// @param selector Component receiving focus when the modal is closed.
        /// @param enabled Predicate that disables opening when the row is locked.
        /// @return None.
        /// @throws None.
        auto make_choice_selector = [&](std::string title,
                                        std::string label,
                                        std::vector<std::string> values,
                                        std::vector<std::string> display_values,
                                        std::vector<std::string> descriptions,
                                        int &selected,
                                        std::string &row_text,
                                        std::function<void(int)> on_selected,
                                        Component &selector,
                                        std::function<bool()> enabled = {})
        {
            row_text = format_selector_row(
                label, display_values[static_cast<std::size_t>(selected)]);
            int *selected_index = &selected;
            std::string *display_text = &row_text;
            Component *selector_component = &selector;
            selector = Button(
                &row_text,
                [&, title = std::move(title), label = std::move(label),
                 values = std::move(values),
                 display_values = std::move(display_values),
                 descriptions = std::move(descriptions),
                 on_selected = std::move(on_selected), enabled = std::move(enabled),
                 selected_index, display_text, selector_component]
                {
                    if (enabled && !enabled())
                        return;
                    selection_modal_title = title;
                    selection_modal_entries.clear();
                    for (std::size_t index = 0;
                         index < display_values.size();
                         ++index)
                    {
                        selection_modal_entries.push_back(
                            display_values[index] + "  —  " + descriptions[index]);
                    }
                    selected_selection_modal_entry = *selected_index;
                    selection_modal_trigger = *selector_component;
                    /// @brief Applies the chosen value and returns focus to its selector row.
                    ///
                    /// @param choice_index Confirmed modal choice index.
                    /// @return None.
                    /// @throws None.
                    selection_modal_apply =
                        [&, label, values, display_values, on_selected,
                         selected_index, display_text](int choice_index)
                    {
                        if (choice_index < 0 ||
                            choice_index >= static_cast<int>(values.size()))
                            return;
                        *selected_index = choice_index;
                        if (on_selected)
                            on_selected(choice_index);
                        *display_text = format_selector_row(
                            label,
                            display_values[static_cast<std::size_t>(choice_index)]);
                        close_selection_modal();
                    };
                    show_selection_modal = true;
                    selection_modal_events->TakeFocus();
                },
                mc_selector_option());
        };

        std::string base_system_selector_text;
        std::string book_focus_selector_text;
        std::string init_system_selector_text;
        std::string mta_selector_text;
        std::string optimization_selector_text;
        std::string test_level_selector_text;
        std::string package_format_selector_text;
        std::string track_method_selector_text;
        std::string image_format_selector_text;
        std::string image_boot_selector_text;
        std::string custom_file = config.custom_file;
        Component base_system_selector;
        Component book_focus_selector;
        Component init_system_selector;
        Component mta_selector;
        Component optimization_preset_selector;
        Component test_level_selector;
        Component package_format_selector;
        Component track_method_selector;
        Component image_format_selector;
        Component image_boot_selector;
        bool updating_optimization_preset = false;
        std::function<void()> update_optimization_preset;
        /// @brief Locks the base-system choice whenever GLFS focus is selected.
        ///
        /// @return True when a base system can be selected independently.
        /// @throws None.
        const std::function<bool()> base_system_choice_enabled =
            [&] { return selected_book_focus != 2; };

        make_choice_selector(
            "SELECT BASE SYSTEM", "Base system",
            base_system_values, base_system_labels, base_system_descriptions,
            selected_base_system, base_system_selector_text,
            {}, base_system_selector,
            base_system_choice_enabled);
        /// @brief Forces the MLFS base whenever the user chooses the GLFS focus.
        ///
        /// @param selected Book-focus index confirmed in the modal.
        /// @return None.
        /// @throws None.
        make_choice_selector(
            "SELECT BOOK FOCUS", "Book focus",
            book_focus_values, book_focus_labels, book_focus_descriptions,
            selected_book_focus, book_focus_selector_text,
            [&](int selected)
            {
                if (selected == 2)
                {
                    selected_base_system = 1;
                    base_system_selector_text = format_selector_row(
                        "Base system", base_system_labels[1]);
                }
            },
            book_focus_selector);
        make_choice_selector(
            "SELECT INIT SYSTEM", "Init system",
            init_systems, init_systems, init_system_descriptions,
            selected_init_system, init_system_selector_text,
            {}, init_system_selector);
        auto name_input = Input(&distro_name, "Distribution name", mc_input_option());
        auto architecture_input = Input(&target_arch, "Target architecture", mc_input_option());
        auto custom_file_input = Input(
            &custom_file, "Optional custom_packages.toml", mc_input_option());
        auto jobs_input = Input(&jobs_text, "Jobs", mc_input_option());
        auto cache_dir_input = Input(
            &cache_dir, "Optional source cache directory", mc_input_option());
        auto source_cache_dir_input = Input(
            &source_cache_dir, "Optional local source cache dir", mc_input_option());
        PackageBrowserState browser(
            available_packages,
            config.selected_packages,
            config.include_recommended,
            config.include_optional,
            config.mta);
        int active_book = 0;
        /// @brief Refreshes dependency closure after a different MTA is selected.
        ///
        /// @param selected MTA choice index confirmed in the modal.
        /// @return None.
        /// @throws None.
        make_choice_selector(
            "SELECT MTA PROVIDER", "MTA (server-mail provider)",
            mta_values, mta_labels, mta_descriptions,
            selected_mta, mta_selector_text,
            [&](int selected)
            {
                browser.set_mta(
                    mta_values[static_cast<std::size_t>(selected)]);
            },
            mta_selector);

        InputOption search_opt;
        search_opt.transform = mc_input_option().transform;
        // The search filter is a single-line field; never let Return insert a newline.
        search_opt.multiline = false;
        search_opt.on_change = [&]
        {
            browser.set_search_query(browser.search_query);
        };
        auto search_box = Input(
            &browser.search_query,
            "Type to filter packages...",
            search_opt);

        Components package_pages;
        // Last rendered size of each book's list pane; used to size the
        // scroll window exactly instead of guessing the surrounding chrome.
        std::array<Box, 6> list_pane_boxes{};
        for (size_t book_index = 0; book_index < browser.package_trees.size(); ++book_index)
        {
            MenuOption menu_opt;
            menu_opt.focused_entry = &browser.selected_indexes[book_index];
            menu_opt.entries_option.transform = mc_menu_entry;
            menu_opt.on_enter = [&, book_index]
            {
                const int selected_index = browser.selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(browser.menu_entries[book_index].size()))
                    return;

                const PackageMenuEntry entry =
                    browser.menu_entries[book_index][static_cast<size_t>(selected_index)];
                if (entry.is_back)
                {
                    browser.navigate_up(book_index);
                    return;
                }
                else if (entry.is_submenu)
                {
                    browser.open_selected_folder(book_index);
                    return;
                }
                else if (entry.subpackage_index >= 0)
                {
                    browser.toggle_member(
                        available_packages[entry.package_index],
                        static_cast<std::size_t>(entry.subpackage_index));
                }
                else
                {
                    const auto &pkg = available_packages[entry.package_index];
                    browser.toggle_package(pkg);
                }
            };
            auto pkg_menu = Menu(
                &browser.display_labels[book_index],
                &browser.selected_indexes[book_index],
                menu_opt);
            auto pkg_menu_events = CatchEvent(pkg_menu, [&, book_index](Event event)
            {
                if (event != Event::Character(' '))
                    return false;
                const int selected_index = browser.selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(browser.menu_entries[book_index].size()))
                    return true;
                const PackageMenuEntry entry =
                    browser.menu_entries[book_index][static_cast<size_t>(selected_index)];
                if (entry.is_back)
                    return true;
                if (entry.is_submenu && entry.submenu != nullptr)
                {
                    // Space on a folder or grouped package toggles everything in it.
                    if (entry.submenu->is_group())
                        browser.toggle_package(
                            available_packages[entry.submenu->group_package_index]);
                    else
                        (void)browser.set_folder_selected(
                            book_index,
                            browser.folder_selection(entry.submenu).second !=
                                SelectionState::Full);
                    return true;
                }
                if (entry.subpackage_index >= 0)
                {
                    browser.toggle_member(
                        available_packages[entry.package_index],
                        static_cast<std::size_t>(entry.subpackage_index));
                    return true;
                }
                const auto &pkg = available_packages[entry.package_index];
                browser.toggle_package(pkg);
                return true;
            });
            auto page_content = Container::Vertical({pkg_menu_events});
            /// @brief Renders one book's package list and its optional package inspector pane.
            ///
            /// @return The package browser view for the captured book.
            /// @throws None.
            package_pages.push_back(Renderer(page_content, [&, book_index, pkg_menu_events]
                                             {
                const std::string breadcrumb = browser.breadcrumb(book_index);
                Element list_content;
                if (browser.display_labels[book_index].empty())
                {
                    const std::string empty_message =
                        browser.show_selected_only && browser.search_query.empty()
                            ? "No selected or implied packages in this book."
                            : browser.search_query.empty() && !browser.show_selected_only
                                  ? "No packages in this section."
                                  : "No packages match the search.";
                    list_content = vbox({
                        text(empty_message),
                        text("Use the book structure or search to find packages.") | dim});
                }
                else
                {
                    list_content = pkg_menu_events->Render() |
                                   vscroll_indicator | frame | flex |
                                   kMcPanelBackground;
                }

                // The pane height comes from the previous frame (reflect); before
                // the first frame, fall back to the fixed chrome around the list:
                // window frame (2), top bar (1), action row (1), hint row (1),
                // bottom separator (1), package-browser frame (2), book header (1).
                // The two scroll indicator rows are subtracted only when shown.
                const int entry_count =
                    static_cast<int>(browser.display_labels[book_index].size());
                const Box &pane_box = list_pane_boxes[book_index];
                const int measured_rows = pane_box.y_max - pane_box.y_min + 1;
                const int fitting_rows = measured_rows > 0
                    ? measured_rows
                    : std::max(1, Terminal::Size().dimy - 9);
                const bool list_overflows = entry_count > fitting_rows;
                const int visible_rows =
                    list_overflows ? std::max(1, fitting_rows - 2) : fitting_rows;
                // FTXUI's frame keeps the focused row centred (clamped at both
                // ends); mirror that so the scroll indicators match the view.
                const int window_start = std::clamp(
                    browser.selected_indexes[book_index] - (visible_rows - 1) / 2,
                    0,
                    std::max(0, entry_count - visible_rows));
                const bool has_entries_above = list_overflows && window_start > 0;
                const bool has_entries_below =
                    list_overflows && window_start + visible_rows < entry_count;
                if (list_overflows)
                {
                    list_content = vbox({
                        render_scroll_indicator(has_entries_above,
                                                "\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2\u25B2"),
                        list_content | flex,
                        render_scroll_indicator(has_entries_below,
                                                "\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC\u25BC")});
                }

                Element left_pane = vbox({list_content | flex}) |
                    reflect(list_pane_boxes[book_index]) |
                    flex | kMcPanelBackground;
                if (!info_pane_visible())
                    return left_pane | flex | kMcPanelBackground;

                // Inspector width: ~40% of the terminal, 36-72 columns; text
                // rows exclude the border (2) and the scroll bar (1).
                const int inspector_width =
                    std::clamp(Terminal::Size().dimx * 2 / 5, 36, 72);
                const int inspector_text_width = inspector_width - 3;
                const auto wrapped_text_inspector = [&](const std::string &line)
                {
                    return wrapped_text(line, inspector_text_width);
                };
                Elements inspector_lines;
                const int selected_index = browser.selected_indexes[book_index];
                if (selected_index < 0 ||
                    selected_index >= static_cast<int>(browser.menu_entries[book_index].size()))
                {
                    inspector_lines.push_back(
                        text("Select a folder or package to inspect.") | dim);
                }
                else
                {
                    const PackageMenuEntry &entry =
                        browser.menu_entries[book_index][static_cast<size_t>(selected_index)];
                    if (entry.is_back)
                    {
                        inspector_lines.push_back(text("Back to parent") |
                                                  color(Color::Yellow) | bold);
                        inspector_lines.push_back(wrapped_text_inspector(
                            "Current path: " + breadcrumb));
                        inspector_lines.push_back(
                            wrapped_text_inspector("Press Enter, Backspace, or Left to return to the parent."));
                    }
                    else if (entry.is_submenu && !entry.submenu->is_group())
                    {
                        const auto [subfolder_count, package_count] =
                            browser.folder_counts(entry.submenu);
                        const auto [selection_counts, selection_state] =
                            browser.folder_selection(entry.submenu);
                        inspector_lines.push_back(
                            text(entry.submenu->title) | color(Color::Yellow) | bold);
                        inspector_lines.push_back(text(
                            "Subfolders: " + std::to_string(subfolder_count)));
                        inspector_lines.push_back(text(
                            "Buildable packages: " + std::to_string(package_count)));
                        inspector_lines.push_back(
                            text("Selected: " + std::to_string(selection_counts.first) +
                                 " of " + std::to_string(selection_counts.second) +
                                 (selection_state == SelectionState::Full      ? "  [*] all"
                                  : selection_state == SelectionState::Partial ? "  [~] some"
                                                                               : "")) |
                            color(selection_state == SelectionState::None ? kMcLightCyan
                                                                          : Color::Yellow));
                        inspector_lines.push_back(wrapped_text_inspector(
                            "Enter/Right opens the folder; Space or a/n selects all or none."));
                    }
                    else if (entry.subpackage_index >= 0)
                    {
                        const auto member_lines = format_member_info_lines(
                            browser, available_packages[entry.package_index],
                            entry.package_index,
                            static_cast<std::size_t>(entry.subpackage_index));
                        for (std::size_t line = 0; line < member_lines.size(); ++line)
                        {
                            Element element = wrapped_text_inspector(member_lines[line]);
                            if (line == 0)
                                element = element | color(Color::Yellow) | bold;
                            inspector_lines.push_back(element);
                        }
                    }
                    else
                    {
                        const auto &pkg = available_packages[entry.package_index];
                        inspector_lines.push_back(
                            wrapped_text_inspector(PackageBrowserState::package_title(pkg)) |
                            color(Color::Yellow) | bold);
                        inspector_lines.push_back(wrapped_text_inspector("ID: " + pkg.node_id));
                        if (!browser.members_of(entry.package_index).empty())
                        {
                            inspector_lines.push_back(wrapped_text_inspector(
                                "Grouped package with " +
                                std::to_string(browser.members_of(entry.package_index).size()) +
                                " packages built in sequence. Enter/Right lists them; "
                                "Space selects or clears the whole group.") |
                                color(Color::CyanLight));
                        }
                        if (pkg.estimated_sbu > 0.0)
                        {
                            inspector_lines.push_back(text(
                                "Est. build time: " +
                                format_sbu_estimate(pkg.estimated_sbu) + " SBU"));
                        }
                        if (pkg.estimated_disk_mb > 0.0)
                        {
                            inspector_lines.push_back(text(
                                "Est. disk space: " +
                                format_disk_estimate(pkg.estimated_disk_mb)));
                        }
                        switch (pkg.context)
                        {
                        case core::ExecContext::HostCrossUser:
                            inspector_lines.push_back(text("Context: HostCrossUser"));
                            break;
                        case core::ExecContext::ChrootRoot:
                            inspector_lines.push_back(text("Context: ChrootRoot"));
                            break;
                        case core::ExecContext::ChrootUnprivileged:
                            inspector_lines.push_back(text("Context: ChrootUnprivileged"));
                            break;
                        }

                        if (pkg.book == core::BookSource::LFS ||
                            pkg.book == core::BookSource::MLFS)
                        {
                            inspector_lines.push_back(
                                text("[BASE] Included by profile") | bold);
                        }
                        else if (browser.package_selection(pkg) == SelectionState::Full)
                        {
                            inspector_lines.push_back(
                                text("[X] Explicitly selected") |
                                color(Color::Yellow) | bold);
                        }
                        else if (browser.package_selection(pkg) == SelectionState::Partial &&
                                 !browser.is_implied(pkg.node_id))
                        {
                            const auto &members = browser.members_of(entry.package_index);
                            const auto chosen = std::count_if(
                                members.begin(), members.end(),
                                [&](const core::GroupMember &member)
                                { return browser.is_member_selected(pkg, member); });
                            inspector_lines.push_back(
                                text("[~] Partially selected: " +
                                     std::to_string(chosen) + " of " +
                                     std::to_string(members.size()) + " packages") |
                                color(Color::Yellow) | bold);
                        }
                        else if (browser.is_implied(pkg.node_id))
                        {
                            const std::vector<std::string> parents =
                                browser.required_by_roots(pkg.node_id);
                            std::string parent_list;
                            for (const auto &parent : parents)
                            {
                                if (!parent_list.empty())
                                    parent_list += ", ";
                                parent_list += parent;
                            }
                            inspector_lines.push_back(wrapped_text_inspector(
                                "[DEP] Pulled in by: " +
                                (parent_list.empty() ? std::string("dependency closure")
                                                     : parent_list)) |
                                color(Color::CyanLight) | bold);
                        }
                        else
                        {
                            inspector_lines.push_back(text("Not selected") | dim);
                        }

                        /// @brief Adds a labeled direct-dependency group to the inspector.
                        ///
                        /// @param title Group heading.
                        /// @param dependencies Direct dependency references to display.
                        /// @return None.
                        /// @throws None.
                        auto append_dependency_group =
                            [&](std::string_view title,
                                const std::vector<std::string> &dependencies,
                                bool show_when_empty)
                        {
                            if (dependencies.empty() && !show_when_empty)
                                return;
                            inspector_lines.push_back(
                                text(std::string(title) + " (" +
                                     std::to_string(dependencies.size()) + "):") |
                                bold);
                            if (dependencies.empty())
                            {
                                inspector_lines.push_back(text("  (none)") | dim);
                                return;
                            }
                            for (const auto &dependency : dependencies)
                            {
                                const DependencyStatus status =
                                    classify_dependency(browser, dependency, pkg);
                                inspector_lines.push_back(
                                    hbox({text("  "),
                                          text(status.marker) | bold,
                                          wrapped_text(status.label, inspector_text_width - 6)}) |
                                    color(status.color));
                            }
                        };
                        append_dependency_group("Required", pkg.dependencies.required, true);
                        append_dependency_group("Recommended", pkg.dependencies.recommended, true);
                        append_dependency_group("Optional", pkg.dependencies.optional, false);
                        append_dependency_group(
                            "Runtime", pkg.dependencies.runtime_required, false);
                        append_dependency_group(
                            "Runtime (recommended)",
                            pkg.dependencies.runtime_recommended, false);

                        inspector_lines.push_back(text("Sources and patches:") | bold);
                        if (pkg.artifacts.empty())
                        {
                            inspector_lines.push_back(text("  (none)") | dim);
                        }
                        else
                        {
                            for (const auto &artifact : pkg.artifacts)
                            {
                                inspector_lines.push_back(wrapped_text_inspector(
                                    std::string(artifact.is_patch ? "  Patch: "
                                                                  : "  Source: ") +
                                    artifact.filename));
                            }
                        }
                    }
                }

                // Vertical scrolling (J/K, [ ]): the frame centres the focus
                // row, so focus the row half a view below the wanted top row.
                const std::string inspector_key =
                    std::to_string(book_index) + ":" + std::to_string(selected_index) +
                    ":" + browser.breadcrumb(book_index);
                if (inspector_key != inspector_scroll_key)
                {
                    inspector_scroll_key = inspector_key;
                    inspector_scroll = 0;
                }
                // The content height comes from its layout requirement: a
                // reflect() box inside the frame is clipped to the visible
                // area when rendered, so it cannot tell how much is hidden.
                Element inspector_content = vbox(std::move(inspector_lines));
                inspector_content->ComputeRequirement();
                const int content_rows = inspector_content->requirement().min_y;
                const int view_rows = inspector_view_box.y_max - inspector_view_box.y_min + 1;
                inspector_max_scroll = std::max(0, content_rows - std::max(1, view_rows));
                inspector_scroll = std::clamp(inspector_scroll, 0, inspector_max_scroll);
                const std::string scroll_label =
                    inspector_max_scroll > 0
                        ? " J/K " + std::to_string(inspector_scroll * 100 /
                                                   std::max(1, inspector_max_scroll)) + "% "
                        : std::string();
                Element info_pane = vbox({
                    hbox({text("PACKAGE INSPECTOR") | color(Color::Yellow) | bold,
                          filler(),
                          text(scroll_label) | color(Color::Black) | bgcolor(kMcCyan)}),
                    separator() | color(kMcBorder) | bgcolor(kMcBlue),
                    inspector_content |
                        focusPosition(0, inspector_scroll + std::max(0, view_rows - 1) / 2) |
                        vscroll_indicator | yframe | flex | reflect(inspector_view_box)}) |
                    borderStyled(LIGHT, kMcBorder) |
                    // ~40% of the width, but never cramped nor wastefully wide.
                    size(WIDTH, EQUAL, inspector_width) |
                    kMcPanelBackground;
                return hbox({left_pane, info_pane}) | flex | kMcPanelBackground; }));
        }

        int active_main_page = 0;
        int active_settings_page = 0;
        int last_settings_category = 0;
        Component settings_main_menu;
        Components settings_category_buttons;
        std::function<void()> focus_settings_main_menu;
        Component package_tabs;
        Component settings_pages;
        int focused_book = active_book;
        MenuOption book_tab_option = MenuOption::Horizontal();
        book_tab_option.focused_entry = &focused_book;
        book_tab_option.entries_option.transform = [&](const EntryState &state)
        {
            EntryState tab_state = state;
            tab_state.active = state.index == 6
                                   ? active_main_page == 1
                                   : state.index == active_book &&
                                         active_main_page == 0;
            return mc_book_tab(tab_state);
        };
        /// @brief Updates the visible page as a top navigation tab changes.
        ///
        /// @return None.
        /// @throws None.
        auto activate_top_tab = [&]
        {
            if (focused_book == 6)
            {
                last_settings_category = 0;
                active_main_page = 1;
                active_settings_page = 0;
            }
            else
            {
                active_book = focused_book;
                active_main_page = 0;
            }
        };
        book_tab_option.on_change = activate_top_tab;
        book_tab_option.on_enter = [&]
        {
            activate_top_tab();
            if (focused_book == 6 && settings_main_menu)
            {
                if (focus_settings_main_menu)
                    focus_settings_main_menu();
                else
                    settings_main_menu->TakeFocus();
            }
            else if (focused_book != 6 && package_tabs)
                package_tabs->TakeFocus();
        };
        std::vector<std::string> top_navigation_labels = browser.book_tab_labels;
        top_navigation_labels.push_back("7:SETTINGS");
        auto book_navigation = Menu(
            &top_navigation_labels, &focused_book, book_tab_option);
        package_tabs = Container::Tab(std::move(package_pages), &active_book);

        const std::vector<std::string> settings_category_labels = {
            "  Book & Distribution  --->",
            "  Dependencies  --->",
            "  Build Settings  --->",
            "  Build Layout & Sources  --->",
            "  Optimization  --->",
            "  System & Locale (Ch. 8-9)  --->",
            "  Kernel & Storage (Ch. 10)  --->",
            "  Disk Image  --->"};
        /// @brief Creates a settings category button that selects and focuses its submenu.
        ///
        /// @param label Visible category entry.
        /// @param page One-based settings page index.
        /// @return Focusable button component for the category.
        /// @throws None.
        auto make_settings_category_button = [&](std::string label, int page)
        {
            ButtonOption option = mc_selector_option();
            option.on_click = [&, page]
            {
                last_settings_category = page - 1;
                active_settings_page = page;
                active_main_page = 1;
                if (settings_pages)
                    settings_pages->TakeFocus();
            };
            return Button(label, option.on_click, option);
        };
        for (std::size_t category = 0;
             category < settings_category_labels.size();
             ++category)
        {
            settings_category_buttons.push_back(make_settings_category_button(
                settings_category_labels[category],
                static_cast<int>(category + 1)));
        }
        settings_main_menu = Container::Vertical(settings_category_buttons);
        /// @brief Focuses the first real category entry instead of a static heading.
        ///
        /// @return None.
        /// @throws None.
        focus_settings_main_menu = [&]
        {
            if (!settings_category_buttons.empty())
            {
                const int maximum_index =
                    static_cast<int>(settings_category_buttons.size()) - 1;
                const int category_index =
                    std::clamp(last_settings_category, 0, maximum_index);
                settings_category_buttons[
                    static_cast<std::size_t>(category_index)]->TakeFocus();
            }
            else if (settings_main_menu)
                settings_main_menu->TakeFocus();
        };

        auto hostname_input = Input(&hostname, "hostname", mc_input_option());
        auto timezone_input = Input(&timezone, "Region/City", mc_input_option());
        auto locale_input = Input(&locale, "C.UTF-8", mc_input_option());
        auto keymap_input = Input(&keymap, "us", mc_input_option());
        auto paper_size_input = Input(&paper_size, "A4 or letter", mc_input_option());
        auto network_device_input = Input(
            &network_device, "enp0s3 or eth0", mc_input_option());
        auto ip_address_input = Input(
            &ip_address, "192.168.1.10/24", mc_input_option());
        auto gateway_input = Input(
            &gateway, "192.168.1.1", mc_input_option());
        auto dns_server_input = Input(
            &dns_server, "1.1.1.1", mc_input_option());
        auto domain_name_input = Input(
            &domain_name, "localdomain", mc_input_option());
        auto kernel_config_input = Input(
            &kernel_config, "/path/to/.config", mc_input_option());
        auto root_device_input = Input(&root_device, "/dev/sda2", mc_input_option());
        auto root_fstype_input = Input(&root_fstype, "ext4", mc_input_option());
        auto recommended_option = mc_checkbox_option();
        /// @brief Rebuilds package rows after the recommendation setting changes.
        ///
        /// @return None.
        /// @throws None.
        recommended_option.on_change = [&] {
            browser.set_include_recommended(config.include_recommended);
        };
        auto toggle_rec = Checkbox(
            "Include Recommended Dependencies", &config.include_recommended,
            recommended_option);
        auto optional_option = mc_checkbox_option();
        /// @brief Rebuilds package rows after the optional-dependency setting changes.
        ///
        /// @return None.
        /// @throws None.
        optional_option.on_change = [&] {
            browser.set_include_optional(config.include_optional);
        };
        auto toggle_opt = Checkbox(
            "Include Optional Dependencies", &config.include_optional,
            optional_option);
        make_choice_selector(
            "SELECT PACKAGE TEST LEVEL", "Package test level",
            test_level_values, test_level_labels, test_level_descriptions,
            selected_test_level, test_level_selector_text,
            /// @brief Stores the canonical test-level value selected by the user.
            ///
            /// @param selected Test-level choice index.
            /// @return None.
            /// @throws None.
            [&](int selected)
            {
                config.test_level =
                    test_level_values[static_cast<std::size_t>(selected)];
            },
            test_level_selector);
        auto toggle_del_la_files = Checkbox(
            "Delete .la libtool files after chroot builds",
            &config.del_la_files,
            mc_checkbox_option());
        auto toggle_strip_binaries = Checkbox(
            "Strip debug symbols from binaries and libraries",
            &config.strip_binaries,
            mc_checkbox_option());
        auto toggle_save_temp_system = Checkbox(
            "Save temporary system snapshot after Chapter 7 setup",
            &config.save_temp_system,
            mc_checkbox_option());
        auto toggle_track_files = Checkbox(
            "Track installed files per package",
            &config.track_files,
            mc_checkbox_option());
        make_choice_selector(
            "SELECT BINARY PACKAGE FORMAT", "Binary package format",
            package_formats, package_formats, package_format_descriptions,
            selected_package_format, package_format_selector_text,
            /// @brief Stores the selected binary-package export format.
            ///
            /// @param selected Format choice index.
            /// @return None.
            /// @throws None.
            [&](int selected)
            {
                config.package_format =
                    package_formats[static_cast<std::size_t>(selected)];
            },
            package_format_selector);
        make_choice_selector(
            "SELECT FILE TRACKING METHOD", "File tracking method",
            track_methods, track_methods, track_method_descriptions,
            selected_track_method, track_method_selector_text,
            /// @brief Stores the selected installed-file tracking method.
            ///
            /// @param selected Method choice index.
            /// @return None.
            /// @throws None.
            [&](int selected)
            {
                config.track_method =
                    track_methods[static_cast<std::size_t>(selected)];
            },
            track_method_selector);
        auto track_method_visible = Maybe(
            track_method_selector, [&] { return config.track_files; });
        auto package_dir_input = Input(
            &config.package_dir, "./packages", mc_input_option());
        auto temp_system_output_input = Input(
            &config.temp_system_output, "./alfs-temp-system.tar.zst",
            mc_input_option());
        /// @brief Populates optimization inputs when a built-in preset is selected.
        ///
        /// @return None.
        /// @throws std::runtime_error If the preset is not supported.
        update_optimization_preset = [&]
        {
            if (selected_optimization_preset < 0 ||
                selected_optimization_preset >=
                    static_cast<int>(optimization_preset_values.size()) ||
                optimization_preset_values[static_cast<std::size_t>(
                    selected_optimization_preset)] == "custom")
                return;
            updating_optimization_preset = true;
            core::DistroConfig preset_config = config;
            preset_config.optimize_preset =
                optimization_preset_values[static_cast<std::size_t>(
                    selected_optimization_preset)];
            const core::OptimizationFlags flags =
                preset_config.effective_optimization_flags();
            optimization_cflags = flags.cflags;
            optimization_cxxflags = flags.cxxflags;
            optimization_ldflags = flags.ldflags;
            optimization_rustflags = flags.rustflags;
            updating_optimization_preset = false;
        };
        make_choice_selector(
            "SELECT OPTIMIZATION PRESET", "Optimization preset",
            optimization_preset_values, optimization_preset_labels,
            optimization_preset_descriptions,
            selected_optimization_preset, optimization_selector_text,
            /// @brief Reapplies built-in compiler flags after modal selection.
            ///
            /// @param selected Optimization preset index.
            /// @return None.
            /// @throws std::runtime_error If a preset cannot be resolved.
            [&](int)
            {
                if (update_optimization_preset)
                    update_optimization_preset();
            },
            optimization_preset_selector);
        InputOption optimization_input_option = mc_input_option();
        /// @brief Switches the preset selection to custom when a flag is edited.
        ///
        /// @return None.
        /// @throws None.
        optimization_input_option.on_change = [&]
        {
            if (!updating_optimization_preset)
            {
                selected_optimization_preset = 3;
                optimization_selector_text = format_selector_row(
                    "Optimization preset", optimization_preset_labels[3]);
            }
        };
        auto optimization_cflags_input = Input(
            &optimization_cflags, "-O3 -pipe -march=native",
            optimization_input_option);
        auto optimization_cxxflags_input = Input(
            &optimization_cxxflags, "-O3 -pipe -march=native",
            optimization_input_option);
        auto optimization_ldflags_input = Input(
            &optimization_ldflags, "-Wl,-O1,--as-needed",
            optimization_input_option);
        auto optimization_rustflags_input = Input(
            &optimization_rustflags, "-C target-cpu=native -C opt-level=3",
            optimization_input_option);

        auto render_input_row = [](std::string_view label, const Component &input)
        {
            using namespace ftxui;
            const bool focused = input->Focused();
            // Pad labels to one column so the inputs line up; narrow terminals
            // get a narrower label column.
            const std::size_t label_width = static_cast<std::size_t>(
                std::clamp(Terminal::Size().dimx / 4, 14, 26));
            std::string padded(label);
            if (padded.size() < label_width)
                padded.resize(label_width, ' ');
            Element label_element = text("  " + padded + " ") |
                                   color(focused ? Color::Black : Color::White) |
                                   bgcolor(focused ? kMcCyan : kMcBlue);
            Element input_element = input->Render() |
                                    color(focused ? Color::Yellow : Color::CyanLight) |
                                    bgcolor(focused ? kMcBlue : kMcInputRecessed);
            if (focused)
            {
                label_element |= bold;
                input_element |= bold;
            }
            return hbox({label_element, input_element | flex}) | xflex;
        };

        std::array<std::vector<std::string>, 8> settings_back_labels;
        for (auto &labels : settings_back_labels)
            labels.push_back("  [..] Back to settings menu");
        std::array<int, 8> settings_back_indexes = {};
        /// @brief Creates a submenu entry that returns to the Settings Main Menu.
        ///
        /// @param page_index Index of the settings page owning the back entry.
        /// @return A menu component for returning to the settings categories.
        /// @throws None.
        auto make_settings_back_menu = [&](size_t page_index)
        {
            MenuOption back_opt;
            back_opt.focused_entry = &settings_back_indexes[page_index];
            back_opt.entries_option.transform = mc_menu_entry;
            back_opt.on_enter = [&]
            {
                active_main_page = 1;
                active_settings_page = 0;
                focus_settings_main_menu();
            };
            return Menu(
                &settings_back_labels[page_index],
                &settings_back_indexes[page_index],
                back_opt);
        };
        Components settings_back_menus;
        for (size_t page_index = 0; page_index < settings_back_labels.size(); ++page_index)
            settings_back_menus.push_back(make_settings_back_menu(page_index));

        auto settings_main_page_content = Container::Vertical({settings_main_menu});
        /// @brief Renders the categorized Settings Main Menu with its breadcrumb.
        ///
        /// @return Scrollable settings category list.
        /// @throws None.
        auto settings_main_page = Renderer(settings_main_page_content, [&]
        {
            Elements categories = {
                text("  *** Book & Target ***") | color(Color::Yellow) | bold,
                settings_category_buttons[0]->Render(),
                settings_category_buttons[1]->Render(),
                text("  *** Build & Layout ***") | color(Color::Yellow) | bold,
                settings_category_buttons[2]->Render(),
                settings_category_buttons[3]->Render(),
                settings_category_buttons[4]->Render(),
                text("  *** System & Image ***") | color(Color::Yellow) | bold,
                settings_category_buttons[5]->Render(),
                settings_category_buttons[6]->Render(),
                settings_category_buttons[7]->Render()};
            Element body = vbox(std::move(categories)) |
                           vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings") | color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       text("Settings Main Menu") | color(Color::Cyan) | bold,
                       body,
                       text("Enter: open category  |  Esc: return to package browser") | dim}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto distribution_page_content = Container::Vertical({
            settings_back_menus[0], base_system_selector, book_focus_selector,
            init_system_selector, name_input, architecture_input, custom_file_input});
        /// @brief Renders profile, target, identity, and custom recipe settings.
        ///
        /// @return Scrollable Book & Distribution settings page.
        /// @throws None.
        auto distribution_page = Renderer(distribution_page_content, [&]
        {
            Elements rows = {
                settings_back_menus[0]->Render(),
                text("  *** Profile & Base ***") | color(Color::Yellow) | bold,
                base_system_selector->Render()};
            if (selected_book_focus == 2)
            {
                rows.push_back(
                    text("  GLFS requires MLFS; the base system is locked to MLFS.") |
                    color(Color::Yellow) | dim);
            }
            rows.push_back(book_focus_selector->Render());
            rows.push_back(init_system_selector->Render());
            rows.push_back(text("  *** Identity & Custom Recipes ***") |
                           color(Color::Yellow) | bold);
            rows.push_back(render_input_row("Distribution name:", name_input));
            rows.push_back(render_input_row("Target architecture:", architecture_input));
            rows.push_back(render_input_row("Custom packages TOML:", custom_file_input));
            Element body = vbox(std::move(rows)) |
                           vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> Book & Distribution") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto dependencies_page_content = Container::Vertical({
            settings_back_menus[1], toggle_rec, toggle_opt, mta_selector});
        /// @brief Renders dependency traversal and virtual-provider settings.
        ///
        /// @return Scrollable Dependencies settings page.
        /// @throws None.
        auto dependencies_page = Renderer(dependencies_page_content, [&]
        {
            Element body = vbox({
                       settings_back_menus[1]->Render(),
                       text("  *** Dependency Traversal ***") |
                           color(Color::Yellow) | bold,
                       toggle_rec->Render(), toggle_opt->Render(),
                       text("  *** Virtual Providers ***") |
                           color(Color::Yellow) | bold,
                       mta_selector->Render()}) |
                       vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> Dependencies") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto build_settings_page_content = Container::Vertical({
            settings_back_menus[2], jobs_input, test_level_selector,
            toggle_track_files, track_method_visible, toggle_del_la_files,
            toggle_strip_binaries, package_format_selector});
        /// @brief Renders package build, test, tracking, and packaging controls.
        ///
        /// @return Scrollable Build Settings page.
        /// @throws None.
        auto build_settings_page = Renderer(build_settings_page_content, [&]
        {
            Elements rows = {
                settings_back_menus[2]->Render(),
                text("  *** Compilation & Testing ***") |
                    color(Color::Yellow) | bold,
                render_input_row("Parallel jobs:", jobs_input),
                test_level_selector->Render(),
                text("  *** Post-Build & Packaging ***") |
                    color(Color::Yellow) | bold,
                toggle_track_files->Render()};
            if (config.track_files)
                rows.push_back(track_method_selector->Render());
            rows.push_back(toggle_del_la_files->Render());
            rows.push_back(toggle_strip_binaries->Render());
            rows.push_back(package_format_selector->Render());
            Element body = vbox(std::move(rows)) |
                           vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> Build Settings") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto package_dir_visible = Maybe(
            package_dir_input,
            [&] { return selected_package_format != 0; });
        auto temp_system_output_visible = Maybe(
            temp_system_output_input,
            [&] { return config.save_temp_system; });
        auto build_layout_page_content = Container::Vertical({
            settings_back_menus[3], cache_dir_input, source_cache_dir_input,
            toggle_save_temp_system, temp_system_output_visible,
            package_dir_visible});
        /// @brief Renders source caches, package output, and Chapter 7 snapshot paths.
        ///
        /// @return Scrollable Build Layout & Sources page.
        /// @throws None.
        auto build_layout_page = Renderer(build_layout_page_content, [&]
        {
            Elements rows = {
                settings_back_menus[3]->Render(),
                text("  *** Source Caches ***") | color(Color::Yellow) | bold,
                render_input_row("Source cache directory:", cache_dir_input),
                render_input_row("Prefetched source dir:", source_cache_dir_input),
                text("  *** Outputs & Snapshots ***") |
                    color(Color::Yellow) | bold,
                toggle_save_temp_system->Render()};
            if (config.save_temp_system)
            {
                rows.push_back(render_input_row(
                    "Temp system snapshot path:", temp_system_output_input));
            }
            if (selected_package_format != 0)
            {
                rows.push_back(render_input_row(
                    "Package output directory:", package_dir_input));
            }
            Element body = vbox(std::move(rows)) |
                           vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> Build Layout & Sources") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto optimization_cflags_visible = Maybe(
            optimization_cflags_input,
            [&] { return selected_optimization_preset == 3; });
        auto optimization_cxxflags_visible = Maybe(
            optimization_cxxflags_input,
            [&] { return selected_optimization_preset == 3; });
        auto optimization_ldflags_visible = Maybe(
            optimization_ldflags_input,
            [&] { return selected_optimization_preset == 3; });
        auto optimization_rustflags_visible = Maybe(
            optimization_rustflags_input,
            [&] { return selected_optimization_preset == 3; });
        auto optimization_page_content = Container::Vertical({
            settings_back_menus[4], optimization_preset_selector,
            optimization_cflags_visible, optimization_cxxflags_visible,
            optimization_ldflags_visible, optimization_rustflags_visible});
        /// @brief Renders the optimization preset and optional custom compiler flags.
        ///
        /// @return Scrollable Optimization settings page.
        /// @throws None.
        auto optimization_page = Renderer(optimization_page_content, [&]
        {
            Elements rows = {
                settings_back_menus[4]->Render(),
                text("  *** Compiler & Linker Optimization ***") |
                    color(Color::Yellow) | bold,
                optimization_preset_selector->Render()};
            if (selected_optimization_preset == 3)
            {
                rows.push_back(render_input_row("CFLAGS:", optimization_cflags_input));
                rows.push_back(render_input_row("CXXFLAGS:", optimization_cxxflags_input));
                rows.push_back(render_input_row("LDFLAGS:", optimization_ldflags_input));
                rows.push_back(render_input_row("RUSTFLAGS:", optimization_rustflags_input));
            }
            rows.push_back(text(
                "  Flags apply only to eligible chroot packages not in opt_blacklist.toml.") |
                dim);
            Element body = vbox(std::move(rows)) |
                           vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> Optimization") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto system_page_content = Container::Vertical({
            settings_back_menus[5], hostname_input, timezone_input, locale_input,
            keymap_input, paper_size_input, network_device_input, ip_address_input,
            gateway_input, dns_server_input, domain_name_input});
        /// @brief Renders locale and optional network override controls.
        ///
        /// @return Scrollable System & Locale settings page.
        /// @throws None.
        auto system_page = Renderer(system_page_content, [&]
        {
            Element body = vbox({
                       settings_back_menus[5]->Render(),
                       text("  *** Host & Locale ***") | color(Color::Yellow) | bold,
                       render_input_row("Hostname:", hostname_input),
                       render_input_row("Timezone:", timezone_input),
                       render_input_row("Locale:", locale_input),
                       render_input_row("Console keymap:", keymap_input),
                       render_input_row("Paper size:", paper_size_input),
                       text("  *** Network Overrides (systemd) ***") |
                           color(Color::Yellow) | bold,
                       render_input_row("Network device:", network_device_input),
                       render_input_row("IP address:", ip_address_input),
                       render_input_row("Gateway:", gateway_input),
                       render_input_row("DNS server:", dns_server_input),
                       render_input_row("Domain name:", domain_name_input)}) |
                       vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> System & Locale (Ch. 8-9)") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        auto kernel_page_content = Container::Vertical({
            settings_back_menus[6], kernel_config_input,
            root_device_input, root_fstype_input});
        /// @brief Renders kernel configuration status and root filesystem controls.
        ///
        /// @return Scrollable Kernel & Storage settings page.
        /// @throws None.
        auto kernel_page = Renderer(kernel_page_content, [&]
        {
            std::string kernel_status;
            bool kernel_config_valid = false;
            if (kernel_config.empty())
            {
                kernel_status = "No kernel .config specified; make defconfig will be used.";
            }
            else
            {
                std::error_code ec;
                kernel_config_valid =
                    std::filesystem::is_regular_file(kernel_config, ec) && !ec;
                if (kernel_config_valid)
                    kernel_status = "Kernel config file exists.";
                else
                    kernel_status = "Warning: kernel config file does not exist or is not a regular file.";
            }
            Element body = vbox({
                       settings_back_menus[6]->Render(),
                       text("  *** Kernel Configuration ***") |
                           color(Color::Yellow) | bold,
                       render_input_row("Kernel .config path:", kernel_config_input),
                       text("  " + kernel_status) |
                           (kernel_config.empty() || kernel_config_valid
                                ? color(Color::Green)
                                : color(Color::Red)),
                       text("  *** Root Filesystem ***") | color(Color::Yellow) | bold,
                       render_input_row("Root device:", root_device_input),
                       render_input_row("Root filesystem type:", root_fstype_input)}) |
                       vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                       text("(Top) -> Settings -> Kernel & Storage (Ch. 10)") |
                           color(Color::Yellow) | bold,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       body}) |
                   flex | kMcPanelBackground | kMcFrame;
        });

        std::string image_esp_size_text = std::to_string(config.image_esp_size_mb);
        auto image_output_input = Input(&image_output, "./alfs-disk.img", mc_input_option());
        auto image_size_input = Input(&image_size, "auto, 4G, 8192M", mc_input_option());
        auto image_esp_size_input = Input(&image_esp_size_text, "256", mc_input_option());
        auto image_cmdline_input = Input(&image_kernel_cmdline, "rw quiet", mc_input_option());
        make_choice_selector(
            "SELECT IMAGE FORMAT", "Image format",
            image_formats, image_formats, image_format_descriptions,
            image_format_index, image_format_selector_text,
            {}, image_format_selector);
        make_choice_selector(
            "SELECT BOOT MODE", "Boot mode",
            image_boot_modes, image_boot_modes, image_boot_descriptions,
            image_boot_mode_index, image_boot_selector_text,
            {}, image_boot_selector);
        auto image_initramfs_checkbox = Checkbox(
            "Generate initramfs if missing", &image_generate_initramfs,
            mc_checkbox_option());
        auto image_page_content = Container::Vertical({
            settings_back_menus[7], image_output_input,
            image_format_selector, image_size_input, image_boot_selector,
            image_esp_size_input, image_initramfs_checkbox,
            image_cmdline_input});
        /// @brief Renders output, boot, partition, and initramfs image settings.
        ///
        /// @return Scrollable Disk Image settings page.
        /// @throws None.
        auto image_page = Renderer(image_page_content, [&]
        {
            Element body = vbox({
                settings_back_menus[7]->Render(),
                text("  *** Output & Format ***") | color(Color::Yellow) | bold,
                render_input_row("Output path:", image_output_input),
                image_format_selector->Render(),
                render_input_row("Disk size:", image_size_input),
                text("  *** Boot & Partitions ***") | color(Color::Yellow) | bold,
                image_boot_selector->Render(),
                render_input_row("ESP size (MiB):", image_esp_size_input),
                image_initramfs_checkbox->Render(),
                render_input_row("Kernel cmdline:", image_cmdline_input)}) |
                vscroll_indicator | frame | flex | kMcPanelBackground;
            return vbox({
                text("(Top) -> Settings -> Disk Image") |
                    color(Color::Yellow) | bold,
                separator() | color(kMcBorder) | bgcolor(kMcBlue),
                body}) | flex | kMcPanelBackground | kMcFrame;
        });
        settings_pages = Container::Tab(
            {settings_main_page, distribution_page, dependencies_page,
             build_settings_page, build_layout_page, optimization_page,
             system_page, kernel_page, image_page},
            &active_settings_page);

        auto package_browser_content = Container::Vertical({package_tabs});
        auto package_browser = Renderer(package_browser_content, [&]
                                        {
            const std::size_t book_index = static_cast<std::size_t>(active_book);
            Elements header_rows = {
                text(" Book: " + book_display_name(active_book)) |
                    color(Color::Yellow) | bold};
            const std::string breadcrumb = browser.breadcrumb(book_index);
            if (!breadcrumb.empty())
            {
                header_rows.push_back(
                    text("  " + breadcrumb) | color(Color::Yellow));
            }
            if (!show_search_modal && !browser.search_query.empty())
            {
                header_rows.push_back(
                    text("  [Filter: \"" + browser.search_query +
                         "\" - Esc/Backspace to clear]") |
                    bgcolor(kMcActiveTab) | color(Color::White) | bold);
            }
            header_rows.push_back(filler());
            return vbox({
                       hbox(std::move(header_rows)) | xflex | kMcPanelBackground,
                       package_tabs->Render() | flex | kMcPanelBackground}) |
                   flex | kMcPanelBackground | kMcFrame; });
        auto main_pages = Container::Tab(
            {package_browser, settings_pages},
            &active_main_page);

        const Components text_inputs = {
            name_input, architecture_input, custom_file_input, jobs_input,
            cache_dir_input, source_cache_dir_input, package_dir_input,
            optimization_cflags_input,
            optimization_cxxflags_input, optimization_ldflags_input,
            optimization_rustflags_input,
            temp_system_output_input,
            hostname_input, timezone_input, locale_input, keymap_input,
            paper_size_input, kernel_config_input, root_device_input,
            root_fstype_input, network_device_input, ip_address_input,
            gateway_input, dns_server_input, domain_name_input,
            image_output_input, image_size_input, image_esp_size_input, image_cmdline_input};
        auto text_input_focused = [&]
        {
            return std::any_of(
                text_inputs.begin(), text_inputs.end(),
                [](const Component &input) { return input->Focused(); });
        };

        /// @brief Validates and copies the edited UI values into the configuration.
        ///
        /// @return True when the current settings are valid and saved in memory.
        /// @throws None.
        auto save_configuration = [&]
        {
            if (config.test_level != "none" && config.test_level != "critical" &&
                config.test_level != "all")
            {
                config_error =
                    "Package test level must be none, critical, or all.";
                return false;
            }
            config.run_tests = config.test_level != "none";
            if (config.temp_system_output.empty())
            {
                config_error = "Temporary system snapshot path must not be empty.";
                return false;
            }
            std::uint64_t parsed_esp_size = 0;
            const auto esp_parse = std::from_chars(image_esp_size_text.data(),
                image_esp_size_text.data() + image_esp_size_text.size(), parsed_esp_size);
            if (esp_parse.ec != std::errc{} || esp_parse.ptr != image_esp_size_text.data() + image_esp_size_text.size() || parsed_esp_size < 33)
            {
                config_error = "ESP size must be a whole number of at least 33 MiB (FAT32 minimum).";
                return false;
            }
            if (image_format_index < 0 || image_format_index >= static_cast<int>(image_formats.size()) ||
                image_boot_mode_index < 0 || image_boot_mode_index >= static_cast<int>(image_boot_modes.size()))
            {
                config_error = "Disk image format or boot mode selection is invalid.";
                return false;
            }
            if (image_kernel_cmdline.find_first_of("\r\n") != std::string::npos || image_kernel_cmdline.find('\0') != std::string::npos)
            {
                config_error = "Kernel command line must not contain newline or NUL characters.";
                return false;
            }
            if (image_output.empty() || image_size.empty())
            {
                config_error = "Disk image output path and size must not be empty.";
                return false;
            }
            if (paper_size != "A4" && paper_size != "letter")
            {
                config_error = "Paper size must be either A4 or letter.";
                return false;
            }
            if (config.package_format != "none" &&
                config.package_format != "tar.zst" &&
                config.package_format != "deb" &&
                config.package_format != "pacman")
            {
                config_error =
                    "Package format must be none, tar.zst, deb, or pacman.";
                return false;
            }
            if (std::find(track_methods.begin(), track_methods.end(), config.track_method) ==
                track_methods.end())
            {
                config_error = "File tracking method must be auto, overlay, or snapshot.";
                return false;
            }
            if (config.package_format != "none" && !config.track_files)
            {
                config_error =
                    "Binary package export requires 'Track installed files per package' to be enabled.";
                return false;
            }
            if (selected_mta < 0 ||
                selected_mta >= static_cast<int>(mta_values.size()))
            {
                config_error = "MTA selection is invalid.";
                return false;
            }
            if (selected_optimization_preset < 0 ||
                selected_optimization_preset >=
                    static_cast<int>(optimization_preset_values.size()))
            {
                config_error = "Optimization preset selection is invalid.";
                return false;
            }
            const std::array<std::string_view, 4> optimization_values = {
                optimization_cflags, optimization_cxxflags,
                optimization_ldflags, optimization_rustflags};
            if (std::any_of(
                    optimization_values.begin(), optimization_values.end(),
                    [](std::string_view value)
                    {
                        return value.find_first_of("\r\n") !=
                                   std::string_view::npos ||
                               value.find('\0') != std::string_view::npos;
                    }))
            {
                config_error =
                    "Optimization flags must not contain newline or NUL characters.";
                return false;
            }
            int jobs = 0;
            const auto parsed_jobs = std::from_chars(
                jobs_text.data(), jobs_text.data() + jobs_text.size(), jobs);
            if (parsed_jobs.ec != std::errc{} ||
                parsed_jobs.ptr != jobs_text.data() + jobs_text.size() ||
                jobs < 1)
            {
                config_error = "Jobs must be a positive whole number.";
                return false;
            }
            config.name = distro_name;
            config.target_arch = target_arch;
            config.custom_file = custom_file;
            config.jobs = jobs;
            config.cache_dir = cache_dir;
            config.source_cache_dir = source_cache_dir;
            config.image_output = image_output;
            config.image_format = image_formats[static_cast<std::size_t>(image_format_index)];
            config.image_boot_mode = image_boot_modes[static_cast<std::size_t>(image_boot_mode_index)];
            config.image_size = image_size;
            config.image_esp_size_mb = parsed_esp_size;
            config.image_generate_initramfs = image_generate_initramfs;
            config.image_kernel_cmdline = image_kernel_cmdline;
            config.optimize_preset = optimization_preset_values[
                static_cast<std::size_t>(selected_optimization_preset)];
            config.cflags = optimization_cflags;
            config.cxxflags = optimization_cxxflags;
            config.ldflags = optimization_ldflags;
            config.rustflags = optimization_rustflags;
            config.mta = mta_values[static_cast<std::size_t>(selected_mta)];
            config.hostname = hostname;
            config.timezone = timezone;
            config.locale = locale;
            config.keymap = keymap;
            config.paper_size = paper_size;
            config.kernel_config = kernel_config;
            config.root_device = root_device;
            config.root_fstype = root_fstype;
            config.network_device = network_device;
            config.ip_address = ip_address;
            config.gateway = gateway;
            config.dns_server = dns_server;
            config.domain_name = domain_name;
            config.network_device_configured = true;
            config.ip_address_configured = true;
            config.gateway_configured = true;
            config.dns_server_configured = true;
            config.domain_name_configured = true;
            config.init_system = init_systems[static_cast<size_t>(selected_init_system)];
            config.profile = compose_profile(
                base_system_values[static_cast<std::size_t>(selected_base_system)],
                book_focus_values[static_cast<std::size_t>(selected_book_focus)]);
            config.selected_packages.assign(
                browser.selected_set.begin(), browser.selected_set.end());
            std::sort(config.selected_packages.begin(), config.selected_packages.end());
            config_error.clear();
            saved = true;
            return true;
        };
        auto save_and_exit = [&]
        {
            if (save_configuration())
                screen.ExitLoopClosure()();
        };
        auto cancel_and_exit = [&]
        {
            saved = false;
            screen.ExitLoopClosure()();
        };

        std::string save_button_label = "Save & Exit [F10]";
        std::string quit_button_label = "Cancel [Esc]";
        auto btn_save = Button(
            &save_button_label, save_and_exit, mc_action_button_option());

        auto btn_quit = Button(
            &quit_button_label, cancel_and_exit, mc_action_button_option());

        auto layout = Container::Vertical({
            book_navigation,
            main_pages,
            Maybe(search_box, &show_search_modal),
            Maybe(selection_modal_events, &show_selection_modal),
            Container::Horizontal({btn_save, btn_quit})});

        /// @brief Renders the full-height package browser, settings pages, and modal overlays.
        ///
        /// @return Complete configurator screen.
        /// @throws None.
        /// @brief Builds the status-bar summary, shortened to fit the terminal width.
        ///
        /// @param width Current terminal width in columns.
        /// @return Profile, selection counts, and SBU/disk totals in the longest
        ///         form that leaves room for the action buttons.
        /// @throws None.
        const auto status_summary = [&](int width) -> std::string
        {
            const std::string profile = compose_profile(
                base_system_values[static_cast<std::size_t>(selected_base_system)],
                book_focus_values[static_cast<std::size_t>(selected_book_focus)]);
            const std::string description =
                std::string(selected_base_system == 0 ? "LFS" : "MLFS") + " + " +
                (selected_book_focus == 0   ? "Base Only"
                 : selected_book_focus == 1 ? "BLFS"
                 : selected_book_focus == 2 ? "GLFS"
                                            : "SLFS");
            const std::string selected = std::to_string(browser.selected_set.size());
            const std::string dependencies = std::to_string(std::count_if(
                browser.implied_set.begin(), browser.implied_set.end(),
                [](const std::string &node_id)
                { return !node_id.starts_with("lfs:") && !node_id.starts_with("mlfs:"); }));
            const std::string sbu = format_sbu_estimate(browser.selected_estimated_sbu());
            const std::string disk = format_disk_estimate(browser.selected_estimated_disk_mb());
            const std::vector<std::string> variants = {
                "Profile: " + profile + " (" + description + ") | " + selected +
                    " selected + " + dependencies + " deps | ~" + sbu + " SBU, " +
                    disk + " disk",
                profile + " | " + selected + " sel + " + dependencies + " deps | ~" +
                    sbu + " SBU, " + disk,
                selected + "+" + dependencies + " pkgs | ~" + sbu + " SBU",
                selected + "+" + dependencies + " pkgs"};
            // Roughly 34 columns are taken by the two buttons and spacing.
            const std::size_t room = static_cast<std::size_t>(std::max(0, width - 34));
            for (const std::string &variant : variants)
            {
                if (variant.size() <= room)
                    return variant;
            }
            return variants.back();
        };

        auto renderer = Renderer(layout, [&]
                                 {
            for (std::size_t book_index = 0;
                 book_index < browser.book_tab_labels.size();
                 ++book_index)
            {
                top_navigation_labels[book_index] =
                    browser.book_tab_labels[book_index];
            }
            const auto screen_size = Terminal::Size();
            const bool compact = screen_size.dimx < 100;
            const bool narrow = screen_size.dimx < 80;
            save_button_label = narrow ? "Save [F10]" : "Save & Exit [F10]";
            quit_button_label = narrow ? "Quit [Esc]" : "Cancel [Esc]";
            if (screen_size.dimx < 60 || screen_size.dimy < 16)
            {
                return vbox({
                           filler(),
                           text("Terminal too small") | bold | color(Color::Yellow) | hcenter,
                           text(std::to_string(screen_size.dimx) + "x" +
                                std::to_string(screen_size.dimy) +
                                " (needs at least 60x16)") | hcenter,
                           text(show_quit_confirm
                                    ? "Quit without saving? Y discard, S save, N keep editing"
                                    : "Enlarge the window, or press F10 to save / Esc to quit.") |
                               dim | hcenter,
                           filler()}) |
                       flex | color(Color::White) | kMcPanelBackground;
            }
            Element header =
                hbox({
                    compact ? emptyElement()
                            : text(" ALFS-NEXT ") |
                                  bgcolor(kMcCyan) | color(Color::Black) | bold,
                    compact ? emptyElement() : text(" "),
                    book_navigation->Render() | flex}) |
                bgcolor(kMcCyan) | xflex;
            // The error banner takes a row only while there is an error, and the
            // page frame directly below the cyan top bar needs no extra
            // separator, so the package list gets the full height.
            Element error_banner = config_error.empty()
                ? emptyElement()
                : hbox({text(" " + config_error + " "), filler()}) |
                      bgcolor(Color::Red) | color(Color::White) | bold | xflex;
            Element base_ui = vbox({
                       header,
                       error_banner,
                       main_pages->Render() | flex | kMcPanelBackground,
                       separator() | color(kMcBorder) | bgcolor(kMcBlue),
                       hbox({btn_save->Render(),
                             text("  "),
                             btn_quit->Render(),
                             filler(),
                             text(status_summary(screen_size.dimx) + "  ")}) |
                           kMcPanelBackground | xflex,
                       render_key_hints(
                           active_main_page == 0
                               ? std::vector<std::pair<std::string, std::string>>{
                                     {"Space", "Toggle"}, {"Enter", "Open"},
                                     {"/", "Search"}, {"?", "Details"},
                                     {"i", "Inspector"}, {"J/K", "Scroll inspector"},
                                     {"s", "Selected only"},
                                     {"a/n", "All/None"}, {"g", "Go to folder"},
                                     {"1-6", "Books"}, {"7", "Settings"},
                                     {"F10", "Save"}, {"Esc", "Back/Quit"}}
                               : std::vector<std::pair<std::string, std::string>>{
                                     {"Up/Down", "Move"}, {"Enter", "Select/Edit"},
                                     {"Space", "Toggle"}, {"Esc", "Back"},
                                     {"1-6", "Books"}, {"F10", "Save"}})}) |
                   flex | color(Color::White) | kMcPanelBackground | kMcFrame;
            if (show_quit_confirm)
            {
                Element quit_modal =
                    vbox({
                        hbox({text(" QUIT WITHOUT SAVING? ") |
                                  bgcolor(Color::Red) | color(Color::White) | bold,
                              filler()}),
                        separator() | color(kMcBorder) | bgcolor(kMcBlue),
                        paragraph(" Changes to the package selection and settings "
                                  "made in this session will be lost.") |
                            color(kMcLightCyan),
                        text(""),
                        hbox({text(" "),
                              text(" Y ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                              text(" Discard  "),
                              text(" S ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                              text(" Save & exit  "),
                              text(" N ") | bgcolor(kMcCyan) | color(Color::Black) | bold,
                              text(" Keep editing ")})}) |
                    borderStyled(LIGHT, kMcBorder) | bgcolor(kMcBlue) |
                    size(WIDTH, LESS_THAN, 64) | center;
                return dbox({base_ui, quit_modal | clear_under}) | flex;
            }
            if (show_search_modal)
            {
                const auto terminal_size = Terminal::Size();
                const std::size_t match_count =
                    browser.display_labels[static_cast<std::size_t>(active_book)].size();
                const std::string match_label =
                    std::to_string(match_count) +
                    (match_count == 1 ? " match" : " matches");
                Element search_modal =
                    vbox({
                        hbox({
                            text(" SEARCH PACKAGES ") |
                                bgcolor(kMcCyan) | color(Color::Black) | bold,
                            filler()}),
                        separator() | color(kMcBorder) | bgcolor(kMcBlue),
                        hbox({
                            text(" Filter: ") | color(Color::White),
                            search_box->Render() | flex}) |
                            kMcPanelBackground,
                        text(" " + match_label + " in " +
                             book_display_name(active_book)) |
                            color(Color::CyanLight),
                        separator() | color(kMcBorder) | bgcolor(kMcBlue),
                        text(" Enter Apply  |  Esc Clear & Close ") |
                            color(Color::Yellow)}) |
                    borderStyled(LIGHT, kMcBorder) |
                    bgcolor(kMcBlue) |
                    size(WIDTH, EQUAL,
                         std::max(30, std::min(40, terminal_size.dimx - 8))) |
                    size(HEIGHT, LESS_THAN, 8);
                // Dock the dialog at the top-right corner (over the inspector
                // header) so it never hides the result list on the left.
                Element search_overlay = vbox({
                    text(""),
                    text(""),
                    hbox({filler(), search_modal | clear_under, text("  ")}),
                    filler()});
                return dbox({base_ui, search_overlay}) | flex;
            }
            if (show_selection_modal)
            {
                const auto terminal_size = Terminal::Size();
                Element selection_modal =
                    vbox({
                        hbox({
                            text(" " + selection_modal_title + " ") |
                                bgcolor(kMcCyan) | color(Color::Black) | bold,
                            filler()}),
                        separator() | color(kMcBorder) | bgcolor(kMcBlue),
                        selection_modal_events->Render() |
                            vscroll_indicator | frame | flex,
                        separator() | color(kMcBorder) | bgcolor(kMcBlue),
                        text(" Enter Select  |  Esc / q Cancel ") |
                            color(Color::Yellow)}) |
                    borderStyled(LIGHT, kMcBorder) |
                    bgcolor(kMcBlue) |
                    size(WIDTH, LESS_THAN,
                         std::max(28, terminal_size.dimx - 6)) |
                    size(HEIGHT, LESS_THAN,
                         std::max(9, terminal_size.dimy - 4)) |
                    center;
                return dbox({base_ui, selection_modal | clear_under}) | flex;
            }
            if (!show_symbol_info)
                return base_ui;

            // The details view always uses the whole screen (one column of
            // margin); its text is wrapped to the width, so it never needs
            // horizontal scrolling.
            const auto terminal_size = Terminal::Size();
            const int modal_width = std::max(20, terminal_size.dimx - 2);
            const int modal_height = std::max(8, terminal_size.dimy - 2);
            std::vector<std::string> rows;
            for (const std::string &line : symbol_info_lines)
            {
                for (std::string &row : wrap_text_rows(line, modal_width - 3))
                    rows.push_back(std::move(row));
            }
            symbol_info_row_count = rows.size();
            // Border (2), title (1), two separators (2), footer (1).
            const std::size_t visible_line_count =
                static_cast<std::size_t>(std::max(1, modal_height - 6));
            const std::size_t maximum_scroll =
                rows.size() > visible_line_count ? rows.size() - visible_line_count : 0;
            symbol_info_scroll = std::min(symbol_info_scroll, maximum_scroll);
            Elements visible_lines;
            const std::size_t visible_end =
                std::min(rows.size(), symbol_info_scroll + visible_line_count);
            for (std::size_t line_index = symbol_info_scroll; line_index < visible_end;
                 ++line_index)
            {
                Element row = text(rows[line_index]) | color(kMcLightCyan);
                if (line_index == 0)
                    row = row | color(Color::Yellow) | bold;
                visible_lines.push_back(row);
            }
            const std::string scroll_hint =
                maximum_scroll == 0
                    ? "All " + std::to_string(rows.size()) + " lines"
                    : std::to_string(symbol_info_scroll + 1) + "-" +
                          std::to_string(visible_end) + " / " + std::to_string(rows.size());
            Element symbol_info_modal =
                vbox({
                    hbox({
                        text(" PACKAGE DETAILS ") |
                            bgcolor(kMcCyan) | color(Color::Black) | bold,
                        filler(),
                        text(" Esc / q / ? Close ") |
                            bgcolor(kMcCyan) | color(Color::Black)}),
                    separator() | color(kMcBorder) | bgcolor(kMcBlue),
                    vbox(std::move(visible_lines)) | flex,
                    separator() | color(kMcBorder) | bgcolor(kMcBlue),
                    hbox({text(" Up/Down j/k Line  PgUp/PgDn Space Page  Home/End ") |
                              color(Color::Yellow),
                          filler(),
                          text(" " + scroll_hint + " ") | color(Color::Yellow)})}) |
                borderStyled(LIGHT, kMcBorder) |
                bgcolor(kMcBlue) |
                size(WIDTH, EQUAL, modal_width) |
                size(HEIGHT, EQUAL, modal_height) |
                center;
            return dbox({base_ui, symbol_info_modal | clear_under}) | flex; });

        /// @brief Handles global configurator shortcuts before forwarding other events.
        ///
        /// @param event Keyboard or terminal event received by the configurator.
        /// @return True when the event is consumed by a global shortcut.
        /// @throws None.
        auto interactive = CatchEvent(renderer, [&](Event event)
                                      {
            if (show_quit_confirm)
            {
                if (event == Event::Character('y') || event == Event::Character('Y'))
                {
                    show_quit_confirm = false;
                    cancel_and_exit();
                }
                else if (event == Event::Character('s') ||
                         event == Event::Character('S') || event == Event::F10 ||
                         event == Event::Return)
                {
                    show_quit_confirm = false;
                    save_and_exit();
                }
                else if (event == Event::Character('n') ||
                         event == Event::Character('N') ||
                         event == Event::Escape || event == Event::Character('q'))
                {
                    show_quit_confirm = false;
                }
                return true;
            }
            if (show_selection_modal)
            {
                if (event == Event::Escape || event == Event::Character('q'))
                {
                    close_selection_modal();
                    return true;
                }
                if (event == Event::Character(' '))
                {
                    const std::function<void(int)> apply = selection_modal_apply;
                    if (apply)
                        apply(selected_selection_modal_entry);
                    return true;
                }
                return false;
            }
            if (show_search_modal)
            {
                if (event == Event::Escape)
                {
                    browser.clear_search();
                    show_search_modal = false;
                    package_tabs->TakeFocus();
                    return true;
                }
                if (event == Event::Return || event == Event::ArrowDown)
                {
                    show_search_modal = false;
                    browser.selected_indexes[static_cast<std::size_t>(active_book)] = 0;
                    package_tabs->TakeFocus();
                    return true;
                }
                if (event == Event::Tab || event == Event::TabReverse)
                    return true;
                return false;
            }
            if (show_symbol_info)
            {
                if (event == Event::Escape ||
                    event == Event::Character('q') ||
                    event == Event::Character('?'))
                {
                    show_symbol_info = false;
                    return true;
                }

                const std::size_t page = static_cast<std::size_t>(
                    std::max(1, std::max(8, Terminal::Size().dimy - 2) - 6));
                const std::size_t maximum_scroll =
                    symbol_info_row_count > page ? symbol_info_row_count - page : 0;
                if (event == Event::ArrowDown || event == Event::Character('j'))
                    symbol_info_scroll = std::min(symbol_info_scroll + 1, maximum_scroll);
                else if (event == Event::ArrowUp || event == Event::Character('k'))
                    symbol_info_scroll -= symbol_info_scroll > 0 ? 1 : 0;
                else if (event == Event::PageDown || event == Event::Character(' '))
                    symbol_info_scroll = std::min(symbol_info_scroll + page, maximum_scroll);
                else if (event == Event::PageUp)
                    symbol_info_scroll -= std::min(symbol_info_scroll, page);
                else if (event == Event::Home || event == Event::Character('g'))
                    symbol_info_scroll = 0;
                else if (event == Event::End || event == Event::Character('G'))
                    symbol_info_scroll = maximum_scroll;
                return true;
            }
            if (event == Event::F10)
            {
                save_and_exit();
                return true;
            }
            if (active_main_page == 1)
            {
                if ((event == Event::Escape || event == Event::Backspace) &&
                    !text_input_focused())
                {
                    if (active_settings_page > 0)
                    {
                        active_settings_page = 0;
                        focus_settings_main_menu();
                    }
                    else
                    {
                        active_main_page = 0;
                        focused_book = active_book;
                        package_tabs->TakeFocus();
                    }
                    return true;
                }
                if (event == Event::Escape || event == Event::Backspace)
                    return false;
            }
            if (event == Event::Escape)
            {
                if (!browser.search_query.empty())
                {
                    browser.clear_search();
                }
                else if (browser.show_selected_only)
                {
                    browser.show_selected_only = false;
                    browser.rebuild_lists();
                }
                else if (!browser.navigation_stacks[static_cast<size_t>(active_book)].empty())
                    browser.navigate_up(static_cast<size_t>(active_book));
                else
                    show_quit_confirm = true; // never discard work on a stray Esc
                return true;
            }
            if (active_main_page == 0 && !text_input_focused() &&
                event == Event::Backspace && !browser.search_query.empty())
            {
                browser.clear_search();
                return true;
            }
            if (event == Event::Backspace && !text_input_focused() &&
                active_main_page == 0 && browser.search_query.empty() &&
                !browser.navigation_stacks[static_cast<size_t>(active_book)].empty())
            {
                browser.navigate_up(static_cast<size_t>(active_book));
                return true;
            }
            if (event == Event::Backspace && !text_input_focused() &&
                active_main_page == 0 && browser.search_query.empty() &&
                browser.navigation_stacks[static_cast<size_t>(active_book)].empty() &&
                browser.show_selected_only)
            {
                browser.show_selected_only = false;
                browser.rebuild_lists();
                return true;
            }

            int requested_tab = -1;
            if (event == Event::F1) requested_tab = 0;
            else if (event == Event::F2) requested_tab = 1;
            else if (event == Event::F3) requested_tab = 2;
            else if (event == Event::F4) requested_tab = 3;
            else if (event == Event::F5) requested_tab = 4;
            else if (event == Event::F6) requested_tab = 5;
            else if (event == Event::F7) requested_tab = 6;
            else if (!text_input_focused() && event == Event::Character('7'))
                requested_tab = 6;
            else if (!text_input_focused())
            {
                if (event == Event::Character('1')) requested_tab = 0;
                else if (event == Event::Character('2')) requested_tab = 1;
                else if (event == Event::Character('3')) requested_tab = 2;
                else if (event == Event::Character('4')) requested_tab = 3;
                else if (event == Event::Character('5')) requested_tab = 4;
                else if (event == Event::Character('6')) requested_tab = 5;
            }

            if (requested_tab >= 0)
            {
                focused_book = requested_tab;
                if (requested_tab == 6)
                {
                    last_settings_category = 0;
                    active_main_page = 1;
                    active_settings_page = 0;
                    focus_settings_main_menu();
                }
                else
                {
                    active_book = requested_tab;
                    active_main_page = 0;
                    package_tabs->TakeFocus();
                }
                return true;
            }
            if (event == Event::Character('/') && !text_input_focused())
            {
                focused_book = active_book;
                active_main_page = 0;
                show_search_modal = true;
                search_box->TakeFocus();
                return true;
            }
            if (active_main_page == 0 && !text_input_focused() &&
                event == Event::Character('?'))
            {
                const std::size_t book_index =
                    static_cast<std::size_t>(active_book);
                const int selected_index =
                    browser.selected_indexes[book_index];
                if (selected_index >= 0 &&
                    selected_index <
                        static_cast<int>(browser.menu_entries[book_index].size()))
                {
                    const PackageMenuEntry &entry =
                        browser.menu_entries[book_index][
                            static_cast<std::size_t>(selected_index)];
                    const bool group_folder = entry.is_submenu && entry.submenu != nullptr &&
                                              entry.submenu->is_group();
                    if (!entry.is_back && (!entry.is_submenu || group_folder) &&
                        entry.package_index < available_packages.size())
                    {
                        const auto &package = available_packages[entry.package_index];
                        if (entry.subpackage_index >= 0)
                        {
                            symbol_info_lines = format_member_info_lines(
                                browser, package, entry.package_index,
                                static_cast<std::size_t>(entry.subpackage_index));
                        }
                        else
                        {
                            symbol_info_lines = format_package_info_lines(browser, package);
                            const auto &members = browser.members_of(entry.package_index);
                            if (!members.empty())
                            {
                                symbol_info_lines.push_back(
                                    "Packages in this group (" +
                                    std::to_string(members.size()) + "):");
                                for (const auto &member : members)
                                    symbol_info_lines.push_back(
                                        std::string(browser.is_member_selected(package, member)
                                                        ? "  [X] "
                                                        : "  [ ] ") +
                                        member.label);
                            }
                        }
                        symbol_info_scroll = 0;
                        show_symbol_info = true;
                        return true;
                    }
                }
            }
            if (active_main_page == 0 && !text_input_focused())
            {
                const std::size_t book_index =
                    static_cast<std::size_t>(active_book);
                if (info_pane_visible() &&
                    (event == Event::Character('J') || event == Event::Character('K') ||
                     event == Event::Character(']') || event == Event::Character('[')))
                {
                    // Scroll the inspector pane: J/K by line, ] / [ by page.
                    const int page = std::max(1, inspector_view_box.y_max -
                                                     inspector_view_box.y_min);
                    const int delta = event == Event::Character('J')   ? 1
                                      : event == Event::Character('K') ? -1
                                      : event == Event::Character(']') ? page
                                                                       : -page;
                    inspector_scroll =
                        std::clamp(inspector_scroll + delta, 0, inspector_max_scroll);
                    return true;
                }
                if (event == Event::Character('a') ||
                    event == Event::Character('n'))
                {
                    const bool select = event == Event::Character('a');
                    (void)browser.set_folder_selected(book_index, select);
                    return true;
                }
                if (event == Event::Character('g'))
                {
                    const int selected_index =
                        browser.selected_indexes[book_index];
                    if (selected_index >= 0 &&
                        selected_index <
                            static_cast<int>(
                                browser.menu_entries[book_index].size()))
                    {
                        const PackageMenuEntry &entry =
                            browser.menu_entries[book_index][
                                static_cast<std::size_t>(selected_index)];
                        if (!entry.is_back && !entry.is_submenu)
                        {
                            (void)browser.jump_to_package(
                                book_index, entry.package_index, entry.subpackage_index);
                        }
                    }
                    return true;
                }
                if (event == Event::Character('j') ||
                    event == Event::Character('k'))
                {
                    const int entry_count = static_cast<int>(
                        browser.display_labels[book_index].size());
                    if (entry_count > 0)
                    {
                        const int delta =
                            event == Event::Character('j') ? 1 : -1;
                        browser.selected_indexes[book_index] = std::clamp(
                            browser.selected_indexes[book_index] + delta,
                            0,
                            entry_count - 1);
                    }
                    return true;
                }
                if (event == Event::Character('l'))
                {
                    (void)browser.open_selected_folder(book_index);
                    return true;
                }
                if (event == Event::Character('h'))
                {
                    if (browser.search_query.empty() &&
                        !browser.show_selected_only &&
                        !browser.navigation_stacks[book_index].empty())
                    {
                        browser.navigate_up(book_index);
                    }
                    return true;
                }
                if (event == Event::Character('G'))
                {
                    browser.selected_indexes[book_index] =
                        browser.display_labels[book_index].empty()
                            ? 0
                            : static_cast<int>(
                                  browser.display_labels[book_index].size() - 1);
                    return true;
                }
            }
            if (active_main_page == 0)
            {
                if (event == Event::Character('s') && !text_input_focused())
                {
                    browser.show_selected_only = !browser.show_selected_only;
                    browser.rebuild_lists();
                    return true;
                }
                if (event == Event::F9 ||
                    (event == Event::Character('i') && !text_input_focused()))
                {
                    show_info_pane = !info_pane_visible();
                    info_pane_auto = false;
                    return true;
                }
            }
            if (!text_input_focused() && active_main_page == 0 &&
                browser.search_query.empty() && package_tabs->Focused())
            {
                if (event == Event::ArrowLeft &&
                    !browser.navigation_stacks[static_cast<size_t>(active_book)].empty())
                {
                    browser.navigate_up(static_cast<size_t>(active_book));
                    return true;
                }
                if (event == Event::ArrowRight &&
                    browser.open_selected_folder(static_cast<size_t>(active_book)))
                    return true;
            }
            return false;
        });

        screen.Loop(interactive);
        return saved;
    }
} // namespace alfs::tui
