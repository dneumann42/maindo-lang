#include "http_repl.hpp"
#include "state.hpp"
#include "../eval_internal.hpp"
#include "../primitives.hpp"
#include "../runtime.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <list>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace maindo::runtime_detail
{
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto max_header = 8192u;
constexpr auto max_body = 256u * 1024;
thread_local bool remote_evaluation = false;
thread_local unsigned deferred = 0;

struct FileDescriptor
{
    explicit FileDescriptor(int fd) : fd(fd) {}
    ~FileDescriptor() { if (fd >= 0) close(fd); }
    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;
    int fd;
};

[[noreturn]] void socket_error(const char *action)
{
    throw std::system_error(errno, std::generic_category(), action);
}

std::string generate_token()
{
    std::array<unsigned char, 32> bytes;
    std::size_t offset = 0;
    while (offset < bytes.size())
    {
        const auto count = getrandom(bytes.data() + offset, bytes.size() - offset, 0);
        if (count > 0) offset += count;
        else if (count == 0) throw std::runtime_error("could not generate HTTP REPL credentials");
        else if (errno != EINTR) socket_error("generate HTTP REPL credentials");
    }

    constexpr std::string_view hex = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (const auto byte : bytes)
    {
        token += hex[byte >> 4];
        token += hex[byte & 15];
    }
    return token;
}

std::string credential_directory() { return "/tmp/maindo-repl-" + std::to_string(geteuid()); }

unsigned port_number(const Object &value)
{
    const auto *integer = value.get_if<Int>();
    if (!integer) throw std::runtime_error("HTTP REPL port must be an integer");
    if (integer->value < 0 || integer->value > 65535)
        throw std::runtime_error("HTTP REPL port must be between 0 and 65535");
    return static_cast<unsigned>(integer->value);
}

struct Credentials
{
    std::string token = generate_token();
    FileDescriptor directory{-1};
    std::string pending;
    std::string published;

    void publish(unsigned port)
    {
        const auto owner = geteuid();
        const auto path = credential_directory();
        if (mkdir(path.c_str(), 0700) < 0 && errno != EEXIST)
            socket_error("create HTTP REPL credential directory");
        directory.fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (directory.fd < 0) socket_error("open HTTP REPL credential directory");
        struct stat info{};
        if (fstat(directory.fd, &info) < 0) socket_error("inspect HTTP REPL credential directory");
        if (info.st_uid != owner || (info.st_mode & 0777) != 0700)
            throw std::runtime_error("HTTP REPL credential directory must be owned by the current user and have mode 0700");

        // The socket reserves this port until after credential cleanup.
        auto name = std::to_string(port) + ".authorization";
        auto temporary = name + ".tmp";
        if (unlinkat(directory.fd, temporary.c_str(), 0) < 0 && errno != ENOENT)
            socket_error("remove stale HTTP REPL temporary credential");
        const FileDescriptor file(openat(directory.fd, temporary.c_str(),
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (file.fd < 0) socket_error("create HTTP REPL credential file");
        pending = std::move(temporary);
        if (fchmod(file.fd, 0600) < 0) socket_error("set HTTP REPL credential file permissions");

        const auto header = "Authorization: Bearer " + token + "\n";
        auto remaining = std::string_view(header);
        while (!remaining.empty())
        {
            const auto count = write(file.fd, remaining.data(), remaining.size());
            if (count > 0) remaining.remove_prefix(count);
            else if (count == 0) throw std::runtime_error("could not write HTTP REPL credentials");
            else if (errno != EINTR) socket_error("write HTTP REPL credentials");
        }
        if (renameat(directory.fd, pending.c_str(), directory.fd, name.c_str()) < 0)
            socket_error("publish HTTP REPL credential file");
        published = std::move(name);
        pending.clear();
    }

    ~Credentials()
    {
        if (!pending.empty()) unlinkat(directory.fd, pending.c_str(), 0);
        if (!published.empty()) unlinkat(directory.fd, published.c_str(), 0);
    }
};

struct ProtocolError
{
    std::string_view status;
};

bool ready(int fd, short events, Clock::time_point deadline)
{
    pollfd descriptor{fd, events, 0};
    while (Clock::now() < deadline)
    {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        const auto count = ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if (count > 0) return true;
        if (count == 0 || errno != EINTR) break;
    }
    return false;
}

bool authorized(std::string_view value, std::string_view expected)
{
    if (value.size() != expected.size()) return false;
    unsigned difference = 0;
    for (std::size_t i = 0; i < value.size(); ++i)
        difference |= static_cast<unsigned char>(value[i] ^ expected[i]);
    return difference == 0;
}

// One client connection. The server reads requests from many connections at
// once, so an idle or slow client cannot delay another client's request.
struct Connection
{
    enum class Phase { Reading, Queued, Offered, Evaluating, Writing };

    explicit Connection(int fd) : socket(fd) {}

    FileDescriptor socket;
    Phase phase = Phase::Reading;
    bool authenticated = false;
    Clock::time_point deadline = Clock::now() + 2s;
    std::string input;
    std::optional<std::size_t> body;
    std::size_t size = 0;
    std::string output;
    std::size_t sent = 0;
};

// Parses the request received so far. Returns the body once all of it has
// arrived, or nothing while more input is needed.
std::optional<std::string> parse_request(Connection &connection, std::string_view token)
{
    const auto &input = connection.input;
    if (!connection.body)
    {
        const auto end = input.find("\r\n\r\n");
        if (end == std::string::npos)
        {
            if (input.size() >= max_header) throw ProtocolError{"431 Request Header Fields Too Large"};
            return std::nullopt;
        }
        if (end + 4 > max_header) throw ProtocolError{"431 Request Header Fields Too Large"};

        auto header = std::string_view(input).substr(0, end);
        const auto first = header.substr(0, header.find("\r\n"));
        if (first != "POST /eval HTTP/1.1" && first != "POST /eval HTTP/1.0")
            throw ProtocolError{"404 Not Found"};
        header.remove_prefix(first.size());
        std::optional<std::size_t> size;
        bool authenticated = false;
        while (!header.empty())
        {
            header.remove_prefix(2);
            const auto line = header.substr(0, header.find("\r\n"));
            header.remove_prefix(line.size());
            const auto colon = line.find(':');
            if (colon == std::string_view::npos) throw ProtocolError{"400 Bad Request"};
            std::string name(line.substr(0, colon));
            for (auto &c : name)
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            const auto field = line.substr(colon + 1);
            auto value = field.substr(std::min(field.find_first_not_of(" \t"), field.size()));
            if (name == "transfer-encoding") throw ProtocolError{"400 Bad Request"};
            if (name == "authorization")
            {
                if (authenticated || !value.starts_with("Bearer ") || !authorized(value.substr(7), token))
                    throw ProtocolError{"401 Unauthorized"};
                authenticated = true;
            }
            if (name == "content-length")
            {
                std::size_t length = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), length);
                if (size || parsed.ec != std::errc{} || parsed.ptr != value.end())
                    throw ProtocolError{"400 Bad Request"};
                size = length;
            }
        }
        if (!authenticated) throw ProtocolError{"401 Unauthorized"};
        if (!size) throw ProtocolError{"411 Length Required"};
        if (*size > max_body) throw ProtocolError{"413 Content Too Large"};
        connection.body = end + 4;
        connection.size = *size;
    }
    if (input.size() - *connection.body < connection.size) return std::nullopt;
    return input.substr(*connection.body, connection.size);
}

void start_response(Connection &connection, std::string_view status, std::string_view text)
{
    connection.output = "HTTP/1.1 " + std::string(status) + "\r\nContent-Type: text/plain; charset=utf-8\r\n"
                        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n"
                        "Content-Length: " + std::to_string(text.size()) + "\r\n\r\n";
    connection.output += text;
    connection.sent = 0;
    connection.phase = Connection::Phase::Writing;
    connection.deadline = Clock::now() + 2s;
}
}

