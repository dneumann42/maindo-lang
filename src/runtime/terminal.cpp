#include "../runtime.hpp"
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <system_error>
#include <unistd.h>

namespace maindo
{
namespace
{
volatile std::sig_atomic_t input_interrupted = 0;

void interrupt_input(int)
{
    input_interrupted = 1;
}

class InputInterrupt
{
public:
    InputInterrupt()
    {
        sigset_t interrupt;
        sigemptyset(&interrupt);
        sigaddset(&interrupt, SIGINT);
        if (sigprocmask(SIG_BLOCK, &interrupt, &previous_mask) == -1)
            throw std::system_error(errno, std::generic_category(), "block SIGINT");

        struct sigaction action{};
        action.sa_handler = interrupt_input;
        sigemptyset(&action.sa_mask);
        input_interrupted = 0;
        if (sigaction(SIGINT, &action, &previous_action) == -1)
        {
            const auto error = errno;
            sigprocmask(SIG_SETMASK, &previous_mask, nullptr);
            throw std::system_error(error, std::generic_category(), "handle SIGINT");
        }
        wait_mask = previous_mask;
        sigdelset(&wait_mask, SIGINT);
    }

    ~InputInterrupt()
    {
        sigprocmask(SIG_SETMASK, &previous_mask, nullptr);
        sigaction(SIGINT, &previous_action, nullptr);
    }

    sigset_t wait_mask{};

private:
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
    pollfd input{STDIN_FILENO, POLLIN, 0};
    for (;;)
    {
        const auto size = terminal_dimensions();
        if (size.ws_col && (size.ws_col != columns || size.ws_row != rows)) return false;
        const auto ready = poll(&input, 1, size.ws_col ? 75 : -1);
        if (ready > 0) return true;
        if (ready < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "wait for terminal input");
    }
}

std::string read_terminal_byte(int timeout_ms)
{
    if (timeout_ms >= 0)
    {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        int ready;
        do { ready = poll(&input, 1, timeout_ms); }
        while (ready < 0 && errno == EINTR);
        if (ready == 0) return {};
        if (ready < 0)
            throw std::system_error(errno, std::generic_category(), "wait for terminal byte");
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
    InputInterrupt interrupt;
    NonblockingInput input;
    std::cout << prompt << std::flush;
    if (!std::cout) throw std::runtime_error("write prompt to stdout failed");

    std::string line;
    while (!input_interrupted)
    {
        // Unblock SIGINT atomically with the wait so a Ctrl+C at the prompt is caught.
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(STDIN_FILENO, &readable);
        if (pselect(STDIN_FILENO + 1, &readable, nullptr, nullptr, nullptr,
                    &interrupt.wait_mask) == -1)
        {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "wait for stdin");
        }
        if (input_interrupted) break;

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
