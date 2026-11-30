#include "runtime.hpp"
#include "diagnostics.hpp"
#include "envs.hpp"
#include "primitives.hpp"

#include <atomic>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <locale.h>
#include <span>

namespace maindo
{
std::string_view object_type(const Object &value) noexcept
{
    if (value.get_if<Nothing>()) return "nothing";
    if (is_number(value)) return "number";
    if (value.get_if<Boolean>()) return "boolean";
    if (value.get_if<Char>()) return "char";
    if (value.get_if<String>()) return "string";
    if (value.get_if<Symbol>()) return "symbol";
    if (value.get_if<Node>()) return "syntax";
    if (value.get_if<List>()) return "list";
    if (value.get_if<Record>()) return "record";
    if (value.get_if<Struct>()) return "struct";
    if (value.get_if<ClassRef>()) return "class";
    if (value.get_if<GenericRef>()) return "generic";
    if (value.get_if<Apply>()) return "tuple";
    if (value.get_if<BorrowedRef>()) return "reference";
    if (value.get_if<SharedRef>()) return "shared reference";
    if (value.get_if<UniqueRef>()) return "unique reference";
    if (value.get_if<WeakRef>()) return "weak reference";
    if (value.get_if<Callable>()) return "callable";
    if (value.get_if<Type>()) return "type";
    return "environment";
}

namespace
{
using SyntaxType = Node::Type;

// fresh-name numbers names per compilation; see exchange_fresh_names.
thread_local std::uint64_t fresh_names = 0;

Node syntax_atom(SyntaxType type, std::string_view name)
{
    return {type, std::string(name), {}};
}

Node syntax_form(std::string_view name, std::vector<Node> args = {})
{
    args.insert(args.begin(), syntax_atom(SyntaxType::Symbol, name));
    return {SyntaxType::List, {}, std::move(args)};
}

// A call to maindo.Core.name: generated declarations reach Core's primitives
// and commands by their full name, so no definition at the use site replaces
// them.
Node core_form(std::string_view name, std::vector<Node> args = {})
{
    Node path = syntax_form(".", {syntax_form(".", {syntax_atom(SyntaxType::Symbol, "maindo"),
                                                    syntax_atom(SyntaxType::Symbol, "Core")}),
                                  syntax_atom(SyntaxType::Symbol, name)});
    args.insert(args.begin(), std::move(path));
    return {SyntaxType::List, {}, std::move(args)};
}

bool syntax_named(const Node &node, std::string_view name)
{
    return node.type == SyntaxType::Symbol && node.lexeme == name;
}

bool syntax_head(const Node &node, std::string_view name)
{
    return node.type == SyntaxType::List && !node.children.empty() &&
           syntax_named(node.children.front(), name);
}

Type type_argument(const Object &value)
{
    if (const auto *type = value.get_if<Type>()) return *type;
    if (const auto *symbol = value.get_if<Symbol>())
    {
        Type type{symbol->name, {}};
        if (is_symbol_type(type)) return type;
    }
    throw std::runtime_error("expected a type");
}

Node syntax_type(Type type)
{
    Node node{SyntaxType::TypeLiteral, {}, {}};
    node.annotation = std::make_shared<const Type>(std::move(type));
    return node;
}

Node type_declaration(const Node &name, const Node &definition)
{
    if (!is_type_node(name) || !name.annotation->subclass.empty() || !is_type_node(definition))
        throw std::runtime_error("type expects a name and a type definition");
    auto binding = syntax_atom(SyntaxType::Symbol, "$type-" + name.annotation->name);
    return syntax_form("$bind", {std::move(binding), core_form("declare-type", {name, definition})});
}

Object enum_declarations(const List &args)
{
    const auto &items = args.items;
    if (items.size() != 2)
        throw std::runtime_error("enum expects a name and a list of members");
    const auto &name = as<Node>(items[0]);
    const auto &list = as<Node>(items[1]);
    if (!is_type_node(name) || !name.annotation->subclass.empty() ||
        !syntax_head(list, "list") || list.children.size() < 2)
        throw std::runtime_error("enum expects a type name and a nonempty list of members");

    const auto family = syntax_type({name.annotation->name + "Symbol", {}});
    List result{{type_declaration(family, syntax_type({"Symbol", {}}))}};
    Type members{"Union", {}};
    for (std::size_t i = 1; i < list.children.size(); ++i)
    {
        const auto &member = list.children[i];
        if (!is_type_node(member) || !member.annotation->subclass.empty() ||
            *member.annotation == *name.annotation || *member.annotation == *family.annotation)
            throw std::runtime_error("expected a distinct enum member type name");
        if (std::ranges::find(members.subclass, *member.annotation) != members.subclass.end())
            throw std::runtime_error("duplicate enum member: " + member.annotation->name);
        members.subclass.push_back(*member.annotation);
        result.items.emplace_back(type_declaration(member, family));
    }
    // A one-member enum still has its own type object and dispatch identity.
    result.items.emplace_back(type_declaration(name, syntax_type(std::move(members))));
    const auto values = syntax_atom(SyntaxType::Symbol, "$enum-" + name.annotation->name);
    result.items.emplace_back(syntax_form("$bind", {values, list}));

    const auto argument = syntax_atom(SyntaxType::Symbol, "member");
    const auto meta = syntax_type({"Type", {*name.annotation}});
    const auto operation = [](std::string_view module, std::string_view name) {
        return syntax_form(".", {syntax_form(".", {syntax_atom(SyntaxType::Symbol, "maindo"),
                                                   syntax_atom(SyntaxType::Symbol, module)}),
                                  syntax_atom(SyntaxType::Symbol, name)});
    };
    const auto add_method = [&](Node generic, const Node &domain, Node expression, const Node &returns) {
        auto body = syntax_form("do", {std::move(expression)});
        body.annotation = returns.annotation;
        result.items.emplace_back(core_form("method", {
            std::move(generic),
            argument, domain, std::move(body)}));
    };
    add_method(operation("Core", "low"), meta, list.children[1], name);
    add_method(operation("Core", "high"), meta, list.children.back(), name);
    const auto iterate = operation("Iterators", "items");
    add_method(iterate, meta, Node{SyntaxType::List, {}, {iterate, values}}, syntax_type({"Callable", {}}));
    for (const auto op : {"next", "prev", "ord"})
        add_method(operation("Core", op), name, core_form("$enum-member", {values, argument, syntax_atom(SyntaxType::String, op)}),
                   op == std::string_view("ord") ? syntax_type({"Int", {}}) : name);
    return result;
}

Object class_declarations(const List &args, bool constructor)
{
    const auto &items = args.items;
    if (items.empty())
        throw std::runtime_error(constructor ? "struct expects arguments" : "class expects arguments");
    const auto &name_node = as<Node>(items.front());
    const auto name = type_from_node(name_node);
    if (!constructor && items.size() == 3 && syntax_head(as<Node>(items.back()), "do"))
        return Nothing{};
    if (constructor && !name)
    {
        if (items.size() != 2) throw std::runtime_error("struct expects a class and record");
        return Nothing{};
    }
    if (!name || !name->subclass.empty())
        throw std::runtime_error("expected a class name");

    std::vector<Node> operands;
    for (std::size_t i = 1; i < items.size(); ++i)
        operands.push_back(as<Node>(items[i]));
    auto members = std::span<const Node>(operands);
    if (constructor && members.size() == 1 && syntax_head(members.front(), "list"))
        members = std::span<const Node>(members.front().children).subspan(1);

    std::vector<Node> fields, requirements, parameters, entries;
    for (std::size_t i = 0; i < members.size(); ++i)
    {
        const auto &member = members[i];
        if (!constructor && syntax_head(member, ".") && member.children.size() == 3 &&
            type_from_node(member.children[1]) == Type{"Self", {}})
        {
            if (++i >= members.size() || !is_type_node(members[i]))
                throw std::runtime_error("Self field requires a type");
            fields.push_back(syntax_form("list", {syntax_atom(SyntaxType::String, member.children[2].lexeme),
                                                  members[i]}));
            continue;
        }

        const auto &field = constructor ? parameter_binding(member) : member;
        if (field.type != SyntaxType::Symbol)
            throw std::runtime_error("expected a field or operation name");
        if (!constructor)
        {
            requirements.push_back(field);
            continue;
        }

        auto parameter = member;
        auto annotation = syntax_atom(SyntaxType::Symbol, "nothing");
        if (field.annotation)
        {
            annotation = {SyntaxType::TypeLiteral, {}, {}, field.offset};
            annotation.annotation = field.annotation;
        }
        else if (i + 1 < members.size() && is_type_node(members[i + 1]))
        {
            annotation = members[++i];
            auto &binding = member.type == SyntaxType::Symbol ? parameter : parameter.children[1];
            binding.annotation = annotation.annotation;
        }
        parameters.push_back(std::move(parameter));
        fields.push_back(syntax_form("list", {syntax_atom(SyntaxType::String, field.lexeme),
                                              std::move(annotation)}));
        auto reference = syntax_atom(SyntaxType::Symbol, field.lexeme);
        auto entry = syntax_form("=", {reference, reference});
        entry.lexeme = "=";
        entries.push_back(std::move(entry));
    }

    auto binding = syntax_atom(SyntaxType::Symbol, "$class-" + name->name);
    auto declaration = syntax_form("$bind", {binding, core_form("declare-class", {
        name_node, syntax_form("list", std::move(requirements)), syntax_form("list", std::move(fields))
    })});
    List result{{std::move(declaration)}};
    if (constructor)
    {
        parameters.insert(parameters.begin(), syntax_atom(SyntaxType::Symbol, name->name));
        auto body = core_form("make-struct", {binding,
            core_form("record", {syntax_form("list", std::move(entries))})});
        body.annotation = name_node.annotation;
        parameters.push_back(std::move(body));
        result.items.emplace_back(syntax_form("fun", std::move(parameters)));
        auto self = syntax_atom(SyntaxType::Symbol, "self");
        auto module = syntax_form(".", {syntax_atom(SyntaxType::Symbol, "maindo"),
                                        syntax_atom(SyntaxType::Symbol, "Tostring")});
        auto tostring = syntax_form(".", {module, syntax_atom(SyntaxType::Symbol, "tostring")});
        auto collection = syntax_form(".", {std::move(module), syntax_atom(SyntaxType::Symbol, "collection-text")});
        Node call{SyntaxType::List, {}, {std::move(collection), tostring, self}};
        auto formatter = syntax_form("lambda", {self, std::move(call)});
        result.items.emplace_back(core_form("register-method", {binding, tostring, std::move(formatter)}));
    }
    return result;
}

bool contains_unique_value(const Object &value)
{
    if (const auto *reference = value.get_if<UniqueRef>()) return bool(reference->value);
    if (const auto *list = value.get_if<List>())
        return std::ranges::any_of(list->items, contains_unique_value);
    if (const auto *tuple = value.get_if<Apply>())
        return std::ranges::any_of(tuple->arguments, contains_unique_value);
    return false;
}

Object collection_parts(const GenericRef &tostring, const Object &value)
{
    const auto render = [&](const Object &item) -> Object {
        // Borrowed collection fields can contain unique references.
        if (contains_unique_value(item))
        {
            if (item.get_if<UniqueRef>()) return String{"<unique reference>"};
            return collection_parts(tostring, item);
        }
        if (item.get_if<Char>()) return String{display(item)};
        auto text = as<String>(dispatch(tostring, {item})).text;
        return String{item.get_if<String>() ? string_literal(text) : std::move(text)};
    };
    const auto pair = [&](const Object &key, const Object &item) {
        const auto *symbol = key.get_if<Symbol>();
        auto label = symbol && reads_as(symbol->name, syntax_atom(SyntaxType::Symbol, symbol->name))
            ? Object{String{symbol->name}} : render(key);
        return List{{String{"pair"}, Nothing{}, List{{std::move(label), render(item)}}}};
    };
    const auto sequence = [&](std::string kind, Object label, const std::vector<Object> &values) {
        List items;
        items.items.reserve(values.size());
        for (const auto &item : values) items.items.push_back(render(item));
        return List{{String{std::move(kind)}, std::move(label), std::move(items)}};
    };

    if (const auto *list = value.get_if<List>())
        return sequence("list", Nothing{}, list->items);
    if (const auto *tuple = value.get_if<Apply>())
    {
        if (tuple->ident == "=" && tuple->arguments.size() == 2)
            return pair(tuple->arguments[0], tuple->arguments[1]);
        return sequence("tuple", String{tuple->ident}, tuple->arguments);
    }
    const auto *instance = value.get_if<Struct>();
    const auto &record = instance ? instance->fields : as<Record>(value);
    if (record.namespace_record) return String{"<module>"};
    List fields;
    fields.items.reserve(record.values.size());
    for (const auto &[key, item] : record.values) fields.items.emplace_back(pair(key, item));
    if (instance) return List{{String{"struct"}, String{instance->klass->name}, std::move(fields)}};
    return List{{String{"record"}, Nothing{}, std::move(fields)}};
}

}

namespace
{
// Keep existing entries in order. Generated IR uses their numeric identifiers.
#define MAINDO_PRIMITIVES(X) \
    X(List, "list", -1) \
    X(CollectionParts, "collection-parts", 2) \
    X(SortText, "sort-text", 1) \
    X(OpaqueText, "opaque-text", 1) \
    X(ToText, "to-text", 1) \
    X(ToSource, "to-source", 1) \
    X(JoinText, "join-text", 2) \
    X(StartsWith, "starts-with", 2) \
    X(Write, "write", 1) \
    X(ReadInputLine, "read-input-line", 1) \
    X(ErrorDetails, "error-details", 1) \
    X(Number, "number", 1) \
    X(Symbol, "symbol", 1) \
    X(Char, "char", 1) \
    X(Codepoint, "codepoint", 1) \
    X(Byte, "byte", 1) \
    X(Fail, "fail", 1) \
    X(RaiseValue, "raise-value", 1) \
    X(Exec, "exec-words", 1) \
    X(ReadSourceFile, "read-source-file", 1) \
    X(SourceParts, "source-parts", 2) \
    X(SameSourceSyntax, "same-source-syntax", 2) \
    X(TextColumn, "text-column", 2) \
    X(SyntaxSymbolName, "syntax-symbol-name", 1) \
    X(SyntaxAtomText, "syntax-atom-text", 1) \
    X(FieldSpecification, "field-specification", 1) \
    X(Equal, "==", 2) \
    X(SharedReference, "&+", 1) \
    X(UniqueReference, "&^", 1) \
    X(WeakReference, "&!", 1) \
    X(Shared, "shared", 1) \
    X(Unique, "unique", 1) \
    X(Weak, "weak", 1) \
    X(FileStreamOperations, "file-stream-operations", 2) \
    X(StringStreamOperations, "string-stream-operations", 1) \
    X(ProgramArguments, "program-arguments", 0) \
    X(Lock, "lock", 1) \
    X(Length, "length", 1) \
    X(Append, "append", 2) \
    X(Record, "record", 1) \
    X(Pair, "pair", 2) \
    X(Member, ".", 2) \
    X(MakeStruct, "make-struct", 2) \
    X(MakeClass, "make-class", 3) \
    X(MakeFieldClass, "make-field-class", 3) \
    X(RegisterMethod, "register-method", 3) \
    X(ClassOf, "class-of", 1) \
    X(ClassName, "class-name", 1) \
    X(ClassCapabilities, "class-capabilities", 1) \
    X(Generic, "make-generic", 2) \
    X(DeclareGeneric, "declare-generic", 3) \
    X(EnumDeclarations, "enum-declarations", 1) \
    X(TypeDeclarations, "type-declarations", 1) \
    X(DeclareType, "declare-type", 2) \
    X(TypeValue, "$type-value", 1) \
    X(EnumMember, "$enum-member", 3) \
    X(ClassDeclarations, "class-declarations", 1) \
    X(StructDeclarations, "struct-declarations", 1) \
    X(DeclareClass, "declare-class", 3) \
    X(Is, "is", 2) \
    X(Supports, "supports", 2) \
    X(CheckType, "check-type", 2) \
    X(MakeEnvironment, "make-environment", 0) \
    X(EnvironmentDefine, "environment-define", 3) \
    X(EnvironmentNames, "environment-names", 1) \
    X(TypedMethodSyntax, "typed-method-syntax", 1) \
    X(MethodTypes, "method-types", 1) \
    X(TypedMethodLambda, "typed-method-lambda", 1) \
    X(RegisterTypedMethod, "register-typed-method", 3) \
    X(Index, "[]", 2) \
    X(NumberAdd, "number-add", 2) \
    X(NumberSubtract, "number-subtract", 2) \
    X(NumberMultiply, "number-multiply", 2) \
    X(NumberDivide, "number-divide", 2) \
    X(NumberRemainder, "number-remainder", 2) \
    X(NumberFloorDivide, "number-floor-divide", 2) \
    X(RealPower, "real-power", 2) \
    X(Less, "<", 2) \
    X(NumberLessOrEqual, "number-less-or-equal", 2) \
    X(TerminalSize, "terminal-size", 0) \
    X(TerminalWait, "terminal-wait", 2) \
    X(TerminalPaste, "terminal-paste", 0) \
    X(TerminalRaster, "$terminal-raster", 3) \
    X(TerminalText, "$terminal-text", 1) \
    X(TerminalLines, "$terminal-lines", 2) \
    X(TerminalDiff, "$terminal-grid-diff", 3) \
    X(AppendRef, "$append-list-ref", 2) \
    X(NativeLayout, "$native-layout", 3) \
    X(MountedHasKey, "$mounted-has-key", 2) \
    X(TerminalComposite, "$terminal-composite", 2) \
    X(SyntaxForm, "syntax-form", 1) \
    X(SyntaxPair, "syntax-pair", 1) \
    X(SyntaxAnnotate, "syntax-annotate", 2) \
    X(FreshName, "fresh-name", 1)

enum class Opcode : std::uint32_t
{
#define MAINDO_OPCODE(id, name, arity) id,
    MAINDO_PRIMITIVES(MAINDO_OPCODE)
#undef MAINDO_OPCODE
};

constexpr Primitive primitive_table[]{
#define MAINDO_PRIMITIVE(id, name, arity) {name, arity, static_cast<std::uint32_t>(Opcode::id)},
    MAINDO_PRIMITIVES(MAINDO_PRIMITIVE)
#undef MAINDO_PRIMITIVE
};
#undef MAINDO_PRIMITIVES

static_assert(std::ranges::all_of(primitive_table, [](const Primitive &entry) {
    return entry.arity <= 3;
}));
}

std::span<const Primitive> primitives()
{
    return primitive_table;
}

const Primitive *find_primitive(std::string_view name)
{
    for (const auto &primitive : primitive_table)
        if (primitive.name == name) return &primitive;
    return nullptr;
}

std::optional<int> primitive_arity(std::string_view name)
{
    if (const auto *primitive = find_primitive(name)) return primitive->arity;
    return std::nullopt;
}

namespace
{
template<class Items>
const auto &item_at(const Items &items, std::size_t index, std::string_view collection)
{
    if (index >= items.size())
        throw std::out_of_range(std::string(collection) + " index " + std::to_string(index) +
                                " out of range (size " + std::to_string(items.size()) + ')');
    return items[index];
}

Object source_part(const SourcePart &part, std::string_view source)
{
    auto text = source.substr(part.begin, part.end - part.begin);
    if (part.kind == "comment")
        while (!text.empty() && IsWhitespace(text.back())) text.remove_suffix(1);
    List children;
    const bool sequence = part.kind == "root" || part.kind == "block" || part.kind == "list";
    const bool term = part.kind == "term";
    const bool opaque = term && std::ranges::any_of(part.children, [](const auto &child) {
        return child.kind == "comment";
    });
    const auto add_literal = [&](std::size_t begin, std::size_t end) {
        if (begin < end)
            children.items.push_back(source_part({"literal", begin, end, {}}, source));
    };
    auto kind = part.kind;
    if (term && !opaque && !part.children.empty() &&
        (part.children.size() != 1 || part.children.front().begin != part.begin ||
         part.children.front().end != part.end))
        kind = "attached";
    auto end = part.begin;
    if (!opaque)
    {
        for (const auto &child : part.children)
        {
            if (sequence && end != part.begin)
            {
                const auto gap = source.substr(end, child.begin - end);
                std::size_t lines = 0;
                for (std::size_t i = 0; i < gap.size(); ++i)
                    if (gap[i] == '\n' || (gap[i] == '\r' && gap.substr(i + 1, 1) != "\n"))
                        ++lines;
                if (lines > 1)
                    children.items.emplace_back(Record{{{Symbol{"kind"}, String{"blank"}}}});
            }
            if (term)
            {
                auto literal_end = child.begin;
                // The quote marker attaches to its operand.
                if (end == part.begin && source[end] == '\'' && child.kind == "term")
                    literal_end = end + 1;
                add_literal(end, literal_end);
            }
            children.items.push_back(source_part(child, source));
            end = child.end;
        }
        if (term && !part.children.empty()) add_literal(end, part.end);
    }
    return Record{{
        {Symbol{"kind"}, String{std::string(kind)}},
        {Symbol{"text"}, String{std::string(text)}},
        {Symbol{"multiline"}, Boolean{text.find_first_of("\r\n") != text.npos}},
        {Symbol{"children"}, std::move(children)},
    }};
}

std::int64_t multiply_integers(std::int64_t lhs, std::int64_t rhs)
{
    std::int64_t result;
    if (__builtin_mul_overflow(lhs, rhs, &result)) throw std::runtime_error("integer overflow");
    return result;
}

std::partial_ordering compare_integer_real(std::int64_t integer, double real)
{
    if (std::isnan(real)) return std::partial_ordering::unordered;
    if (real >= 0x1p63) return std::partial_ordering::less;
    if (real < -0x1p63) return std::partial_ordering::greater;
    const auto truncated = static_cast<std::int64_t>(real);
    if (integer != truncated) return integer <=> truncated;
    return static_cast<double>(truncated) <=> real;
}

std::partial_ordering compare_numbers(const Object &lhs, const Object &rhs)
{
    const auto *left = lhs.get_if<Int>();
    const auto *right = rhs.get_if<Int>();
    if (left && right) return left->value <=> right->value;
    if (left) return compare_integer_real(left->value, as_real(rhs));
    if (right)
    {
        const auto reverse = compare_integer_real(right->value, as_real(lhs));
        return 0 <=> reverse;
    }
    return as_real(lhs) <=> as_real(rhs);
}

double text_column(std::string_view text, double column)
{
    // Use UTF-8 display widths independently of the caller's locale.
    static const auto utf8 = [] {
        if (const auto locale = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr))
            return locale;
        return newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr);
    }();
    const auto previous = utf8 ? uselocale(utf8) : nullptr;
    while (!text.empty())
    {
        const auto rune = utf8::decode(text);
        if (rune.value == '\n' || rune.value == '\r') column = 0;
        else if (rune.value == '\t') column = (std::floor(column / 8) + 1) * 8;
        else if (rune.valid && rune.value >= 128 && previous)
            column += std::max(0, wcwidth(static_cast<wchar_t>(rune.value)));
        else ++column;
        text.remove_prefix(rune.size);
    }
    if (previous) uselocale(previous);
    return column;
}

