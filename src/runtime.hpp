#pragma once

#include <spawn.h>

#include "objects.hpp"
#include "reader.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string_view>

namespace owl
{
enum class BuiltinCheck : unsigned
{
    None, Int, Real, Number, Char, Boolean, Nothing, List, Record, Symbol, Callable
};

inline BuiltinCheck builtin_check(std::string_view name)
{
    using enum BuiltinCheck;
    switch (name.size())
    {
    case 3: if (name == "Int") return Int; break;
    case 4:
        if (name == "Real") return Real;
        if (name == "List") return List;
        if (name == "Char") return Char;
        break;
    case 6:
        if (name == "Number") return Number;
        if (name == "Record") return Record;
        if (name == "Symbol") return Symbol;
        break;
    case 7:
        if (name == "Boolean") return Boolean;
        if (name == "Nothing") return Nothing;
        break;
    case 8: if (name == "Callable") return Callable; break;
    }
    return None;
}

bool builtin_check_unshadowed(BuiltinCheck check) noexcept;
std::string_view object_type(const Object &value) noexcept;
ClassRef class_of(const Object &value);
ClassRef class_from_expression(const Type &expression);
std::string string_bytes(const Object &value);
std::optional<Callable> receiver_method(const Object &value, const GenericRef &generic);
void register_method(const ClassRef &target, const GenericRef &generic, const Callable &method);
bool has_type(const Object &value, const Type &type);
bool supports_generic(const Object &value, const GenericRef &generic);
void declare_named_type(const Type &name, const Type &definition);
const Type *named_type(std::string_view name);
ClassRef declare_class(const ClassRef &klass);
std::shared_ptr<const CallableCode> decode_callable_code(std::string_view bytes);
// The code of a function its module registered when it initialized, or null.
std::shared_ptr<const CallableCode> module_function_code(std::string_view module, std::string_view name);
ClassRef declared_class(std::string_view name);
std::vector<ClassRef> declared_classes();
// Whether name is a built-in type name.
bool builtin_type(std::string_view name);
ClassRef builtin_class(std::string_view name);

// The declarations type judgments consult. The runtime answers from the
// declarations it has run, the type checker from those its program resolves to.
struct TypeScope
{
    virtual ~TypeScope() = default;
    virtual const Type *named_type(std::string_view name) const = 0;
    // A class whose type is its members: the fields and operations it requires.
    virtual ClassRef declared_class(std::string_view name) const = 0;
    // A class whose instances also have the types of its capabilities.
    virtual ClassRef nominal_class(std::string_view name) const { return builtin_class(name); }
    ClassRef class_named(std::string_view name) const
    {
        auto klass = declared_class(name);
        return klass ? klass : nominal_class(name);
    }
    // Whether a compiler-only closure type ($fn...) is a subtype of the
    // expected type.
    virtual bool closure_subtype(const Type &, const Type &) const { return false; }
};
const TypeScope &runtime_types();
bool is_subtype(const Type &actual, const Type &expected, const TypeScope &scope = runtime_types());
// Counts subtype queries answered by assuming one still in progress; their
// answers hold only within that outer query.
std::uint64_t subtype_assumptions();
bool is_symbol_type(const Type &type, const TypeScope &scope = runtime_types());
// Whether type mentions name, directly or through named type definitions.
bool refers_to(const Type &type, std::string_view name, const TypeScope &scope);
// The field a class or one of its capabilities declares.
const FieldSpec *find_field(const Class &klass, std::string_view name);
bool is_record_class(const Class &klass);

// The applicable method that no other dominates, that is, none is at least
// as narrow in every parameter and strictly narrower in one. Null when there
// is none or when several remain (ambiguous).
template <class Narrower>
const TypedMethod *most_specific(std::span<const TypedMethod *const> applicable, Narrower narrower,
                                 bool &ambiguous)
{
    const auto dominates = [&](const TypedMethod &left, const TypedMethod &right) {
        bool strict = false;
        for (std::size_t i = 0; i < left.types.size(); ++i)
        {
            if (!narrower(i, left.types[i], right.types[i])) return false;
            strict |= !narrower(i, right.types[i], left.types[i]);
        }
        return strict;
    };
    const TypedMethod *winner = nullptr;
    for (const auto *candidate : applicable)
    {
        if (std::ranges::any_of(applicable, [&](const auto *other) { return dominates(*other, *candidate); }))
            continue;
        ambiguous = winner;
        if (ambiguous) return nullptr;
        winner = candidate;
    }
    return winner;
}
// The most precise static type that describes a value.
Type type_of_value(const Object &value);
// Replaces every Self in a generic signature type with the bound type.
Type replace_self(Type type, const Type &self);
// The type a call binds to Self: that of the argument in the signature's
// first Self or (type Self) parameter, given the type of argument i.
template <class TypeOf>
std::optional<Type> self_binding(const Type &signature, std::size_t count, TypeOf type_of)
{
    for (std::size_t i = 0; i < count && i + 1 < signature.subclass.size(); ++i)
        if (self_parameter(signature.subclass[i]))
        {
            Type type = type_of(i);
            if (signature.subclass[i].name == "Self") return type;
            if (type.name == "Type" && type.subclass.size() == 1) return std::move(type.subclass.front());
            break;
        }
    return std::nullopt;
}
void register_typed_method(const GenericRef &generic, std::vector<Type> types, const Callable &method);
// Whether the class or one of its capabilities declares a field named key.
bool declares_field(const Class &klass, const Object &key);
// The method a dispatch selects for the arguments, or, when direct, the
// candidate native procedure itself.
struct DispatchTarget
{
    Callable implementation;
    bool direct = false;
};
void invalidate_dispatch_cache();
// Bumped by every change that can alter which method a dispatch selects.
std::uint64_t current_dispatch_generation();
// These scalar variants have no value-dependent type membership, so every
// value of one kind selects the same method. Symbols, collections,
// and references can match based on their contents and have no kind.
std::optional<unsigned> scalar_kind(const Object &value);
inline constexpr std::size_t max_scalar_shape_arguments = 8;
// A shape packs the kinds of up to max_scalar_shape_arguments arguments
// after a leading 1, so the empty shape is 1 and 0 means "not scalar".
inline std::uint32_t add_scalar_kind(std::uint32_t shape, unsigned kind) { return (shape << 3) | kind; }
DispatchTarget prepare_dispatch(const GenericRef &generic, const std::vector<Object> &args,
                                NativeProcedure candidate = nullptr);
Object dispatch(const GenericRef &generic, std::vector<Object> args);

template<class T>
const T &as(const Object &value)
{
    if (const auto *entry = value.get_if<T>())
        return *entry;
    constexpr auto expected = [] {
        if constexpr (std::is_same_v<T, Number>) return "number";
        if constexpr (std::is_same_v<T, String>) return "string";
        if constexpr (std::is_same_v<T, Boolean>) return "boolean";
        if constexpr (std::is_same_v<T, Char>) return "char";
        if constexpr (std::is_same_v<T, Symbol>) return "symbol";
        if constexpr (std::is_same_v<T, List>) return "list";
        if constexpr (std::is_same_v<T, Record>) return "record";
        if constexpr (std::is_same_v<T, Node>) return "syntax";
        if constexpr (std::is_same_v<T, SharedRef>) return "shared reference";
        if constexpr (std::is_same_v<T, WeakRef>) return "weak reference";
        if constexpr (std::is_same_v<T, Callable>) return "callable";
        if constexpr (std::is_same_v<T, Type>) return "type";
        if constexpr (std::is_same_v<T, ClassRef>) return "class";
        if constexpr (std::is_same_v<T, GenericRef>) return "generic";
        if constexpr (std::is_same_v<T, std::shared_ptr<Environment>>) return "environment";
    }();
    throw std::runtime_error(std::string("expected ") + expected + ", got " +
                             std::string(object_type(value)));
}

inline bool is_number(const Object &value)
{
    return value.get_if<Int>() || value.get_if<Real>();
}

inline double as_real(const Object &value)
{
    if (const auto *integer = value.get_if<Int>()) return static_cast<double>(integer->value);
    return as<Real>(value).value;
}

template<class T>
std::optional<T> parse_numeric(std::string_view text)
{
    if (text.starts_with('+'))
    {
        text.remove_prefix(1);
        if (text.starts_with('-')) return {};
    }
    if (text.empty()) return {};
    T value;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec == std::errc{} && result.ptr == end) return value;
    return {};
}

