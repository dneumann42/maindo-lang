#include "profile.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace maindo::profile
{
namespace
{
std::uint64_t now()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Stat
{
    double total = 0;
    double self = 0;
    double max = 0;
    std::uint64_t count = 0;
};

struct Event
{
    std::uint64_t thread;
    std::uint64_t start;
    std::uint64_t duration;
    const char *name;
};

struct Collector
{
    std::mutex mutex;
    std::unordered_map<const char *, Stat> stats;
    std::vector<Event> events;
    std::uint64_t epoch = 0;
};

Collector &collector()
{
    // Deliberately leaked: the exit-time dump runs after ordinary static
    // destruction, and function-local statics here would die before AtExit.
    static auto *instance = new Collector;
    return *instance;
}

bool is_enabled = false;
bool write_trace = false;
std::string trace_path;
std::once_flag init_flag;

void initialize()
{
    std::call_once(init_flag, [] {
        const auto *table = std::getenv("MAINDO_PROFILE");
        const auto *trace = std::getenv("MAINDO_PROFILE_JSON");
        write_trace = trace && *trace;
        if (write_trace) trace_path = trace;
        is_enabled = write_trace || (table && std::string_view(table) == "1");
        if (is_enabled) collector().epoch = now();
    });
}

std::uint64_t thread_key()
{
    return static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id())) & 0xffff;
}

thread_local Stage *running = nullptr;

void write_table(std::vector<std::pair<const char *, Stat>> &entries, std::uint64_t event_count)
{
    std::sort(entries.begin(), entries.end(), [](const auto &lhs, const auto &rhs) {
        return lhs.second.self > rhs.second.self;
    });
    const auto ms = [](double nanoseconds) { return nanoseconds / 1e6; };
    std::fprintf(stderr, "\n=== maindo profile ===\n");
    std::fprintf(stderr, "%-30s %8s %10s %10s %10s\n", "stage", "count", "total ms", "self ms", "max ms");
    for (const auto &[name, stat]: entries)
        std::fprintf(stderr, "%-30s %8llu %10.2f %10.2f %10.2f\n", name,
                     static_cast<unsigned long long>(stat.count), ms(stat.total), ms(stat.self), ms(stat.max));
    if (event_count)
        std::fprintf(stderr, "%-30s %8llu\n", "(trace events)", static_cast<unsigned long long>(event_count));
}

void write_trace_file(const std::vector<Event> &events, std::uint64_t epoch)
{
    auto *out = std::fopen(trace_path.c_str(), "we");
    if (!out)
    {
        std::fprintf(stderr, "maindo profile: cannot write %s\n", trace_path.c_str());
        return;
    }
    const auto micros = [](std::uint64_t nanoseconds) { return static_cast<double>(nanoseconds) / 1e3; };
    std::fprintf(out, "{\"traceEvents\":[");
    bool first = true;
    for (const auto &event: events)
    {
        std::fprintf(out, "%s{\"name\":\"%s\",\"cat\":\"maindo\",\"ph\":\"X\",\"pid\":1,\"tid\":%llu,"
                       "\"ts\":%.3f,\"dur\":%.3f}",
                     first ? "" : ",", event.name, static_cast<unsigned long long>(event.thread),
                     micros(event.start - epoch), micros(event.duration));
        first = false;
    }
    std::fprintf(out, ",{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":1,\"tid\":0,\"s\":\"g\","
                   "\"args\":{\"name\":\"maindo\"}}],\"displayTimeUnit\":\"ms\"}\n");
    std::fclose(out);
    std::fprintf(stderr, "maindo profile: wrote %s (%zu events)\n", trace_path.c_str(), events.size());
}

struct AtExit
{
    ~AtExit()
    {
        try { dump(); }
        catch (...) {}
    }
};
AtExit at_exit;
}

bool enabled()
{
    initialize();
    return is_enabled;
}

Stage::Stage(const char *stage_name) : name(stage_name), parent(running), active(enabled())
{
    if (!active) return;
    start = now();
    running = this;
}

Stage::~Stage()
{
    if (!active) return;
    const auto end = now();
    const auto duration = end - start;
    running = parent;
    auto &state = collector();
    {
        std::lock_guard lock(state.mutex);
        auto &stat = state.stats[name];
        ++stat.count;
        stat.total += static_cast<double>(duration);
        stat.self += static_cast<double>(duration - children);
        stat.max = std::max(stat.max, static_cast<double>(duration));
        if (write_trace) state.events.push_back({thread_key(), start, duration, name});
    }
    if (parent) parent->children += duration;
}

void dump()
{
    if (!is_enabled) return;
    auto &state = collector();
    std::vector<std::pair<const char *, Stat>> entries;
    std::vector<Event> events;
    std::uint64_t epoch;
    {
        std::lock_guard lock(state.mutex);
        entries.assign(state.stats.begin(), state.stats.end());
        events.swap(state.events);
        state.stats.clear();
        epoch = state.epoch;
    }
    if (write_trace && !events.empty()) write_trace_file(events, epoch);
    if (!entries.empty() && std::getenv("MAINDO_PROFILE"))
    {
        const auto event_count = events.size();
        write_table(entries, write_trace ? event_count : 0);
    }
}
}
