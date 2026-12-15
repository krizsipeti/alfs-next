#include "alfs/tui/LogViewer.hpp"

#include "alfs/runner/JobRunner.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>

#include <sys/stat.h>

namespace alfs::tui
{

namespace
{
/// @brief Bytes read at a time while indexing.
constexpr std::size_t kIndexChunk = std::size_t{1} << 20;
/// @brief Lines read at a time while searching.
constexpr std::size_t kSearchBlock = 2048;
/// @brief Bytes at the start of a file compared to notice that it was rewritten.
constexpr std::size_t kPrefixBytes = 256;
/// @brief Largest byte range read in one go; longer ranges are read line by line.
constexpr std::uint64_t kRangeLimit = std::uint64_t{4} << 20;

/// @brief Lower-cases ASCII letters.
/// @param text Text.
/// @return Copy with A-Z replaced by a-z.
/// @throws None.
std::string ascii_lower(std::string_view text)
{
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(), [](unsigned char character)
                           { return static_cast<char>(std::tolower(character)); });
    return lower;
}

/// @brief Turns raw bytes of one line into display text.
/// @param raw Line without its newline.
/// @return Sanitized line cut to `kLogLineLimit` bytes.
/// @throws None.
std::string display_line(std::string_view raw)
{
    std::string line = runner::sanitize_output_line(raw.substr(0, kLogLineLimit));
    std::erase(line, '\r');
    return line;
}

/// @brief Tells whether a line has make's `Error <digit>` (as in `*** [all] Error 2`).
/// @param line Line.
/// @return True when found.
/// @throws None.
bool has_make_error(std::string_view line)
{
    for (std::size_t at = line.find(" Error "); at != std::string_view::npos;
         at = line.find(" Error ", at + 1))
    {
        const std::size_t digit = at + 7;
        if (digit < line.size() && std::isdigit(static_cast<unsigned char>(line[digit])) != 0)
        {
            return true;
        }
    }
    return false;
}
} // namespace

LogIndex::LogIndex(std::filesystem::path path)
    : path_(std::move(path))
{
}

const std::filesystem::path &LogIndex::path() const
{
    return path_;
}

/// @brief Forgets every indexed line.
/// @throws None.
void LogIndex::reset()
{
    starts_.assign(1, 0);
    scanned_ = 0;
    inode_ = 0;
    prefix_.clear();
}

bool LogIndex::refresh()
{
    struct stat info{};
    if (path_.empty() || ::stat(path_.c_str(), &info) != 0)
    {
        const bool had_lines = scanned_ != 0;
        reset();
        return had_lines;
    }
    const auto size = static_cast<std::uint64_t>(info.st_size);
    const auto inode = static_cast<std::uint64_t>(info.st_ino);
    bool changed = false;
    if (rewritten(size, inode))
    {
        reset();
        changed = true;
    }
    inode_ = inode;
    if (size == scanned_)
    {
        return changed;
    }
    scan_appended(size);
    return true;
}

/// @brief Tells whether the file is no longer the one indexed (replaced, shrunk, or rewritten).
/// @param size Current size.
/// @param inode Current inode.
/// @return True when the index must start over.
/// @throws None.
bool LogIndex::rewritten(std::uint64_t size, std::uint64_t inode) const
{
    if ((inode_ != 0 && inode != inode_) || size < scanned_)
    {
        return true;
    }
    if (prefix_.empty())
    {
        return false;
    }
    std::ifstream input(path_, std::ios::binary);
    std::string head(prefix_.size(), '\0');
    input.read(head.data(), static_cast<std::streamsize>(head.size()));
    return static_cast<std::size_t>(input.gcount()) != head.size() || head != prefix_;
}

/// @brief Records the line starts of the bytes between the last scan and @p size.
/// @param size Current size.
/// @throws None.
void LogIndex::scan_appended(std::uint64_t size)
{
    std::ifstream input(path_, std::ios::binary);
    input.seekg(static_cast<std::streamoff>(scanned_));
    std::vector<char> buffer(kIndexChunk);
    while (input && scanned_ < size)
    {
        const auto wanted =
            static_cast<std::streamsize>(std::min<std::uint64_t>(buffer.size(), size - scanned_));
        input.read(buffer.data(), wanted);
        const auto got = static_cast<std::size_t>(input.gcount());
        if (got == 0)
        {
            break;
        }
        if (prefix_.size() < kPrefixBytes)
        {
            prefix_.append(buffer.data(), std::min(got, kPrefixBytes - prefix_.size()));
        }
        const char *data = buffer.data();
        for (const char *at = data;
             (at = static_cast<const char *>(std::memchr(at, '\n', got - (at - data)))) != nullptr;
             ++at)
        {
            starts_.push_back(scanned_ + static_cast<std::uint64_t>(at - data) + 1);
        }
        scanned_ += got;
    }
}

std::size_t LogIndex::line_count() const
{
    return starts_.back() < scanned_ ? starts_.size() : starts_.size() - 1;
}

