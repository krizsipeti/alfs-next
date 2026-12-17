#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ExecutorDetail.hpp"

namespace alfs::runner::detail
{
namespace
{
/// @brief Meson options that only build or install a package's own test suite.
constexpr std::array<std::string_view, 9> kTestOptionNames = {
    "tests",       "installed_tests", "installed-tests", "install-tests",  "install_tests",
    "build-tests", "build_tests",     "build-testsuite", "build_testsuite"};

/// @brief A meson options file read token by token: strings, comments, punctuation.
class OptionsScanner
{
public:
    explicit OptionsScanner(std::string_view text)
        : text_(text)
    {
    }

    /// @brief Skips white space and `#` comments.
    void skip_blank() noexcept
    {
        while (pos_ < text_.size())
        {
            const char ch = text_[pos_];
            if (ch == '#')
            {
                const std::size_t end = text_.find('\n', pos_);
                pos_ = end == std::string_view::npos ? text_.size() : end;
            }
            else if (std::isspace(static_cast<unsigned char>(ch)) != 0)
                ++pos_;
            else
                return;
        }
    }

    /// @brief Reads a '...' or '''...''' string literal at the cursor.
    /// @return Its contents (escapes kept as written); nullopt if none is here.
    std::optional<std::string> string_literal()
    {
        skip_blank();
        if (pos_ >= text_.size() || text_[pos_] != '\'')
            return std::nullopt;
        if (text_.substr(pos_, 3) == "'''")
        {
            const std::size_t end = text_.find("'''", pos_ + 3);
            const std::size_t stop = end == std::string_view::npos ? text_.size() : end;
            std::string value(text_.substr(pos_ + 3, stop - pos_ - 3));
            pos_ = end == std::string_view::npos ? text_.size() : end + 3;
            return value;
        }
        std::string value;
        for (++pos_; pos_ < text_.size() && text_[pos_] != '\''; ++pos_)
        {
            if (text_[pos_] == '\\' && pos_ + 1 < text_.size())
                value += text_[pos_++];
            value += text_[pos_];
        }
        if (pos_ < text_.size())
            ++pos_;
        return value;
    }

    /// @brief Skips one value: a string, a bracketed list, or a bare word.
    void skip_value()
    {
        skip_blank();
        if (pos_ >= text_.size())
            return;
        if (text_[pos_] == '\'')
        {
            (void)string_literal();
            return;
        }
        if (text_[pos_] == '[')
        {
            (void)string_list();
            return;
        }
        while (pos_ < text_.size() && text_[pos_] != ',' && text_[pos_] != ')')
            ++pos_;
    }

    /// @brief Reads a bracketed list, keeping its string elements.
    std::vector<std::string> string_list()
    {
        std::vector<std::string> items;
        skip_blank();
        if (pos_ >= text_.size() || text_[pos_] != '[')
            return items;
        ++pos_;
        while (true)
        {
            skip_blank();
            if (pos_ >= text_.size())
                return items;
            if (text_[pos_] == ']')
            {
                ++pos_;
                return items;
            }
            if (auto item = string_literal())
                items.push_back(std::move(*item));
            else
                ++pos_; // a comma or an unexpected character
        }
    }

    /// @brief Reads an identifier at the cursor; empty if none is here.
    std::string_view identifier() noexcept
    {
        skip_blank();
        const std::size_t start = pos_;
        while (pos_ < text_.size() &&
               (std::isalnum(static_cast<unsigned char>(text_[pos_])) != 0 || text_[pos_] == '_'))
            ++pos_;
        return text_.substr(start, pos_ - start);
    }

    /// @brief Consumes @p ch after blanks; false (cursor unchanged past blanks) if absent.
    bool accept(char ch) noexcept
    {
        skip_blank();
        if (pos_ < text_.size() && text_[pos_] == ch)
        {
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool done() const noexcept { return pos_ >= text_.size(); }

    /// @brief Moves past one character that starts no token.
    void advance() noexcept { ++pos_; }

private:
    std::string_view text_;
    std::size_t pos_ = 0;
};

/// @brief What one `option(...)` call declares.
struct OptionDeclaration
{
    std::string name;
    std::string type;
    std::vector<std::string> choices;
};

/// @brief Reads the arguments of an `option(` call; the cursor is after `(`.
OptionDeclaration read_option(OptionsScanner &scanner)
{
    OptionDeclaration option;
    if (auto name = scanner.string_literal())
        option.name = std::move(*name);
    while (!scanner.done() && !scanner.accept(')'))
    {
        if (scanner.accept(','))
            continue;
        const std::string_view key = scanner.identifier();
        if (key.empty())
        {
            // A positional value; skip_value() stops at the next , or ).
            scanner.skip_value();
            continue;
        }
        if (!scanner.accept(':'))
            continue;
        if (key == "type")
        {
            if (auto type = scanner.string_literal())
                option.type = std::move(*type);
        }
        else if (key == "choices")
            option.choices = scanner.string_list();
        else
            scanner.skip_value();
    }
    return option;
}
} // namespace

std::vector<std::string> meson_test_switches_from_text(std::string_view options_text)
{
    std::vector<std::string> flags;
    OptionsScanner scanner(options_text);
    while (!scanner.done())
    {
        if (scanner.string_literal())
            continue; // a stray string outside option()
        const std::string_view word = scanner.identifier();
        if (word.empty())
        {
            scanner.advance();
            continue;
        }
        if (word != "option" || !scanner.accept('('))
            continue;
        const OptionDeclaration option = read_option(scanner);
        if (std::find(kTestOptionNames.begin(), kTestOptionNames.end(), option.name) ==
            kTestOptionNames.end())
            continue;
        if (option.type == "boolean" ||
            (option.type == "combo" && std::find(option.choices.begin(), option.choices.end(),
                                                 "false") != option.choices.end()))
            flags.push_back("-D" + option.name + "=false");
        else if (option.type == "feature")
            flags.push_back("-D" + option.name + "=disabled");
    }
    return flags;
}

std::vector<std::string> meson_test_switches(const std::filesystem::path &source_tree)
{
    for (const char *name : {"meson.options", "meson_options.txt"})
    {
        std::error_code error;
        const std::filesystem::path file = source_tree / name;
        if (!std::filesystem::is_regular_file(file, error))
            continue;
        std::ifstream input(file, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(input)),
                               std::istreambuf_iterator<char>());
        return meson_test_switches_from_text(text);
    }
    return {};
}
} // namespace alfs::runner::detail
