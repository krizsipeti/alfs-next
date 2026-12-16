#include "alfs/core/ShellText.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <utility>

namespace alfs::core
{
namespace
{
/// @brief Characters that end an unquoted shell word.
constexpr std::string_view kWordEnd = ";&|<>()";
/// @brief Characters that end a command (in code).
constexpr std::string_view kCommandSeparators = ";&|(`\n";

/// @brief Marks a range of bytes with one kind.
/// @param kinds Classification to update.
/// @param begin First byte.
/// @param end One past the last byte (clamped to the size).
/// @param kind Kind to set.
/// @throws None.
void mark(std::vector<ShellTextKind> &kinds, std::size_t begin, std::size_t end,
          ShellTextKind kind)
{
    end = std::min(end, kinds.size());
    for (std::size_t index = begin; index < end; ++index)
        kinds[index] = kind;
}

/// @brief One pending here-document of the current line.
struct PendingHeredoc
{
    /// @brief Delimiter word with its quotes removed.
    std::string delimiter;
    /// @brief `<<-`: leading tabs of body lines are ignored.
    bool strip_tabs = false;
};

/// @brief Reads a here-document delimiter word, removing its quotes.
/// @param text Command block.
/// @param kinds Classification; quoted parts of the word are marked.
/// @param position Start of the word; set past it.
/// @return The delimiter, empty when there is no word.
/// @throws std::bad_alloc If the delimiter cannot be stored.
std::string read_delimiter(std::string_view text, std::vector<ShellTextKind> &kinds,
                           std::size_t &position)
{
    std::string delimiter;
    while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position])) == 0 &&
           kWordEnd.find(text[position]) == std::string_view::npos)
    {
        const char character = text[position];
        if (character == '\'' || character == '"')
        {
            const std::size_t close = text.find(character, position + 1);
            const std::size_t end = close == std::string_view::npos ? text.size() : close;
            delimiter.append(text.substr(position + 1, end - position - 1));
            mark(kinds, position, end + 1, ShellTextKind::Quoted);
            position = std::min(end + 1, text.size());
            continue;
        }
        if (character == '\\' && position + 1 < text.size())
        {
            delimiter += text[position + 1];
            mark(kinds, position, position + 2, ShellTextKind::Quoted);
            position += 2;
            continue;
        }
        delimiter += character;
        ++position;
    }
    return delimiter;
}

/// @brief Marks the bodies of the pending here-documents, starting after a newline.
/// @param text Command block.
/// @param kinds Classification to update.
/// @param position First byte of the first body line; set past the last body.
/// @param pending Here-documents in the order they were opened; cleared.
/// @throws None.
void mark_heredoc_bodies(std::string_view text, std::vector<ShellTextKind> &kinds,
                         std::size_t &position, std::vector<PendingHeredoc> &pending)
{
    for (const PendingHeredoc &heredoc : pending)
    {
        while (position < text.size())
        {
            const std::size_t newline = text.find('\n', position);
            const std::size_t line_end = newline == std::string_view::npos ? text.size() : newline;
            std::string_view line = text.substr(position, line_end - position);
            if (heredoc.strip_tabs)
                line.remove_prefix(std::min(line.find_first_not_of('\t'), line.size()));
            mark(kinds, position, line_end + 1, ShellTextKind::HeredocBody);
            position = std::min(line_end + 1, text.size());
            if (line == heredoc.delimiter)
                break;
        }
    }
    pending.clear();
}

/// @brief Tells whether a word assigns a shell variable (`NAME=value`).
/// @param word Word, quotes included.
/// @return True for an assignment.
/// @throws None.
bool is_assignment(std::string_view word)
{
    const std::size_t equals = word.find('=');
    if (equals == 0 || equals == std::string_view::npos)
        return false;
    if (std::isdigit(static_cast<unsigned char>(word[0])) != 0)
        return false;
    return std::ranges::all_of(word.substr(0, equals),
                               [](char character)
                               {
                                   return std::isalnum(static_cast<unsigned char>(character)) !=
                                              0 ||
                                          character == '_';
                               });
}

/// @brief Tells whether a word runs the word after it as a command.
/// @param word Word.
/// @return True for `env`, `exec`, `time`, `nice`, `then`, `do`, `else`, `!`, or `{`.
/// @throws None.
bool is_command_prefix(std::string_view word)
{
    static constexpr std::array<std::string_view, 9> kPrefixes = {
        "env", "exec", "time", "nice", "then", "do", "else", "!", "{"};
    return std::ranges::find(kPrefixes, word) != kPrefixes.end();
}
} // namespace