struct HttpRepl::State
{
    // Connections that have not sent a complete authorized request. When more
    // arrive, the oldest is dropped, so a stream of idle connections cannot
    // keep a valid client from being read.
    static constexpr std::size_t max_unauthenticated = 16;

    FileDescriptor listener{socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    FileDescriptor wake{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    Credentials credentials;
    Evaluate evaluate;
    unsigned port;
    std::mutex mutex;
    std::optional<std::string> pending;
    std::optional<HttpReplResult> result;
    std::jthread worker;

    State(unsigned requested, Evaluate evaluator)
        : evaluate(std::move(evaluator))
    {
        if (listener.fd < 0) socket_error("create HTTP REPL socket");
        if (wake.fd < 0) socket_error("create HTTP REPL event");
        const int reuse = 1;
        if (setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
            socket_error("configure HTTP REPL socket");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(requested);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener.fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0)
            socket_error("bind HTTP REPL to loopback");
        if (listen(listener.fd, 64) < 0) socket_error("listen for HTTP REPL requests");
        socklen_t size = sizeof(address);
        if (getsockname(listener.fd, reinterpret_cast<sockaddr *>(&address), &size) < 0)
            socket_error("read HTTP REPL port");
        port = ntohs(address.sin_port);
        credentials.publish(port);
        worker = std::jthread([this](std::stop_token stop) { serve(stop); });
    }

    void signal()
    {
        const std::uint64_t one = 1;
        while (write(wake.fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }

    // Serves every connection from one thread. Only one request at a time is
    // handed to the program, which evaluates it at its next checkpoint.
    void serve(std::stop_token stop)
    {
        std::list<Connection> connections;
        std::list<std::pair<Connection *, std::string>> queue;
        Connection *active = nullptr;
        std::vector<pollfd> descriptors;
        std::vector<Connection *> polled;
        while (!stop.stop_requested())
        {
            auto now = Clock::now();
            if (active) settle(active, now);
            if (!active && !queue.empty())
            {
                active = queue.front().first;
                {
                    std::lock_guard lock(mutex);
                    pending.emplace(std::move(queue.front().second));
                }
                queue.pop_front();
                active->phase = Connection::Phase::Offered;
                active->deadline = now + 2s;
            }

            for (auto &connection : connections)
                if (connection.phase == Connection::Phase::Reading && now >= connection.deadline)
                    start_response(connection, "400 Bad Request", "400 Bad Request");
            std::erase_if(connections, [&](const Connection &connection) {
                return connection.phase == Connection::Phase::Writing && now >= connection.deadline;
            });

            descriptors.assign({{listener.fd, POLLIN, 0}, {wake.fd, POLLIN, 0}});
            polled.clear();
            auto deadline = now + 50ms;
            for (auto &connection : connections)
            {
                short events = 0;
                if (connection.phase == Connection::Phase::Reading) events = POLLIN;
                else if (connection.phase == Connection::Phase::Writing) events = POLLOUT;
                if (connection.phase == Connection::Phase::Reading ||
                    connection.phase == Connection::Phase::Writing ||
                    connection.phase == Connection::Phase::Offered)
                    deadline = std::min(deadline, connection.deadline);
                if (!events) continue;
                descriptors.push_back({connection.socket.fd, events, 0});
                polled.push_back(&connection);
            }
            const auto wait = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
            const auto count = ::poll(descriptors.data(), descriptors.size(),
                                      static_cast<int>(std::max<std::int64_t>(wait.count(), 0)));
            if (count <= 0) continue;

            if (descriptors[1].revents)
            {
                std::uint64_t value = 0;
                while (read(wake.fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
            }
            for (std::size_t i = 0; i < polled.size(); ++i)
            {
                if (!descriptors[i + 2].revents) continue;
                auto &connection = *polled[i];
                if (connection.phase == Connection::Phase::Reading) receive(connection, queue);
                else transmit(connection);
            }
            std::erase_if(connections, [](const Connection &connection) {
                return connection.phase == Connection::Phase::Writing &&
                       connection.sent == connection.output.size();
            });
            if (descriptors[0].revents) accept_clients(connections);
        }
    }

    // Advance the request after the program accepts it or returns a response.
    void settle(Connection *&active, Clock::time_point now)
    {
        std::unique_lock lock(mutex);
        if (active->phase == Connection::Phase::Offered && !pending) active->phase = Connection::Phase::Evaluating;
        if (active->phase == Connection::Phase::Offered && now >= active->deadline)
        {
            pending.reset();
            lock.unlock();
            start_response(*active, "503 Service Unavailable", "Program has not reached a REPL checkpoint.\n");
            active = nullptr;
            return;
        }
        if (active->phase != Connection::Phase::Evaluating || !result) return;
        auto response = std::move(*result);
        result.reset();
        lock.unlock();
        start_response(*active, response.success ? "200 OK" : "422 Unprocessable Content", response.text);
        active = nullptr;
    }

    void receive(Connection &connection, std::list<std::pair<Connection *, std::string>> &queue)
    {
        try
        {
            char buffer[4096];
            while (true)
            {
                const auto length = recv(connection.socket.fd, buffer, sizeof(buffer), 0);
                if (length > 0) connection.input.append(buffer, length);
                else if (length < 0 && errno == EINTR) continue;
                else if (length < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
                else throw ProtocolError{"400 Bad Request"};
                if (auto source = parse_request(connection, credentials.token))
                {
                    connection.authenticated = true;
                    connection.phase = Connection::Phase::Queued;
                    connection.input.clear();
                    queue.emplace_back(&connection, std::move(*source));
                    return;
                }
            }
        }
        catch (const ProtocolError &error) { start_response(connection, error.status, error.status); }
    }

    static void transmit(Connection &connection)
    {
        while (connection.sent < connection.output.size())
        {
            const auto written = send(connection.socket.fd, connection.output.data() + connection.sent,
                                      connection.output.size() - connection.sent, MSG_NOSIGNAL);
            if (written > 0) connection.sent += written;
            else if (written < 0 && errno == EINTR) continue;
            else if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            else
            {
                connection.sent = connection.output.size();
                return;
            }
        }
    }

    void accept_clients(std::list<Connection> &connections)
    {
        while (true)
        {
            const auto fd = accept4(listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) return;
            const auto unauthenticated = std::ranges::count_if(connections, [](const Connection &connection) {
                return !connection.authenticated;
            });
            if (static_cast<std::size_t>(unauthenticated) >= max_unauthenticated)
                connections.erase(std::ranges::find_if(connections, [](const Connection &connection) {
                    return !connection.authenticated;
                }));
            connections.emplace_back(fd);
        }
    }

    bool poll()
    {
        if (remote_evaluation) return false;
        std::optional<std::string> source;
        {
            std::lock_guard lock(mutex);
            if (!pending) return false;
            source = std::exchange(pending, {});
        }
        signal();
        remote_evaluation = true;
        struct Restore { ~Restore() { remote_evaluation = false; } } restore;
        const TraceBoundary boundary;
        auto response = evaluate(std::move(*source));
        {
            std::lock_guard lock(mutex);
            result.emplace(std::move(response));
        }
        signal();
        return true;
    }
};

HttpRepl::HttpRepl(unsigned port, Evaluate evaluate)
    : state(std::make_unique<State>(port, std::move(evaluate))) {}

HttpRepl::~HttpRepl() = default;
unsigned HttpRepl::port() const { return state->port; }
bool HttpRepl::poll() { return state->poll(); }

unsigned start_http_repl(const Object &port, std::function<bool(std::string)> action)
{
    const auto requested = port_number(port);
    if (!modules) throw std::runtime_error("HTTP REPL requires an active program");
    if (modules->http_repl) throw std::runtime_error("the program already has an HTTP REPL");
    auto *program = modules;
    modules->http_repl = std::make_unique<HttpRepl>(requested,
        [program, action = std::move(action)](std::string source) -> HttpReplResult {
            Boxes values;
            Installed installed(program, &values);
            std::ostringstream output;
            auto success = true;
            try
            {
                maindo::with_captured_output(output, [&] { success = action(std::move(source)); });
            }
            catch (const maindo::Raised &error)
            {
                success = false;
                output << error.what() << '\n' << error.details;
            }
            catch (const std::exception &error)
            {
                success = false;
                maindo::print_error(output, error);
            }
            return {success, std::move(output).str()};
        });
    return modules->http_repl->port();
}

HttpReplResult remote_http_eval(const Object &port_value, std::string_view source)
{
    const auto port = port_number(port_value);
    if (port == 0) throw std::runtime_error("connect to an HTTP REPL with its bound port, not 0");
    if (source.size() > max_body) throw std::runtime_error("HTTP REPL input is too large");
    const auto unavailable = [&](std::string_view reason) {
        return std::runtime_error("cannot connect to the HTTP REPL on 127.0.0.1:" + std::to_string(port) +
                                  ": " + std::string(reason));
    };

    // Trust only credentials in this user's private directory.
    const auto path = credential_directory();
    const FileDescriptor directory(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (directory.fd < 0 || fstat(directory.fd, &info) < 0 || info.st_uid != geteuid() ||
        (info.st_mode & 0777) != 0700)
        throw unavailable("no credentials; is a program serving it?");
    const auto name = std::to_string(port) + ".authorization";
    const FileDescriptor file(openat(directory.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (file.fd < 0 || fstat(file.fd, &info) < 0 || info.st_uid != geteuid() || (info.st_mode & 0077))
        throw unavailable("no credentials; is a program serving it?");
    std::string header;
    char buffer[4096];
    for (;;)
    {
        const auto count = read(file.fd, buffer, sizeof(buffer));
        if (count > 0) header.append(buffer, count);
        else if (count == 0) break;
        else if (errno != EINTR) socket_error("read HTTP REPL credentials");
        if (header.size() > 1024) throw unavailable("malformed credentials");
    }
    while (!header.empty() && (header.back() == '\n' || header.back() == '\r')) header.pop_back();
    if (!header.starts_with("Authorization: Bearer ") || header.find_first_of("\r\n") != std::string::npos)
        throw unavailable("malformed credentials");

    const FileDescriptor connection(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (connection.fd < 0) socket_error("create HTTP REPL client socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(connection.fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0)
    {
        if (errno != EINPROGRESS) throw unavailable(std::generic_category().message(errno));
        if (!ready(connection.fd, POLLOUT, Clock::now() + 2s)) throw unavailable("connection timed out");
        int error = 0;
        socklen_t size = sizeof(error);
        if (getsockopt(connection.fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0) error = errno;
        if (error) throw unavailable(std::generic_category().message(error));
    }

    const auto request = "POST /eval HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n" + header +
                         "\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: " +
                         std::to_string(source.size()) + "\r\nConnection: close\r\n\r\n";
    auto deadline = Clock::now() + 5s;
    for (auto part : {std::string_view(request), source})
        while (!part.empty())
        {
            if (!ready(connection.fd, POLLOUT, deadline)) throw unavailable("request timed out");
            const auto written = send(connection.fd, part.data(), part.size(), MSG_NOSIGNAL);
            if (written > 0) part.remove_prefix(written);
            else if (written < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                throw unavailable(std::generic_category().message(errno));
        }

    // Compiling the input can take a while, so wait longer for the reply.
    deadline = Clock::now() + 120s;
    std::string reply;
    for (;;)
    {
        if (!ready(connection.fd, POLLIN, deadline)) throw unavailable("no reply from the program");
        const auto length = recv(connection.fd, buffer, sizeof(buffer), 0);
        if (length > 0) reply.append(buffer, length);
        else if (length == 0) break;
        else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            throw unavailable(std::generic_category().message(errno));
        if (reply.size() > max_body * 64) throw unavailable("reply is too large");
    }
    const auto end = reply.find("\r\n\r\n");
    const auto status_line = std::string_view(reply).substr(0, reply.find("\r\n"));
    if (end == std::string::npos || !status_line.starts_with("HTTP/1.") || status_line.size() < 12)
        throw unavailable("malformed reply");
    const auto status = status_line.substr(9, 3);
    auto body = reply.substr(end + 4);
    if (status == "200") return {true, std::move(body)};
    if (status == "422") return {false, std::move(body)};
    return {false, "HTTP REPL replied " + std::string(status_line.substr(9)) + ": " + body};
}

DeferHttpRepl::DeferHttpRepl() { ++deferred; }
DeferHttpRepl::~DeferHttpRepl() { --deferred; }

bool has_http_repl()
{
    return !deferred && modules && ExecutionLock::owns_current_program() &&
           modules->http_repl && !modules->reload_undo;
}

bool poll_http_repl()
{
    return has_http_repl() && modules->http_repl->poll();
}

void require_local_terminal_input()
{
    if (remote_evaluation) throw std::runtime_error("terminal input is unavailable in the HTTP REPL");
}
}