inline bool integer_spelling(std::string_view text)
{
    if (text.starts_with('+') || text.starts_with('-')) text.remove_prefix(1);
    return !text.empty() && text.find_first_not_of("0123456789") == text.npos;
}

inline bool truth(const Object &value)
{
    const auto *flag = value.get_if<Boolean>();
    return flag ? flag->truthy : !value.get_if<Nothing>();
}

inline std::string string_literal(std::string_view value)
{
    std::string text = "\"";
    for (char ch : value)
    {
        switch (ch)
        {
            case '\0': text += "\\0"; break;
            case '\n': text += "\\n"; break;
            case '\r': text += "\\r"; break;
            case '\t': text += "\\t"; break;
            case '"': text += "\\\""; break;
            case '\\': text += "\\\\"; break;
            default: text += ch;
        }
    }
    return text + '"';
}

inline std::string syntax_text(const Node &node, bool source = false)
{
    if (node.annotation)
    {
        if (node.type == Node::Type::TypeLiteral) return type_text(*node.annotation);
        auto plain = node;
        plain.annotation.reset();
        if (source && !plain.children.empty() && plain.children.front().type == Node::Type::Symbol &&
            plain.children.front().lexeme == "do")
        {
            return "-> " + type_text(*node.annotation) + " " + syntax_text(plain, true);
        }
        return syntax_text(plain, source) + " " + type_text(*node.annotation);
    }
    if (node.type == Node::Type::Char)
        return "(char " + string_literal(node.lexeme) + ')';
    if (node.type == Node::Type::String)
        return string_literal(node.lexeme);
    if (node.type != Node::Type::List)
        return node.lexeme;
    const auto &parts = node.children;
    const bool list = is_list_form(node);
    if (source && (list || (!parts.empty() && parts.front().type == Node::Type::Symbol &&
                            parts.front().lexeme == "do")))
    {
        std::string text = list ? "[" : "{";
        for (std::size_t i = 1; i < parts.size(); ++i)
        {
            if (i > 1) text += ", ";
            text += syntax_text(parts[i], true);
        }
        return text + (list ? ']' : '}');
    }
    if (source && parts.size() == 3 && parts[0].type == Node::Type::Symbol)
    {
        const auto &op = parts[0].lexeme;
        if (op == "[]")
        {
            // xs.0 for a literal position, xs.(i) for any other index.
            const auto &key = parts[2];
            const auto receiver = syntax_text(parts[1], true);
            if (key.type == Node::Type::Number && !key.lexeme.empty() &&
                std::ranges::all_of(key.lexeme, [](char c) { return c >= '0' && c <= '9'; }))
                return receiver + "." + key.lexeme;
            auto index = syntax_text(key, true);
            // A call needs no second pair of parentheses: xs.(- n 1).
            if (key.type == Node::Type::List && !is_list_form(key) && index.starts_with('(') && index.ends_with(')'))
                index = index.substr(1, index.size() - 2);
            return receiver + ".(" + index + ')';
        }
        if (op == ".")
            return syntax_text(parts[1], true) + "." + syntax_text(parts[2], true);
        if (op == ":=" || op == "=" || op == "@@=" || (op == ":" && node.lexeme == ":"))
            return "(" + syntax_text(parts[1], true) + " " + op + " " +
                   syntax_text(parts[2], true) + ')';
    }
    std::string text = "(";
    for (const auto &child : parts)
    {
        if (text.size() > 1)
            text += ' ';
        text += syntax_text(child, source);
    }
    return text + ')';
}

