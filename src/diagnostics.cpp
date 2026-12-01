#include "diagnostics.hpp"
#include "eval_internal.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <ostream>
#include <sstream>
#include <utility>
#include <vector>

namespace maindo
{
namespace
{
// Columns count characters (Unicode scalars), not bytes.
struct Position
{
    std::size_t line = 1;
    std::size_t start = 0;
    std::size_t end = 0;
    std::size_t column = 1;
};

Position position(std::string_view text, std::uint32_t offset)
{
    Position result;
    const auto limit = std::min<std::size_t>(offset, text.size());
    for (std::size_t i = 0; i < limit; ++i)
    {
        if (text[i] == '\r' && i + 1 < limit && text[i + 1] == '\n') ++i;
        if (text[i] == '\r' || text[i] == '\n')
        {
            ++result.line;
            result.start = i + 1;
        }
    }
    result.end = limit;
    result.column = utf8::length(text.substr(result.start, limit - result.start)) + 1;
    return result;
}

struct Frame
{
    const char *name;
    const char *file;
    std::string_view text;
    std::uint32_t offset;
};

thread_local std::vector<Frame> frames;
thread_local std::size_t trace_floor = 0;
}

TraceBoundary::TraceBoundary() noexcept : previous(std::exchange(trace_floor, frames.size())) {}
TraceBoundary::~TraceBoundary() { trace_floor = previous; }

std::string source_position(std::string_view text, std::uint32_t offset)
{
    const auto at = position(text, offset);
    return std::to_string(at.line) + ':' + std::to_string(at.column);
}

std::string source_window(std::string_view name, std::string_view text, std::uint32_t offset)
{
    if (offset == no_offset) return {};
    const auto at = position(text, offset);
    const auto end = text.find_first_of("\r\n", at.start);
    const auto line = text.substr(at.start, end == text.npos ? end : end - at.start);
    const auto label = std::to_string(at.line);
    const auto width = std::to_string(at.line + 1).size();
    std::ostringstream out;
    out << name << ':' << label << ':' << at.column << '\n';
    const auto row = [&](std::size_t number, std::string_view contents) {
        const auto digits = std::to_string(number);
        out << ' ' << std::string(width - digits.size(), ' ') << digits << " | " << contents << '\n';
    };
    if (at.start > 0)
    {
        auto previous_end = at.start - 1;
        if (text[previous_end] == '\n' && previous_end > 0 && text[previous_end - 1] == '\r')
            --previous_end;
        const auto newline = previous_end > 0 ? text.find_last_of("\r\n", previous_end - 1) : text.npos;
        const auto start = newline == text.npos ? 0 : newline + 1;
        row(at.line - 1, text.substr(start, previous_end - start));
    }
    row(at.line, line);
    out << ' ' << std::string(width, ' ') << " | ";
    // One pad per character before the caret; tabs stay tabs to keep alignment.
    for (auto before = text.substr(at.start, at.end - at.start); !before.empty();)
    {
        out << (before.front() == '\t' ? '\t' : ' ');
        before.remove_prefix(utf8::decode(before).size);
    }
    out << "^\n";
    if (end != text.npos)
    {
        auto start = end + 1;
        if (text[end] == '\r' && start < text.size() && text[start] == '\n') ++start;
        if (start < text.size())
        {
            const auto next_end = text.find_first_of("\r\n", start);
            row(at.line + 1, text.substr(start, next_end == text.npos ? next_end : next_end - start));
        }
    }
    return out.str();
}

std::string source_trace(std::string_view name, std::string_view text, std::uint32_t offset,
                         std::string_view stage)
{
    if (offset == no_offset || name.empty()) return {};
    return source_window(name, text, offset) + "Source trace\n  at " + std::string(stage) + " (" +
        std::string(name) + ':' + source_position(text, offset) + ")\n";
}

std::string source_trace(const SourceText &source, std::uint32_t offset, std::string_view stage)
{
    return source_trace(source.name, source.text, offset, stage);
}

std::string stack_trace()
{
    const auto floor = std::min(trace_floor, frames.size());
    if (frames.size() == floor) return {};
    std::ostringstream out;
    const auto end = frames.rend() - static_cast<std::ptrdiff_t>(floor);
    auto origin = std::find_if(frames.rbegin(), end, [](const Frame &frame) {
        return frame.offset != no_offset && !std::string_view(frame.file).starts_with("<builtin>/maindo/");
    });
    // Inside a boundary, library frames alone do not locate the error.
    if (origin == end && floor == 0)
        origin = std::find_if(frames.rbegin(), end, [](const Frame &frame) {
            return frame.offset != no_offset;
        });
    if (origin != end) out << source_window(origin->file, origin->text, origin->offset);
    out << "Stack trace (most recent call first)\n";
    for (auto it = frames.rbegin(); it != end; ++it)
    {
        out << "  at " << it->name << " (" << it->file;
        if (it->offset != no_offset) out << ':' << source_position(it->text, it->offset);
        out << ")\n";
    }
    return out.str();
}

std::size_t trace_depth() noexcept { return frames.size(); }

void trace_offset(std::uint32_t offset) noexcept
{
    if (offset != no_offset && !frames.empty()) frames.back().offset = offset;
}

void restore_trace(std::size_t depth) noexcept
{
    if (frames.size() > depth) frames.resize(depth);
}

extern "C" void md_trace_enter(const char *name, const char *file, const char *text, std::uint64_t length)
{
    frames.push_back({name, file, {text, length}, no_offset});
}

extern "C" void md_trace_site(const char *file, const char *text, std::uint64_t length,
                              std::uint32_t offset)
{
    if (frames.empty()) return;
    auto &frame = frames.back();
    frame.file = file;
    frame.text = {text, length};
    frame.offset = offset;
}

extern "C" void md_trace_leave() { frames.pop_back(); }
extern "C" std::uint64_t md_trace_depth() { return trace_depth(); }

Diagnostic::Diagnostic(std::string message, std::string details, std::exception_ptr original,
                       bool includes_trace)
    : std::runtime_error(std::move(message)), details(std::move(details)),
      original(std::move(original)), includes_trace(includes_trace)
{
}

Fault::Fault(const char *message) : Diagnostic(message, stack_trace(), {}, true) {}

void print_error(std::ostream &out, const std::exception &error)
{
    out << "maindo: " << error.what() << '\n';
    if (auto *diagnostic = dynamic_cast<const Diagnostic *>(&error))
        out << diagnostic->details;
    else if (auto *raised = dynamic_cast<const Raised *>(&error)) out << raised->details;
}
}
