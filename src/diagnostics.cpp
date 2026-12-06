#include "diagnostics.hpp"
#include "eval_internal.hpp"
#include "profile.hpp"
#include "utf8.hpp"

#include <pthread.h>

#include <algorithm>
#include <cstdlib>
#include <deque>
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

// A leading byte order mark is not part of the first line.
std::size_t content_start(std::string_view text)
{
    return text.starts_with("\xEF\xBB\xBF") ? 3 : 0;
}

Position position(std::string_view text, std::uint32_t offset)
{
    Position result;
    result.start = content_start(text);
    auto limit = std::clamp<std::size_t>(offset, result.start, std::max(result.start, text.size()));
    // The \n of a \r\n ends the same line as its \r.
    if (limit < text.size() && text[limit] == '\n' && limit > result.start && text[limit - 1] == '\r')
        --limit;
    for (std::size_t i = result.start; i < limit; ++i)
    {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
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
    // The frame replays a failed native integer region on the boxed path.
    bool replay = false;
};

thread_local std::vector<Frame> frames;

struct UiStage
{
    std::size_t depth;
    profile::Stage stage;
    UiStage(std::size_t depth, const char *name) : depth(depth), stage(name) {}
};

thread_local std::deque<UiStage> ui_stages;
const bool profile_ui = std::getenv("MAINDO_PROFILE_UI") != nullptr;

const char *ui_stage_name(std::string_view name)
{
    if (name == "gallery-view" || name == "duck-view") return "ui: build view";
    if (name == "dispatch-input") return "ui: dispatch input";
    if (name == "frame") return "ui: layout and mount";
    if (name == "draw-queue") return "ui: build draw queue";
    if (name == "render-checked") return "ui: render frame";
    return nullptr;
}
thread_local std::size_t trace_floor = 0;
// One past the index of the frame whose replay disables native regions.
thread_local std::size_t replay_frame = 0;
thread_local std::uintptr_t stack_end = 0;

[[gnu::cold, gnu::noinline]] std::uintptr_t find_stack_end() noexcept
{
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) != 0) return 1;
    void *low = nullptr;
    std::size_t size = 0;
    const bool found = pthread_attr_getstack(&attributes, &low, &size) == 0;
    pthread_attr_destroy(&attributes);
    return found && size > 2 * stack_reserve ? reinterpret_cast<std::uintptr_t>(low) : 1;
}

[[gnu::always_inline]] inline std::uintptr_t current_stack_end() noexcept
{
    if (!stack_end) [[unlikely]] stack_end = find_stack_end();
    return stack_end;
}
}

// The lowest address of this thread's stack, or 1 when it is unknown.
// Code running within stack_reserve bytes of it reports a stack overflow.
// Code on any other stack is never within that window.
extern "C" std::uintptr_t md_stack_end() noexcept { return current_stack_end(); }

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
    if (at.line > 1)
    {
        auto previous_end = at.start - 1;
        if (text[previous_end] == '\n' && previous_end > 0 && text[previous_end - 1] == '\r')
            --previous_end;
        const auto newline = previous_end > 0 ? text.find_last_of("\r\n", previous_end - 1) : text.npos;
        const auto start = newline == text.npos ? content_start(text) : newline + 1;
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
    // Deep recursion would print one line per frame, so runs of an identical
    // line are folded, and the middle of a still-long trace is elided.
    std::vector<std::pair<std::string, std::size_t>> lines;
    for (auto it = frames.rbegin(); it != end; ++it)
    {
        std::string line = "  at " + std::string(it->name) + " (" + std::string(it->file);
        if (it->offset != no_offset) line += ':' + source_position(it->text, it->offset);
        line += ")\n";
        if (!lines.empty() && lines.back().first == line) ++lines.back().second;
        else lines.emplace_back(std::move(line), 1);
    }
    constexpr std::size_t head = 40, tail = 20;
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        if (lines.size() > head + tail + 1 && i == head)
        {
            std::size_t omitted = 0;
            for (; i < lines.size() - tail; ++i) omitted += lines[i].second;
            out << "  ... " << omitted << " more frames\n";
        }
        const auto &[line, count] = lines[i];
        out << line;
        if (count > 1) out << "  [previous line repeated " << count - 1 << " more times]\n";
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
    if (profile_ui)
        while (!ui_stages.empty() && ui_stages.back().depth > depth)
            ui_stages.pop_back();
    if (frames.size() > depth) frames.resize(depth);
}

TraceSite trace_site() noexcept
{
    if (frames.empty()) return {};
    return {frames.back().file, frames.back().text, frames.back().offset};
}

void restore_trace(std::size_t depth, const TraceSite &site) noexcept
{
    restore_trace(depth);
    if (site.file && frames.size() == depth)
    {
        frames.back().file = site.file;
        frames.back().text = site.text;
        frames.back().offset = site.offset;
    }
}

extern "C" void md_trace_enter(const char *name, const char *file, const char *text, std::uint64_t length)
{
    frames.push_back({name, file, {text, length}, no_offset});
    if (profile_ui)
        if (const auto *stage = ui_stage_name(name)) ui_stages.emplace_back(frames.size(), stage);
    if (reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)) - current_stack_end() < stack_reserve) [[unlikely]]
        throw Fault("stack overflow");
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

extern "C" void md_trace_leave()
{
    if (profile_ui && !ui_stages.empty() && ui_stages.back().depth == frames.size())
        ui_stages.pop_back();
    frames.pop_back();
}

// Whether native integer regions may run: not while a frame below replays a
// failed region on the boxed path to report its fault. Nested regions would
// only fail again, and replay once per level of recursion.
extern "C" bool md_native_int_enabled()
{
    return !replay_frame || replay_frame > frames.size() || !frames[replay_frame - 1].replay;
}

// Marks the current frame as replaying a failed region.
extern "C" void md_native_int_replay()
{
    if (frames.empty()) return;
    if (md_native_int_enabled()) replay_frame = frames.size();
    frames.back().replay = true;
}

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