inline bool reads_as(std::string_view text, const Node &node)
{
    Reader reader{.source = text};
    try
    {
        return ReadExpr(reader) == node && reader.atEof();
    }
    catch (const std::runtime_error &)
    {
        return false;
    }
}

inline std::string number_literal(double value)
{
    if (std::isnan(value)) return "(/ 0 0)";
    if (std::isinf(value)) return value < 0 ? "(/ -1 0)" : "(/ 1 0)";
    // Fixed notation is accepted by the reader, including for subnormal values.
    std::array<char, 512> buffer;
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                      value, std::chars_format::fixed);
    if (result.ec != std::errc{})
        throw std::runtime_error("cannot print number as owl source");
    return {buffer.data(), result.ptr};
}

inline std::string real_literal(double value)
{
    auto text = number_literal(value);
    if (std::isfinite(value) && text.find('.') == text.npos) text += ".0";
    return text;
}

inline std::string display(const Object &value);

inline std::string pair_text(const Object &key, const Object &value)
{
    if (const auto *symbol = key.get_if<Symbol>();
        symbol && reads_as(symbol->name, Node{Node::Type::Symbol, symbol->name, {}}))
        return "(" + symbol->name + " : " + display(value) + ')';
    return "(" + display(key) + " : " + display(value) + ')';
}