std::uint64_t LogIndex::indexed_bytes() const
{
    return scanned_;
}

std::vector<std::string> LogIndex::read_lines(std::size_t first, std::size_t count) const
{
    const std::size_t total = line_count();
    if (first >= total || count == 0)
    {
        return {};
    }
    const std::size_t last = std::min(total, first + count);
    std::ifstream input(path_, std::ios::binary);
    if (!input)
    {
        return {};
    }
    const auto line_end = [&](std::size_t line)
    {
        return line + 1 < starts_.size() ? starts_[line + 1] - 1 : scanned_;
    };
    std::vector<std::string> lines;
    lines.reserve(last - first);
    const bool whole_range = line_end(last - 1) - starts_[first] <= kRangeLimit;
    std::string raw;
    for (std::size_t line = first; line < last; ++line)
    {
        const std::uint64_t length = line_end(line) - starts_[line];
        if (!whole_range || line == first)
        {
            input.seekg(static_cast<std::streamoff>(starts_[line]));
        }
        raw.resize(static_cast<std::size_t>(
            whole_range ? length : std::min<std::uint64_t>(length, kLogLineLimit)));
        input.read(raw.data(), static_cast<std::streamsize>(raw.size()));
        raw.resize(static_cast<std::size_t>(input.gcount()));
        lines.push_back(display_line(raw));
        if (whole_range && line + 1 < last)
        {
            input.ignore(1); // the newline
        }
    }
    return lines;
}

std::optional<std::size_t> LogIndex::find(const std::function<bool(std::string_view)> &matches,
                                          std::size_t from, bool forward) const
{
    const std::size_t total = line_count();
    if (total == 0 || (forward && from >= total))
    {
        return std::nullopt;
    }
    if (forward)
    {
        for (std::size_t block = from; block < total; block += kSearchBlock)
        {
            const std::vector<std::string> lines = read_lines(block, kSearchBlock);
            const auto found = std::ranges::find_if(lines, matches);
            if (found != lines.end())
            {
                return block + static_cast<std::size_t>(found - lines.begin());
            }
        }
        return std::nullopt;
    }
    for (std::size_t end = std::min(from, total - 1) + 1; end > 0;)
    {
        const std::size_t begin = end > kSearchBlock ? end - kSearchBlock : 0;
        const std::vector<std::string> lines = read_lines(begin, end - begin);
        for (std::size_t index = lines.size(); index > 0; --index)
        {
            if (matches(lines[index - 1]))
            {
                return begin + index - 1;
            }
        }
        end = begin;
    }
    return std::nullopt;
}

bool term_is_case_sensitive(std::string_view term)
{
    return std::ranges::any_of(term, [](unsigned char character)
                               { return std::isupper(character) != 0; });
}

std::vector<std::pair<std::size_t, std::size_t>> find_term(std::string_view line,
                                                           std::string_view term)
{
    std::vector<std::pair<std::size_t, std::size_t>> spans;
    if (term.empty())
    {
        return spans;
    }
    const bool exact = term_is_case_sensitive(term);
    const std::string haystack = exact ? std::string(line) : ascii_lower(line);
    const std::string needle = exact ? std::string(term) : ascii_lower(term);
    for (std::size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + needle.size()))
    {
        spans.emplace_back(at, needle.size());
    }
    return spans;
}

bool is_error_line(std::string_view line)
{
    const std::string lower = ascii_lower(line);
    constexpr std::array<std::string_view, 6> kLowerMarks = {
        "error:", "fatal:", "fatal error", "[error]", "failed with exit code", "failed preparing"};
    if (std::ranges::any_of(kLowerMarks, [&](std::string_view mark)
                            { return lower.find(mark) != std::string::npos; }))
    {
        return true;
    }
    return line.find("FAILED") != std::string_view::npos || line.starts_with("FAIL:") ||
           has_make_error(line);
}

void LogViewer::open(const std::filesystem::path &path)
{
    if (path == index_.path())
    {
        return;
    }
    index_ = LogIndex(path);
    top_ = 0;
    following_ = true;
    match_line_.reset();
    message_.clear();
    static_cast<void>(index_.refresh());
    top_ = max_top();
}

const std::filesystem::path &LogViewer::path() const
{
    return index_.path();
}

bool LogViewer::refresh()
{
    const bool changed = index_.refresh();
    if (following_ || top_ > max_top())
    {
        top_ = max_top();
    }
    if (match_line_ && *match_line_ >= index_.line_count())
    {
        match_line_.reset();
    }
    return changed;
}

void LogViewer::set_rows(std::size_t rows)
{
    rows_ = std::max<std::size_t>(1, rows);
    top_ = following_ ? max_top() : std::min(top_, max_top());
}

/// @brief Returns the largest first line that still fills the view.
/// @return Line number.
/// @throws None.
std::size_t LogViewer::max_top() const
{
    const std::size_t total = index_.line_count();
    return total > rows_ ? total - rows_ : 0;
}

/// @brief Stops following the end of the file.
/// @throws None.
void LogViewer::stop_following()
{
    following_ = false;
}