std::string terminal_text(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    while (!text.empty())
    {
        const auto rune = utf8::decode(text);
        if (rune.value == 9) result += "    ";
        else if (rune.value == 10 || (rune.value >= 32 && rune.value < 127) || rune.value >= 160)
        {
            if (rune.valid) result.append(text.substr(0, rune.size));
            else result += utf8::encode(rune.value);
        }
        text.remove_prefix(rune.size);
    }
    return result;
}

Object terminal_lines(std::string_view input, const Object &limit)
{
    const auto clean = terminal_text(input);
    std::string_view text(clean);
    List lines;
    std::string line;
    double width = 0;
    const auto emit = [&] {
        Record entry;
        entry.values.emplace(Symbol{"text"}, String{std::exchange(line, {})});
        entry.values.emplace(Symbol{"width"}, Real{std::exchange(width, 0)});
        lines.items.emplace_back(std::move(entry));
    };
    if (limit.get_if<Nothing>())
    {
        for (;;)
        {
            const auto newline = text.find('\n');
            const auto part = text.substr(0, newline);
            line.assign(part);
            width = text_column(part, 0);
            emit();
            if (newline == text.npos) break;
            text.remove_prefix(newline + 1);
        }
        return lines;
    }
    const auto available = as_real(limit);
    std::string_view separator;
    const auto trailing = [&] {
        if (width + separator.size() <= available)
        {
            line.append(separator);
            width += separator.size();
        }
        emit();
        separator = {};
    };
    while (!text.empty())
    {
        if (text.front() == '\n')
        {
            trailing();
            text.remove_prefix(1);
            continue;
        }
        const bool spaces = text.front() == ' ';
        const auto count = spaces ? text.find_first_not_of(' ') : text.find_first_of(" \n");
        const auto token = text.substr(0, count);
        text.remove_prefix(token.size());
        if (spaces)
        {
            separator = token;
            continue;
        }
        const auto token_width = text_column(token, 0);
        if (width + (separator.size() + token_width) > available)
        {
            if (width > 0) emit();
        }
        else
        {
            line.append(separator);
            width += separator.size();
        }
        line.append(token);
        width += token_width;
        separator = {};
    }
    trailing();
    return lines;
}