inline std::string display(const Object &value)
{
    if (auto *callable = value.get_if<Callable>(); callable && callable->source)
    {
        const auto &source = *callable->source;
        const auto &code = *source.code;
        if (!source.captures) return code.expression;
        const auto &values = source.captures->get_if<List>()->items;
        std::string text = "((lambda";
        for (const auto &parameter : code.parameters)
            text += " " + parameter;
        text += " { " + code.expression + " })";
        for (const auto &capture : values)
            text += " " + display(capture);
        return text + ')';
    }
    if (auto *type = value.get_if<Type>()) return type_text(*type);
    if (auto *c = value.get_if<Char>()) return "(char " + string_literal(utf8::encode(c->value)) + ')';
    if (auto *s = value.get_if<String>()) return string_literal(s->text);
    if (auto *s = value.get_if<Symbol>()) return "(symbol " + string_literal(s->name) + ')';
    if (auto *b = value.get_if<Boolean>()) return b->truthy ? "true" : "false";
    if (auto *n = value.get_if<Int>()) return std::to_string(n->value);
    if (auto *n = value.get_if<Real>()) return real_literal(n->value);
    if (auto *node = value.get_if<Node>())
    {
        auto text = syntax_text(*node, true);
        if (reads_as(text, *node))
            return "'" + text;
    }
    if (auto *list = value.get_if<List>())
    {
        std::string text = "[";
        for (const auto &item : list->items)
        {
            if (text.size() > 1) text += ' ';
            text += display(item);
        }
        return text + ']';
    }
    if (auto *record = value.get_if<Record>(); record && !record->namespace_record)
    {
        std::vector<std::string> fields;
        for (const auto &[key, entry] : record->values)
            fields.push_back(pair_text(key, entry));
        std::ranges::sort(fields);
        std::string text = "(record [";
        for (const auto &field : fields)
        {
            if (text.back() != '[') text += ' ';
            text += field;
        }
        return text + "])";
    }
    if (auto *pair = value.get_if<Apply>(); pair && pair->ident == pair_value_tag && pair->arguments.size() == 2)
        return pair_text(pair->arguments[0], pair->arguments[1]);
    if (value.get_if<Nothing>()) return "nothing";
    throw std::runtime_error("value cannot be printed as owl source");
}

bool can_access_borrow(const BorrowedRef &ref);

inline std::shared_ptr<BorrowedBinding> live_binding(const BorrowedRef &ref)
{
    auto binding = ref.binding.lock();
    if (!binding) throw std::runtime_error("borrowed reference outlived its binding");
    if (!can_access_borrow(ref))
        throw std::runtime_error("borrowed reference belongs to another execution");
    return binding;
}

inline Object &local_referent(const Object &ref)
{
    if (const auto *borrow = ref.get_if<BorrowedRef>())
        return live_binding(*borrow)->value;
    if (const auto *unique = ref.get_if<UniqueRef>(); unique && unique->value)
        return *unique->value;
    throw std::runtime_error("expected a live reference");
}

