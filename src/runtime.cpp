#include "runtime.hpp"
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
            *output << as<String>(args[0]).text << std::flush;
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
    std::optional<Type> annotation{};
    const Type *checked_signature = nullptr;
    bool moved = false;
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

struct ModuleState
{
    List arguments;
    std::array<NativeProcedure, maindo::layout_operators.size()> layout_methods{};
    unsigned builtin_shadows = 0;
    std::unordered_map<std::string, Type, NameHash, std::equal_to<>> types;
    std::unordered_map<std::string, ClassRef, NameHash, std::equal_to<>> classes;
    std::map<const char *, std::map<const char *, std::shared_ptr<const maindo::SourceText>>> sources;
    using Code = std::unordered_map<void *, std::shared_ptr<void>>;
    std::shared_ptr<maindo::EvalCache> eval_cache;
    std::shared_ptr<Code> code;
    std::map<std::string, Box, std::less<>> slots;
    std::set<std::string, std::less<>> initialized;
    std::unordered_set<const char *> initialized_fast;
    std::unordered_map<const char *, Box *> globals_fast;
    // The generated byte arrays live in the executable or in a retained eval image.
    std::unordered_map<ConstantKey, Object, ConstantHash> constants;
};
thread_local Boxes *arena;
thread_local ModuleState *modules;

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
    if (const auto *n = value.get_if<Int>(); n && n->value >= -integer_limit && n->value < integer_limit)
        return integer_value(n->value);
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
    entry.annotation.reset();
    entry.checked_signature = nullptr;
    entry.borrow.reset();
    entry.bindings.reset();
    entry.moved = false;
}

Object take(Box *entry)
{
    if (immediate(entry)) return unpack(entry);
    Object result = std::move(entry->value);
    arena->erase(entry);
    return result;
}
void require_type(const Object &value, const Type &type)
{
    if (!maindo::has_type(value, type))
        throw std::runtime_error("expected " + type_text(type) + ", got " +
                                 std::string(maindo::object_type(value)));
}

void set_annotation(Box &slot, const Type &type)
{
    if (slot.annotation && *slot.annotation != type)
        throw std::runtime_error("cannot change a binding's declared type");
    require_type(slot.value, type);
    slot.annotation = type;
}

void assign(Box &slot, Box *value)
{
    if (immediate(value))
    {
        auto next = unpack(value);
        if (slot.annotation) require_type(next, *slot.annotation);
        slot.value = std::move(next);
        slot.moved = false;
        return;
    }
    if (slot.annotation)
        set_annotation(*value, *slot.annotation);
    slot.annotation = value->annotation;
    slot.moved = false;
    slot.value = take(value);
}

