#include "alfs/core/ShellText.hpp"

#include <cassert>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using alfs::core::classify_shell_text;
using alfs::core::is_command_position;
using alfs::core::ShellTextKind;

/// @brief Returns the kind of the first byte of a substring.
/// @param text Command block.
/// @param needle Substring that occurs in @p text.
/// @return Kind of its first byte.
/// @throws None (asserts that @p needle occurs).
ShellTextKind kind_of(std::string_view text, std::string_view needle)
{
    const std::size_t position = text.find(needle);
    assert(position != std::string_view::npos);
    return classify_shell_text(text)[position];
}

/// @brief Tells whether a word (its first occurrence) is in command position.
/// @param text Command block.
/// @param word Word that occurs in @p text.
/// @return The result of is_command_position().
/// @throws None (asserts that @p word occurs).
bool command_at(std::string_view text, std::string_view word)
{
    const std::size_t position = text.find(word);
    assert(position != std::string_view::npos);
    return is_command_position(text, classify_shell_text(text), position);
}
} // namespace

/// @brief Checks the shell text scanner.
/// @return Zero on success.
/// @throws None.
int main()
{
    // Quotes, escapes, and comments.
    assert(kind_of("echo 'a b' x", "a b") == ShellTextKind::Quoted);
    assert(kind_of("echo \"a \\\" b\" x", "b\"") == ShellTextKind::Quoted);
    assert(kind_of("echo \"a \\\" b\" x", " x") == ShellTextKind::Code);
    assert(kind_of("make # cmake ..\nls", "cmake") == ShellTextKind::Comment);
    assert(kind_of("make # cmake ..\nls", "ls") == ShellTextKind::Code);
    assert(kind_of("echo a#b cmake", "cmake") == ShellTextKind::Code);

    // Here-documents: quoted delimiters with punctuation, <<- with tabs,
    // two on one line, and no body for <<<, quoted <<, or arithmetic <<.
    const std::string_view heredoc = "cat > f << 'EOF-1'\nbody\nEOF-1\nafter";
    assert(kind_of(heredoc, "body") == ShellTextKind::HeredocBody);
    assert(kind_of(heredoc, "EOF-1\nafter") == ShellTextKind::HeredocBody);
    assert(kind_of(heredoc, "after") == ShellTextKind::Code);
    const std::string_view tabs = "cat <<-END\n\tbody\n\tEND\nafter";
    assert(kind_of(tabs, "body") == ShellTextKind::HeredocBody);
    assert(kind_of(tabs, "after") == ShellTextKind::Code);
    const std::string_view two = "paste <<A <<\"B\"\none\nA\ntwo\nB\nafter";
    assert(kind_of(two, "one") == ShellTextKind::HeredocBody);
    assert(kind_of(two, "two") == ShellTextKind::HeredocBody);
    assert(kind_of(two, "after") == ShellTextKind::Code);
    assert(kind_of("cat <<< word\nnext", "next") == ShellTextKind::Code);
    assert(kind_of("echo \"a << b\"\nnext", "next") == ShellTextKind::Code);
    assert(kind_of("x=$(( 1 << 2 ))\nnext", "next") == ShellTextKind::Code);
    assert(kind_of("cat << EOF\nunterminated", "unterminated") == ShellTextKind::HeredocBody);

    // Command position.
    assert(command_at("cmake ..", "cmake"));
    assert(command_at("make && cmake ..", "cmake"));
    assert(command_at("CC=gcc CFLAGS=\"-O2 -g\" cmake ..", "cmake"));
    assert(command_at("if true; then cmake ..; fi", "cmake"));
    assert(command_at("(cd b && cmake ..)", "cmake"));
    assert(command_at("env X=1 cmake ..", "cmake"));
    assert(command_at("make \\\n  && cmake ..", "cmake"));
    assert(command_at("cat << E\nx\nE\ncmake ..", "cmake .."));
    assert(command_at("cat << E\nx\nE\nCC=gcc cmake ..", "cmake .."));
    assert(!command_at("which cmake", "cmake"));
    assert(!command_at("command -v cmake", "cmake"));
    assert(!command_at("echo cmake ..", "cmake"));
    assert(!command_at("echo 'cmake ..'", "cmake"));
    assert(!command_at("# cmake ..", "cmake"));

    std::cout << "Shell text tests passed.\n";
    return 0;
}
