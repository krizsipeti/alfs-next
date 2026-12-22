/// @file
/// @brief Test helper run inside the sandboxes of `test_sandbox.cpp`: tells whether the
///        sandbox can connect to an abstract UNIX socket.
///
/// @details `abstract_socket_probe <name>` connects a stream socket to the abstract
/// address `@<name>`: a name in the network namespace, not in the file system, like
/// an X server's `@/tmp/.X11-unix/X0`. `abstract_socket_probe --inner` listens on an
/// abstract address the kernel picks and connects to it, as programs inside the
/// sandbox may. The exit status tells the outcome: kConnected, kRefused (no socket
/// has the name in this network namespace), kDenied (`EPERM`: a Landlock scope), or
/// kError. CMake builds it without sanitizers, because it is copied into a chroot,
/// which has no sanitizer runtime.

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <span>
#include <string_view>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace
{
/// @brief Exit status: the connection was made.
constexpr int kConnected = 0;
/// @brief Exit status: no socket has the name in this network namespace (`ECONNREFUSED`).
constexpr int kRefused = 1;
/// @brief Exit status: a security module denied the connection (`EPERM`).
constexpr int kDenied = 2;
/// @brief Exit status: wrong arguments or another failure.
constexpr int kError = 3;

/// @brief An abstract UNIX socket address with the length that names the socket.
struct AbstractAddress
{
    /// @brief The address; `sun_path` starts with a NUL byte.
    sockaddr_un address{};
    /// @brief Bytes of @ref address that belong to it.
    socklen_t length = 0;
};

/// @brief Builds the address of an abstract UNIX socket.
///
/// @param name Name without the leading NUL byte; cut to fit `sun_path`.
/// @return The address.
/// @throws None.
AbstractAddress abstract_address(std::string_view name)
{
    AbstractAddress result;
    result.address.sun_family = AF_UNIX;
    // sun_path[0] stays NUL: the name lives in the abstract namespace.
    const std::size_t copied =
        name.copy(&result.address.sun_path[1], sizeof(result.address.sun_path) - 1);
    result.length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + copied);
    return result;
}

/// @brief Connects a new stream socket to an abstract address and tells the outcome.
///
/// @param address Address to connect to.
/// @param shown Name of the socket in a message.
/// @return kConnected, kRefused, kDenied, or kError.
/// @throws None.
int connect_to(const AbstractAddress &address, std::string_view shown)
{
    const int client = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (client < 0)
    {
        std::cerr << "socket: " << std::strerror(errno) << '\n';
        return kError;
    }
    const int result =
        ::connect(client, reinterpret_cast<const sockaddr *>(&address.address), address.length);
    const int error = errno;
    ::close(client);
    if (result == 0)
        return kConnected;
    std::cerr << "connect @" << shown << ": " << std::strerror(error) << '\n';
    if (error == ECONNREFUSED)
        return kRefused;
    return error == EPERM ? kDenied : kError;
}

/// @brief Listens on an abstract address the kernel picks, then connects to it.
///
/// @return kConnected when the socket made here accepts the connection, else as connect_to().
/// @throws None.
int connect_inner()
{
    const int listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0)
    {
        std::cerr << "socket: " << std::strerror(errno) << '\n';
        return kError;
    }
    AbstractAddress address;
    address.address.sun_family = AF_UNIX;
    address.length = sizeof(address.address);
    // Binding only the address family autobinds: the kernel picks a free abstract name.
    if (::bind(listener, reinterpret_cast<const sockaddr *>(&address.address),
               sizeof(sa_family_t)) != 0 ||
        ::listen(listener, 1) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr *>(&address.address), &address.length) !=
            0)
    {
        std::cerr << "listen on an abstract socket: " << std::strerror(errno) << '\n';
        ::close(listener);
        return kError;
    }
    const int result = connect_to(address, "(made inside)");
    ::close(listener);
    return result;
}
} // namespace

/// @brief Connects to an abstract UNIX socket and exits with the outcome.
///
/// @param argc Argument count.
/// @param argv The socket's name without the leading `@`, or `--inner`.
/// @return kConnected, kRefused, kDenied, or kError.
int main(int argc, char **argv)
{
    const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
    if (arguments.size() != 2)
    {
        std::cerr << "usage: abstract_socket_probe <name> | --inner\n";
        return kError;
    }
    const std::string_view argument = arguments[1];
    if (argument == "--inner")
        return connect_inner();
    return connect_to(abstract_address(argument), argument);
}