Object update_field(const Object &target, std::span<const Object> path, Object value)
{
    const auto *instance = target.get_if<Struct>();
    const auto *record = instance ? &instance->fields : target.get_if<Record>();
    if (!record || record->namespace_record)
        throw std::runtime_error("field assignment requires a record");
    const auto &key = path.front();
    const auto &name = maindo::as<Symbol>(key).name;
    if (path.size() > 1)
    {
        const auto nested = record->values.find(key);
        if (nested == record->values.end())
            throw std::runtime_error("record key not found: " + name);
        value = update_field(nested->second, path.subspan(1), std::move(value));
    }
    if (instance && instance->klass->fields && !maindo::check_field(*instance->klass, key, value))
        throw std::runtime_error("undeclared field in class " + instance->klass->name + ": " + name);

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
    std::set<std::string_view> seen;
    const auto depends_on_name = [&](const auto &visit, const Type &type) -> bool {
        if (type.name == name.name) return true;
        if (const auto *parent = named_type(type.name); parent && seen.insert(type.name).second)
            if (visit(visit, *parent)) return true;
        return std::ranges::any_of(type.subclass, [&](const Type &member) {
            return visit(visit, member);
        });
    };
    if (depends_on_name(depends_on_name, definition))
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

bool maindo::is_symbol_type(const Type &type)
{
    if (!type.subclass.empty()) return false;
    const auto *definition = named_type(type.name);
    return definition && (*definition == Type{"Symbol", {}} || is_symbol_type(*definition));
}

void maindo::declare_class(const ClassRef &klass)
{
    if (!modules) throw std::runtime_error("class declaration requires an active program");
    modules->classes.insert_or_assign(klass->name, klass);
    modules->builtin_shadows |= 1u << static_cast<unsigned>(builtin_check(klass->name));
    invalidate_dispatch_cache();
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

extern "C" void md_global_set(const char *name, Box *value)
{
    assign(modules->slots[name], value);
}

extern "C" Box *md_start(const char *name, Box *(*initialize)())
{
    if (!modules->initialized.emplace(name).second) return box(Nothing{});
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
    static const Type signature{"Function", {{"Self", {}}, {"Any", {}}, {"Any", {}}}};
    if (!generic || (*generic)->signature != signature) return false;
    static const std::vector<Object> arguments{Int{0}, Int{0}};
    try { return maindo::prepare_dispatch(*generic, arguments, expected).direct; }
    catch (const std::runtime_error &) { return false; }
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
extern "C" Box *md_nothing() { return small_value(0); }
extern "C" Box *md_boolean(bool value) { return small_value(1 + value); }
extern "C" Box *md_integer(std::int64_t value) { return integer_value(value); }
extern "C" Box *md_real(double value) { return temporary(Real{value}); }
extern "C" Box *md_char(std::uint32_t value) { return temporary(Char{static_cast<char32_t>(value)}); }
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
    // Only a Maindo raise is consumed. A native runtime error keeps unwinding.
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
}

extern "C" Box *md_copy(Box *value)
{
    if (value->moved) throw std::runtime_error("use of a moved typed binding");
    if (auto *tagged = tagged_scalar(value->value)) return tagged;
    return box(value->value);
}
extern "C" Box *md_borrow(Box *slot)
{
    if (slot->moved) throw std::runtime_error("use of a moved typed binding");
    if (!slot->borrow)
        slot->borrow = std::make_shared<BorrowedBinding>(BorrowedBinding{
            slot->value, slot->annotation, slot->moved});
    return box(BorrowedRef{slot->borrow});
}
extern "C" Box *md_move(Box *value)
{
    if (value->moved) throw std::runtime_error("use of a moved typed binding");
    value->moved = value->annotation.has_value();
    return temporary(maindo::move_from(value->value));
}
extern "C" Box *md_declare_type(Box *slot, Box *type)
{
    auto descriptor = take(type);
    set_annotation(*slot, maindo::as<Type>(descriptor));
    return slot;
}
extern "C" Box *md_declare_annotation(Box *slot, const char *data, std::uint64_t size)
{
    set_annotation(*slot, maindo::as<Type>(compiled_constant(data, size)));
    return slot;
}
extern "C" Box *md_check_annotation(Box *value, const char *data, std::uint64_t size)
{
    Object scratch;
    try { require_type(inspect(value, scratch), maindo::as<Type>(compiled_constant(data, size))); }
    catch (...) { md_drop(value); throw; }
    if (!immediate(value)) clear_box_metadata(*value);
    return value;
}
extern "C" void md_assign(Box *slot, Box *value) { assign(*slot, value); }
extern "C" void md_set_field(Box *slot, Box *path, Box *value)
{
    if (slot->moved) throw std::runtime_error("use of a moved typed binding");
    auto keys = take(path);
    const auto &fields = maindo::as<List>(keys).items;
    if (const auto *ref = slot->value.get_if<BorrowedRef>())
    {
        auto binding = maindo::live_binding(*ref);
        auto updated = update_field(binding->value, fields, take(value));
        if (binding->annotation) require_type(updated, *binding->annotation);
        if (slot->annotation && slot->annotation->name == "Ref" && !slot->annotation->subclass.empty())
            require_type(updated, slot->annotation->subclass.front());
        binding->value = std::move(updated);
        return;
    }
    auto updated = update_field(slot->value, fields, take(value));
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
extern "C" void md_receiver(Box *args, Box *receiver)
{
    auto *record = immediate(receiver) ? nullptr : receiver->value.get_if<Record>();
    if (record && record->namespace_record)
        take(receiver);
    else
        md_push(args, receiver);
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

void bind_procedure_arguments(Box *args, const List &signature)
{
    auto &items = args->value.edit_list();
    const auto &parameters = signature.items;
    std::vector<std::string_view> names, labels;
    names.reserve(parameters.size());
    labels.reserve(items.size());
    for (const auto &parameter : parameters)
    {
        if (auto *required = parameter.get_if<Symbol>()) names.push_back(required->name);
        else names.push_back(maindo::as<String>(parameter).text);
    }
    for (const auto &item : items) labels.push_back(argument_label(item));
    const auto bound = maindo::bind_arguments(names, labels);
    List ordered;
    for (std::size_t i = 0; i < parameters.size(); ++i)
    {
        if (!bound[i])
        {
            if (parameters[i].get_if<Symbol>())
                throw std::runtime_error("missing required argument: " + std::string(names[i]));
            ordered.items.emplace_back(Apply{"=", {}});
            continue;
        }
        auto &item = items[*bound[i]];
        if (labels[*bound[i]].empty()) ordered.items.push_back(std::move(item));
        else ordered.items.push_back(std::move(item.get_if<Apply>()->arguments[1]));
    }
    args->value = std::move(ordered);
}
}

// A function whose last parameter ends in ... receives its remaining
// positional arguments as a list. Named arguments still bind by name.
extern "C" Box *md_bind_rest(Box *args, std::uint64_t arity, const char *signature, std::uint64_t length)
{
    if (auto **stack = stack_arguments(args))
    {
        List values;
        values.items.reserve(arity);
        for (std::size_t i = 0; i < arity; ++i) values.items.push_back(take(stack[i]));
        args = box(std::move(values));
    }
    args->checked_signature = nullptr;
    const auto &parameters = maindo::as<List>(compiled_constant(signature, length)).items;
    auto &items = args->value.edit_list();
    const auto fixed = parameters.size() - 1;
    std::vector<std::optional<Object>> bound(fixed);
    List rest;
    std::size_t next = 0;
    std::vector<Object> positional;
    for (auto &item : items)
    {
        const auto label = argument_label(item);
        if (label.empty())
        {
            positional.push_back(std::move(item));
            continue;
        }
        std::size_t index = 0;
        while (index < fixed && maindo::parameter_name(parameters[index]) != label) ++index;
        if (index == fixed) throw std::runtime_error("unknown named argument: " + std::string(label));
        if (bound[index]) throw std::runtime_error("duplicate argument: " + std::string(label));
        bound[index] = std::move(item.get_if<Apply>()->arguments[1]);
    }
    for (std::size_t i = 0; i < positional.size(); ++i)
    {
        while (next < fixed && bound[next]) ++next;
        if (next < fixed) bound[next++] = std::move(positional[i]);
        else rest.items.push_back(std::move(positional[i]));
    }
    List ordered;
    for (std::size_t i = 0; i < fixed; ++i)
    {
        if (bound[i]) ordered.items.push_back(std::move(*bound[i]));
        else if (parameters[i].get_if<Symbol>())
            throw std::runtime_error("missing required argument: " + std::string(maindo::parameter_name(parameters[i])));
        else ordered.items.emplace_back(Apply{"=", {}});
    }
    ordered.items.emplace_back(std::move(rest));
    args->value = std::move(ordered);
    return args;
}

extern "C" void md_bind_arguments(Box *args, Box *signature)
{
    const auto spec = take(signature);
    bind_procedure_arguments(args, maindo::as<List>(spec));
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
        List values;
        values.items.reserve(arity);
        for (std::size_t i = 0; i < arity; ++i)
            values.items.push_back(take(stack[i]));
        args = box(std::move(values));
    }
    else
    {
        const auto &items = args->value.get_if<List>()->items;
        if (items.size() == arity && std::ranges::none_of(items, [](const Object &item) {
                return !argument_label(item).empty();
            }))
            return args;
    }
    args->checked_signature = nullptr;
    bind_procedure_arguments(args, maindo::as<List>(compiled_constant(signature, length)));
    return args;
}

extern "C" Box *md_pop_argument(Box *args, std::uint64_t index)
{
    if (auto **stack = stack_arguments(args))
    {
        auto *value = stack[index];
        if (!immediate(value))
            if (const auto *missing = value->value.get_if<Apply>();
                missing && missing->ident == "=" && missing->arguments.empty())
            {
                md_drop(value);
                return nullptr;
            }
        auto *slot = md_slot(value);
        clear_box_metadata(*slot);
        return slot;
    }
    auto &item = args->value.edit_list().at(index);
    const auto *missing = item.get_if<Apply>();
    return missing && missing->ident == "=" && missing->arguments.empty()
        ? nullptr : box(std::move(item));
}
namespace
{
bool contains_self(const Type &type)
{
    return type.name == "Self" || std::ranges::any_of(type.subclass, contains_self);
}
}

extern "C" Box *md_pop_typed_argument(Box *args, std::uint64_t index,
                                     const char *data, std::uint64_t size)
{
    auto *slot = md_pop_argument(args, index);
    const auto &type = maindo::as<Type>(compiled_constant(data, size));
    const auto *signature = stack_arguments(args) ? nullptr : args->checked_signature;
    // The caller has no defaults, and the positional binder kept the
    // original values and order. The generic already checked this contract.
    if (signature && index + 1 < signature->subclass.size() &&
        signature->subclass[index] == type && !contains_self(type))
        slot->annotation = type;
    else
        set_annotation(*slot, type);
    return slot;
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
        const auto *instance = receiver->value.get_if<Struct>();
        const auto *record = instance ? &instance->fields : receiver->value.get_if<Record>();
        if (record)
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
extern "C" Box *md_member_slot(Box *slot, const char *key, std::uint64_t length,
                               std::uint32_t receiver_offset)
{
    if (slot->moved)
    {
        maindo::trace_offset(receiver_offset);
        throw std::runtime_error("use of a moved typed binding");
    }
    const auto *instance = slot->value.get_if<Struct>();
    const auto *record = instance ? &instance->fields : slot->value.get_if<Record>();
    if (!record)
    {
        auto *copy = [&] {
            try { return md_copy(slot); }
            catch (...) { maindo::trace_offset(receiver_offset); throw; }
        }();
        return md_member(copy, key, length);
    }

    const auto found = record->values.find(std::string_view(key, length));
    if (found == record->values.end()) throw std::out_of_range("record key not found");
    if (auto *tagged = tagged_scalar(found->second)) return tagged;
    return box(found->second);
}
extern "C" Box *md_read_ref(Box *ref)
{
    if (ref->moved) throw std::runtime_error("use of a moved typed binding");
    if (ref->annotation) require_type(ref->value, *ref->annotation);
    return temporary(maindo::referent(ref->value));
}
extern "C" void md_write_ref(Box *ref, Box *value)
{
    if (ref->moved) throw std::runtime_error("use of a moved typed binding");
    auto next = take(value);
    if (ref->annotation && is_reference_type(ref->annotation->name) && !ref->annotation->subclass.empty())
        require_type(next, ref->annotation->subclass.front());
    if (const auto *borrow = ref->value.get_if<BorrowedRef>())
    {
        auto binding = maindo::live_binding(*borrow);
        if (binding->annotation) require_type(next, *binding->annotation);
        binding->value = std::move(next);
    }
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
        [procedure, captured, code = modules->code](std::vector<Object> args)
        {
            return take(static_cast<Box *>(procedure(box(List{std::move(args)}),
                                                     captured ? box(*captured) : nullptr)));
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

Box *check_boxed_result(const GenericRef &generic, const std::optional<Type> &self, Box *result)
{
    Object scratch;
    try { maindo::check_dispatch_result(generic, self, inspect(result, scratch)); }
    catch (...) { md_drop(result); throw; }
    return result;
}

Box *invoke_dispatch(Box *callable, Box *args, const GenericRef &generic, NativeProcedure candidate)
{
    auto target = [&] {
        try { return maindo::prepare_dispatch(generic, args->value.get_if<List>()->items, candidate); }
        catch (...) { md_drop(args); md_drop(callable); throw; }
    }();
    args->checked_signature = generic->signature ? &*generic->signature : nullptr;
    if (target.direct)
    {
        callable->annotation = std::move(target.self);
        return nullptr;
    }
    auto owner = take(callable);
    auto *result = invoke_boxed(target.implementation, args);
    return check_boxed_result(maindo::as<GenericRef>(owner), target.self, result);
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
    auto self = std::move(callable->annotation);
    auto function = take(callable);
    return check_boxed_result(maindo::as<GenericRef>(function), self, result);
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

maindo::Bindings md_bindings(void *value)
{
    auto *context = static_cast<Box *>(value);
    auto bindings = std::move(*context->bindings);
    md_drop(context);
    return bindings;
}

namespace
{
thread_local std::vector<std::shared_ptr<Environment>> eval_environments;
}

void push_eval_environment(std::shared_ptr<Environment> scope)
{
    eval_environments.push_back(std::move(scope));
}

void pop_eval_environment() { eval_environments.pop_back(); }

extern "C" Box *md_eval_env()
{
    if (eval_environments.empty())
        throw std::runtime_error("eval environment is not available");
    return box(Object{eval_environments.back()});
}

extern "C" void md_env_define(void *environment, const char *name, Box *value)
{
    auto *holder = environment
        ? static_cast<Box *>(environment)->value.get_if<std::shared_ptr<Environment>>() : nullptr;
    if (!holder || !*holder || !name)
        throw std::runtime_error("eval environment is not available");
    // Unique references cannot be copied, so they stay out of the environment.
    if (value->value.get_if<UniqueRef>()) return;
    (*holder)->assign(Symbol{name}, value->value);
}

namespace
{
Object run(void *(*entry)(void *), void *bindings, int argc, char **argv,
           std::shared_ptr<void> code)
{
    ModuleState local_modules;
    auto *previous_modules = modules;
    if (!modules)
    {
        for (int i = 1; i < argc; ++i)
            local_modules.arguments.items.emplace_back(String{argv[i]});
        modules = &local_modules;
        maindo::invalidate_dispatch_cache();
    }
    Boxes values;
    auto *previous = std::exchange(arena, &values);
    struct Restore
    {
        Boxes *previous;
        ModuleState *previous_modules;
        std::size_t depth;
        ~Restore()
        {
            arena = previous;
            if (modules != previous_modules) maindo::invalidate_dispatch_cache();
            modules = previous_modules;
            maindo::restore_trace(depth);
        }
    } restore{previous, previous_modules, maindo::trace_depth()};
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
    ModuleState modules;
    Boxes values;
    ModuleState *previous_modules = nullptr;
    Boxes *previous_arena = nullptr;
};

maindo::ProgramScope::ProgramScope()
{
    if (modules && arena) return;
    state = std::make_unique<State>();
    state->previous_modules = modules;
    state->previous_arena = arena;
    if (!modules)
    {
        modules = &state->modules;
        maindo::invalidate_dispatch_cache();
    }
    if (!arena) arena = &state->values;
}

maindo::ProgramScope::~ProgramScope()
{
    if (!state) return;
    arena = state->previous_arena;
    if (modules != state->previous_modules) maindo::invalidate_dispatch_cache();
    modules = state->previous_modules;
}

std::shared_ptr<maindo::EvalCache> &maindo::execution_eval_cache()
{
    return modules->eval_cache;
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
