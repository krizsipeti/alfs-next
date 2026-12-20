#include "alfs/core/ShellText.hpp"

#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"

namespace
{
using alfs::test::require;

using alfs::core::classify_shell_text;
using alfs::core::is_command_position;
using alfs::core::ShellTextKind;

/// @brief Returns the kind of the first byte of a substring.
/// @param text Command block.
/// @param needle Substring that occurs in @p text.
/// @return Kind of its first byte.
/// @throws std::runtime_error If @p needle does not occur.
ShellTextKind kind_of(std::string_view text, std::string_view needle)
{
    const std::size_t position = text.find(needle);
    require(position != std::string_view::npos, "the test text contains the needle");
    return classify_shell_text(text)[position];
}

/// @brief Tells whether a word (its first occurrence) is in command position.
/// @param text Command block.
/// @param word Word that occurs in @p text.
/// @return The result of is_command_position().
/// @throws std::runtime_error If @p word does not occur.
bool command_at(std::string_view text, std::string_view word)
{
    const std::size_t position = text.find(word);
    require(position != std::string_view::npos, "the test text contains the word");
    return is_command_position(text, classify_shell_text(text), position);
}
} // namespace

/// @brief Checks the shell text scanner.
/// @return Zero on success.
/// @throws std::runtime_error If a check fails.
int main()
{
    // Quotes, escapes, and comments.
    require(kind_of("echo 'a b' x", "a b") == ShellTextKind::Quoted,
            "text in single quotes is quoted");
    require(kind_of(R"(echo "a \" b" x)", "b\"") == ShellTextKind::Quoted,
            "an escaped double quote stays inside the double quotes");
    require(kind_of(R"(echo "a \" b" x)", " x") == ShellTextKind::Code,
            "text after the closing double quote is code");
    require(kind_of("make # cmake ..\nls", "cmake") == ShellTextKind::Comment,
            "text after # is a comment");
    require(kind_of("make # cmake ..\nls", "ls") == ShellTextKind::Code,
            "the line after a comment is code");
    require(kind_of("echo a#b cmake", "cmake") == ShellTextKind::Code,
            "a # inside a word starts no comment");

    // Here-documents: quoted delimiters with punctuation, <<- with tabs,
    // two on one line, and no body for <<<, quoted <<, or arithmetic <<.
    const std::string_view heredoc = "cat > f << 'EOF-1'\nbody\nEOF-1\nafter";
    require(kind_of(heredoc, "body") == ShellTextKind::HeredocBody,
            "a here-document body is recognized");
    require(kind_of(heredoc, "EOF-1\nafter") == ShellTextKind::HeredocBody,
            "the delimiter line belongs to the here-document");
    require(kind_of(heredoc, "after") == ShellTextKind::Code,
            "the line after the delimiter is code");
    const std::string_view tabs = "cat <<-END\n\tbody\n\tEND\nafter";
    require(kind_of(tabs, "body") == ShellTextKind::HeredocBody,
            "a <<- here-document body is recognized");
    require(kind_of(tabs, "after") == ShellTextKind::Code,
            "a tab-indented delimiter ends a <<- here-document");
    const std::string_view two = "paste <<A <<\"B\"\none\nA\ntwo\nB\nafter";
    require(kind_of(two, "one") == ShellTextKind::HeredocBody,
            "the first of two here-documents on one line has a body");
    require(kind_of(two, "two") == ShellTextKind::HeredocBody,
            "the second here-document follows the first");
    require(kind_of(two, "after") == ShellTextKind::Code, "the line after both delimiters is code");
    require(kind_of("cat <<< word\nnext", "next") == ShellTextKind::Code,
            "<<< opens no here-document");
    require(kind_of("echo \"a << b\"\nnext", "next") == ShellTextKind::Code,
            "a quoted << opens no here-document");
    require(kind_of("x=$(( 1 << 2 ))\nnext", "next") == ShellTextKind::Code,
            "an arithmetic << opens no here-document");
    require(kind_of("cat << EOF\nunterminated", "unterminated") == ShellTextKind::HeredocBody,
            "an unterminated here-document runs to the end");

    // Command position.
    require(command_at("cmake ..", "cmake"), "the first word is in command position");
    require(command_at("make && cmake ..", "cmake"), "a word after && is in command position");
    require(command_at("CC=gcc CFLAGS=\"-O2 -g\" cmake ..", "cmake"),
            "a word after assignments is in command position");
    require(command_at("if true; then cmake ..; fi", "cmake"),
            "a word after then is in command position");
    require(command_at("(cd b && cmake ..)", "cmake"),
            "a word after && in a subshell is in command position");
    require(command_at("env X=1 cmake ..", "cmake"),
            "a word after env and an assignment is in command position");
    require(command_at("make \\\n  && cmake ..", "cmake"),
            "a word after a line continuation and && is in command position");
    require(command_at("cat << E\nx\nE\ncmake ..", "cmake .."),
            "the first word after a here-document is in command position");
    require(command_at("cat << E\nx\nE\nCC=gcc cmake ..", "cmake .."),
            "a word after a here-document and an assignment is in command position");
    require(!command_at("which cmake", "cmake"), "an argument of which is not in command position");
    require(!command_at("command -v cmake", "cmake"),
            "an argument of command -v is not in command position");
    require(!command_at("echo cmake ..", "cmake"),
            "an argument of echo is not in command position");
    require(!command_at("echo 'cmake ..'", "cmake"), "a quoted word is not in command position");
    require(!command_at("# cmake ..", "cmake"), "a word in a comment is not in command position");

    std::cout << "Shell text tests passed.\n";
    return 0;
}