void LogViewer::scroll(long delta)
{
    message_.clear();
    if (delta < 0)
    {
        stop_following();
        const auto up = static_cast<std::size_t>(-delta);
        top_ = top_ > up ? top_ - up : 0;
        return;
    }
    top_ = std::min(top_ + static_cast<std::size_t>(delta), max_top());
}

void LogViewer::page(bool down)
{
    const long step = static_cast<long>(rows_ > 1 ? rows_ - 1 : 1);
    scroll(down ? step : -step);
}

void LogViewer::home()
{
    message_.clear();
    stop_following();
    top_ = 0;
}

void LogViewer::end()
{
    message_.clear();
    following_ = true;
    top_ = max_top();
}

/// @brief Puts a found line in view, a third from the top when the view has to move.
/// @param line Line number.
/// @throws None.
void LogViewer::show_line(std::size_t line)
{
    match_line_ = line;
    stop_following();
    if (line < top_ || line >= top_ + rows_)
    {
        const std::size_t above = rows_ / 3;
        top_ = std::min(line > above ? line - above : 0, max_top());
    }
}

/// @brief Searches from the last match while it is in view, otherwise from the view (from the
///        top of the file while following), and wraps around the file once.
/// @param matches Predicate on a line.
/// @param forward Towards the end.
/// @param not_found Note when nothing matches.
/// @return True when a line matched.
/// @throws None.
bool LogViewer::find_and_show(const std::function<bool(std::string_view)> &matches, bool forward,
                              const std::string &not_found)
{
    message_.clear();
    const std::size_t total = index_.line_count();
    if (total == 0)
    {
        message_ = not_found;
        return false;
    }
    const bool shown_match = match_line_ && *match_line_ >= top_ && *match_line_ < top_ + rows_;
    std::optional<std::size_t> found;
    if (forward)
    {
        // From the end of a followed log there is nothing below: start at the top.
        std::size_t start = following_ ? 0 : top_;
        if (shown_match)
        {
            start = *match_line_ + 1;
        }
        found = index_.find(matches, start, true);
    }
    else
    {
        const std::size_t start = shown_match ? *match_line_ : top_ + rows_;
        if (start > 0)
        {
            found = index_.find(matches, start - 1, false);
        }
    }
    if (!found)
    {
        found = index_.find(matches, forward ? 0 : total - 1, forward);
        if (found)
        {
            message_ = forward ? "Search wrapped to the top" : "Search wrapped to the bottom";
        }
    }
    if (!found)
    {
        message_ = not_found;
        return false;
    }
    show_line(*found);
    return true;
}

bool LogViewer::search(const std::string &term, bool forward)
{
    if (!term.empty() && term != term_)
    {
        term_ = term;
        match_line_.reset();
    }
    forward_ = forward;
    if (term_.empty())
    {
        message_ = "No search term";
        return false;
    }
    const std::string wanted = term_;
    return find_and_show([&wanted](std::string_view line)
                         { return !find_term(line, wanted).empty(); }, forward,
                         "Pattern not found: " + term_);
}

bool LogViewer::repeat_search(bool reverse)
{
    const bool direction = reverse ? !forward_ : forward_;
    const bool saved = forward_;
    const bool found = search({}, direction);
    forward_ = saved;
    return found;
}

bool LogViewer::next_error(bool forward)
{
    return find_and_show(is_error_line, forward,
                         forward ? "No error line found" : "No error line found above");
}

void LogViewer::begin_prompt(bool forward)
{
    prompting_ = true;
    prompt_.clear();
    forward_ = forward;
    message_.clear();
}

bool LogViewer::prompting() const
{
    return prompting_;
}

void LogViewer::prompt_type(std::string_view text)
{
    prompt_ += text;
}

void LogViewer::prompt_backspace()
{
    while (!prompt_.empty())
    {
        const auto last = static_cast<unsigned char>(prompt_.back());
        prompt_.pop_back();
        if ((last & 0xC0U) != 0x80U)
        {
            break;
        }
    }
}

bool LogViewer::prompt_accept()
{
    prompting_ = false;
    return search(prompt_, forward_);
}

void LogViewer::prompt_cancel()
{
    prompting_ = false;
    prompt_.clear();
}

const std::string &LogViewer::prompt_text() const
{
    return prompt_;
}

bool LogViewer::search_forward() const
{
    return forward_;
}

std::size_t LogViewer::top() const
{
    return top_;
}

std::size_t LogViewer::rows() const
{
    return rows_;
}

std::size_t LogViewer::line_count() const
{
    return index_.line_count();
}

bool LogViewer::following() const
{
    return following_;
}

const std::string &LogViewer::term() const
{
    return term_;
}

std::optional<std::size_t> LogViewer::match_line() const
{
    return match_line_;
}

const std::string &LogViewer::message() const
{
    return message_;
}

std::vector<std::string> LogViewer::visible_lines() const
{
    return index_.read_lines(top_, rows_);
}

} // namespace alfs::tui
