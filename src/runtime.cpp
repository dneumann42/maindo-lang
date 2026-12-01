#include "runtime.hpp"
#include "native_int.hpp"
#include "value_abi.hpp"
#include "eval_internal.hpp"
#include "diagnostics.hpp"
#include "envs.hpp"
#include "primitives.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cxxabi.h>
#include <cstdint>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <span>
#include <sys/select.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <unordered_set>

extern char **environ;

namespace maindo
{
namespace
{
std::string raised_message(const Object &value, const char *diagnostic)
{
    if (diagnostic) return diagnostic;
    if (value.diagnostics) return value.diagnostics->message;
    if (auto *text = value.get_if<String>()) return text->text;
    try { return "raised " + display(value); }
    catch (const std::runtime_error &) { return "raised " + std::string(object_type(value)); }
}
}

Raised::Raised(Object value, const char *diagnostic)
    : std::runtime_error(raised_message(value, diagnostic)), value(std::move(value)),
      details(this->value.diagnostics ? this->value.diagnostics->trace : stack_trace()) {}

[[noreturn]] void raise_value(Object value, const char *diagnostic)
{
    throw Raised(std::move(value), diagnostic);
}

int spawn_and_wait(char *const argv[], char *const environment[], const posix_spawn_file_actions_t *actions)
{
    pid_t child;
    if (int error = posix_spawnp(&child, argv[0], actions, nullptr, argv, environment))
        throw std::system_error(error, std::generic_category(), argv[0]);
    int status;
    while (waitpid(child, &status, 0) == -1)
        if (errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "waitpid");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

namespace
{
void check_spawn(int error)
{
    if (error) throw std::system_error(error, std::generic_category(), "configure exec redirection");
}

class Capture
{
    struct CloseFile
    {
        void operator()(std::FILE *stream) const { std::fclose(stream); }
    };

public:
    Capture() : file(std::tmpfile())
    {
        if (!file) throw std::system_error(errno, std::generic_category(), "create exec capture");
        if (fileno(file.get()) > STDERR_FILENO) return;
        const int fd = fcntl(fileno(file.get()), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (fd == -1) throw std::system_error(errno, std::generic_category(), "duplicate exec capture");
        auto *stream = fdopen(fd, "w+b");
        if (!stream)
        {
            const int error = errno;
            close(fd);
            throw std::system_error(error, std::generic_category(), "open exec capture");
        }
        file.reset(stream);
    }

    void redirect(posix_spawn_file_actions_t &actions, int target) const
    {
        const int fd = fileno(file.get());
        check_spawn(posix_spawn_file_actions_adddup2(&actions, fd, target));
        check_spawn(posix_spawn_file_actions_addclose(&actions, fd));
    }

    std::string read() const
    {
        if (std::fseek(file.get(), 0, SEEK_SET) != 0)
            throw std::system_error(errno, std::generic_category(), "seek exec capture");
        std::string result;
        char buffer[8192];
        while (const auto size = std::fread(buffer, 1, sizeof buffer, file.get()))
            result.append(buffer, size);
        if (std::ferror(file.get()))
            throw std::system_error(errno, std::generic_category(), "read exec capture");
        return result;
    }

private:
    std::unique_ptr<std::FILE, CloseFile> file;
};

}

Object exec_command(std::vector<std::string> command)
{
    if (command.empty() || command.front().empty())
        throw std::runtime_error("exec requires a program name");
    std::vector<char *> argv;
    argv.reserve(command.size() + 1);
    for (auto &word : command)
    {
        if (word.find('\0') != std::string::npos)
            throw std::runtime_error("exec arguments cannot contain null bytes");
        argv.push_back(word.data());
    }
    argv.push_back(nullptr);

    // Separate files let the child write to either stream while the caller waits.
    const Capture output, errors;
    posix_spawn_file_actions_t actions;
    check_spawn(posix_spawn_file_actions_init(&actions));
    auto destroy_actions = [](posix_spawn_file_actions_t *value) { posix_spawn_file_actions_destroy(value); };
    const std::unique_ptr<posix_spawn_file_actions_t, decltype(destroy_actions)> cleanup(&actions, destroy_actions);
    output.redirect(actions, STDOUT_FILENO);
    errors.redirect(actions, STDERR_FILENO);
    const int status = spawn_and_wait(argv.data(), environ, &actions);
    auto error = errors.read();
    if (!error.empty()) raise_value(String{std::move(error)});
    if (status != 0)
        raise_value(String{"process exited with status " + std::to_string(status)});
    return String{output.read()};
}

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

namespace
{
List stream_operations(std::shared_ptr<std::istream> input,
                       std::shared_ptr<std::ostream> output)
{
    using Operation = std::function<Object(std::vector<Object>)>;
    auto read = std::make_shared<const Operation>(
        [input = std::move(input)](std::vector<Object> args) -> Object
        {
            if (!args.empty()) throw std::runtime_error("stream read expects no arguments");
            if (!input) throw std::runtime_error("stream is write-only");
            std::string line;
            if (std::getline(*input, line)) return String{std::move(line)};
            if (input->eof() && !input->bad()) return Nothing{};
            throw std::runtime_error("stream read failed");
        });
    auto write = std::make_shared<const Operation>(
        [output = std::move(output)](std::vector<Object> args) -> Object
        {
            if (args.size() != 1) throw std::runtime_error("stream write expects one argument");
            if (!output) throw std::runtime_error("stream is read-only");
            // A string stream can receive more text after a read reaches EOF.
            if (output->eof() && !output->bad()) output->clear();
            *output << string_bytes(args[0]) << std::flush;
            if (!*output) throw std::runtime_error("stream write failed");
            return Nothing{};
        });
    return List{{Callable{std::move(read)}, Callable{std::move(write)}}};
}
}

Object file_stream_operations(const std::string &path, std::string_view mode)
{
    if (path.find('\0') != std::string::npos)
        throw std::runtime_error("file stream path contains a null byte");
    if (mode == "r")
    {
        auto input = std::make_shared<std::ifstream>(path, std::ios::binary);
        if (!*input) throw std::runtime_error("cannot open file stream: " + path);
        return stream_operations(std::move(input), nullptr);
    }
    if (mode == "w" || mode == "a")
    {
        const auto flags = mode == "a" ? std::ios::app : std::ios::trunc;
        auto output = std::make_shared<std::ofstream>(path, std::ios::binary | flags);
        if (!*output) throw std::runtime_error("cannot open file stream: " + path);
        return stream_operations(nullptr, std::move(output));
    }
    throw std::runtime_error("file stream mode must be r, w, or a");
}

Object string_stream_operations(const std::string &text)
{
    auto buffer = std::make_shared<std::stringstream>(text, std::ios::in | std::ios::out | std::ios::ate);
    return stream_operations(buffer, buffer);
}


}

namespace
{
struct Box
{
    Object value;
    Box *previous = nullptr;
    Box *next = nullptr;
    std::unique_ptr<maindo::Bindings> bindings;
    std::shared_ptr<BorrowedBinding> borrow{};
};
// Stable addresses for live slots, with immediate reuse of released storage.
class Boxes
{
public:
    Box *push(Object value)
    {
        auto *entry = free ? std::exchange(free, free->next) : &storage.emplace_back();
        entry->value = std::move(value);
        entry->previous = last;
        entry->next = nullptr;
        if (last) last->next = entry;
        last = entry;
        return entry;
    }

    void erase(Box *entry)
    {
        if (entry->previous) entry->previous->next = entry->next;
        if (entry->next) entry->next->previous = entry->previous;
        else last = entry->previous;
        *entry = Box{};
        entry->next = std::exchange(free, entry);
    }

    void rewind(Box *mark)
    {
        while (mark->next) erase(mark->next);
    }

private:
    std::deque<Box> storage;
    Box *last = nullptr;
    Box *free = nullptr;
};

struct ConstantKey
{
    const char *data;
    std::uint64_t size;
    bool operator==(const ConstantKey &) const = default;
};
struct ConstantHash
{
    std::size_t operator()(ConstantKey key) const
    {
        return std::hash<const char *>{}(key.data) ^ key.size;
    }
};
struct NameHash
{
    using is_transparent = void;
    std::size_t operator()(std::string_view name) const { return std::hash<std::string_view>{}(name); }
};

// Closures hold a weak reference so they can reinstall their program's
// state when called outside it, without keeping finished programs alive.
struct ModuleState : std::enable_shared_from_this<ModuleState>
{
    List arguments;
    std::array<NativeProcedure, maindo::layout_operators.size()> layout_methods{};
    std::array<NativeProcedure, static_cast<unsigned>(maindo::IntegerOperator::Count)> integer_operators{};
    unsigned builtin_shadows = 0;
    std::unordered_map<std::string, Type, NameHash, std::equal_to<>> types;
    std::unordered_map<std::string, ClassRef, NameHash, std::equal_to<>> classes;
    std::map<const char *, std::map<const char *, std::shared_ptr<const maindo::SourceText>>> sources;
    using Code = std::unordered_map<void *, std::shared_ptr<void>>;
    std::shared_ptr<maindo::EvalCache> eval_cache;
    std::shared_ptr<Code> code;
    std::map<std::string, Box, std::less<>> slots;
    struct EvalFunction
    {
        Object callable;
        std::shared_ptr<Environment> environment;
    };
    std::unordered_map<std::uint64_t, EvalFunction> eval_functions;
    std::unordered_map<std::uint64_t, Object> eval_commands;
    std::unordered_map<std::uint64_t, std::shared_ptr<const maindo::EvalTypeScope>> eval_type_scopes;
    std::map<std::string, std::vector<std::function<void()>>, std::less<>> reload_removals;
    std::map<std::string, GenericRef, std::less<>> reload_generics;
    std::set<std::string, std::less<>> initialized;
    std::unordered_set<const char *> initialized_fast;
    std::unordered_map<const char *, Box *> globals_fast;
    // The generated byte arrays live in the executable or in a retained eval image.
    std::unordered_map<ConstantKey, Object, ConstantHash> constants;
};
thread_local Boxes *arena;
thread_local ModuleState *modules;

// Makes a program's module state and value arena active on this thread.
class Installed
{
public:
    Installed(ModuleState *state, Boxes *values)
        : previous_modules(std::exchange(modules, state)), previous_arena(std::exchange(arena, values))
    {
        if (modules != previous_modules) maindo::invalidate_dispatch_cache();
    }
    ~Installed()
    {
        arena = previous_arena;
        if (modules == previous_modules) return;
        maindo::invalidate_dispatch_cache();
        modules = previous_modules;
    }
    Installed(const Installed &) = delete;
    Installed &operator=(const Installed &) = delete;

private:
    ModuleState *previous_modules;
    Boxes *previous_arena;
};

Box *box(Object value)
{
    return arena->push(std::move(value));
}

// Generated values use the low bits of an aligned Box pointer. Slots
// and unwind marks always have storage. Zero remains the missing-argument ABI.
static_assert(alignof(Box) > maindo::value_abi::tag_mask);
using namespace maindo::value_abi;

std::uintptr_t bits(Box *value) { return reinterpret_cast<std::uintptr_t>(value); }
bool immediate(Box *value) { return bits(value) & tag_mask; }

Box **stack_arguments(Box *value)
{
    const auto word = bits(value);
    return (word & tag_mask) == arguments_tag ? reinterpret_cast<Box **>(word & ~tag_mask) : nullptr;
}

Box *integer_value(std::int64_t value)
{
    if (const auto word = maindo::value_abi::integer(value)) return reinterpret_cast<Box *>(word);
    return box(Int{value});
}

Box *small_value(unsigned payload) { return reinterpret_cast<Box *>(small(payload)); }

Object unpack(Box *value)
{
    const auto word = bits(value);
    if ((word & tag_mask) == integer_tag) return Int{static_cast<std::intptr_t>(word) >> tag_bits};
    const auto payload = word >> tag_bits;
    if (payload >= text_base)
    {
        const auto packed = payload - text_base;
        const auto length = (packed >> text_size_shift) & 7;
        char bytes[6];
        for (std::size_t i = 0; i < length; ++i)
            bytes[i] = static_cast<char>(packed >> (i * 8));
        std::string text(bytes, length);
        if (packed >> text_symbol_shift) return Symbol{std::move(text)};
        return String{std::move(text)};
    }
    if (payload >= real_zero) return Real{unbox_real(payload)};
    if (!payload) return Nothing{};
    if (payload < 3) return Boolean{payload == 2};
    return Char{static_cast<char32_t>(payload - 3)};
}

Box *tagged_scalar(const Object &value)
{
    if (value.diagnostics) return nullptr;
    if (const auto *b = value.get_if<Boolean>()) return small_value(1 + b->truthy);
    if (const auto *n = value.get_if<Int>()) return reinterpret_cast<Box *>(integer(n->value));
    if (const auto *r = value.get_if<Real>()) return reinterpret_cast<Box *>(real(r->value));
    if (const auto *s = value.get_if<String>()) return reinterpret_cast<Box *>(text(s->text, false));
    if (const auto *s = value.get_if<Symbol>()) return reinterpret_cast<Box *>(text(s->name, true));
    if (const auto *c = value.get_if<Char>(); c && c->value <= 0x10ffff) return small_value(3 + c->value);
    return value.get_if<Nothing>() ? small_value(0) : nullptr;
}

Box *temporary(Object value)
{
    if (auto *tagged = tagged_scalar(value)) return tagged;
    return box(std::move(value));
}

const Object &inspect(Box *value, Object &scratch)
{
    if (!immediate(value)) return value->value;
    return scratch = unpack(value);
}

void clear_box_metadata(Box &entry)
{
    entry.borrow.reset();
    entry.bindings.reset();
}

Object take(Box *entry)
{
    if (immediate(entry)) return unpack(entry);
    Object result = std::move(entry->value);
    arena->erase(entry);
    return result;
}
void assign(Box &slot, Box *value)
{
    slot.value = immediate(value) ? unpack(value) : take(value);
}

const Record *record_fields(const Object &value)
{
    if (const auto *instance = value.get_if<Struct>()) return &instance->fields;
    return value.get_if<Record>();
}

bool reference_value(const Object &value)
{
    return value.get_if<BorrowedRef>() || value.get_if<SharedRef>() ||
           value.get_if<UniqueRef>() || value.get_if<WeakRef>();
}

void check_reference_replacement(const Object &target, const Object &value)
{
    if (!target.get_if<Nothing>() && !reference_value(target))
        throw std::runtime_error("reference replacement requires a reference slot");
    if (!value.get_if<Nothing>() && !reference_value(value))
        throw std::runtime_error("reference replacement requires a reference or nothing");
}

enum class FieldAssignment : std::uint64_t { Replace, Set, Rebind };

bool write_reference(Object &target, Object &value)
{
    if (const auto *borrow = target.get_if<BorrowedRef>())
        maindo::live_binding(*borrow)->value = std::move(value);
    else if (target.get_if<SharedRef>() || target.get_if<UniqueRef>())
        maindo::referent(target) = std::move(value);
    else if (target.get_if<WeakRef>())
        throw std::runtime_error("lock a weak reference before assigning through it");
    else return false;
    return true;
}

Object update_field(const Object &target, std::span<const Object> path, Object value, FieldAssignment mode)
{
    const auto *instance = target.get_if<Struct>();
    const auto *record = record_fields(target);
    if (!record || record->namespace_record)
        throw std::runtime_error("field assignment requires a record");
    const auto &key = path.front();
    const auto &name = maindo::as<Symbol>(key).name;
    if (path.size() > 1)
    {
        const auto nested = record->values.find(key);
        if (nested == record->values.end())
            throw std::runtime_error("record key not found: " + name);
        value = update_field(nested->second, path.subspan(1), std::move(value), mode);
    }
    else if (mode != FieldAssignment::Replace)
    {
        if (const auto found = record->values.find(key); found != record->values.end())
        {
            auto field = found->second;
            if (mode == FieldAssignment::Rebind) check_reference_replacement(field, value);
            else if (write_reference(field, value)) return target;
        }
        else if (mode == FieldAssignment::Rebind)
            throw std::runtime_error("record key not found: " + name);
    }
    if (instance && instance->klass->fields && !maindo::declares_field(*instance->klass, key))
        throw std::runtime_error("undeclared field in class " + instance->klass->name + ": " + name);
    // Records are copyable values, so like `record [...]` they reject a live
    // unique reference. Copying throws "unique reference must be moved".
    (void)Object(value);

    auto updated = *record;
    updated.values.insert_or_assign(key, std::move(value));
    if (instance) return Struct{instance->klass, std::move(updated)};
    return updated;
}

}

bool maindo::builtin_check_unshadowed(BuiltinCheck check) noexcept
{
    return !modules || !(modules->builtin_shadows & (1u << static_cast<unsigned>(check)));
}

const Type *maindo::named_type(std::string_view name)
{
    if (!modules) return nullptr;
    const auto found = modules->types.find(name);
    return found == modules->types.end() ? nullptr : &found->second;
}

void maindo::declare_named_type(const Type &name, const Type &definition)
{
    if (!modules || !name.subclass.empty() || name.name.empty())
        throw std::runtime_error("expected a named type declaration");
    if (refers_to(definition, name.name, runtime_types()))
        throw std::runtime_error("cyclic type declaration: " + name.name);
    const auto [entry, inserted] = modules->types.try_emplace(name.name, definition);
    if (inserted)
    {
        modules->builtin_shadows |= 1u << static_cast<unsigned>(builtin_check(name.name));
        invalidate_dispatch_cache();
    }
    if (!inserted && entry->second != definition)
        throw std::runtime_error("conflicting type declaration: " + name.name);
}

ClassRef maindo::declare_class(const ClassRef &klass)
{
    if (!modules) throw std::runtime_error("class declaration requires an active program");
    if (public_nominal_name(klass->name) != klass->name)
        if (const auto found = modules->classes.find(klass->name); found != modules->classes.end())
            return found->second;
    modules->classes.insert_or_assign(klass->name, klass);
    modules->builtin_shadows |= 1u << static_cast<unsigned>(builtin_check(klass->name));
    invalidate_dispatch_cache();
    return klass;
}

ClassRef maindo::declared_class(std::string_view name)
{
    if (!modules) return {};
    const auto it = modules->classes.find(name);
    return it == modules->classes.end() ? ClassRef{} : it->second;
}

extern "C" Box *md_global(const char *name)
{
    auto &cache = modules->globals_fast;
    if (auto found = cache.find(name); found != cache.end()) return found->second;
    auto it = modules->slots.find(name);
    if (it == modules->slots.end())
        throw std::runtime_error("module value used before initialization: " + std::string(name));
    return cache.emplace(name, &it->second).first->second;
}

namespace
{
thread_local std::string_view registration_owner;
}

extern "C" void md_global_set(const char *name, Box *value)
{
    auto &slot = modules->slots[name];
    assign(slot, value);
    if (!registration_owner.empty())
        if (const auto *generic = slot.value.get_if<GenericRef>())
        {
            const std::string_view key(name);
            const auto member = key.find('.', registration_owner.size());
            if (member != key.npos)
            {
                auto &previous = modules->reload_generics[std::string(registration_owner) + std::string(key.substr(member))];
                if (previous && previous->signature == (*generic)->signature &&
                    previous->arity == (*generic)->arity && previous->name == (*generic)->name)
                    slot.value = previous;
                else previous = *generic;
            }
        }
}

extern "C" Box *md_start(const char *name, Box *(*initialize)())
{
    if (!modules->initialized.emplace(name).second) return box(Nothing{});
    struct RegistrationScope
    {
        std::string_view previous;
        ~RegistrationScope() { registration_owner = previous; }
    } registration{registration_owner};
    registration_owner = {};
    if (maindo::reload_transaction_active())
    {
        std::string_view key(name);
        if (const auto generation = key.rfind('#'); generation != key.npos)
            registration_owner = key.substr(0, generation);
    }
    try
    {
        auto *result = initialize();
        modules->initialized_fast.insert(name);
        return result;
    }
    catch (...)
    {
        modules->initialized.erase(name);
        throw;
    }
}

extern "C" void md_initialize(const char *name, Box *(*initialize)())
{
    if (!modules->initialized_fast.contains(name) && !modules->initialized.contains(name))
        take(md_start(name, initialize));
}

extern "C" void md_layout_operator(std::uint64_t index, NativeProcedure operation)
{
    modules->layout_methods.at(index) = operation;
}

bool maindo::native_layout_math()
{
    if (named_type("Number") || named_type("Int") || named_type("Real")) return false;
    static const auto names = [] {
        std::array<std::string, layout_operators.size()> keys;
        for (std::size_t i = 0; i < keys.size(); ++i)
            keys[i] = "maindo:Core." + std::string(layout_operators[i]);
        return keys;
    }();
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        const auto slot = modules->slots.find(names[i]);
        if (slot == modules->slots.end()) return false;
        const auto *generic = slot->second.value.get_if<GenericRef>();
        if (!generic || !matches_native_binary(*generic, modules->layout_methods[i], i >= 4))
            return false;
    }
    return true;
}

extern "C" bool md_native_int_types()
{
    return !maindo::named_type("Int") && !maindo::named_type("Number");
}

extern "C" bool md_native_int_operator(const char *space, const char *name, NativeProcedure expected)
{
    if (!modules->initialized.contains(space)) return false;
    const auto slot = modules->slots.find(name);
    if (slot == modules->slots.end()) return false;
    const auto *generic = slot->second.value.get_if<GenericRef>();
    static const Type signature{"Function", {{"Self", {}}, {"Object", {}}, {"Object", {}}}};
    if (!generic || (*generic)->signature != signature) return false;
    static const std::vector<Object> arguments{Int{0}, Int{0}};
    try { return maindo::prepare_dispatch(*generic, arguments, expected).direct; }
    catch (const std::runtime_error &) { return false; }
}

extern "C" void md_note_native_int_operator(std::uint64_t index, NativeProcedure operation)
{
    modules->integer_operators.at(index) = operation;
}

extern "C" bool md_native_int_operator_at(const char *space, const char *name, std::uint64_t index)
{
    const auto expected = modules->integer_operators.at(index);
    return expected && md_native_int_operator(space, name, expected);
}

extern "C" bool md_native_int_argument(Box *slot)
{
    // A caught integer can carry an observable, value-specific diagnostic.
    return slot->value.get_if<Int>() && !slot->value.diagnostics;
}

extern "C" std::int64_t md_unbox_integer(Box *slot)
{
    return slot->value.get_if<Int>()->value;
}

extern "C" Box *md_const(const char *data, std::uint64_t size)
{
    std::istringstream in(std::string(data, size));
    return box(maindo::decode(in));
}
namespace
{
const Object &compiled_constant(const char *data, std::uint64_t size)
{
    auto &constants = modules->constants;
    const ConstantKey key{data, size};
    if (auto found = constants.find(key); found != constants.end()) return found->second;
    std::istringstream in(std::string(data, size));
    auto value = maindo::decode(in);
    return constants.try_emplace(key, std::move(value)).first->second;
}
}

extern "C" Box *md_constant(const char *data, std::uint64_t size)
{
    return box(compiled_constant(data, size));
}

extern "C" Box *md_slot(Box *value) { return immediate(value) ? box(unpack(value)) : value; }
extern "C" Box *md_empty_slot() { return box(Nothing{}); }
extern "C" Box *md_integer(std::int64_t value) { return integer_value(value); }
extern "C" Box *md_real(double value) { return temporary(Real{value}); }
extern "C" Box *md_string(const char *data, std::uint64_t length)
{
    return temporary(String{std::string(data, length)});
}
extern "C" Box *md_symbol(const char *data, std::uint64_t length)
{
    return temporary(Symbol{std::string(data, length)});
}

extern "C" Box *md_quote(Box *syntax, const char *file, const char *text, std::uint64_t length)
{
    auto value = take(syntax);
    // LLVM can merge identical source text from different files.
    auto &source = modules->sources[file][text];
    if (!source)
        source = std::make_shared<const maindo::SourceText>(maindo::SourceText{file, std::string(text, length)});
    return box(Object(*value.get_if<Node>(), source));
}
extern "C" void md_drop(Box *value) { if (!immediate(value)) arena->erase(value); }
extern "C" void md_rewind(Box *mark) { arena->rewind(mark); }
extern "C" Box *md_catch(void *exception, Box *mark, std::uint64_t trace_mark)
{
    // The landing pad catches every unwind so it can discard the abandoned boxes.
    // Every runtime error is consumed except an arithmetic fault.
    __cxxabiv1::__cxa_begin_catch(exception);
    struct EndCatch
    {
        ~EndCatch() { __cxxabiv1::__cxa_end_catch(); }
    } caught;
    md_rewind(mark);
    try { throw; }
    catch (maindo::Raised &error)
    {
        maindo::restore_trace(trace_mark);
        if (!error.value.diagnostics)
            error.value.diagnostics = std::make_shared<const ErrorDetails>(
                ErrorDetails{error.what(), std::move(error.details)});
        return box(std::move(error.value));
    }
    catch (const maindo::Fault &) { throw; }
    catch (const std::exception &error)
    {
        // A native error is caught as its message, the way `fail message` raises it.
        auto *diagnostic = dynamic_cast<const maindo::Diagnostic *>(&error);
        Object value = String{error.what()};
        value.diagnostics = std::make_shared<const ErrorDetails>(
            ErrorDetails{error.what(), diagnostic ? diagnostic->details : maindo::stack_trace()});
        maindo::restore_trace(trace_mark);
        return box(std::move(value));
    }
}

extern "C" Box *md_copy(Box *value)
{
    if (auto *tagged = tagged_scalar(value->value)) return tagged;
    return box(value->value);
}
extern "C" Box *md_borrow(Box *slot)
{
    if (!slot->borrow) slot->borrow = std::make_shared<BorrowedBinding>(BorrowedBinding{slot->value});
    return box(BorrowedRef{slot->borrow});
}
extern "C" Box *md_move(Box *value)
{
    return temporary(maindo::move_from(value->value));
}
extern "C" void md_assign(Box *slot, Box *value) { assign(*slot, value); }
extern "C" void md_set(Box *slot, Box *value)
{
    auto next = take(value);
    if (!write_reference(slot->value, next)) assign(*slot, box(std::move(next)));
}
extern "C" void md_rebind(Box *slot, Box *value)
{
    auto next = take(value);
    check_reference_replacement(slot->value, next);
    assign(*slot, box(std::move(next)));
}

extern "C" void md_set_field(Box *slot, Box *path, Box *value, std::uint64_t mode)
{
    auto keys = take(path);
    const auto &fields = maindo::as<List>(keys).items;
    if (const auto *ref = slot->value.get_if<BorrowedRef>())
    {
        auto binding = maindo::live_binding(*ref);
        binding->value = update_field(binding->value, fields, take(value), static_cast<FieldAssignment>(mode));
        return;
    }
    auto updated = update_field(slot->value, fields, take(value), static_cast<FieldAssignment>(mode));
    assign(*slot, box(std::move(updated)));
}
extern "C" bool md_truth(Box *value)
{
    if (immediate(value)) return bits(value) != small(0) && bits(value) != small(1);
    return maindo::truth(take(value));
}
extern "C" Box *md_args() { return box(List{}); }
extern "C" void md_push(Box *args, Box *value)
{
    args->value.push_list(take(value));
}
extern "C" void md_push_item(Box *list, Box *value) { list->value.push_item(take(value)); }
extern "C" Box *md_namespace(Box *args)
{
    auto values = take(args);
    auto &items = values.edit_list();
    Record record;
    record.namespace_record = true;
    for (std::size_t i = 0; i < items.size(); i += 2)
        record.values.emplace(std::move(items[i]), std::move(items[i + 1]));
    return box(std::move(record));
}
extern "C" Box *md_pop(Box *args, std::uint64_t index)
{
    return box(std::move(args->value.edit_list().at(index)));
}
namespace
{
std::string_view argument_label(const Object &item)
{
    // Only a symbolic key in a pair names a parameter.
    const auto *pair = item.get_if<Apply>();
    const auto *key = pair && pair->ident == "=" && pair->arguments.size() == 2
        ? pair->arguments[0].get_if<Symbol>() : nullptr;
    return key ? std::string_view(key->name) : std::string_view{};
}

// An empty pair marks an omitted optional argument.
bool is_missing(const Object &item)
{
    const auto *pair = item.get_if<Apply>();
    return pair && pair->ident == "=" && pair->arguments.empty();
}

Box *argument_list(Box **stack, std::uint64_t arity)
{
    List values;
    values.items.reserve(arity);
    for (std::size_t i = 0; i < arity; ++i) values.items.push_back(take(stack[i]));
    return box(std::move(values));
}

// Positional arguments occupy the leading parameter slots, and a trailing
// rest parameter (a one-item List in the signature) collects any extra ones.
// Named arguments can fill any other slot, regardless of call-site order.
Box *bind_procedure_arguments(Box *args, const char *signature, std::uint64_t length)
{
    const auto &parameters = maindo::as<List>(compiled_constant(signature, length)).items;
    const bool has_rest = !parameters.empty() && parameters.back().get_if<List>();
    const auto fixed = parameters.size() - has_rest;
    std::vector<std::optional<Object>> bound(fixed);
    List rest;
    std::size_t positional = 0;
    for (auto &item : args->value.edit_list())
    {
        const auto label = argument_label(item);
        std::size_t index = 0;
        if (!label.empty())
        {
            while (index < fixed && maindo::parameter_name(parameters[index]) != label) ++index;
            if (index == fixed) throw std::runtime_error("unknown named argument: " + std::string(label));
        }
        else if (positional < fixed) index = positional++;
        else if (has_rest)
        {
            rest.items.push_back(std::move(item));
            continue;
        }
        else throw std::runtime_error("wrong function argument count");
        if (bound[index])
            throw std::runtime_error("duplicate argument: " + std::string(maindo::parameter_name(parameters[index])));
        bound[index] = label.empty() ? std::move(item) : std::move(item.get_if<Apply>()->arguments[1]);
    }
    List ordered;
    for (std::size_t i = 0; i < fixed; ++i)
    {
        if (bound[i]) ordered.items.push_back(std::move(*bound[i]));
        else if (parameters[i].get_if<Symbol>())
            throw std::runtime_error("missing required argument: " + std::string(maindo::parameter_name(parameters[i])));
        else ordered.items.emplace_back(Apply{"=", {}});
    }
    if (has_rest) ordered.items.emplace_back(std::move(rest));
    args->value = std::move(ordered);
    return args;
}
}

// A function whose last parameter ends in ... receives its remaining
// positional arguments as a list. Named arguments still bind by name.
extern "C" Box *md_bind_rest(Box *args, std::uint64_t arity, const char *signature, std::uint64_t length)
{
    if (auto **stack = stack_arguments(args)) args = argument_list(stack, arity);
    return bind_procedure_arguments(args, signature, length);
}

extern "C" Box *md_bind_procedure(Box *args, std::uint64_t arity,
                                   const char *signature, std::uint64_t length)
{
    if (auto **stack = stack_arguments(args))
    {
        const auto named = [](Box *item) {
            return !immediate(item) && !argument_label(item->value).empty();
        };
        if (std::none_of(stack, stack + arity, named)) return args;
        // A dynamically produced named pair uses the regular binder.
        args = argument_list(stack, arity);
    }
    else
    {
        const auto &items = args->value.get_if<List>()->items;
        if (items.size() == arity && std::ranges::none_of(items, [](const Object &item) {
                return !argument_label(item).empty();
            }))
            return args;
    }
    return bind_procedure_arguments(args, signature, length);
}

extern "C" Box *md_pop_argument(Box *args, std::uint64_t index)
{
    if (auto **stack = stack_arguments(args))
    {
        auto *value = stack[index];
        if (!immediate(value) && is_missing(value->value))
        {
            md_drop(value);
            return nullptr;
        }
        auto *slot = md_slot(value);
        clear_box_metadata(*slot);
        return slot;
    }
    auto &item = args->value.edit_list().at(index);
    return is_missing(item) ? nullptr : box(std::move(item));
}
namespace
{
bool contains_self(const Type &type)
{
    return type.name == "Self" || std::ranges::any_of(type.subclass, contains_self);
}
}

Object maindo::program_arguments()
{
    if (!modules) throw std::runtime_error("program arguments require an active program");
    return modules->arguments;
}


extern "C" Box *md_builtin(const char *name, Box *args)
{
    auto value = take(args);
    return box(maindo::builtin(name, std::move(value.edit_list())));
}
extern "C" Box *md_primitive(std::uint32_t opcode, Box *first, Box *second, Box *third)
{
    // Generated operands are owned temporaries. Return the result in the
    // first operand's box and release all other boxes on both exit paths.
    struct Operands
    {
        std::array<Box *, 3> boxes;
        ~Operands()
        {
            for (auto *operand : boxes)
                if (operand) md_drop(operand);
        }
    } operands{{first, second, third}};

    std::array<std::optional<Object>, 3> scratch;
    std::array<Object *, 3> arguments;
    std::size_t count = 0;
    for (auto *operand : operands.boxes)
        if (operand)
        {
            if (immediate(operand))
            {
                arguments[count] = &scratch[count].emplace(unpack(operand));
            }
            else
            {
                clear_box_metadata(*operand);
                arguments[count] = &operand->value;
            }
            ++count;
        }
    auto result = maindo::execute_primitive(opcode, std::span(arguments).first(count));
    if (auto *tagged = tagged_scalar(result)) return tagged;
    if (!first || immediate(first)) return box(std::move(result));
    first->value = std::move(result);
    operands.boxes.front() = nullptr;
    return first;
}
extern "C" Box *md_member(Box *receiver, const char *key, std::uint64_t length)
{
    const std::string_view field(key, length);
    if (!immediate(receiver))
    {
        if (const auto *record = record_fields(receiver->value))
        {
            const auto found = record->values.find(field);
            if (found == record->values.end())
            {
                md_drop(receiver);
                throw std::out_of_range("record key not found");
            }
            clear_box_metadata(*receiver);
            if (auto *tagged = tagged_scalar(found->second))
            {
                md_drop(receiver);
                return tagged;
            }
            // Copy the selected value before dropping its owning record.
            try { receiver->value = found->second; }
            catch (...) { md_drop(receiver); throw; }
            return receiver;
        }
    }
    static const auto opcode = maindo::find_primitive(".")->opcode;
    return md_primitive(opcode, receiver, temporary(Symbol{std::string(field)}), nullptr);
}
extern "C" Box *md_member_slot(Box *slot, const char *key, std::uint64_t length)
{
    const auto *record = record_fields(slot->value);
    if (!record) return md_member(md_copy(slot), key, length);

    const auto found = record->values.find(std::string_view(key, length));
    if (found == record->values.end()) throw std::out_of_range("record key not found");
    if (auto *tagged = tagged_scalar(found->second)) return tagged;
    return box(found->second);
}
extern "C" Box *md_read_ref(Box *ref)
{
    return temporary(maindo::referent(ref->value));
}
extern "C" void md_write_ref(Box *ref, Box *value)
{
    auto next = take(value);
    if (const auto *borrow = ref->value.get_if<BorrowedRef>())
        maindo::live_binding(*borrow)->value = std::move(next);
    else maindo::referent(ref->value) = std::move(next);
}
extern "C" Box *md_closure(NativeProcedure procedure, Box *captures, Box *signature, Box *source)
{
    auto type = maindo::as<Type>(take(signature));
    auto captured = captures ? std::make_shared<Object>(take(captures)) : nullptr;
    auto source_parts = take(source);
    const auto &parts = maindo::as<List>(source_parts).items;
    auto metadata = std::make_shared<CallableSource>();
    metadata->expression = maindo::as<String>(parts.front()).text;
    metadata->captures = captured;
    for (std::size_t i = 1; i < parts.size(); ++i)
        metadata->parameters.push_back(maindo::as<String>(parts[i]).text);
    return box(Callable{std::make_shared<const std::function<Object(std::vector<Object>)>>(
        // Procedure addresses from eval remain live for as long as any closure uses them.
        [procedure, captured, code = modules->code,
         program = modules->weak_from_this()](std::vector<Object> args)
        {
            const auto call = [&] {
                return take(static_cast<Box *>(procedure(box(List{std::move(args)}),
                                                         captured ? box(*captured) : nullptr)));
            };
            // A closure whose program ended, such as a compiled command,
            // runs in the active program. One whose program is still alive
            // reinstalls it when called from a host or another thread.
            const auto state = program.lock();
            if (state ? modules == state.get() && arena : modules && arena) return call();
            if (!state) throw std::runtime_error("function called after its program ended");
            Boxes values;
            Installed installed(state.get(), &values);
            return call();
        }), std::move(type), std::move(metadata), captured ? nullptr : procedure});
}
namespace
{
Box *invoke_boxed(const Callable &callable, Box *args)
{
    if (callable.native)
        return static_cast<Box *>(callable.native(args, nullptr));
    auto values = take(args);
    return box((*callable.value)(std::move(values.edit_list())));
}

Box *invoke_dispatch(Box *callable, Box *args, const GenericRef &generic, NativeProcedure candidate)
{
    auto target = [&] {
        try { return maindo::prepare_dispatch(generic, args->value.get_if<List>()->items, candidate); }
        catch (...) { md_drop(args); md_drop(callable); throw; }
    }();
    if (target.direct) return nullptr;
    md_drop(callable);
    return invoke_boxed(target.implementation, args);
}
}

extern "C" Box *md_invoke(Box *callable, Box *args)
{
    if (const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>())
        return invoke_dispatch(callable, args, *generic, nullptr);
    auto function = take(callable);
    if (const auto *target = function.get_if<Callable>())
        return invoke_boxed(*target, args);
    auto values = take(args);
    return box(maindo::invoke(function, std::move(values.edit_list())));
}

// A null result hands the original arguments to the direct IR call.
extern "C" Box *md_dispatch_prepare(Box *callable, Box *args, NativeProcedure candidate)
{
    if (const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>())
        return invoke_dispatch(callable, args, *generic, candidate);
    return md_invoke(callable, args);
}

extern "C" Box *md_dispatch_finish(Box *callable, Box *result)
{
    md_drop(callable);
    return result;
}

void *md_box(Object &&value) { return box(std::move(value)); }
Object md_take(void *value) { return take(static_cast<Box *>(value)); }

extern "C" Box *md_context()
{
    auto *context = box(Nothing{});
    context->bindings = std::make_unique<maindo::Bindings>();
    return context;
}
extern "C" void md_bind(Box *context, const char *name, Box *slot)
{
    context->bindings->emplace_back(name, slot);
}
extern "C" void *md_import(const maindo::Bindings *bindings, std::uint64_t index)
{
    return bindings->at(index).second;
}

Type maindo::binding_type(void *slot, bool preserve_callable_signature)
{
    Object scratch;
    const auto &value = inspect(static_cast<Box *>(slot), scratch);
    if (preserve_callable_signature)
        if (const auto *function = value.get_if<Callable>(); function &&
            function->signature && function->signature->name == "Function" &&
            !function->signature->subclass.empty())
            return *function->signature;
    return type_of_value(value);
}

maindo::Bindings md_bindings(void *value)
{
    auto *context = static_cast<Box *>(value);
    auto bindings = std::move(*context->bindings);
    md_drop(context);
    return bindings;
}

namespace
{
// Imported values use ordinary slots so the eval body can borrow and
// rebind them. Keep active copies coherent when a named function writes.
struct EvalFrame
{
    std::shared_ptr<Environment> environment;
    std::map<std::string, Box *, std::less<>> slots;
};
thread_local std::vector<EvalFrame> eval_environments;
}

void push_eval_environment(std::shared_ptr<Environment> scope)
{
    eval_environments.push_back({std::move(scope), {}});
}

void pop_eval_environment() { eval_environments.pop_back(); }

void maindo::save_eval_type_scope(std::uint64_t id, std::shared_ptr<const EvalTypeScope> scope)
{
    modules->eval_type_scopes.emplace(id, std::move(scope));
}

std::shared_ptr<const maindo::EvalTypeScope> maindo::saved_eval_type_scope(std::uint64_t id)
{
    if (const auto found = modules->eval_type_scopes.find(id); found != modules->eval_type_scopes.end())
        return found->second;
    return {};
}

void maindo::save_eval_command(std::uint64_t id, Object command)
{
    modules->eval_commands.emplace(id, std::move(command));
}

Object maindo::saved_eval_command(std::uint64_t id)
{
    return modules->eval_commands.at(id);
}

extern "C" void md_save_eval_function(std::uint64_t id, Box *value)
{
    modules->eval_functions.insert_or_assign(id, ModuleState::EvalFunction{take(value), eval_environments.back().environment});
}

extern "C" Box *md_saved_eval_function(std::uint64_t id)
{
    return box(modules->eval_functions.at(id).callable);
}

extern "C" Box *md_eval_env()
{
    if (eval_environments.empty())
        throw std::runtime_error("eval environment is not available");
    return box(Object{eval_environments.back().environment});
}

extern "C" void md_track_eval_binding(const char *name, Box *slot)
{
    eval_environments.back().slots.insert_or_assign(name, slot);
}

extern "C" void md_env_define(void *environment, const char *name, Box *value)
{
    auto *holder = environment
        ? static_cast<Box *>(environment)->value.get_if<std::shared_ptr<Environment>>() : nullptr;
    if (!holder || !*holder || !name)
        throw std::runtime_error("eval environment is not available");
    if (value->value.get_if<UniqueRef>())
        throw std::runtime_error("unique references cannot be stored in an environment");
    (*holder)->assign(Symbol{name}, value->value);
    for (auto &frame : eval_environments)
        if (frame.environment == *holder)
            if (const auto slot = frame.slots.find(name); slot != frame.slots.end() && slot->second != value)
                assign(*slot->second, box(value->value));
}

extern "C" Box *md_eval_global(std::uint64_t id, const char *name, Box *expected)
{
    const auto &environment = modules->eval_functions.at(id).environment;
    auto type = take(expected);
    auto value = environment->find(Symbol{name});
    if (!value || !maindo::has_type(*value, maindo::as<Type>(type)))
        throw std::runtime_error("environment binding has changed type: " + std::string(name));
    return box(std::move(*value));
}

extern "C" void md_write_eval_global(std::uint64_t id, const char *name, Box *value)
{
    md_env_define(box(modules->eval_functions.at(id).environment), name, value);
}

namespace
{
Object run(void *(*entry)(void *), void *bindings, int argc, char **argv,
           std::shared_ptr<void> code)
{
    std::shared_ptr<ModuleState> local_modules;
    if (!modules)
    {
        local_modules = std::make_shared<ModuleState>();
        for (int i = 1; i < argc; ++i)
            local_modules->arguments.items.emplace_back(String{argv[i]});
    }
    struct RestoreTrace
    {
        std::size_t depth;
        ~RestoreTrace() { maindo::restore_trace(depth); }
    } restore_trace{maindo::trace_depth()};
    Boxes values;
    Installed installed(modules ? modules : local_modules.get(), &values);
    try
    {
        if (code)
        {
            if (!modules->code) modules->code = std::make_shared<ModuleState::Code>();
            auto *image = code.get();
            modules->code->try_emplace(image, std::move(code));
        }
        return take(static_cast<Box *>(entry(bindings)));
    }
    catch (const maindo::Raised &) { throw; }
    catch (const maindo::Diagnostic &) { throw; }
    catch (const std::exception &error)
    {
        throw maindo::Diagnostic(error.what(), maindo::stack_trace(), std::current_exception(), true);
    }
}
}

struct maindo::ProgramScope::State
{
    std::shared_ptr<ModuleState> owned = modules ? nullptr : std::make_shared<ModuleState>();
    Boxes values;
    Installed installed{modules ? modules : owned.get(), arena ? arena : &values};
};

maindo::ProgramScope::ProgramScope()
{
    if (!modules || !arena) state = std::make_unique<State>();
}

maindo::ProgramScope::~ProgramScope() = default;

std::shared_ptr<maindo::EvalCache> &maindo::execution_eval_cache()
{
    return modules->eval_cache;
}

namespace
{
thread_local std::vector<std::function<void()>> *reload_undo = nullptr;
}

bool maindo::reload_transaction_active() { return reload_undo != nullptr; }

void maindo::record_reload_undo(std::function<void()> undo)
{
    reload_undo->push_back(std::move(undo));
}

std::string_view maindo::reload_registration_owner() { return registration_owner; }

void maindo::record_reload_removal(std::function<void()> remove)
{
    modules->reload_removals[std::string(registration_owner)].push_back(std::move(remove));
}

Object maindo::run_reload_transaction(const std::vector<std::string> &owners,
                                     const std::function<Object()> &initialize)
{
    if (reload_undo) return initialize();
    auto removals = modules->reload_removals;
    auto generics = modules->reload_generics;
    auto types = modules->types;
    auto classes = modules->classes;
    const auto builtin_shadows = modules->builtin_shadows;
    const auto layout_methods = modules->layout_methods;
    const auto integer_operators = modules->integer_operators;
    auto initialized = modules->initialized;
    auto initialized_fast = modules->initialized_fast;
    std::set<std::string, std::less<>> slots;
    for (const auto &[key, value] : modules->slots) slots.insert(key);
    std::vector<std::function<void()>> undo;
    reload_undo = &undo;
    try
    {
        for (const auto &owner : owners)
            if (auto found = modules->reload_removals.find(owner); found != modules->reload_removals.end())
            {
                for (const auto &remove : found->second) remove();
                modules->reload_removals.erase(found);
            }
        auto result = initialize();
        reload_undo = nullptr;
        return result;
    }
    catch (...)
    {
        reload_undo = nullptr;
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) (*it)();
        modules->reload_removals.swap(removals);
        modules->reload_generics.swap(generics);
        modules->types.swap(types);
        modules->classes.swap(classes);
        modules->builtin_shadows = builtin_shadows;
        modules->layout_methods = layout_methods;
        modules->integer_operators = integer_operators;
        modules->initialized.swap(initialized);
        modules->initialized_fast.swap(initialized_fast);
        modules->globals_fast.clear();
        std::erase_if(modules->slots, [&](const auto &slot) { return !slots.contains(slot.first); });
        invalidate_dispatch_cache();
        throw;
    }
}

Object md_run_eval(void *(*entry)(void *), maindo::Bindings &bindings, std::shared_ptr<void> code)
{
    return run(entry, &bindings, 0, nullptr, std::move(code));
}

Object maindo::run_program(void *(*entry)(void *), int argc, char **argv)
{
    return run(entry, nullptr, argc, argv, {});
}

extern "C" void md_run(void *(*entry)(void *), int argc, char **argv)
{
    maindo::run_program(entry, argc, argv);
}
