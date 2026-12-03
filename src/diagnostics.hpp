#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <iosfwd>
#include <stdexcept>
#include <string>
#include <string_view>

struct Node;

namespace maindo
{
inline constexpr std::uint32_t no_offset = UINT32_MAX;
// Generated code reports a stack overflow once it reaches this many bytes
// above the end of its thread's stack, leaving room to raise the fault.
inline constexpr std::uintptr_t stack_reserve = 256 * 1024;

struct SourceText
{
    std::string name;
    std::string text;
    std::size_t inspection_prefix = 0;
};

SourceText generated_source(Node &program);
std::string source_window(std::string_view name, std::string_view text, std::uint32_t offset);
std::string source_position(std::string_view text, std::uint32_t offset);
std::string source_trace(std::string_view name, std::string_view text, std::uint32_t offset,
                         std::string_view stage);
std::string source_trace(const SourceText &source, std::uint32_t offset, std::string_view stage);
std::string stack_trace();
std::size_t trace_depth() noexcept;
void trace_offset(std::uint32_t offset) noexcept;
void restore_trace(std::size_t depth) noexcept;
// The site recorded in the innermost frame. Code a caller runs can record its
// own sites there, so a caller restores it before that code's text can go.
struct TraceSite
{
    const char *file = nullptr;
    std::string_view text;
    std::uint32_t offset = no_offset;
};
TraceSite trace_site() noexcept;
void restore_trace(std::size_t depth, const TraceSite &site) noexcept;

// Stack traces omit the frames active when a boundary begins, such as the
// program code that is waiting while a REPL client's input runs.
class TraceBoundary
{
public:
    TraceBoundary() noexcept;
    ~TraceBoundary();
    TraceBoundary(const TraceBoundary &) = delete;
    TraceBoundary &operator=(const TraceBoundary &) = delete;

private:
    std::size_t previous;
};

class Diagnostic : public std::runtime_error
{
public:
    Diagnostic(std::string message, std::string details, std::exception_ptr original = {}, bool includes_trace = false);
    const std::string details;
    const std::exception_ptr original;
    const bool includes_trace;
};

// An arithmetic trap (integer division by zero or overflow) or a stack
// overflow. Unlike every other runtime error, catch does not consume it, so
// it ends the program.
struct Fault final : Diagnostic
{
    explicit Fault(const char *message);
};

void print_error(std::ostream &out, const std::exception &error);
}