// Paint a surface once in stacking order into contiguous rows. Cell styles
// and blank cells share immutable backing storage with the final grid.
const Object &surface_field(const Object &object, std::string_view name)
{
    const auto *instance = object.get_if<Struct>();
    const auto &record = instance ? instance->fields : as<Record>(object);
    const auto field = record.values.find(name);
    if (field == record.values.end()) throw std::out_of_range("record key not found");
    return field->second;
}

std::int64_t cell_coordinate(const Object &value, bool round_up = false)
{
    if (const auto *n = value.get_if<Int>()) return n->value;
    const auto coordinate = as_real(value);
    if (const auto n = exact_integer(round_up ? std::ceil(coordinate) : std::floor(coordinate))) return *n;
    throw std::runtime_error("terminal coordinate is out of range");
}

Object terminal_cell(std::string text, const Object &style)
{
    Record cell;
    cell.values.emplace(Symbol{"text"}, String{std::move(text)});
    cell.values.emplace(Symbol{"style"}, style);
    return cell;
}

void raster_line(std::vector<Object> &row, std::int64_t x, std::int64_t left,
                 std::int64_t right, std::string_view text, const Object &style)
{
    std::string glyph;
    std::int64_t width = 0;
    const auto paint = [&] {
        if (x < left || x >= right || width > right - x) return;
        row[x] = terminal_cell(std::move(glyph), style);
        if (width > 1)
        {
            const auto continuation = terminal_cell("", style);
            std::fill_n(row.begin() + x + 1, width - 1, continuation);
        }
    };
    while (!text.empty())
    {
        const auto rune = utf8::decode(text);
        const auto bytes = text.substr(0, rune.size);
        const auto advance = rune.value >= 32 && rune.value < 127 ? 1
            : static_cast<std::int64_t>(text_column(bytes, 0));
        if (advance > 0)
        {
            if (width)
            {
                paint();
                if (x > std::numeric_limits<std::int64_t>::max() - width) return;
                x += width;
            }
            glyph.assign(bytes);
            width = advance;
        }
        else if (width)
            glyph.append(bytes);
        text.remove_prefix(rune.size);
    }
    if (width) paint();
}

