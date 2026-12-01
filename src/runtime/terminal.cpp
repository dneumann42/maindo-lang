#include "../runtime.hpp"
#include "http_repl.hpp"
#include <atomic>
#include <cerrno>
#include <pthread.h>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <system_error>
#include <unistd.h>

namespace maindo
{
std::mutex &console_input_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::mutex &interrupt_handler_mutex()
{
    static std::mutex mutex;
    return mutex;
}

void write_console(std::string_view text)
{
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    std::cout << text << std::flush;
    if (!std::cout) throw std::runtime_error("write to stdout failed");
}

namespace
{
std::atomic<bool> input_interrupted{false};
static_assert(decltype(input_interrupted)::is_always_lock_free);

void interrupt_input(int)
{
    input_interrupted.store(true, std::memory_order_relaxed);
}

class InputInterrupt
{
public:
    InputInterrupt()
    {
        sigset_t interrupt;
        sigemptyset(&interrupt);
        sigaddset(&interrupt, SIGINT);
        if (const auto error = pthread_sigmask(SIG_BLOCK, &interrupt, &previous_mask))
            throw std::system_error(error, std::generic_category(), "block SIGINT");

        struct sigaction action{};
        action.sa_handler = interrupt_input;
        sigemptyset(&action.sa_mask);
        input_interrupted.store(false, std::memory_order_relaxed);
        if (sigaction(SIGINT, &action, &previous_action) == -1)
        {
            const auto error = errno;
            pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr);
            throw std::system_error(error, std::generic_category(), "handle SIGINT");
        }
        wait_mask = previous_mask;
        sigdelset(&wait_mask, SIGINT);
    }

    ~InputInterrupt()
    {
        sigaction(SIGINT, &previous_action, nullptr);
        pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr);
    }

    sigset_t wait_mask{};

private:
    std::unique_lock<std::mutex> handler_lock{interrupt_handler_mutex()};
    sigset_t previous_mask{};
    struct sigaction previous_action{};
};

class NonblockingInput
{
public:
    NonblockingInput() : flags(fcntl(STDIN_FILENO, F_GETFL))
    {
        if (flags == -1 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) == -1)
            throw std::system_error(errno, std::generic_category(), "configure stdin");
    }

    ~NonblockingInput()
    {
        fcntl(STDIN_FILENO, F_SETFL, flags);
    }

private:
    int flags;
};
}

namespace
{
winsize terminal_dimensions()
{
    winsize size{};
    for (const int fd : {STDOUT_FILENO, STDIN_FILENO})
        if (ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col && size.ws_row)
            return size;
    return {};
}
}

Object terminal_size()
{
    const auto size = terminal_dimensions();
    if (!size.ws_col) return Nothing{};
    Record result;
    result.values.emplace(Symbol{"width"}, Int{size.ws_col});
    result.values.emplace(Symbol{"height"}, Int{size.ws_row});
    return result;
}

bool wait_terminal_input(std::int64_t columns, std::int64_t rows)
{
    runtime_detail::require_local_terminal_input();
    std::lock_guard input_lock(console_input_mutex());
    pollfd input{STDIN_FILENO, POLLIN, 0};
    for (;;)
    {
        const auto size = terminal_dimensions();
        if (size.ws_col && (size.ws_col != columns || size.ws_row != rows)) return false;
        // A remote evaluation may have changed what the screen shows.
        if (runtime_detail::poll_http_repl()) return false;
        const auto timeout = size.ws_col ? 75 : -1;
        const auto ready = poll(&input, 1, runtime_detail::has_http_repl() ? 50 : timeout);
        if (ready > 0) return true;
        if (ready < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "wait for terminal input");
    }
}

std::string read_terminal_byte(int timeout_ms)
{
    runtime_detail::require_local_terminal_input();
    std::lock_guard input_lock(console_input_mutex());
    const bool checkpoint = timeout_ms < 0 && runtime_detail::has_http_repl();
    if (timeout_ms >= 0 || checkpoint)
    {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        for (;;)
        {
            if (checkpoint) runtime_detail::poll_http_repl();
            const auto ready = poll(&input, 1, checkpoint ? 50 : timeout_ms);
            if (ready > 0) break;
            if (ready == 0 && !checkpoint) return {};
            if (ready < 0 && errno != EINTR)
                throw std::system_error(errno, std::generic_category(), "wait for terminal byte");
        }
    }

    char byte;
    ssize_t count;
    do { count = read(STDIN_FILENO, &byte, 1); }
    while (count < 0 && errno == EINTR);
    if (count < 0)
        throw std::system_error(errno, std::generic_category(), "read terminal byte");
    return count == 0 ? std::string{} : std::string(1, byte);
}

Object read_terminal_paste()
{
    runtime_detail::require_local_terminal_input();
    std::lock_guard input_lock(console_input_mutex());
    constexpr std::string_view end = "\x1b[201~";
    std::string text;
    for (;;)
    {
        char byte;
        const auto count = read(STDIN_FILENO, &byte, 1);
        if (count == 0) return String{std::move(text)};
        if (count < 0)
        {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "read terminal paste");
        }
        text.push_back(byte);
        if (text.ends_with(end))
        {
            text.resize(text.size() - end.size());
            return String{std::move(text)};
        }
    }
}

Object read_input_line(const std::string &prompt)
{
    runtime_detail::require_local_terminal_input();
    std::lock_guard input_lock(console_input_mutex());
    InputInterrupt interrupt;
    NonblockingInput input;
    write_console(prompt);

    std::string line;
    while (!input_interrupted.load(std::memory_order_relaxed))
    {
        runtime_detail::poll_http_repl();
        // Another host thread may receive SIGINT without waking this wait.
        const timespec timeout{0, 50'000'000};
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(STDIN_FILENO, &readable);
        const auto ready = pselect(STDIN_FILENO + 1, &readable, nullptr, nullptr, &timeout,
                                   &interrupt.wait_mask);
        if (ready == -1)
        {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "wait for stdin");
        }
        if (input_interrupted.load(std::memory_order_relaxed)) break;
        if (!ready) continue;

        char next;
        const auto count = read(STDIN_FILENO, &next, 1);
        if (count == -1)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            throw std::system_error(errno, std::generic_category(), "read stdin");
        }
        if (count == 0 && line.empty()) return Nothing{};
        if (count == 0 || next == '\n') return String{std::move(line)};
        line.push_back(next);
    }
    return Nothing{};
}
}
