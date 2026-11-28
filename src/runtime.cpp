#include "runtime.hpp"
#include "eval_internal.hpp"

#include <bit>
#include <cstdint>
#include <list>

namespace maindo
{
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
thread_local Boxes *arena;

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

extern "C" Box *md_const(const char *data, std::uint64_t size)
{
    std::istringstream in(std::string(data, size));
    return box(maindo::decode(in));
}
extern "C" void md_drop(Box *value) { arena->erase(value->position); }
extern "C" void md_rewind(Box *mark) { arena->erase(std::next(mark->position), arena->end()); }
extern "C" Box *md_copy(Box *value) { return box(value->value); }
extern "C" Box *md_move(Box *value) { return box(maindo::move_from(value->value)); }
extern "C" void md_assign(Box *slot, Box *value) { slot->value = take(value); }
extern "C" bool md_truth(Box *value) { return maindo::truth(take(value)); }
extern "C" Box *md_args() { return box(List{}); }
extern "C" void md_push(Box *args, Box *value)
{
    args->value.get_if<List>()->items.push_back(take(value));
}
extern "C" Box *md_pop(Box *args, std::uint64_t index)
{
    auto &list = *args->value.get_if<List>();
    return box(std::move(list.items.at(index)));
}
extern "C" void md_arity(Box *args, std::uint64_t expected)
{
    if (maindo::as<List>(args->value).items.size() != expected)
        throw std::runtime_error("wrong function argument count");
}
extern "C" Box *md_builtin(const char *name, Box *args)
{
    auto value = take(args);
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

extern "C" void md_run(void *(*entry)(void *), std::ostream *output, void *bindings)
{
    Boxes values;
    auto *previous = std::exchange(arena, &values);
    try
    {
        if (auto result = take(static_cast<Box *>(entry(bindings))); output)
            maindo::encode(*output, result);
        arena = previous;
    }
    catch (...)
    {
        arena = previous;
        throw;
    }
}
