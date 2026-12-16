#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace alfs::core
{
/// @brief What a byte of a shell command block is.
enum class ShellTextKind : std::uint8_t
{
    /// @brief Shell code: command words, operators, unquoted arguments.
    Code,
    /// @brief Inside single or double quotes (the quotes included) or escaped by a backslash.
    Quoted,
    /// @brief A `#` comment up to its newline.
    Comment,
    /// @brief A here-document body, its closing delimiter line included.
    HeredocBody,
};

/// @brief Classifies every byte of a shell command block.
///
/// @details A light scanner for book commands, not a full shell parser:
/// quotes, backslash escapes, comments (`#` at a word start), and
/// here-documents. A here-document starts at `<<` or `<<-` in code (not
/// `<<<`, not inside `(( ))` arithmetic) followed by a delimiter word, quoted
/// or not and of any characters a shell word may hold (`'EOF-1'`); its body
/// starts on the next line and ends at a line equal to the delimiter (leading
/// tabs ignored for `<<-`). Several here-documents on one line follow each
/// other.
///
/// @param text Command block.
/// @return One kind per byte of @p text.
/// @throws std::bad_alloc If the result cannot be allocated.
[[nodiscard]] std::vector<ShellTextKind> classify_shell_text(std::string_view text);

/// @brief Tells whether a word starts in command position.
///
/// @details The word must be code, and every word between it and the previous
/// command separator (`;`, `&`, `|`, `(`, a backquote, a newline, or the start)
/// must be a variable assignment (`CC=gcc`, `FLAGS="-O2 -g"`) or a prefix that
/// runs the next word as a command (`env`, `exec`, `time`, `nice`, `then`, `do`,
/// `else`, `!`, `{`). So `cmake` is a command in `CC=gcc cmake ..` but not in
/// `which cmake` or `command -v cmake`.
///
/// @param text Command block.
/// @param kinds Result of classify_shell_text() for @p text.
/// @param position Offset of the word's first byte.
/// @return True when the word is run as a command.
/// @throws None.
[[nodiscard]] bool is_command_position(std::string_view text,
                                       const std::vector<ShellTextKind> &kinds,
                                       std::size_t position);
} // namespace alfs::core
