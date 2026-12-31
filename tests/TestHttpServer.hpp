#pragma once

/// @file TestHttpServer.hpp
/// @brief A loopback HTTP server that answers with scripted responses.

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace alfs::test
{
/// @brief One response of a ScriptedHttpServer.
struct ScriptedResponse
{
    /// @brief Status code and reason, such as "302 Found".
    std::string status = "200 OK";
    /// @brief Extra header lines, each ending in CRLF.
    std::string headers;
    std::string body;
};

/// @brief Answers loopback HTTP requests with a fixed list of responses, in order.
///
/// @details A HEAD request gets the status and headers of its response, with the
/// Content-Length of the body, but not the body.
class ScriptedHttpServer
{
public:
    /// @brief Opens an ephemeral loopback port and starts serving the responses.
    ///
    /// @param responses One response per expected request, in request order.
    /// @throws std::runtime_error If the listener cannot be created or bound.
    explicit ScriptedHttpServer(std::vector<ScriptedResponse> responses)
        : listener_(socket(AF_INET, SOCK_STREAM, 0))
        , responses_(std::move(responses))
    {

        if (listener_ < 0)
        {
            throw std::runtime_error("Unable to create the test HTTP listener.");
        }

        try
        {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = 0;
            if (bind(listener_, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
            {
                throw std::runtime_error("Unable to bind the test HTTP listener.");
            }
            if (listen(listener_, 2) < 0)
            {
                throw std::runtime_error("Unable to listen on the test HTTP port.");
            }

            socklen_t address_length = sizeof(address);
            if (getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &address_length) < 0)
            {
                throw std::runtime_error("Unable to inspect the test HTTP port.");
            }
            port_ = ntohs(address.sin_port);
            worker_ = std::thread([this] { serve(); });
        }
        catch (...)
        {
            close(listener_);
            listener_ = -1;
            throw;
        }
    }

    ScriptedHttpServer(const ScriptedHttpServer &) = delete;
    ScriptedHttpServer &operator=(const ScriptedHttpServer &) = delete;
    ScriptedHttpServer(ScriptedHttpServer &&) = delete;
    ScriptedHttpServer &operator=(ScriptedHttpServer &&) = delete;

    /// @brief Stops the listener and joins its worker thread.
    ///
    /// @throws None.
    ~ScriptedHttpServer()
    {
        if (worker_.joinable())
        {
            shutdown(listener_, SHUT_RDWR);
            worker_.join();
        }
        if (listener_ >= 0)
        {
            close(listener_);
        }
    }

    /// @brief Returns a loopback URL served by this test fixture.
    ///
    /// @param path Absolute URL path, such as "/source.tar.gz".
    /// @return HTTP URL for the fixture's ephemeral port.
    /// @throws None.
    [[nodiscard]] std::string url(std::string_view path) const
    {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }

    /// @brief Returns the request paths observed by the server.
    ///
    /// @return Paths in request order; valid to inspect after joining the worker.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &paths() const { return paths_; }

    /// @brief Returns the request methods observed by the server.
    ///
    /// @return Methods such as "GET" or "HEAD", in request order; valid to inspect after
    ///         joining the worker.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &methods() const { return methods_; }

    /// @brief Returns the User-Agent headers observed by the server.
    ///
    /// @return Headers in request order; valid to inspect after joining the worker.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &user_agents() const { return user_agents_; }

    /// @brief Returns the Authorization header values observed by the server.
    ///
    /// @return One entry per request, in request order; empty where the request
    ///         carried no Authorization header. Valid to inspect after joining.
    /// @throws None.
    [[nodiscard]] const std::vector<std::string> &authorizations() const { return authorizations_; }

    /// @brief Waits for every scripted request and rethrows any server-side failure.
    ///
    /// @throws std::runtime_error If an expected request or response fails.
    void join_and_rethrow()
    {
        if (worker_.joinable())
        {
            worker_.join();
        }
        if (server_error_)
        {
            std::rethrow_exception(server_error_);
        }
    }

private:
    /// @brief Answers one request per scripted response.
    ///
    /// @return None.
    /// @throws std::runtime_error If request handling or response transmission fails.
    void serve()
    {
        try
        {
            for (const ScriptedResponse &response : responses_)
            {
                pollfd listener_poll{.fd = listener_, .events = POLLIN, .revents = 0};
                const int ready = poll(&listener_poll, 1, 10000);
                if (ready <= 0 || (listener_poll.revents & POLLIN) == 0)
                {
                    throw std::runtime_error("Timed out waiting for a test HTTP request.");
                }

                const int client = accept(listener_, nullptr, nullptr);
                if (client < 0)
                {
                    throw std::runtime_error("Unable to accept a test HTTP request.");
                }
                try
                {
                    std::string request;
                    std::array<char, 4096> buffer{};
                    while (request.find("\r\n\r\n") == std::string::npos)
                    {
                        if (request.size() >= 16384)
                        {
                            throw std::runtime_error("Test HTTP request headers are too large.");
                        }
                        const ssize_t received = recv(client, buffer.data(), buffer.size(), 0);
                        if (received <= 0)
                        {
                            throw std::runtime_error("Unable to read a test HTTP request.");
                        }
                        request.append(buffer.data(), static_cast<std::size_t>(received));
                    }

                    methods_.push_back(request.substr(0, request.find(' ')));
                    const std::size_t path_start = request.find(' ') + 1;
                    paths_.push_back(
                        request.substr(path_start, request.find(' ', path_start) - path_start));
                    constexpr std::string_view kUserAgentHeader = "User-Agent: ";
                    const std::size_t user_agent_start = request.find(kUserAgentHeader);
                    if (user_agent_start == std::string::npos)
                    {
                        throw std::runtime_error("Test HTTP request omitted its User-Agent.");
                    }
                    const std::size_t value_start = user_agent_start + kUserAgentHeader.size();
                    const std::size_t value_end = request.find("\r\n", value_start);
                    user_agents_.push_back(request.substr(value_start, value_end - value_start));
                    constexpr std::string_view kAuthorizationHeader = "Authorization: ";
                    const std::size_t authorization_start = request.find(kAuthorizationHeader);
                    if (authorization_start == std::string::npos)
                    {
                        authorizations_.emplace_back();
                    }
                    else
                    {
                        const std::size_t auth_start =
                            authorization_start + kAuthorizationHeader.size();
                        const std::size_t auth_end = request.find("\r\n", auth_start);
                        authorizations_.push_back(
                            request.substr(auth_start, auth_end - auth_start));
                    }

                    const std::string_view body = response.body;
                    const std::string headers =
                        "HTTP/1.1 " + response.status + "\r\n" + response.headers +
                        "Content-Type: application/octet-stream\r\n"
                        "Content-Length: " +
                        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
                    const auto send_all = [client](std::string_view data)
                    {
                        std::size_t sent = 0;
                        while (sent < data.size())
                        {
                            const ssize_t count =
                                send(client, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
                            if (count <= 0)
                            {
                                throw std::runtime_error("Unable to send a test HTTP response.");
                            }
                            sent += static_cast<std::size_t>(count);
                        }
                    };
                    send_all(headers);
                    if (methods_.back() != "HEAD")
                    {
                        send_all(body);
                    }
                }
                catch (...)
                {
                    close(client);
                    throw;
                }
                close(client);
            }
        }
        catch (...)
        {
            server_error_ = std::current_exception();
        }
    }

    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::vector<ScriptedResponse> responses_;
    std::thread worker_;
    std::vector<std::string> user_agents_;
    std::vector<std::string> authorizations_;
    std::vector<std::string> paths_;
    std::vector<std::string> methods_;
    std::exception_ptr server_error_;
};
} // namespace alfs::test
