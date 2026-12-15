#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// @file
/// @brief A scrollable, searchable view of a log file that may still grow (FTXUI-free).

namespace alfs::tui
{

/// @brief Longest line kept for display and search; longer lines are cut.
inline constexpr std::size_t kLogLineLimit = 2000;

/// @brief Offsets of the lines of a log file, kept up to date as the file grows.
///
/// @details Only the line start offsets are kept in memory (8 bytes a line),
/// so logs of tens of MB stay cheap; text is read from the file a window at a
/// time. `refresh` scans only the bytes appended since the last call, and starts
/// over when the file shrank, was replaced (another inode), or begins with other
/// bytes than before, as when a retried package truncates and rewrites its log.
/// A last line without a newline counts as a line.
class LogIndex
{
public:
    /// @brief Creates an empty index of no file.
    /// @throws None.
    LogIndex() = default;

    /// @brief Creates an index of a file; nothing is read yet.
    /// @param path Log file.
    /// @throws None.
    explicit LogIndex(std::filesystem::path path);

    /// @brief Returns the indexed file.
    /// @return Path given to the constructor.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const;

    /// @brief Indexes the bytes appended since the last call.
    /// @return True when the lines changed (more lines, a longer last line, or a reset).
    /// @throws None. A missing or unreadable file gives no lines.
    bool refresh();

    /// @brief Returns the number of lines.
    /// @return Lines indexed, counting an unterminated last line.
    /// @throws None.
    [[nodiscard]] std::size_t line_count() const;

    /// @brief Returns the number of bytes indexed.
    /// @return File size at the last `refresh`.
    /// @throws None.
    [[nodiscard]] std::uint64_t indexed_bytes() const;

    /// @brief Reads lines from the file.
    /// @param first First line (0-based).
    /// @param count Lines wanted.
    /// @return Up to @p count lines, sanitized (control sequences and `\r` removed) and cut to
    ///         `kLogLineLimit` bytes.
    /// @throws None. An unreadable file gives no lines.
    [[nodiscard]] std::vector<std::string> read_lines(std::size_t first, std::size_t count) const;

    /// @brief Finds the nearest line that satisfies a predicate.
    /// @param matches Predicate on a sanitized line.
    /// @param from First line to test.
    /// @param forward Search towards the end (true) or the start.
    /// @return Line number, or nothing when no line from @p from on matches.
    /// @throws None.
    [[nodiscard]] std::optional<std::size_t>
    find(const std::function<bool(std::string_view)> &matches, std::size_t from,
         bool forward) const;

private:
    void reset();
    [[nodiscard]] bool rewritten(std::uint64_t size, std::uint64_t inode) const;
    void scan_appended(std::uint64_t size);

