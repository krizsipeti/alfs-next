#include "alfs/runner/EventStream.hpp"

#include "alfs/core/Version.hpp"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace alfs::runner
{

namespace
{
/// @brief Parses the descriptor number of an `fd:N` target.
/// @param target Target text.
/// @return The descriptor, or nothing when @p target does not start with `fd:`.
/// @throws std::runtime_error If the number after `fd:` is not a valid descriptor.
std::optional<int> parse_fd_target(std::string_view target)
{
    constexpr std::string_view kPrefix = "fd:";
    if (!target.starts_with(kPrefix))
    {
        return std::nullopt;
    }
    const std::string_view number = target.substr(kPrefix.size());
    int fd = -1;
    const char *end = number.data() + number.size();
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): from_chars gets the end.
    const auto [ptr, error] = std::from_chars(number.data(), end, fd);
    if (number.empty() || error != std::errc{} || ptr != end || fd < 0 ||
        ::fcntl(fd, F_GETFD) == -1)
    {
        throw std::runtime_error("--events " + std::string(target) +
                                 ": not an open file descriptor");
    }
    return fd;
}

/// @brief Writes a whole buffer, retrying after interrupts and short writes.
/// @param fd Descriptor to write to.
/// @param data Bytes to write.
/// @return True when every byte was written.
/// @throws None.
bool write_all(int fd, std::string_view data)
{
    while (!data.empty())
    {
        const ssize_t written = ::write(fd, data.data(), data.size());
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}
} // namespace

EventStream::~EventStream()
{
    close();
}

EventStream &EventStream::process()
{
    static EventStream stream;
    return stream;
}

void EventStream::open(std::string_view target)
{
    const std::optional<int> inherited = parse_fd_target(target);
    int fd = inherited.value_or(-1);
    if (!inherited)
    {
        const std::string path(target);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open needs the mode argument.
        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0)
        {
            throw std::runtime_error("--events " + path + ": " +
                                     std::system_category().message(errno));
        }
    }
    else
    {
        // Programs the command starts must not keep the reader's pipe open.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl.
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    static_cast<void>(std::signal(SIGPIPE, SIG_IGN));
    close();
    const std::scoped_lock lock(mutex_);
    fd_ = fd;
    owns_fd_ = !inherited;
}

bool EventStream::is_open() const
{
    const std::scoped_lock lock(mutex_);
    return fd_ >= 0;
}

void EventStream::close()
{
    const std::scoped_lock lock(mutex_);
    if (fd_ >= 0 && owns_fd_)
    {
        ::close(fd_);
    }
    fd_ = -1;
    owns_fd_ = false;
}

void EventStream::emit(nlohmann::json event)
{
    const std::scoped_lock lock(mutex_);
    if (fd_ < 0)
    {
        return;
    }
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    event["v"] = kEventSchemaVersion;
    event["time_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    const std::string line =
        event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (!write_all(fd_, line))
    {
        if (owns_fd_)
        {
            ::close(fd_);
        }
        fd_ = -1;
    }
}

void EventStream::started(std::string_view command, const std::vector<std::string> &argv)
{
    emit({{"event", "started"},
          {"command", std::string(command)},
          {"argv", argv},
          {"pid", static_cast<long>(::getpid())},
          {"version", std::string(core::tool_version())}});
}

void EventStream::message(std::string_view level, std::string_view text)
{
    emit({{"event", "message"}, {"level", std::string(level)}, {"text", std::string(text)}});
}

void EventStream::step(std::string_view id, std::string_view label, std::string_view status,
                       std::string_view detail)
{
    emit({{"event", "step"},
          {"id", std::string(id)},
          {"label", std::string(label)},
          {"status", std::string(status)},
          {"detail", std::string(detail)}});
}

void EventStream::progress(const ProgressSnapshot &snapshot)
{
    nlohmann::json event = {
        {"event", "progress"},     {"done", snapshot.done},
        {"total", snapshot.total}, {"node_id", snapshot.node_id},
        {"step", snapshot.step},   {"elapsed_seconds", snapshot.elapsed_seconds}};
    if (snapshot.eta_seconds)
    {
        event["eta_seconds"] = *snapshot.eta_seconds;
    }
    emit(std::move(event));
}

void EventStream::summary(std::string_view title,
                          const std::vector<std::pair<std::string, std::string>> &items,
                          const std::vector<std::string> &warnings)
{
    nlohmann::json listed = nlohmann::json::array();
    for (const auto &[label, value] : items)
    {
        listed.push_back({{"label", label}, {"value", value}});
    }
    emit({{"event", "summary"},
          {"title", std::string(title)},
          {"items", std::move(listed)},
          {"warnings", warnings}});
}

void EventStream::finished(int exit_code)
{
    emit({{"event", "finished"},
          {"exit_code", exit_code},
          {"status", exit_code == 0 ? "ok" : "failed"}});
}

std::optional<nlohmann::json> parse_event_line(std::string_view line)
{
    nlohmann::json event = nlohmann::json::parse(line, nullptr, false);
    if (event.is_discarded() || !event.is_object() || !event.contains("event") ||
        !event["event"].is_string())
    {
        return std::nullopt;
    }
    return event;
}

} // namespace alfs::runner