void raster_surface(std::vector<List> &rows, std::int64_t columns, const Object &surface)
{
    const auto &clip = surface_field(surface, "clip");
    const auto coordinate = [&](const Object &value, std::string_view name) {
        return cell_coordinate(surface_field(value, name));
    };
    const auto left = std::max<std::int64_t>(0, coordinate(clip, "left"));
    const auto &right_edge = surface_field(clip, "right");
    const auto right = std::min(columns, cell_coordinate(right_edge, true));
    const auto glyph_right = std::min(columns, cell_coordinate(right_edge));
    const auto top = std::max<std::int64_t>(0, coordinate(clip, "top"));
    const auto bottom = std::min<std::int64_t>(rows.size(),
                                                cell_coordinate(surface_field(clip, "bottom"), true));
    if (left >= right || top >= bottom) return;

    const auto &style = surface_field(surface, "style");
    if (as<Boolean>(surface_field(surface, "solid")).truthy)
    {
        const auto blank = terminal_cell(" ", style);
        for (auto y = top; y < bottom; ++y)
            std::fill(rows[y].items.begin() + left, rows[y].items.begin() + right, blank);
    }
    const auto &lines = as<List>(surface_field(surface, "lines")).items;
    const auto line_top = coordinate(surface, "top");
    const auto start = coordinate(surface, "start");
    for (auto y = std::max(top, line_top); y < bottom; ++y)
    {
        const auto line = static_cast<std::uint64_t>(y) - static_cast<std::uint64_t>(line_top);
        if (line >= lines.size()) break;
        raster_line(rows[y].items, start, left, glyph_right,
                    as<String>(surface_field(lines[line], "text")).text, style);
    }
    for (const auto &child : as<List>(surface_field(surface, "children")).items)
        raster_surface(rows, columns, child);
}

Object terminal_raster(const Object &surface, const Object &viewport, const List &styles)
{
    const auto &width = surface_field(viewport, "width");
    const auto &height_value = surface_field(viewport, "height");
    const auto columns = std::max<std::int64_t>(0, cell_coordinate(width, true));
    const auto height = std::max<std::int64_t>(0, cell_coordinate(height_value, true));
    const auto &background = styles.items.at(0);
    std::vector<List> rows(height);
    const auto blank = terminal_cell(" ", background);
    for (auto &row : rows) row.items.assign(columns, blank);
    raster_surface(rows, columns, surface);
    if (!rows.empty() && styles.items.size() == 3 && height == cell_coordinate(height_value))
    {
        const auto &style = styles.items[1];
        auto &last = rows.back().items;
        std::ranges::fill(last, terminal_cell(" ", style));
        raster_line(last, 0, 0, cell_coordinate(width), as<String>(styles.items[2]).text, style);
    }
    List grid;
    grid.items.reserve(rows.size());
    for (auto &row : rows) grid.items.emplace_back(std::move(row));
    return grid;
}

// Layers are opaque rectangles of complete styled cells. If an edge cuts
// a wide glyph underneath, blank the uncovered part of that glyph too.
Object terminal_composite(List grid, const List &layers)
{
    const auto continuation = [](const Object &cell) {
        return as<String>(surface_field(cell, "text")).text.empty();
    };
    const auto blank = [](Object &cell) {
        cell = terminal_cell(" ", surface_field(cell, "style"));
    };
    for (const auto &layer : layers.items)
    {
        const auto x = cell_coordinate(surface_field(layer, "x"));
        const auto y = cell_coordinate(surface_field(layer, "y"));
        const auto &source = as<List>(surface_field(layer, "grid")).items;
        for (std::size_t index = 0; index < source.size(); ++index)
        {
            const auto row = y + static_cast<std::int64_t>(index);
            if (row < 0 || row >= std::ssize(grid.items)) continue;
            auto target = as<List>(grid.items[row]);
            const auto &cells = as<List>(source[index]).items;
            const auto left = std::max<std::int64_t>(0, x);
            const auto right = std::min(std::ssize(target.items), x + std::ssize(cells));
            if (left >= right) continue;

            auto lead = left;
            while (lead > 0 && continuation(target.items[lead])) --lead;
            for (; lead < left; ++lead) blank(target.items[lead]);
            for (auto edge = right; edge < std::ssize(target.items) &&
                 continuation(target.items[edge]); ++edge)
                blank(target.items[edge]);

            for (auto column = left; column < right; ++column)
            {
                const auto source_column = column - x;
                target.items[column] = cells[source_column];
                if ((column == left && source_column > 0 && continuation(cells[source_column])) ||
                    (column + 1 == right && source_column + 1 < std::ssize(cells) &&
                     continuation(cells[source_column + 1])))
                    blank(target.items[column]);
            }
            grid.items[row] = std::move(target);
        }
    }
    return grid;
}

