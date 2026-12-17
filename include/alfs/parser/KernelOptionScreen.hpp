#pragma once

#include "alfs/core/KernelOptions.hpp"

#include <pugixml.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace alfs::parser
{

/// @brief Reads the kernel options of one `mconf`-style screen of a book page.
///
/// @details Understands the screens `kernel-config.py` generates and the
/// hand-written ones:
/// - an option line is `<indent><marker> <prompt> [SYMBOL]`, where the symbol
///   may carry `CONFIG_` and the marker is `[*]`, `[ ]`, `[ /*]`, `<*>`,
///   `<M>`, `<*/M>`, `< /*/M>`, `< /M>`, `< >`, `{*}`, `-*-`, `-M-`, `(X)`
///   (the selected entry of a choice), or `(value)` (a string or number
///   option, `(*)` included);
/// - a `...  [SYMBOL]` line carries the symbol of the line before it;
/// - an option whose prompt starts further right than the option above it
///   depends on that one (KernelOption::depends_on when that one is optional);
/// - a line ending in `--->` opens a menu for the lines indented below it
///   (with or without a marker and symbol of its own);
/// - `# ...` lines are comments for the next option;
/// - every other line is skipped.
///
/// @param text Screen text with markup removed and entities decoded.
/// @return Options in screen order.
/// @throws None.
[[nodiscard]] std::vector<core::KernelOption> parse_kernel_option_screen(std::string_view text);

/// @brief Reads the kernel options of a page's "Kernel Configuration" sections.
///
/// @details Looks at every section with `role="kernel"` that is active for
/// the init system, and at @p section itself when it has that role or an ID
/// ending in `-kernel` and no installation section (BLFS "Configuring the
/// Linux Kernel for Wireless"; not the base book's `ch-bootable-kernel`).
/// Screens inside them are parsed with parse_kernel_option_screen(); an
/// `xref` to an ID ending in `-kernel` outside the screens is a reference to
/// another page's options.
///
/// @param section Root section of the page (entities and kernel includes expanded).
/// @param init_system Active init system (`systemd` or `sysv`).
/// @param options Receives the options, without duplicate symbols.
/// @param references Receives the referenced section IDs, without duplicates.
/// @throws None.
void extract_kernel_options(const pugi::xml_node &section, std::string_view init_system,
                            std::vector<core::KernelOption> &options,
                            std::vector<std::string> &references);

/// @brief Copies the options of referenced kernel sections into the packages that point to them.
///
/// @details A copied option gets `via` set to the reference and is skipped
/// when the package lists the symbol itself. References that name no loaded
/// node, or a node without options, are dropped. `kernel_option_refs` is
/// cleared afterwards.
///
/// @param packages Every node loaded from one book.
/// @throws None.
void resolve_kernel_option_references(std::vector<core::PackageNode> &packages);

} // namespace alfs::parser