std::vector<ShellTextKind> classify_shell_text(std::string_view text)
{
    std::vector<ShellTextKind> kinds(text.size(), ShellTextKind::Code);
    std::vector<PendingHeredoc> pending;
    int arithmetic = 0;
    std::size_t index = 0;
    while (index < text.size())
    {
        const char character = text[index];
        if (character == '\n')
        {
            ++index;
            if (!pending.empty())
                mark_heredoc_bodies(text, kinds, index, pending);
            continue;
        }
        if (character == '\\')
        {
            mark(kinds, index, index + 2, ShellTextKind::Quoted);
            index += 2;
            continue;
        }
        if (character == '\'')
        {
            const std::size_t close = text.find('\'', index + 1);
            const std::size_t end = close == std::string_view::npos ? text.size() : close + 1;
            mark(kinds, index, end, ShellTextKind::Quoted);
            index = end;
            continue;
        }
        if (character == '"')
        {
            std::size_t end = index + 1;
            while (end < text.size() && text[end] != '"')
                end += text[end] == '\\' ? 2 : 1;
            end = std::min(end + 1, text.size());
            mark(kinds, index, end, ShellTextKind::Quoted);
            index = end;
            continue;
        }
        const bool word_start =
            index == 0 || std::isspace(static_cast<unsigned char>(text[index - 1])) != 0 ||
            kWordEnd.find(text[index - 1]) != std::string_view::npos;
        if (character == '#' && word_start)
        {
            const std::size_t newline = text.find('\n', index);
            const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
            mark(kinds, index, end, ShellTextKind::Comment);
            index = end;
            continue;
        }
        if (text.substr(index, 2) == "((")
        {
            ++arithmetic;
            index += 2;
            continue;
        }
        if (arithmetic > 0 && text.substr(index, 2) == "))")
        {
            --arithmetic;
            index += 2;
            continue;
        }
        if (arithmetic == 0 && text.substr(index, 2) == "<<")
        {
            if (text.substr(index, 3) == "<<<")
            {
                index += 3; // a here-string has no body
                continue;
            }
            std::size_t word = index + 2;
            PendingHeredoc heredoc;
            if (word < text.size() && text[word] == '-')
            {
                heredoc.strip_tabs = true;
                ++word;
            }
            while (word < text.size() && (text[word] == ' ' || text[word] == '\t'))
                ++word;
            heredoc.delimiter = read_delimiter(text, kinds, word);
            if (!heredoc.delimiter.empty())
                pending.push_back(std::move(heredoc));
            index = word;
            continue;
        }
        ++index;
    }
    return kinds;
}

bool is_command_position(std::string_view text, const std::vector<ShellTextKind> &kinds,
                         std::size_t position)
{
    if (position >= text.size() || kinds.size() != text.size() ||
        kinds[position] != ShellTextKind::Code)
        return false;
    const auto code_at = [&](std::size_t index) { return kinds[index] == ShellTextKind::Code; };
    std::size_t index = position;
    while (true)
    {
        // Blanks, and backslash-newline line continuations.
        while (index > 0)
        {
            if (text[index - 1] == ' ' || text[index - 1] == '\t')
                --index;
            else if (index >= 2 && text[index - 1] == '\n' && text[index - 2] == '\\')
                index -= 2;
            else
                break;
        }
        if (index == 0)
            return true;
        // A here-document body ends with a newline: the next line starts a command.
        if (kinds[index - 1] == ShellTextKind::HeredocBody ||
            (code_at(index - 1) && kCommandSeparators.find(text[index - 1]) != std::string_view::npos))
            return true;
        const std::size_t end = index;
        while (index > 0 && kinds[index - 1] != ShellTextKind::HeredocBody &&
               !(code_at(index - 1) &&
                 (std::isspace(static_cast<unsigned char>(text[index - 1])) != 0 ||
                  kCommandSeparators.find(text[index - 1]) != std::string_view::npos)))
            --index;
        const std::string_view word = text.substr(index, end - index);
        if (!is_assignment(word) && !is_command_prefix(word))
            return false;
    }
}
} // namespace alfs::core