std::string terminal_grid_diff(const List &grid, const List &previous, const Object &format)
{
    const auto &rows = grid.items;
    const auto &old_rows = previous.items;
    const bool full = rows.size() != old_rows.size() ||
        (!rows.empty() && as<List>(rows.front()).items.size() != as<List>(old_rows.front()).items.size());

    std::string output;
    const auto append_number = [&](const Object &number) {
        output += as<String>(invoke(format, {number})).text;
    };
    for (std::size_t y = 0; y < rows.size(); ++y)
    {
        if (!full && rows[y] == old_rows[y]) continue;
        const auto &cells = as<List>(rows[y]).items;
        const auto position = [&](std::size_t column) {
            output += "\x1b[";
            append_number(Int{static_cast<std::int64_t>(y + 1)});
            output += ';';
            if (column == 1) output += '1';
            else append_number(Int{static_cast<std::int64_t>(column)});
            output += 'H';
        };
        const auto *old = full ? nullptr : &as<List>(old_rows[y]).items;
        std::size_t cursor = 0;
        const Object *previous_style = nullptr;
        for (std::size_t x = 0; x < cells.size(); ++x)
        {
            const auto &cell = cells[x];
            if (old && x < old->size() && cell == (*old)[x]) continue;
            const auto &text = as<String>(surface_field(cell, "text")).text;
            if (text.empty()) continue;
            if (cursor != x + 1)
            {
                cursor = x + 1;
                position(cursor);
            }
            const auto &style = surface_field(surface_field(cell, "style"), "parameters");
            if (previous_style != &style &&
                (previous_style ? *previous_style != style : !style.get_if<Nothing>()))
            {
                output += "\x1b[0m";
                const auto &parameters = as<List>(style).items;
                if (!parameters.empty())
                {
                    static const Type numeric_parameters{"List", {{"Number", {}}}};
                    if (!has_type(style, numeric_parameters))
                        throw std::runtime_error("expected (List Number) for terminal style");
                    output += "\x1b[";
                    for (std::size_t i = 0; i < parameters.size(); ++i)
                    {
                        if (i) output += ';';
                        append_number(parameters[i]);
                    }
                    output += 'm';
                }
            }
            previous_style = &style;
            output += text;
            // Screen glyphs contain no cursor controls. For callers supplying
            // standalone cells, use the same width routine as text-column.
            cursor += text == " " ? 1 : static_cast<std::size_t>(text_column(text, 0));
        }
    }
    if (!output.empty()) output += "\x1b[0m";
    return output;
}

}

namespace
{
struct PrimitiveArguments
{
    std::span<Object *const> values;
    Object &operator[](std::size_t index) const { return *values[index]; }
};
}