inline Object read_reference(const Object &ref)
{
    if (const auto *shared = ref.get_if<SharedRef>(); shared && shared->value)
        return shared->value->read();
    return local_referent(ref);
}

// A borrow eval made of a typed binding admits only values of that type.
inline void check_borrow_write(const Object &ref, const Object &value)
{
    if (const auto *borrow = ref.get_if<BorrowedRef>(); borrow && borrow->constraint &&
        !has_type(value, *borrow->constraint))
        throw std::runtime_error("expected " + type_text(*borrow->constraint) + ", got " +
                                 std::string(object_type(value)));
}

inline void write_reference(const Object &ref, Object value)
{
    if (const auto *shared = ref.get_if<SharedRef>(); shared && shared->value)
        shared->value->store(std::move(value));
    else
    {
        check_borrow_write(ref, value);
        local_referent(ref) = std::move(value);
    }
}

inline Object move_from(Object &value)
{
    Object result = std::move(value);
    value = Nothing{};
    return result;
}

// The name of a parameter in an encoded signature: a Symbol is required, a
// String has a default, and a one-item List collects the remaining arguments.
inline std::string_view parameter_name(const Object &parameter)
{
    if (const auto *required = parameter.get_if<Symbol>()) return required->name;
    if (const auto *rest = parameter.get_if<List>()) return rest->items.at(0).get_if<Symbol>()->name;
    return parameter.get_if<String>()->text;
}

bool can_call_native(const std::weak_ptr<runtime_detail::ModuleState> &program);

inline Object invoke(const Object &callable, std::vector<Object> args)
{
    if (const auto *generic = callable.get_if<GenericRef>())
        return dispatch(*generic, std::move(args));
    return (*as<Callable>(callable).value)(std::move(args));
}

Object terminal_size();
std::string read_terminal_byte(int timeout_ms);
Object read_terminal_paste();
bool wait_terminal_input(std::int64_t columns, std::int64_t rows);
Object program_arguments();
Object read_input_line(const std::string &prompt);
int spawn_and_wait(char *const argv[], char *const environment[],
                   const posix_spawn_file_actions_t *actions = nullptr);
Object exec_command(std::vector<std::string> command);
[[noreturn]] void raise_value(Object value, const char *diagnostic = nullptr);
void write_console(std::string_view text);
std::mutex &console_input_mutex();
std::mutex &interrupt_handler_mutex();

Object file_stream_operations(const std::string &path, std::string_view mode);
Object string_stream_operations(const std::string &text);

Object builtin(std::string_view name, std::vector<Object> args);

inline Node syntax_node(const Object &value)
{
    if (auto *node = value.get_if<Node>()) return *node;
    if (auto *type = value.get_if<Type>())
    {
        Node literal{Node::Type::TypeLiteral, {}, {}};
        literal.annotation = std::make_shared<const Type>(*type);
        return literal;
    }
    if (auto *symbol = value.get_if<Symbol>()) return {Node::Type::Symbol, symbol->name, {}};
    if (auto *c = value.get_if<Char>()) return {Node::Type::Char, utf8::encode(c->value), {}};
    if (auto *text = value.get_if<String>()) return {Node::Type::String, text->text, {}};
    if (auto *integer = value.get_if<Int>())
        return {Node::Type::Number, std::to_string(integer->value), {}};
    if (auto *number = value.get_if<Real>())
    {
        if (!std::isfinite(number->value))
            throw std::runtime_error("non-finite number cannot be used as syntax");
        return {Node::Type::Number, real_literal(number->value), {}};
    }
    if (auto *list = value.get_if<List>())
    {
        Node node{Node::Type::List, {}, {}};
        for (const auto &item : list->items) node.children.push_back(syntax_node(item));
        return node;
    }
    if (value.get_if<Boolean>() || value.get_if<Nothing>())
        return {Node::Type::Symbol, display(value), {}};
    throw std::runtime_error("value cannot be used as syntax");
}

void encode(std::ostream &out, const Object &value);
Object decode(std::istream &in);
}