    std::filesystem::path path_;
    /// @brief Start offset of every line; the last entry may equal the size (no line there).
    std::vector<std::uint64_t> starts_{0};
    std::uint64_t scanned_ = 0;
    std::uint64_t inode_ = 0;
    /// @brief First bytes of the file at the last scan (at most `kPrefixBytes`).
    std::string prefix_;
};

/// @brief Tells whether a search term matches case-sensitively.
/// @param term Search term.
/// @return True when the term has an upper-case letter ("smart case").
/// @throws None.
[[nodiscard]] bool term_is_case_sensitive(std::string_view term);

/// @brief Finds every occurrence of a search term in a line.
/// @param line Line.
/// @param term Search term; matched case-insensitively unless it has an upper-case letter.
/// @return Start offset and length of each non-overlapping occurrence.
/// @throws None.
[[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>> find_term(std::string_view line,
                                                                         std::string_view term);

/// @brief Tells whether a log line reports an error.
///
/// @details Matches compiler and tool diagnostics (`error:`, `fatal:`), make's
/// `*** [...] Error 1`, test failures (`FAILED`, `failed`), and the builder's own
/// `[ERROR]` lines.
///
/// @param line Sanitized line.
/// @return True for an error line.
/// @throws None.
[[nodiscard]] bool is_error_line(std::string_view line);

/// @brief State of a log view: position, follow mode, search, and the search prompt.
///
/// @details While following, the view shows the end of the file after every
/// `refresh`. Moving up (a line, a page, Home, a match, or an error above the
/// end) turns following off; `end` turns it on again. A search continues from
/// the last match while it is in view, otherwise from the view; while following,
/// a forward search (or `e`) starts at the top of the file, so `e` from a failed
/// log's end finds its first error. Searches wrap around the file and say so in
/// `message`.
class LogViewer
{
public:
    /// @brief Shows a file, following its end; a different file resets the position.
    /// @param path Log file.
    /// @throws None.
    void open(const std::filesystem::path &path);

    /// @brief Returns the shown file.
    /// @return Path, or empty before `open`.
    /// @throws None.
    [[nodiscard]] const std::filesystem::path &path() const;

    /// @brief Reads what was appended to the file and keeps the end in view while following.
    /// @return True when the lines changed.
    /// @throws None.
    bool refresh();

    /// @brief Sets the number of text rows the view shows.
    /// @param rows Rows (at least 1 is used).
    /// @throws None.
    void set_rows(std::size_t rows);

    /// @brief Moves the view by lines; moving up stops following.
    /// @param delta Lines (negative moves up).
    /// @throws None.
    void scroll(long delta);

    /// @brief Moves the view by a page.
    /// @param down Towards the end.
    /// @throws None.
    void page(bool down);

    /// @brief Shows the first line and stops following.
    /// @throws None.
    void home();

    /// @brief Shows the last lines and follows the file again.
    /// @throws None.
    void end();

    /// @brief Searches for a term from the current position.
    /// @param term Search term (smart case); empty repeats the last term.
    /// @param forward Towards the end.
    /// @return True when a line matched.
    /// @throws None.
    bool search(const std::string &term, bool forward);

    /// @brief Repeats the last search (`n`), or in the other direction (`N`).
    /// @param reverse Search against the last direction.
    /// @return True when a line matched.
    /// @throws None.
    bool repeat_search(bool reverse);

    /// @brief Moves to the next (or previous) error line.
    /// @param forward Towards the end.
    /// @return True when an error line was found.
    /// @throws None.
    bool next_error(bool forward);

    /// @brief Opens the search prompt.
    /// @param forward `/` (true) or `?` (false).
    /// @throws None.
    void begin_prompt(bool forward);

    /// @brief Tells whether the search prompt is open.
    /// @return True while typing a search term.
    /// @throws None.
    [[nodiscard]] bool prompting() const;

    /// @brief Appends typed text to the prompt.
    /// @param text Characters.
    /// @throws None.
    void prompt_type(std::string_view text);

    /// @brief Deletes the last character of the prompt (one UTF-8 sequence).
    /// @throws None.
    void prompt_backspace();

    /// @brief Closes the prompt and searches for its text.
    /// @return True when a line matched.
    /// @throws None.
    bool prompt_accept();

    /// @brief Closes the prompt without searching.
    /// @throws None.
    void prompt_cancel();

    /// @brief Returns the text typed into the prompt.
    /// @return Prompt text.
    /// @throws None.
    [[nodiscard]] const std::string &prompt_text() const;

    /// @brief Tells the direction of the open prompt or the last search.
    /// @return True for `/` (forward).
    /// @throws None.
    [[nodiscard]] bool search_forward() const;

    /// @brief Returns the first line shown.
    /// @return 0-based line number.
    /// @throws None.
    [[nodiscard]] std::size_t top() const;

    /// @brief Returns the number of rows the view shows.
    /// @return Rows set by `set_rows`.
    /// @throws None.
    [[nodiscard]] std::size_t rows() const;

    /// @brief Returns the number of lines of the file.
    /// @return Lines indexed.
    /// @throws None.
    [[nodiscard]] std::size_t line_count() const;

    /// @brief Tells whether the view follows the end of the file.
    /// @return True while following.
    /// @throws None.
    [[nodiscard]] bool following() const;

    /// @brief Returns the last search term.
    /// @return Term, or empty.
    /// @throws None.
    [[nodiscard]] const std::string &term() const;

    /// @brief Returns the line of the last match or error found.
    /// @return Line number, or nothing.
    /// @throws None.
    [[nodiscard]] std::optional<std::size_t> match_line() const;

    /// @brief Returns the note of the last action (`Pattern not found`, `Search wrapped`).
    /// @return Note, or empty.
    /// @throws None.
    [[nodiscard]] const std::string &message() const;

    /// @brief Returns the lines in view.
    /// @return Up to `rows()` lines from `top()`.
    /// @throws None.
    [[nodiscard]] std::vector<std::string> visible_lines() const;

private:
    [[nodiscard]] std::size_t max_top() const;
    void stop_following();
    void show_line(std::size_t line);
    bool find_and_show(const std::function<bool(std::string_view)> &matches, bool forward,
                       const std::string &not_found);

    LogIndex index_;
    std::size_t rows_ = 1;
    std::size_t top_ = 0;
    bool following_ = true;
    std::string term_;
    bool forward_ = true;
    std::optional<std::size_t> match_line_;
    std::string message_;
    bool prompting_ = false;
    std::string prompt_;
};

} // namespace alfs::tui
