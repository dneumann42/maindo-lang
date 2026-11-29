#include "runtime.hpp"
#include "eval_internal.hpp"

#include <bit>
#include <cerrno>
#include <csignal>
#include <cxxabi.h>
#include <cstdint>
#include <fcntl.h>
#include <fstream>
#include <list>
#include <map>
#include <set>
#include <sys/select.h>
#include <system_error>
#include <unistd.h>

namespace maindo
{
Raised::Raised(Object value, const char *diagnostic)
    : std::runtime_error(diagnostic ? diagnostic :
                         value.get_if<String>() ? value.get_if<String>()->text.c_str() :
                                                  "uncaught Maindo value"),
      value(std::move(value)) {}

namespace
{
void write_node(std::ostream &out, const Node &node)
{
    out << static_cast<int>(node.type) << ' ' << std::quoted(node.lexeme)
        << ' ' << node.children.size() << ' ';
    for (const Node &child : node.children)
        write_node(out, child);
}

Node read_node(std::istream &in)
{
    int kind;
    std::string text;
    std::size_t size;
    if (!(in >> kind >> std::quoted(text) >> size) || kind < 0 || kind > 3)
        throw std::runtime_error("invalid serialized syntax");
    Node node{static_cast<Node::Type>(kind), std::move(text), {}};
    while (size--)
        node.children.push_back(read_node(in));
    return node;
}
}

[[noreturn]] void raise_value(Object value, const char *diagnostic)
{
    throw Raised(std::move(value), diagnostic);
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

Object read_input_line(const std::string &prompt)
{
    InputInterrupt interrupt;
    NonblockingInput input;
    std::cout << prompt << std::flush;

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

void encode(std::ostream &out, const Object &value)
{
    if (value.get_if<Nothing>()) out << "n ";
    else if (auto *b = value.get_if<Boolean>()) out << "b " << int(b->truthy) << ' ';
    else if (auto *n = value.get_if<Number>()) out << "d " << std::bit_cast<std::uint64_t>(n->value) << ' ';
    else if (auto *s = value.get_if<String>()) out << "s " << std::quoted(s->text) << ' ';
    else if (auto *s = value.get_if<Symbol>()) out << "y " << std::quoted(s->name) << ' ';
    else if (auto *node = value.get_if<Node>())
    {
        out << "q ";
        write_node(out, *node);
    }
    else if (auto *list = value.get_if<List>())
    {
        out << "l " << list->items.size() << ' ';
        for (const auto &item : list->items) encode(out, item);
    }
    else if (auto *apply = value.get_if<Apply>())
    {
        out << "a " << std::quoted(apply->ident) << ' ' << apply->arguments.size() << ' ';
        for (const auto &arg : apply->arguments) encode(out, arg);
    }
    else if (auto *record = value.get_if<Record>())
    {
        out << "r " << record->values.size() << ' ';
        for (const auto &[key, entry] : record->values)
        {
            encode(out, key);
            encode(out, entry);
        }
    }
    else throw std::runtime_error("value cannot cross the eval boundary");
}

Object decode(std::istream &in)
{
    char tag;
    std::string text;
    std::size_t size;
    switch (in >> tag ? tag : '\0')
    {
        case 'n': return Nothing{};
        case 'b': if (in >> size && size <= 1) return Boolean{size != 0}; break;
        case 'd':
        {
            std::uint64_t bits;
            if (in >> bits) return Number{std::bit_cast<double>(bits)};
            break;
        }
        case 's': if (in >> std::quoted(text)) return String{std::move(text)}; break;
        case 'y': if (in >> std::quoted(text)) return Symbol{std::move(text)}; break;
        case 'q': return read_node(in);
        case 'l':
        case 'a':
        {
            if (tag == 'a' && !(in >> std::quoted(text))) break;
            if (!(in >> size)) break;
            std::vector<Object> items;
            while (size--) items.push_back(decode(in));
            if (tag == 'a') return Apply{std::move(text), std::move(items)};
            return List{std::move(items)};
        }
        case 'r':
        {
            if (!(in >> size)) break;
            Record record;
            while (size--)
            {
                auto key = decode(in);
                record.values.insert_or_assign(std::move(key), decode(in));
            }
            return record;
        }
    }
    throw std::runtime_error("invalid serialized value");
}
}

namespace
{
struct Box;
using Boxes = std::list<Box>;
struct Box
{
    Object value;
    Boxes::iterator position;
    std::unique_ptr<maindo::Bindings> bindings;
};
struct ModuleState
{
    List arguments;
    std::vector<std::shared_ptr<void>> code;
    std::map<std::string, Box, std::less<>> slots;
    std::set<std::string, std::less<>> initialized;
};
thread_local Boxes *arena;
thread_local ModuleState *modules;

Box *box(Object value)
{
    auto position = arena->emplace(arena->end(), Box{std::move(value), {}, {}});
    position->position = position;
    return &*position;
}

Object take(Box *entry)
{
    Object result = std::move(entry->value);
    arena->erase(entry->position);
    return result;
}
}

extern "C" Box *md_global(const char *name)
{
    auto it = modules->slots.find(name);
    if (it == modules->slots.end())
        throw std::runtime_error("module value used before initialization: " + std::string(name));
    return &it->second;
}

extern "C" void md_global_set(const char *name, Box *value)
{
    modules->slots[name].value = take(value);
}

extern "C" Box *md_start(const char *name, Box *(*initialize)())
{
    if (!modules->initialized.emplace(name).second) return box(Nothing{});
    try
    {
        return initialize();
    }
    catch (...)
    {
        modules->initialized.erase(name);
        throw;
    }
}

extern "C" void md_initialize(const char *name, Box *(*initialize)())
{
    if (!modules->initialized.contains(name)) take(md_start(name, initialize));
}

void md_keep_code(std::shared_ptr<void> code)
{
    if (modules) modules->code.push_back(std::move(code));
}

extern "C" Box *md_const(const char *data, std::uint64_t size)
{
    std::istringstream in(std::string(data, size));
    return box(maindo::decode(in));
}
extern "C" void md_drop(Box *value) { arena->erase(value->position); }
extern "C" void md_rewind(Box *mark) { arena->erase(std::next(mark->position), arena->end()); }
extern "C" Box *md_catch(void *exception, Box *mark)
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
    catch (maindo::Raised &error) { return box(std::move(error.value)); }
}

extern "C" Box *md_copy(Box *value) { return box(value->value); }
extern "C" Box *md_move(Box *value) { return box(maindo::move_from(value->value)); }
extern "C" void md_assign(Box *slot, Box *value) { slot->value = take(value); }
extern "C" bool md_truth(Box *value) { return maindo::truth(take(value)); }
extern "C" Box *md_args() { return box(List{}); }
extern "C" void md_push(Box *args, Box *value)
{
    args->value.get_if<List>()->items.push_back(take(value));
}
extern "C" Box *md_namespace(Box *args)
{
    auto values = take(args);
    auto &items = values.get_if<List>()->items;
    Record record;
    record.namespace_record = true;
    for (std::size_t i = 0; i < items.size(); i += 2)
        record.values.emplace(std::move(items[i]), std::move(items[i + 1]));
    return box(std::move(record));
}
extern "C" void md_receiver(Box *args, Box *receiver)
{
    auto *record = receiver->value.get_if<Record>();
    if (record && record->namespace_record)
        take(receiver);
    else
        md_push(args, receiver);
}
extern "C" Box *md_pop(Box *args, std::uint64_t index)
{
    auto &list = *args->value.get_if<List>();
    return box(std::move(list.items.at(index)));
}
extern "C" void md_push_named(Box *args, const char *name, Box *value)
{
    Apply argument{"=", {}};
    argument.arguments.emplace_back(Symbol{name});
    argument.arguments.push_back(take(value));
    args->value.get_if<List>()->items.emplace_back(std::move(argument));
}

extern "C" void md_bind_arguments(Box *args, Box *signature)
{
    auto spec = take(signature);
    auto &items = args->value.get_if<List>()->items;
    const auto &parameters = spec.get_if<List>()->items;
    std::vector<std::string_view> names, labels;
    for (const auto &parameter : parameters)
    {
        if (auto *required = parameter.get_if<Symbol>()) names.push_back(required->name);
        else names.push_back(maindo::as<String>(parameter).text);
    }
    for (const auto &item : items)
    {
        const auto *named = item.get_if<Apply>();
        labels.push_back(named && named->ident == "="
            ? std::string_view(maindo::as<Symbol>(named->arguments[0]).name) : std::string_view{});
    }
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

extern "C" Box *md_pop_argument(Box *args, std::uint64_t index)
{
    auto &item = args->value.get_if<List>()->items.at(index);
    const auto *missing = item.get_if<Apply>();
    return missing && missing->ident == "=" && missing->arguments.empty()
        ? nullptr : box(std::move(item));
}
extern "C" Box *md_builtin(const char *name, Box *args)
{
    auto value = take(args);
    if (std::string_view(name) == "program-arguments")
        return box(modules->arguments);
    return box(maindo::builtin(name, std::move(value.get_if<List>()->items)));
}
extern "C" Box *md_read_ref(Box *ref) { return box(maindo::referent(ref->value)); }
extern "C" void md_write_ref(Box *ref, Box *value) { maindo::referent(ref->value) = take(value); }
using Procedure = Box *(*)(Box *, Box *);
extern "C" Box *md_closure(Procedure procedure, Box *captures)
{
    auto captured = captures ? std::make_shared<Object>(take(captures)) : nullptr;
    return box(Callable{std::make_shared<const std::function<Object(std::vector<Object>)>>(
        [procedure, captured](std::vector<Object> args)
        {
            return take(procedure(box(List{std::move(args)}), captured ? box(*captured) : nullptr));
        })});
}
extern "C" Box *md_invoke(Box *callable, Box *args)
{
    auto function = take(callable);
    auto values = take(args);
    return box(maindo::invoke(function, std::move(values.get_if<List>()->items)));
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

extern "C" void md_run(void *(*entry)(void *), std::ostream *output, void *bindings,
                       int argc, char **argv)
{
    ModuleState local_modules;
    auto *previous_modules = modules;
    if (!modules)
    {
        for (int i = 1; i < argc; ++i)
            local_modules.arguments.items.emplace_back(String{argv[i]});
        modules = &local_modules;
    }
    Boxes values;
    auto *previous = std::exchange(arena, &values);
    try
    {
        if (auto result = take(static_cast<Box *>(entry(bindings))); output)
            maindo::encode(*output, result);
        arena = previous;
        modules = previous_modules;
    }
    catch (...)
    {
        arena = previous;
        modules = previous_modules;
        throw;
    }
}