Object execute_primitive(std::uint32_t id, std::span<Object *const> operands)
{
    if (id >= std::size(primitive_table)) throw std::runtime_error("unknown primitive");
    if (operands.size() != static_cast<std::size_t>(primitive_table[id].arity))
        throw std::runtime_error("wrong argument count for " + std::string(primitive_table[id].name));
    const PrimitiveArguments args{operands};
    const auto op = static_cast<Opcode>(id);
    switch (op)
    {
    case Opcode::ReadSourceFile:
    {
        const auto &path = as<String>(args[0]).text;
        if (path.find('\0') != std::string::npos)
            throw std::runtime_error("source path contains a null byte");
        std::ifstream file;
        if (path != "-")
        {
            file.open(path, std::ios::binary);
            if (!file) throw std::runtime_error("cannot open source: " + path);
        }
        auto &input = path == "-" ? std::cin : file;
        std::string source{std::istreambuf_iterator<char>(input), {}};
        if (input.bad()) throw std::runtime_error("cannot read source: " + path);
        return String{std::move(source)};
    }
    case Opcode::SourceParts:
    {
        const auto &source = as<String>(args[0]).text;
        SourcePart root{"root", 0, source.size(), {}};
        Reader reader{.source = source, .filename = as<String>(args[1]).text, .parts = &root.children};
        Read(reader);
        return source_part(root, source);
    }
    case Opcode::SameSourceSyntax:
    {
        const auto original = Read(as<String>(args[0]).text);
        try
        {
            return Boolean{original == Read(as<String>(args[1]).text)};
        }
        catch (const Diagnostic &)
        {
            return Boolean{false};
        }
    }
    case Opcode::TextColumn:
        return Real{text_column(as<String>(args[0]).text, as_real(args[1]))};

    case Opcode::FileStreamOperations:
        return file_stream_operations(as<String>(args[0]).text, as<String>(args[1]).text);
    case Opcode::StringStreamOperations:
        return string_stream_operations(as<String>(args[0]).text);
    case Opcode::ProgramArguments:
        return program_arguments();
    case Opcode::ErrorDetails:
    {
        const auto &error = args[0].diagnostics;
        if (!error) return Nothing{};
        return String{error->message + '\n' + error->trace};
    }
    case Opcode::ToSource:
        return String{display(args[0])};
    case Opcode::CollectionParts:
        return collection_parts(as<GenericRef>(args[0]), args[1]);
    case Opcode::SortText:
    {
        as<List>(args[0]);
        auto &items = args[0].edit_list();
        const auto text = [](const Object &item) -> const std::string & { return as<String>(item).text; };
        for (const auto &item : items) text(item);
        std::ranges::sort(items, {}, text);
        return std::move(args[0]);
    }
    case Opcode::OpaqueText:
    {
        if (args[0].get_if<Callable>()) return String{display(args[0])};
        if (const auto *klass = args[0].get_if<ClassRef>()) return String{"<class " + (*klass)->name + ">"};
        if (const auto *generic = args[0].get_if<GenericRef>()) return String{"<generic " + (*generic)->name + ">"};
        return String{"<" + std::string(object_type(args[0])) + ">"};
    }
    case Opcode::ToText:
    {
        if (const auto *text = args[0].get_if<String>()) return *text;
        if (const auto *character = args[0].get_if<Char>()) return String{utf8::encode(character->value)};
        if (const auto *real = args[0].get_if<Real>()) return String{number_literal(real->value)};
        return String{display(args[0])};
    }
    case Opcode::SyntaxSymbolName:
    case Opcode::SyntaxAtomText:
    {
        const auto &syntax = as<Node>(args[0]);
        // A capitalized class name reads as a type literal.
        if (syntax.type == Node::Type::TypeLiteral && syntax.annotation && !syntax.annotation->name.empty())
            return String{syntax.annotation->name};
        if (syntax.type == Node::Type::Symbol ||
            (op == Opcode::SyntaxAtomText && syntax.type != Node::Type::List))
            return String{syntax.lexeme};
        throw std::runtime_error(op == Opcode::SyntaxAtomText
            ? "expected a syntax atom" : "expected a bare symbol");
    }
    case Opcode::FieldSpecification:
    {
        const auto &syntax = as<Node>(args[0]);
        // A field is a bare symbol, optionally followed by a type term or
        // carrying an attached annotation.
        std::optional<Type> annotation;
        if (syntax.type == Node::Type::List && syntax.lexeme.empty() &&
            syntax.children.size() == 2 && is_type_node(syntax.children[1]))
        {
            const auto type = type_from_node(syntax.children[1]);
            if (!type) throw std::runtime_error("invalid field type");
            annotation = std::move(*type);
            const auto &field = syntax.children[0];
            if (field.type != Node::Type::Symbol)
                throw std::runtime_error("expected a bare symbol");
            return List{{Symbol{field.lexeme}, annotation ? Object{*annotation} : Object{Nothing{}}}};
        }
        const auto &binding = parameter_binding(syntax);
        if (binding.type != Node::Type::Symbol)
            throw std::runtime_error("expected a bare symbol");
        return List{{Symbol{binding.lexeme},
                     binding.annotation ? Object{*binding.annotation} : Object{Nothing{}}}};
    }
    case Opcode::Symbol:
        return Symbol{as<String>(args[0]).text};
    case Opcode::JoinText:
    {
        as<String>(args[0]);
        auto &text = *args[0].get_if<String>();
        text.text += as<String>(args[1]).text;
        return String{std::move(text)};
    }
    case Opcode::StartsWith:
    {
        const auto &text = as<String>(args[0]).text;
        const auto &prefix = as<String>(args[1]).text;
        return Boolean{text.starts_with(prefix) && utf8::is_boundary(text, prefix.size())};
    }
    case Opcode::Write:
    {
        std::cout << as<String>(args[0]).text;
        std::cout.flush();
        if (!std::cout) throw std::runtime_error("write to stdout failed");
        return Nothing{};
    }
    case Opcode::ReadInputLine:
        return read_input_line(as<String>(args[0]).text);
    case Opcode::Exec:
    {
        const auto &words = as<List>(args[0]).items;
        std::vector<std::string> command;
        command.reserve(words.size());
        for (const auto &word : words) command.push_back(as<String>(word).text);
        return exec_command(std::move(command));
    }
    case Opcode::Number:
    {
        const auto &text = as<String>(args[0]).text;
        const auto start = text.find_first_not_of(" \t\r\n\v\f");
        if (start == text.npos) return Nothing{};
        const std::string_view token = std::string_view(text).substr(start);
        if (integer_spelling(token))
        {
            if (const auto integer = parse_numeric<std::int64_t>(token)) return Int{*integer};
            return Nothing{};
        }
        if (const auto real = parse_numeric<double>(token); real && std::isfinite(*real))
            return Real{*real};
        std::size_t end = 0;
        try
        {
            auto number = std::stod(text, &end);
            if (end == text.size() && std::isfinite(number)) return Real{number};
        }
        catch (const std::logic_error &)
        {
        }
        return Nothing{};
    }
    case Opcode::Fail:
        raise_value(as<String>(args[0]));
    case Opcode::RaiseValue:
        raise_value(std::move(args[0]));
    case Opcode::Char:
    {
        if (const auto *text = args[0].get_if<String>())
        {
            if (!text->text.empty())
            {
                const auto rune = utf8::decode(text->text);
                if (rune.valid && rune.size == text->text.size()) return Char{rune.value};
            }
            throw std::runtime_error("char expects a string containing one Unicode scalar value");
        }
        const auto number = as_real(args[0]);
        if (!(number >= 0 && number <= 0x10ffff && number == std::floor(number)) ||
            !utf8::is_scalar(static_cast<char32_t>(number)))
            throw std::runtime_error("char expects a Unicode scalar value");
        return Char{static_cast<char32_t>(number)};
    }
    case Opcode::Codepoint:
        return Int{as<Char>(args[0]).value};
    case Opcode::Byte:
    {
        const double number = as_real(args[0]);
        if (!(number >= 0 && number <= 255 && number == std::floor(number)))
            throw std::runtime_error("byte expects an integer from 0 to 255");
        return String{std::string(1, static_cast<char>(static_cast<unsigned char>(number)))};
    }
    case Opcode::Equal:
        return Boolean{args[0] == args[1]};
    case Opcode::Shared:
    case Opcode::SharedReference:
        return SharedRef{std::make_shared<Object>(std::move(args[0]))};
    case Opcode::Unique:
    case Opcode::UniqueReference:
        return UniqueRef{std::make_unique<Object>(std::move(args[0]))};
    case Opcode::Weak:
    case Opcode::WeakReference:
    {
        if (args[0].get_if<Nothing>()) return WeakRef{};
        return WeakRef{as<SharedRef>(args[0]).value};
    }
    case Opcode::Lock:
    {
        if (args[0].get_if<Nothing>()) return Nothing{};
        auto owner = as<WeakRef>(args[0]).value.lock();
        if (!owner) return Nothing{};
        return SharedRef{std::move(owner)};
    }
    case Opcode::Length:
    {
        if (auto *list = args[0].get_if<List>()) return Int{static_cast<std::int64_t>(list->items.size())};
        if (auto *node = args[0].get_if<Node>()) return Int{static_cast<std::int64_t>(node->children.size())};
        return Int{static_cast<std::int64_t>(utf8::length(as<String>(args[0]).text))};
    }
    case Opcode::Append:
    {
        if (!args[0].get_if<List>()) throw std::runtime_error("append expects a list");
        args[0].push_list(std::move(args[1]));
        auto result = std::move(args[0]);
        result.diagnostics.reset();
        return result;
    }
    case Opcode::ClassOf:
        return class_of(args[0]);
    case Opcode::ClassName:
        return String{as<ClassRef>(args[0])->name};
    case Opcode::ClassCapabilities:
    {
        const auto &capabilities = as<ClassRef>(args[0])->capabilities;
        return List{{capabilities.begin(), capabilities.end()}};
    }
    case Opcode::Generic:
    {
        const auto &label = as<String>(args[0]).text;
        const auto count = as_real(args[1]);
        if (!(count >= 1 && count <= std::numeric_limits<int>::max() && count == std::floor(count)))
            throw std::runtime_error("generic arity must be a positive integer");
        return std::make_shared<const Generic>(Generic{label, static_cast<std::size_t>(count)});
    }
    case Opcode::TypeDeclarations:
    {
        const auto &items = as<List>(args[0]).items;
        if (items.size() != 2) throw std::runtime_error("type expects a name and a type definition");
        return List{{type_declaration(as<Node>(items[0]), as<Node>(items[1]))}};
    }
    case Opcode::EnumDeclarations:
        return enum_declarations(as<List>(args[0]));
    case Opcode::DeclareType:
    {
        declare_named_type(type_argument(args[0]), type_argument(args[1]));
        return Nothing{};
    }
    case Opcode::TypeValue:
    {
        const auto &type = as<Type>(args[0]);
        if (is_symbol_type(type)) return Symbol{type.name};
        return type;
    }
    case Opcode::EnumMember:
    {
        const auto &members = as<List>(args[0]).items;
        const auto member = std::ranges::find(members, args[1]);
        if (member == members.end()) throw std::runtime_error("value is not an enum member");
        const auto &op = as<String>(args[2]).text;
        if (op == "ord") return Int{member - members.begin()};
        if (op == "next") return std::next(member) == members.end() ? members.front() : *std::next(member);
        if (op == "prev") return member == members.begin() ? members.back() : *std::prev(member);
        throw std::runtime_error("unknown enum operation: " + op);
    }
    case Opcode::DeclareGeneric:
    {
        Type signature{"Function", {}};
        for (const auto &parameter : as<List>(args[1]).items)
            signature.subclass.push_back(type_argument(parameter));
        signature.subclass.push_back(type_argument(args[2]));
        return std::make_shared<const Generic>(Generic{as<String>(args[0]).text,
                                                       signature.subclass.size() - 1, {},
                                                       std::move(signature)});
    }
    case Opcode::ClassDeclarations:
    case Opcode::StructDeclarations:
        return class_declarations(as<List>(args[0]), op == Opcode::StructDeclarations);
    case Opcode::DeclareClass:
    {
        Class klass{type_argument(args[0]).name, {}, {}, std::vector<FieldSpec>{}, true};
        for (const auto &requirement : as<List>(args[1]).items)
            klass.requirements.push_back(as<GenericRef>(requirement));
        for (const auto &field : as<List>(args[2]).items)
        {
            const auto &spec = as<List>(field).items;
            if (spec.size() != 2) throw std::runtime_error("invalid field specification");
            Symbol key{as<String>(spec[0]).text};
            if (std::ranges::find(*klass.fields, key, &FieldSpec::name) != klass.fields->end())
                throw std::runtime_error("duplicate class field: " + key.name);
            auto annotation = spec[1].get_if<Nothing>() ? std::nullopt : std::optional{type_argument(spec[1])};
            klass.fields->push_back({std::move(key), std::move(annotation)});
        }
        auto result = std::make_shared<const Class>(std::move(klass));
        declare_class(result);
        return result;
    }
    case Opcode::Is:
    {
        const auto expected = type_argument(args[1]);
        if (const auto *actual = args[0].get_if<Type>())
            return Boolean{has_type(args[0], expected) || is_subtype(*actual, expected)};
        return Boolean{has_type(args[0], expected)};
    }
    case Opcode::CheckType:
    {
        const auto type = type_argument(args[1]);
        if (!has_type(args[0], type))
            throw std::runtime_error("expected " + type_text(type) + ", got " +
                                     std::string(object_type(args[0])));
        return std::move(args[0]);
    }
    case Opcode::MakeEnvironment:
        return std::make_shared<Environment>();
    case Opcode::EnvironmentDefine:
    {
        auto scope = as<std::shared_ptr<Environment>>(args[0]);
        if (!scope) throw std::runtime_error("environment-define expects an environment");
        Object key;
        if (auto *symbol = args[1].get_if<Symbol>()) key = *symbol;
        else if (auto *text = args[1].get_if<String>()) key = Symbol{text->text};
        else throw std::runtime_error("environment name must be a symbol or string");
        if (args[2].get_if<UniqueRef>())
            throw std::runtime_error("unique references cannot be stored in an environment");
        scope->assign(key, std::move(args[2]));
        return Nothing{};
    }
    case Opcode::EnvironmentNames:
    {
        const auto scope = as<std::shared_ptr<Environment>>(args[0]);
        if (!scope) throw std::runtime_error("environment-names expects an environment");
        List names;
        scope->visit_local([&](const Object &key, const Object &) { names.items.push_back(key); });
        return names;
    }
    case Opcode::TypedMethodSyntax:
    case Opcode::MethodTypes:
    case Opcode::TypedMethodLambda:
    {
        const auto &forms = as<List>(args[0]).items;
        List types;
        bool typed = forms.size() == 2;
        Node lambda;
        lambda.type = Node::Type::List;
        lambda.children.emplace_back(Node::Type::Symbol, "lambda", std::vector<Node>{});
        for (std::size_t i = 1; i + 1 < forms.size(); ++i)
        {
            const auto &parameter = as<Node>(forms[i]);
            const auto &binding = parameter_binding(parameter);
            if (binding.type != Node::Type::Symbol || binding.lexeme.empty())
                throw std::runtime_error("method parameters must be symbols");
            auto annotation = binding.annotation;
            if (i + 2 < forms.size() && is_type_node(as<Node>(forms[i + 1])))
                annotation = as<Node>(forms[++i]).annotation;
            typed |= bool(annotation);
            types.items.emplace_back(annotation ? *annotation : Type{"Any", {}});
            if (op == Opcode::TypedMethodLambda)
            {
                auto &copy = lambda.children.emplace_back(parameter);
                auto &copy_binding = copy.type == Node::Type::List ? copy.children[1] : copy;
                copy_binding.annotation = std::move(annotation);
            }
        }
        if (op == Opcode::TypedMethodSyntax) return Boolean{typed};
        if (op == Opcode::TypedMethodLambda)
        {
            if (forms.empty()) throw std::runtime_error("expected a method form");
            lambda.children.push_back(as<Node>(forms.back()));
            return lambda;
        }
        return types;
    }
    case Opcode::RegisterTypedMethod:
    {
        std::vector<Type> types;
        for (const auto &entry : as<List>(args[1]).items)
        {
            const auto *type = entry.get_if<Type>();
            if (!type) throw std::runtime_error("expected a method type");
            types.push_back(*type);
        }
        register_typed_method(as<GenericRef>(args[0]), std::move(types), as<Callable>(args[2]));
        return Nothing{};
    }
    case Opcode::RegisterMethod:
    {
        register_method(*as<ClassRef>(args[0]), as<GenericRef>(args[1]), as<Callable>(args[2]));
        return Nothing{};
    }
    case Opcode::MakeClass:
    case Opcode::MakeFieldClass:
    {
        const auto &label = as<String>(args[0]).text;
        Node symbol_name{Node::Type::Symbol, label, {}};
        Node type_name{Node::Type::TypeLiteral, {}, {}};
        type_name.annotation = std::make_shared<const Type>(Type{label, {}});
        const bool capitalized = !label.empty() && label.front() >= 'A' && label.front() <= 'Z';
        if (label.empty() || (!reads_as(label, symbol_name) && !(capitalized && reads_as(label, type_name))))
            throw std::runtime_error("class name must be a single symbol");
        Class klass{label, {}, {}, {}, true};
        for (const auto &capability : as<List>(args[1]).items)
            klass.capabilities.push_back(as<ClassRef>(capability));
        if (op == Opcode::MakeFieldClass)
        {
            auto &fields = klass.fields.emplace();
            for (const auto &entry : as<List>(args[2]).items)
            {
                const auto &specification = as<List>(entry).items;
                if (specification.size() != 2)
                    throw std::runtime_error("expected a field name and optional type");
                const auto &field = as<Symbol>(specification[0]);
                if (std::ranges::find(fields, field, &FieldSpec::name) != fields.end())
                    throw std::runtime_error("duplicate class field: " + field.name);
                std::optional<Type> type;
                if (!specification[1].get_if<Nothing>()) type = type_argument(specification[1]);
                fields.push_back({field, std::move(type)});
            }
            return std::make_shared<const Class>(std::move(klass));
        }
        for (const auto &entry : as<List>(args[2]).items)
        {
            const auto *pair = entry.get_if<List>();
            if (!pair || pair->items.size() != 2)
                throw std::runtime_error("class method must be a generic and callable pair");
            const auto &generic = as<GenericRef>(pair->items[0]);
            if (!klass.methods.emplace(generic, as<Callable>(pair->items[1])).second)
                throw std::runtime_error("duplicate method for " + generic->name);
        }
        return std::make_shared<const Class>(std::move(klass));
    }
    case Opcode::MakeStruct:
    {
        const auto &klass = as<ClassRef>(args[0]);
        const auto *fields = args[1].get_if<Record>();
        if (!fields || fields->namespace_record)
            throw std::runtime_error("struct expects a field record");
        if (klass->fields)
            for (const auto &[key, value] : fields->values)
                if (!check_field(*klass, key, value))
                {
                    const auto *field = key.get_if<Symbol>();
                    throw std::runtime_error("undeclared field in class " + klass->name +
                                             ": " + (field ? field->name : std::string(object_type(key))));
                }
        return Struct{klass, *fields};
    }
    case Opcode::Supports:
        return Boolean{supports_generic(args[0], as<GenericRef>(args[1]))};
    case Opcode::Record:
    {
        Record record;
        const auto &items = as<List>(args[0]).items;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (const auto *pair = items[i].get_if<Apply>(); pair && pair->ident == "=")
            {
                if (pair->arguments.size() != 2) throw std::runtime_error("record entry must be a pair");
                record.values.insert_or_assign(pair->arguments[0], pair->arguments[1]);
            }
            else
                record.values.insert_or_assign(Int{static_cast<std::int64_t>(i)}, items[i]);
        }
        return record;
    }
    case Opcode::Pair:
    {
        Apply pair{"=", {}};
        pair.arguments.reserve(2);
        pair.arguments.push_back(std::move(args[0]));
        pair.arguments.push_back(std::move(args[1]));
        return pair;
    }
    case Opcode::Index:
    case Opcode::Member:
    {
        const Object *receiver = &args[0];
        if (const auto *borrow = receiver->get_if<BorrowedRef>())
            receiver = &live_binding(*borrow)->value;
        const auto *record = receiver->get_if<Record>();
        if (const auto *instance = receiver->get_if<Struct>()) record = &instance->fields;
        if (record)
        {
            const auto field = record->values.find(args[1]);
            if (field == record->values.end()) throw std::out_of_range("record key not found");
            return field->second;
        }
        const auto invalid_index = "invalid index: expected a non-negative integer";
        std::size_t offset;
        if (const auto *integer = args[1].get_if<Int>())
        {
            if (!std::in_range<std::size_t>(integer->value)) throw std::runtime_error(invalid_index);
            offset = static_cast<std::size_t>(integer->value);
        }
        else
        {
            const auto index = as_real(args[1]);
            if (!std::isfinite(index) || index < 0 || index != std::floor(index) ||
                index >= std::ldexp(1.0, std::numeric_limits<std::size_t>::digits))
                throw std::runtime_error(invalid_index);
            offset = static_cast<std::size_t>(index);
        }
        if (const auto *node = receiver->get_if<Node>())
            return Object(item_at(node->children, offset, "syntax"), receiver->syntax_source());
        if (const auto *tuple = receiver->get_if<Apply>();
            tuple && tuple->ident == "=" && tuple->arguments.size() == 2)
            return item_at(tuple->arguments, offset, "tuple");
        if (const auto *string = receiver->get_if<String>())
        {
            std::string_view text = string->text;
            std::size_t current = 0;
            while (!text.empty())
            {
                const auto rune = utf8::decode(text);
                if (current == offset) return Char{rune.value};
                text.remove_prefix(rune.size);
                ++current;
            }
            throw std::out_of_range("string index " + std::to_string(offset) +
                                    " out of range (size " + std::to_string(current) + ')');
        }
        if (const auto *list = receiver->get_if<List>()) return item_at(list->items, offset, "list");
        throw std::runtime_error("indexing expects a list, tuple, record, struct, string, or syntax");
    }
    case Opcode::Less:
    case Opcode::NumberLessOrEqual:
    {
        const auto order = compare_numbers(args[0], args[1]);
        return Boolean{order < 0 || (op == Opcode::NumberLessOrEqual && order == 0)};
    }
    case Opcode::NumberAdd:
    case Opcode::NumberSubtract:
    case Opcode::NumberMultiply:
    case Opcode::NumberDivide:
    case Opcode::NumberRemainder:
    case Opcode::NumberFloorDivide:
    case Opcode::RealPower:
    {
        const auto *left = args[0].get_if<Int>();
        const auto *right = args[1].get_if<Int>();
        if (left && right)
        {
            const auto lhs = left->value;
            const auto rhs = right->value;
            std::int64_t result;
            if (op == Opcode::NumberAdd)
            {
                if (__builtin_add_overflow(lhs, rhs, &result)) throw std::runtime_error("integer overflow");
                return Int{result};
            }
            if (op == Opcode::NumberSubtract)
            {
                if (__builtin_sub_overflow(lhs, rhs, &result)) throw std::runtime_error("integer overflow");
                return Int{result};
            }
            if (op == Opcode::NumberMultiply) return Int{multiply_integers(lhs, rhs)};
            if (op == Opcode::NumberRemainder || op == Opcode::NumberFloorDivide)
            {
                if (rhs == 0) throw std::runtime_error("integer division by zero");
                if (rhs == -1)
                {
                    if (op == Opcode::NumberRemainder) return Int{0};
                    return Int{multiply_integers(lhs, -1)};
                }
                const auto remainder = lhs % rhs;
                if (op == Opcode::NumberRemainder) return Int{remainder};
                return Int{lhs / rhs - (remainder != 0 && ((remainder < 0) != (rhs < 0)))};
            }
        }
        const auto lhs = as_real(args[0]);
        const auto rhs = as_real(args[1]);
        if (op == Opcode::NumberAdd) return Real{lhs + rhs};
        if (op == Opcode::NumberSubtract) return Real{lhs - rhs};
        if (op == Opcode::NumberMultiply) return Real{lhs * rhs};
        if (op == Opcode::NumberDivide) return Real{lhs / rhs};
        if (op == Opcode::NumberRemainder) return Real{std::fmod(lhs, rhs)};
        if (op == Opcode::NumberFloorDivide) return Real{std::floor(lhs / rhs)};
        if (op == Opcode::RealPower) return Real{std::pow(lhs, rhs)};
        throw std::runtime_error("unknown primitive");
    }
    case Opcode::TerminalSize:
        return terminal_size();
    case Opcode::TerminalWait:
    {
        const auto *columns = args[0].get_if<Int>();
        const auto *rows = args[1].get_if<Int>();
        if (!columns || !rows) throw std::runtime_error("terminal-wait expects integer dimensions");
        return Boolean{wait_terminal_input(columns->value, rows->value)};
    }
    case Opcode::TerminalPaste:
        return read_terminal_paste();
    case Opcode::TerminalRaster:
        return terminal_raster(args[0], args[1], as<List>(args[2]));
    case Opcode::TerminalText:
        return String{terminal_text(as<String>(args[0]).text)};
    case Opcode::TerminalLines:
        return terminal_lines(as<String>(args[0]).text, args[1]);
    case Opcode::TerminalComposite:
        return terminal_composite(as<List>(args[0]), as<List>(args[1]));
    case Opcode::TerminalDiff:
        return String{terminal_grid_diff(as<List>(args[0]), as<List>(args[1]), args[2])};
    case Opcode::NativeLayout:
        return native_layout(args[0], args[1], as<List>(args[2]));
    case Opcode::MountedHasKey:
        return Boolean{native_mounted_has_key(args[0], args[1])};
    case Opcode::AppendRef:
    {
        auto &list = referent(args[0]);
        as<List>(list);
        list.append_copyable(std::move(args[1]));
        return Nothing{};
    }
    case Opcode::SyntaxForm:
    case Opcode::SyntaxPair:
    {
        // Each part is a list of items, or a syntax list spliced with ~@.
        Node form{Node::Type::List, op == Opcode::SyntaxPair ? "=" : "", {}};
        for (const auto &part : as<List>(args[0]).items)
        {
            if (const auto *items = part.get_if<List>())
                for (const auto &item : items->items) form.children.push_back(syntax_node(item));
            else if (const auto *node = part.get_if<Node>(); node && node->type == Node::Type::List)
                form.children.insert(form.children.end(), node->children.begin(), node->children.end());
            else
                throw std::runtime_error("~@ expects a list of syntax");
        }
        return form;
    }
    case Opcode::SyntaxAnnotate:
    {
        auto node = syntax_node(args[0]);
        const auto *literal = args[1].get_if<Node>();
        if (const auto *type = args[1].get_if<Type>()) node.annotation = std::make_shared<const Type>(*type);
        else if (literal && is_type_node(*literal)) node.annotation = literal->annotation;
        else throw std::runtime_error("syntax-annotate expects a type");
        return node;
    }
    case Opcode::FreshName:
    {
        // The reader splits names at '.', so no source text can spell these.
        std::string prefix;
        if (const auto *node = args[0].get_if<Node>(); node && node->type == Node::Type::Symbol) prefix = node->lexeme;
        else if (const auto *symbol = args[0].get_if<Symbol>()) prefix = symbol->name;
        else prefix = as<String>(args[0]).text;
        return Node{Node::Type::Symbol, prefix + "." + std::to_string(fresh_names++), {}};
    }
    case Opcode::List:
        break;
    }
    throw std::runtime_error("unknown primitive");
}

std::uint64_t exchange_fresh_names(std::uint64_t next) { return std::exchange(fresh_names, next); }

Object builtin(std::string_view name, std::vector<Object> args)
{
    const auto *primitive = find_primitive(name);
    if (!primitive) throw std::runtime_error("unknown primitive: " + std::string(name));
    if (primitive->arity >= 0 && args.size() != static_cast<std::size_t>(primitive->arity))
        throw std::runtime_error("wrong argument count for " + std::string(name));

    if (primitive->opcode == static_cast<std::uint32_t>(Opcode::List)) return List{std::move(args)};
    if (primitive->opcode == static_cast<std::uint32_t>(Opcode::Pair)) return Apply{"=", std::move(args)};
    std::array<Object *, 3> operands{};
    for (std::size_t i = 0; i < args.size(); ++i) operands[i] = &args[i];
    return execute_primitive(primitive->opcode, std::span(operands).first(args.size()));
}
}
