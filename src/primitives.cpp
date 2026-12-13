#include "runtime.hpp"
#include "ui/layout.hpp"
#include "ui/paint.hpp"
#include "diagnostics.hpp"
#include "envs.hpp"
#include "ffi.hpp"
#include "eval_internal.hpp"
#include "primitives.hpp"
#include "runtime/http_repl.hpp"
#include "runtime/persist.hpp"
#include "reader.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <locale.h>
#include <set>
#include <span>
#include <sstream>
#include <unordered_set>

namespace owl
{
namespace
{
thread_local std::shared_ptr<const std::string> last_repl_ir;

std::vector<std::string> repl_module_names(const std::filesystem::path &root)
{
    std::set<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error))
    {
        std::error_code status_error;
        if (entry->path().extension() == ".owl" && entry->is_regular_file(status_error))
            names.insert(capital_name(entry->path().stem().string()));
    }
    return {names.begin(), names.end()};
}

// The earliest source offset in a form.
std::uint32_t form_start(const Node &form)
{
    auto start = form.offset;
    for (const auto &child : form.children) start = std::min(start, form_start(child));
    return start;
}

// The name a top-level form defines, with its kind, or an empty name.
std::pair<std::string, std::string> defined_name(const Node &form)
{
    if (form.type != Node::Type::List || form.children.size() < 2) return {};
    const auto &head = form.children.front();
    const auto &target = form.children[1];
    if (target.type != Node::Type::Symbol) return {};
    if (head.type == Node::Type::Symbol && head.lexeme == ":=" && form.children.size() >= 3)
        return {":=", target.lexeme};
    // Commands such as ui.widget name the kind as the last part of a path.
    const Node *kind = &head;
    while (kind->type == Node::Type::List && kind->children.size() == 3 && kind->children.front().lexeme == ".")
        kind = &kind->children[2];
    if (kind->type != Node::Type::Symbol) return {};
    static constexpr std::string_view kinds[]{
        "fun", "method", "generic", "struct", "class", "enum", "widget", "command", "postfix-command"
    };
    if (std::ranges::find(kinds, kind->lexeme) == std::end(kinds)) return {};
    return {kind->lexeme, target.lexeme};
}

// The top-level definitions in text. Each spans its form, without the blank
// lines, comments and commas before the next form, in character offsets.
List source_definitions(const std::string &text)
{
    Reader reader{.source = text, .filename = "<source>"};
    const auto program = Read(reader);
    std::vector<std::size_t> starts;
    for (std::size_t i = 1; i < program.children.size(); ++i)
        starts.push_back(std::min<std::size_t>(form_start(program.children[i]), text.size()));
    std::vector<std::size_t> characters(text.size() + 1, 0);
    for (std::size_t byte = 0, count = 0; byte <= text.size(); ++count)
    {
        const auto size = byte < text.size() ? utf8::decode(std::string_view(text).substr(byte)).size : 1;
        for (std::size_t i = 0; i < size && byte + i <= text.size(); ++i) characters[byte + i] = count;
        byte += size;
    }
    List definitions;
    for (std::size_t i = 0; i < starts.size(); ++i)
    {
        const auto [kind, name] = defined_name(program.children[i + 1]);
        if (name.empty()) continue;
        auto end = i + 1 < starts.size() ? starts[i + 1] : text.size();
        while (true)
        {
            while (end > starts[i] && std::string_view(" \t\r\n,").contains(text[end - 1])) --end;
            if (end <= starts[i]) break;
            const auto line = text.rfind('\n', end - 1);
            const auto first = text.find_first_not_of(" \t", line == std::string::npos ? 0 : line + 1);
            if (end <= starts[i] || first >= end || text[first] != ';' || first <= starts[i]) break;
            end = line == std::string::npos ? starts[i] : line;
        }
        Record definition;
        definition.values.emplace(Symbol{"kind"}, String{kind});
        definition.values.emplace(Symbol{"name"}, String{name});
        definition.values.emplace(Symbol{"start"}, Int{static_cast<std::int64_t>(characters[starts[i]])});
        definition.values.emplace(Symbol{"end"}, Int{static_cast<std::int64_t>(characters[end])});
        definitions.items.emplace_back(std::move(definition));
    }
    return definitions;
}

}

void publish_repl_ir(std::shared_ptr<const std::string> ir)
{
    last_repl_ir = std::move(ir);
}

std::string repl_module_argument(std::string_view name)
{
    constexpr std::string_view identifier = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    if (!name.empty() && name.front() >= 'A' && name.front() <= 'Z' &&
        name.find_first_not_of(identifier) == name.npos) return std::string(name);
    return string_literal(name);
}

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

std::string string_bytes(const Object &value)
{
    if (const auto *native = value.get_if<String>()) return native->text;
    if (const auto klass = declared_class("String"); klass && has_type(value, {"String", {}}))
    {
        for (const auto &operation : klass->requirements)
        {
            if (operation->name != "characters") continue;
            const auto result = dispatch(operation, {value});
            std::string text;
            for (const auto &character : as<List>(result).items)
                text += utf8::encode(as<Char>(character).value);
            return text;
        }
    }
    return as<String>(value).text;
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

const Type &type_operand(const Object &value, Type &scratch)
{
    if (const auto *type = value.get_if<Type>()) return *type;
    if (const auto *symbol = value.get_if<Symbol>())
    {
        scratch = Type{symbol->name, {}};
        if (is_symbol_type(scratch)) return scratch;
    }
    throw std::runtime_error("expected a type");
}

Type type_argument(const Object &value)
{
    Type scratch;
    return type_operand(value, scratch);
}

// Fields as [name type-or-nothing] entries; a name is a symbol or string.
std::vector<FieldSpec> field_specs(const List &entries)
{
    std::vector<FieldSpec> fields;
    for (const auto &entry : entries.items)
    {
        const auto &spec = as<List>(entry).items;
        if (spec.size() != 2) throw std::runtime_error("expected a field name and optional type");
        const auto *symbol = spec[0].get_if<Symbol>();
        auto name = symbol ? *symbol : Symbol{string_bytes(spec[0])};
        if (std::ranges::find(fields, name, &FieldSpec::name) != fields.end())
            throw std::runtime_error("duplicate class field: " + name.name);
        std::optional<Type> type;
        if (!spec[1].get_if<Boolean>()) type = type_argument(spec[1]);
        fields.push_back({std::move(name), std::move(type)});
    }
    return fields;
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
        auto text = string_bytes(dispatch(tostring, {item}));
        return String{item.get_if<String>() ? string_literal(text) : std::move(text)};
    };
    const auto pair = [&](const Object &key, const Object &item) {
        const auto *symbol = key.get_if<Symbol>();
        auto label = symbol && reads_as(symbol->name, syntax_atom(SyntaxType::Symbol, symbol->name))
            ? Object{String{symbol->name}} : render(key);
        return List{{String{"pair"}, Boolean{false}, List{{std::move(label), render(item)}}}};
    };
    const auto sequence = [&](std::string kind, Object label, const std::vector<Object> &values) {
        List items;
        items.items.reserve(values.size());
        for (const auto &item : values) items.items.push_back(render(item));
        return List{{String{std::move(kind)}, std::move(label), std::move(items)}};
    };

    if (const auto *list = value.get_if<List>())
        return sequence("list", Boolean{false}, list->items);
    if (const auto *tuple = value.get_if<Apply>())
    {
        if (tuple->ident == pair_value_tag && tuple->arguments.size() == 2)
            return pair(tuple->arguments[0], tuple->arguments[1]);
        return sequence("tuple", String{tuple->ident}, tuple->arguments);
    }
    const auto &record = as<Record>(value);
    if (record.namespace_record) return String{"<module>"};
    List fields;
    fields.items.reserve(record.values.size());
    for (const auto &[key, item] : record.values) fields.items.emplace_back(pair(key, item));
    return List{{String{"record"}, Boolean{false}, std::move(fields)}};
}

}

namespace
{
// Keep existing entries in order. Generated IR uses their numeric identifiers.
// The last column is the primitive's type: alternatives separated by ';', each
// parameter types -> result type, with lowercase names as type variables.
// The type checker types the primitives whose column is empty itself.
// Keep retired slots reserved because generated IR calls primitives by opcode.
#define OWL_PRIMITIVES(X) \
    X(List, "list", -1, "") \
    X(CollectionParts, "collection-parts", 2, "Generic Object -> Object") \
    X(Characters, "native-characters", 1, "NativeString -> (List Char)") \
    X(OpaqueText, "opaque-text", 1, "Object -> String") \
    X(ToText, "to-text", 1, "Object -> String") \
    X(ToSource, "to-source", 1, "Object -> String") \
    X(ConcatText, "concat-text", 1, "(List (| String Char)) -> String") \
    X(Write, "write", 1, "String -> Nothing") \
    X(ReadInputLine, "read-input-line", 1, "String -> (| String Nothing)") \
    X(ErrorDetails, "error-details", 1, "Object -> (| String Nothing)") \
    X(Number, "number", 1, "String -> (| Int Real Nothing)") \
    X(Symbol, "symbol", 1, "String -> Symbol") \
    X(Char, "char", 1, "(| String Number) -> Char") \
    X(Codepoint, "codepoint", 1, "Char -> Int") \
    X(Byte, "byte", 1, "Number -> String") \
    X(Fail, "fail", 1, "String -> Never") \
    X(RaiseValue, "raise-value", 1, "Object -> Never") \
    X(Exec, "exec-words", 1, "(List String) -> String") \
    X(ReadSourceFile, "read-source-file", 1, "String -> String") \
    X(SourceParts, "source-parts", 2, "String String -> (Record .children (List Record) .kind String .multiline Boolean .text String)") \
    X(SameSourceSyntax, "same-source-syntax", 2, "String String -> Boolean") \
    X(TextColumn, "text-column", 2, "String Number -> Real") \
    X(SyntaxSymbolName, "syntax-symbol-name", 1, "Syntax -> String") \
    X(SyntaxAtomText, "syntax-atom-text", 1, "Syntax -> String") \
    X(RetiredFieldSpecification, "", 0, "") \
    X(Equal, "==", 2, "Object Object -> Boolean") \
    X(SharedReference, "&+", 1, "") \
    X(UniqueReference, "&^", 1, "") \
    X(WeakReference, "&!", 1, "(SharedRef a) -> (WeakRef a); Nothing -> (WeakRef Never)") \
    X(FileStreamOperations, "file-stream-operations", 2, "String String -> (List Callable)") \
    X(StringStreamOperations, "string-stream-operations", 1, "String -> (List Callable)") \
    X(ProgramArguments, "argv", 0, "-> (List String)") \
    X(Lock, "lock", 1, "(WeakRef a) -> (| (SharedRef a) Nothing); Nothing -> Nothing") \
    X(Length, "length", 1, "(| List String Syntax) -> Int") \
    X(Append, "append", 2, "(List a) b -> (List (| a b))") \
    X(Record, "$record", 1, "") \
    X(Pair, "pair", 2, "Object Object -> Tuple") \
    X(Member, ".", 2, "") \
    X(MakeStruct, "make-struct", 2, "") \
    X(RetiredMakeClass, "", 0, "") \
    X(RetiredMakeFieldClass, "", 0, "") \
    X(RegisterMethod, "register-method", 3, "") \
    X(ClassOf, "class-of", 1, "") \
    X(ValueClass, "value-class", 1, "Object -> Class") \
    X(ClassName, "class-name", 1, "Class -> String") \
    X(ClassCapabilities, "class-capabilities", 1, "Class -> (List Class)") \
    X(Generic, "make-generic", 2, "String Int -> Generic") \
    X(DeclareGeneric, "declare-generic", 3, "") \
    X(DeclareType, "declare-type", 2, "") \
    X(TypeValue, "$type-value", 1, "Type -> Object") \
    X(DeclareClass, "declare-class", 3, "") \
    X(Is, "is", 2, "") \
    X(Supports, "supports", 2, "Object Generic -> Boolean") \
    X(CheckType, "check-type", 2, "") \
    X(MakeEnvironment, "make-environment", 0, "-> Environment") \
    X(EnvironmentDefine, "environment-define", 3, "Environment (| Symbol String) Object -> Nothing") \
    X(EnvironmentNames, "environment-names", 1, "Environment -> (List Symbol)") \
    X(RegisterTypedMethod, "register-typed-method", 3, "") \
    X(Index, "[]", 2, "(List a) Number -> a; String Number -> Char; Syntax Number -> Syntax; Tuple Number -> Object") \
    X(NumberAdd, "number-add", 2, "Int Int -> Int; Real Number -> Real; Number Real -> Real; Number Number -> Number") \
    X(NumberSubtract, "number-subtract", 2, "Int Int -> Int; Real Number -> Real; Number Real -> Real; Number Number -> Number") \
    X(NumberMultiply, "number-multiply", 2, "Int Int -> Int; Real Number -> Real; Number Real -> Real; Number Number -> Number") \
    X(NumberDivide, "number-divide", 2, "Number Number -> Real") \
    X(NumberRemainder, "number-remainder", 2, "Int Int -> Int; Real Number -> Real; Number Real -> Real; Number Number -> Number") \
    X(NumberFloorDivide, "number-floor-divide", 2, "Int Int -> Int; Real Number -> Real; Number Real -> Real; Number Number -> Number") \
    X(RealPower, "real-power", 2, "Number Number -> Real") \
    X(Less, "<", 2, "Number Number -> Boolean") \
    X(NumberLessOrEqual, "number-less-or-equal", 2, "Number Number -> Boolean") \
    X(CaptureOutput, "$capture-output", 2, "(-> Nothing) (String String -> (| String Nothing)) -> String") \
    X(TerminalSize, "terminal-size", 0, "-> (| (Record .height Int .width Int) Nothing)") \
    X(TerminalWait, "terminal-wait", 2, "Number Number -> Boolean") \
    X(TerminalByte, "$terminal-read-byte", 1, "Boolean -> String") \
    X(TerminalLead, "$terminal-utf8-tail-size", 1, "String -> Int") \
    X(TerminalPaste, "terminal-paste", 0, "-> String") \
    X(TerminalRaster, "$terminal-raster", 3, "Surface Viewport List -> (List (List Cell))") \
    X(TerminalText, "$terminal-text", 1, "String -> String") \
    X(TerminalLines, "$terminal-lines", 2, "String (| Number Nothing) -> (List (Record .text String .width Real))") \
    X(TerminalDiff, "$terminal-grid-diff", 3, "(List (List Cell)) (List (List Cell)) Number -> String") \
    X(AppendRef, "$append-list-ref", 2, "(SharedRef (List a)) a -> Nothing") \
    X(NativeLayout, "$native-layout", 3, "Node Viewport List -> (| Placement Nothing); Widget Viewport List -> (| (Record .hooks Boolean .tree Mounted) Nothing)") \
    X(MountedHasKey, "$mounted-has-key", 2, "Object Object -> Boolean") \
    X(TerminalComposite, "$terminal-composite", 2, "(List (List Cell)) List -> (List (List Cell))") \
    X(SyntaxForm, "syntax-form", 1, "List -> Syntax") \
    X(SyntaxPair, "syntax-pair", 1, "List -> Syntax") \
    X(SyntaxAnnotate, "syntax-annotate", 2, "Syntax (| Type Syntax) -> Syntax") \
    X(FreshName, "fresh-name", 1, "(| Syntax Symbol String) -> Syntax") \
    X(SyntaxKind, "syntax-kind", 1, "Syntax -> String") \
    X(SyntaxType, "syntax-type", 1, "Syntax -> (| Type Nothing)") \
    X(MakeType, "make-type", 2, "String (List Type) -> Type") \
    X(SyntaxAt, "syntax-at", 2, "Object Syntax -> Syntax") \
    X(ReplModules, "$repl-modules", 0, "-> (List String)") \
    X(ReplModuleArgument, "$repl-module-argument", 1, "String -> String") \
    X(ReplModulePath, "$repl-module-path", 1, "String -> String") \
    X(SourceDefinitions, "$source-definitions", 1, "String -> (List (Record .end Int .kind String .name String .start Int))") \
    X(ReplIr, "$repl-ir", 0, "-> String") \
    X(ReplMappedIr, "$repl-mapped-ir", 1, "String -> String") \
    X(As, "as", 2, "") \
    X(UnsafeAs, "unsafe-as", 2, "") \
    X(PollHttpRepl, "repl-poll", 0, "-> Boolean") \
    X(ServeHttpRepl, "$serve-http-repl", 2, "Int (String -> Boolean) -> Int") \
    X(RemoteHttpRepl, "$repl-remote-eval", 2, "Int String -> (Record .ok Boolean .text String)") \
    X(FfiCall, "ffi-call", -1, "") \
    X(FfiText, "ffi-text", 1, "Number -> (| String Nothing)") \
    X(FfiBytes, "ffi-bytes", 2, "Number Number -> (| String Nothing)") \
    X(FfiErrno, "ffi-errno", 0, "-> Int") \
    X(FfiLoadPointer, "ffi-load-pointer", 1, "Int -> Int") \
    X(TerminalClipboardSequence, "$terminal-clipboard-sequence", 1, "String -> String") \
    X(FfiLoadUInt32, "ffi-load-u32", 1, "Number -> Int") \
    X(FfiLoadFloat, "ffi-load-float", 1, "Number -> Real") \
    X(FfiStoreFloat, "ffi-store-float", 2, "Number Number -> Nothing") \
    X(FfiStoreInt32, "ffi-store-i32", 2, "Number Number -> Nothing") \
    X(RoundedRectangleMesh, "$rounded-rectangle-mesh", 3, "Number (List Number) (List Number) -> Int") \
    X(SliceNativeText, "$slice-native-text", 3, "Object Object Object -> (| NativeString Nothing)") \
    X(SplitNativeLines, "$split-native-lines", 2, "Object Object -> (| (List String) Nothing)") \
    X(PickleEncode, "pickle-encode", 2, "Object (| Record Nothing) -> String") \
    X(PickleDecode, "pickle-decode", 2, "String (| Record Nothing) -> Object") \
    X(PickleSave, "pickle-save", 3, "Object String (| Record Nothing) -> Boolean") \
    X(PickleLoad, "pickle-load", 2, "String (| Record Nothing) -> Object") \
    X(PickleOpen, "pickle-open", 1, "String -> Int") \
    X(PickleDescribe, "pickle-describe", 1, "Int -> Record") \
    X(PickleFetch, "pickle-fetch", 3, "Int Int (| Record Nothing) -> Object") \
    X(PickleClose, "pickle-close", 1, "Int -> Boolean") \
    X(FailAt, "fail-at", 2, "Syntax String -> Never")

enum class Opcode : std::uint32_t
{
#define OWL_OPCODE(id, name, arity, result) id,
    OWL_PRIMITIVES(OWL_OPCODE)
#undef OWL_OPCODE
};

constexpr Primitive primitive_table[]{
#define OWL_PRIMITIVE(id, name, arity, type) {name, arity, static_cast<std::uint32_t>(Opcode::id), type},
    OWL_PRIMITIVES(OWL_PRIMITIVE)
#undef OWL_PRIMITIVE
};
#undef OWL_PRIMITIVES

static_assert(std::ranges::all_of(primitive_table, [](const Primitive &entry) {
    return entry.arity <= 3;
}));
}

std::span<const Primitive> primitives()
{
    static constexpr auto active = [] {
        constexpr auto count = std::ranges::count_if(primitive_table, [](const Primitive &entry) {
            return !entry.name.empty();
        });
        std::array<Primitive, count> result{};
        std::ranges::copy_if(primitive_table, result.begin(), [](const Primitive &entry) {
            return !entry.name.empty();
        });
        return result;
    }();
    return active;
}

const Primitive *find_primitive(std::string_view name)
{
    for (const auto &primitive : primitives())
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
Object parse_number(std::string_view token)
{
    // Use the reader's numeric spellings without surrounding whitespace.
    if (integer_spelling(token))
    {
        if (const auto integer = parse_numeric<std::int64_t>(token)) return Int{*integer};
        return Nothing{};
    }
    if (const auto real = parse_numeric<double>(token); real && std::isfinite(*real))
        return Real{*real};
    return Nothing{};
}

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
                    children.items.emplace_back(Record{{{Symbol{"kind"}, String{"blank"}}, {Symbol{"text"}, String{}},
                        {Symbol{"multiline"}, Boolean{false}}, {Symbol{"children"}, List{}}}});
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
    if (__builtin_mul_overflow(lhs, rhs, &result)) throw Fault("integer overflow");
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

// OSC 52 encodes the original UTF-8 bytes so source text cannot terminate the escape sequence.
std::string terminal_clipboard_sequence(std::string_view text)
{
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string sequence = "\x1b]52;c;";
    while (!text.empty())
    {
        const auto count = std::min<std::size_t>(text.size(), 3);
        const auto first = static_cast<unsigned char>(text[0]);
        const auto second = count > 1 ? static_cast<unsigned char>(text[1]) : 0;
        const auto third = count > 2 ? static_cast<unsigned char>(text[2]) : 0;
        sequence += alphabet[first >> 2];
        sequence += alphabet[((first & 3) << 4) | (second >> 4)];
        sequence += count > 1 ? alphabet[((second & 15) << 2) | (third >> 6)] : '=';
        sequence += count > 2 ? alphabet[third & 63] : '=';
        text.remove_prefix(count);
    }
    sequence += "\x1b\\";
    return sequence;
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

// Move the source annotation above its instructions so it stays visible
// when an instruction is wider than the inspector.
std::string mapped_ir(std::string_view ir)
{
    std::string result;
    std::string_view function, block, shown_function, shown_block, shown_source;
    constexpr std::string_view marker = " ; owl ";
    while (!ir.empty())
    {
        const auto line = ir.substr(0, ir.find('\n'));
        ir.remove_prefix(std::min(line.size() + 1, ir.size()));
        if (line.starts_with("define ")) function = line;
        else if (line.starts_with("bb") && line.ends_with(':')) block = line;
        else if (const auto note = line.find(marker); note != line.npos)
        {
            if (shown_function != function || shown_block != block)
            {
                if (shown_function != function) result.append(function).append("\n");
                result.append(block).append("\n");
                shown_function = function;
                shown_block = block;
                shown_source = {};
            }
            const auto source = line.substr(note + marker.size());
            if (shown_source != source)
            {
                result.append("; ").append(source).append("\n");
                shown_source = source;
            }
            result.append(line.substr(0, note)).append("\n");
        }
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
    const auto &record = as<Record>(object);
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
                    string_bytes(surface_field(lines[line], "text")), style);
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
        raster_line(last, 0, 0, cell_coordinate(width), string_bytes(styles.items[2]), style);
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
        return string_bytes(surface_field(cell, "text")).empty();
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

std::string terminal_grid_diff(const List &grid, const List &previous, std::int64_t first_row)
{
    const auto &rows = grid.items;
    const auto &old_rows = previous.items;
    const bool full = rows.size() != old_rows.size() ||
        (!rows.empty() && as<List>(rows.front()).items.size() != as<List>(old_rows.front()).items.size());

    std::string output;
    for (std::size_t y = 0; y < rows.size(); ++y)
    {
        if (!full && rows[y] == old_rows[y]) continue;
        const auto &cells = as<List>(rows[y]).items;
        const auto position = [&](std::size_t column) {
            output += "\x1b[";
            output += std::to_string(first_row + static_cast<std::int64_t>(y + 1));
            output += ';';
            if (column == 1) output += '1';
            else output += std::to_string(column);
            output += 'H';
        };
        const auto *old = full ? nullptr : &as<List>(old_rows[y]).items;
        std::size_t cursor = 0;
        const Object *previous_style = nullptr;
        for (std::size_t x = 0; x < cells.size(); ++x)
        {
            const auto &cell = cells[x];
            if (old && x < old->size() && cell == (*old)[x]) continue;
            const auto &text = string_bytes(surface_field(cell, "text"));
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
                        output += number_literal(as_real(parameters[i]));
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
struct CapturedConsole
{
    std::ostringstream output;
    const Object &reader;
    std::ostream *previous_output;
};

thread_local CapturedConsole *captured_console = nullptr;

thread_local std::ostream *captured_output = nullptr;

struct RedirectOutput
{
    std::ostream *previous;
    explicit RedirectOutput(std::ostream *target) : previous(std::exchange(captured_output, target)) {}
    ~RedirectOutput() { captured_output = previous; }
};

struct RedirectConsole
{
    CapturedConsole *previous;
    explicit RedirectConsole(CapturedConsole *target) : previous(std::exchange(captured_console, target)) {}
    ~RedirectConsole() { captured_console = previous; }
};

struct PrimitiveArguments
{
    std::span<Object *const> values;
    Object &operator[](std::size_t index) const { return *values[index]; }
};
}

void with_captured_output(std::ostream &stream, const std::function<void()> &action)
{
    RedirectOutput redirect{&stream};
    RedirectConsole console{nullptr};
    action();
}

void write_output(std::string_view text)
{
    if (captured_output) *captured_output << text;
    else write_console(text);
}

Object execute_primitive(std::uint32_t id, std::span<Object *const> operands)
{
    if (id >= std::size(primitive_table) || primitive_table[id].name.empty())
        throw std::runtime_error("unknown primitive");
    // A negative arity is reserved for forms that lower to their own code;
    // list is intercepted earlier by both callers.
    if (primitive_table[id].arity >= 0 && operands.size() != static_cast<std::size_t>(primitive_table[id].arity))
        throw std::runtime_error("wrong argument count for " + std::string(primitive_table[id].name));
    const PrimitiveArguments args{operands};
    const auto op = static_cast<Opcode>(id);
    switch (op)
    {
    case Opcode::ReadSourceFile:
    {
        const auto &path = string_bytes(args[0]);
        if (path.find('\0') != std::string::npos)
            throw std::runtime_error("source path contains a null byte");
        std::ifstream file;
        if (path != "-")
        {
            file.open(path, std::ios::binary);
            if (!file) throw std::runtime_error("cannot open source: " + path);
        }
        std::unique_lock input_lock(console_input_mutex(), std::defer_lock);
        if (path == "-") input_lock.lock();
        auto &input = path == "-" ? std::cin : file;
        std::string source{std::istreambuf_iterator<char>(input), {}};
        if (input.bad()) throw std::runtime_error("cannot read source: " + path);
        return String{std::move(source)};
    }
    case Opcode::SourceParts:
    {
        const auto &source = string_bytes(args[0]);
        SourcePart root{"root", 0, source.size(), {}};
        const auto filename = string_bytes(args[1]);
        Reader reader{.source = source, .filename = filename, .parts = &root.children};
        Read(reader);
        return source_part(root, source);
    }
    case Opcode::SameSourceSyntax:
    {
        try
        {
            return Boolean{Read(string_bytes(args[0])) == Read(string_bytes(args[1]))};
        }
        catch (const Diagnostic &)
        {
            return Boolean{false};
        }
    }
    case Opcode::TextColumn:
        return Real{text_column(string_bytes(args[0]), as_real(args[1]))};

    case Opcode::FileStreamOperations:
        return file_stream_operations(string_bytes(args[0]), string_bytes(args[1]));
    case Opcode::StringStreamOperations:
        return string_stream_operations(string_bytes(args[0]));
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
    case Opcode::Characters:
    {
        const auto &native = as<String>(args[0]);
        std::string_view text = native.text;
        List characters;
        characters.items.reserve(text.size());
        while (!text.empty())
        {
            const auto rune = utf8::decode(text);
            characters.items.emplace_back(Char{rune.value});
            text.remove_prefix(rune.size);
        }
        return characters;
    }
    case Opcode::SliceNativeText:
    {
        const auto *source = args[0].get_if<String>();
        const auto *first = args[1].get_if<Int>();
        const auto *finish = args[2].get_if<Int>();
        if (!source || !first || (!finish && !args[2].get_if<Nothing>())) return Nothing{};
        std::string_view text = source->text;
        const auto start = std::max<std::int64_t>(0, first->value);
        std::string result;
        for (std::int64_t index = 0; !text.empty() && (!finish || index < finish->value); ++index)
        {
            const auto rune = utf8::decode(text);
            if (index >= start)
            {
                if (rune.valid) result.append(text.substr(0, rune.size));
                else result.append(utf8::encode(rune.value));
            }
            text.remove_prefix(rune.size);
        }
        return String{std::move(result)};
    }
    case Opcode::SplitNativeLines:
    {
        const auto *source = args[0].get_if<String>();
        const auto *separator = args[1].get_if<String>();
        if (!source || !separator || separator->text != "\n") return Nothing{};
        std::string_view text = source->text;
        List lines;
        std::string line;
        while (!text.empty())
        {
            const auto rune = utf8::decode(text);
            if (rune.value == U'\n')
            {
                lines.items.emplace_back(String{std::exchange(line, {})});
            }
            else if (rune.valid) line.append(text.substr(0, rune.size));
            else line.append(utf8::encode(rune.value));
            text.remove_prefix(rune.size);
        }
        lines.items.emplace_back(String{std::move(line)});
        return lines;
    }
    case Opcode::OpaqueText:
    {
        if (args[0].get_if<Callable>()) return String{display(args[0])};
        if (const auto *klass = args[0].get_if<ClassRef>())
        {
            if ((*klass)->expression || (*klass)->name == "String") return String{(*klass)->name};
            return String{"<class " + (*klass)->name + ">"};
        }
        if (const auto *generic = args[0].get_if<GenericRef>()) return String{"<generic " + (*generic)->name + ">"};
        return String{"<" + std::string(object_type(args[0])) + ">"};
    }
    case Opcode::ToText:
    {
        if (const auto *text = args[0].get_if<String>()) return *text;
        if (const auto *character = args[0].get_if<Char>()) return String{utf8::encode(character->value)};
        if (const auto *real = args[0].get_if<Real>()) return String{number_literal(real->value)};
        if (has_type(args[0], {"String", {}})) return String{string_bytes(args[0])};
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
    case Opcode::Symbol:
        return Symbol{string_bytes(args[0])};
    case Opcode::ConcatText:
    {
        std::string text;
        for (const auto &part : as<List>(args[0]).items)
        {
            if (const auto *character = part.get_if<Char>()) text += utf8::encode(character->value);
            else text += string_bytes(part);
        }
        return String{std::move(text)};
    }
    case Opcode::Write:
    {
        if (captured_output) *captured_output << string_bytes(args[0]);
        else write_console(string_bytes(args[0]));
        return Nothing{};
    }
    case Opcode::ReadInputLine:
        if (const auto *console = captured_console)
        {
            runtime_detail::require_local_terminal_input();
            RedirectOutput restore{console->previous_output};
            return invoke(console->reader, {args[0], String{console->output.str()}});
        }
        return read_input_line(string_bytes(args[0]));
    case Opcode::Exec:
    {
        const auto &words = as<List>(args[0]).items;
        std::vector<std::string> command;
        command.reserve(words.size());
        for (const auto &word : words) command.push_back(string_bytes(word));
        return exec_command(std::move(command));
    }
    case Opcode::Number:
        return parse_number(string_bytes(args[0]));
    case Opcode::Fail:
        raise_value(String{string_bytes(args[0])});
    case Opcode::FailAt:
    {
        auto message = string_bytes(args[1]);
        if (const auto source = args[0].syntax_source())
        {
            auto details = source_trace(*source, as<Node>(args[0]).offset, "checking syntax");
            if (!details.empty()) throw Diagnostic(std::move(message), std::move(details));
        }
        raise_value(String{std::move(message)});
    }
    case Opcode::RaiseValue:
        raise_value(std::move(args[0]));
    case Opcode::Char:
    {
        if (has_type(args[0], {"String", {}}))
        {
            const auto text = string_bytes(args[0]);
            if (!text.empty())
            {
                const auto rune = utf8::decode(text);
                if (rune.valid && rune.size == text.size()) return Char{rune.value};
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
    case Opcode::SharedReference:
        return SharedRef{std::make_shared<SharedCell>(std::move(args[0]))};
    case Opcode::UniqueReference:
        return UniqueRef{std::make_unique<Object>(std::move(args[0]))};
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
        if (auto *text = args[0].get_if<String>()) return Int{static_cast<std::int64_t>(utf8::length(text->text))};
        if (has_type(args[0], {"String", {}}))
            return Int{static_cast<std::int64_t>(utf8::length(string_bytes(args[0])))};
        throw std::runtime_error("length expects a string, list, or syntax, got " +
                                 std::string(object_type(args[0])));
    }
    case Opcode::Append:
    {
        if (!args[0].get_if<List>()) throw std::runtime_error("append expects a list");
        args[0].push_item(std::move(args[1]));
        auto result = std::move(args[0]);
        result.diagnostics.reset();
        return result;
    }
    case Opcode::ClassOf:
        return class_from_expression(as<Type>(args[0]));
    case Opcode::ValueClass:
        return class_of(args[0]);
    case Opcode::ClassName:
        return String{std::string(public_nominal_name(as<ClassRef>(args[0])->name))};
    case Opcode::ClassCapabilities:
    {
        const auto &capabilities = as<ClassRef>(args[0])->capabilities;
        return List{{capabilities.begin(), capabilities.end()}};
    }
    case Opcode::Generic:
    {
        const auto &label = string_bytes(args[0]);
        const auto count = as_real(args[1]);
        if (!(count >= 1 && count <= std::numeric_limits<int>::max() && count == std::floor(count)))
            throw std::runtime_error("generic arity must be a positive integer");
        return std::make_shared<const Generic>(Generic{label, static_cast<std::size_t>(count)});
    }
    case Opcode::DeclareType:
    {
        declare_named_type(type_argument(args[0]), type_argument(args[1]));
        return Nothing{};
    }
    case Opcode::TypeValue:
    {
        const auto &type = as<Type>(args[0]);
        if (is_symbol_type(type)) return Symbol{type.name};
        return std::move(*args[0].get_if<Type>());
    }
    case Opcode::DeclareGeneric:
    {
        Type signature{"Function", {}};
        for (const auto &parameter : as<List>(args[1]).items)
            signature.subclass.push_back(type_argument(parameter));
        signature.subclass.push_back(type_argument(args[2]));
        return std::make_shared<const Generic>(Generic{string_bytes(args[0]),
                                                       signature.subclass.size() - 1, {},
                                                       std::move(signature)});
    }
    case Opcode::DeclareClass:
    {
        Class klass{type_argument(args[0]).name, {}, {}, {}, true};
        if (const auto *fields = args[2].get_if<List>()) klass.fields = field_specs(*fields);
        else if (args[2] != Object{Boolean{false}}) throw std::runtime_error("expected class fields or false");
        for (const auto &requirement : as<List>(args[1]).items)
            klass.requirements.push_back(as<GenericRef>(requirement));
        auto result = std::make_shared<const Class>(std::move(klass));
        return declare_class(result);
    }
    case Opcode::Is:
    {
        Type scratch;
        const auto &expected = type_operand(args[1], scratch);
        if (const auto *actual = args[0].get_if<Type>())
            return Boolean{has_type(args[0], expected) || is_subtype(*actual, expected)};
        return Boolean{has_type(args[0], expected)};
    }
    case Opcode::CheckType:
    {
        Type scratch;
        const auto &type = type_operand(args[1], scratch);
        if (!has_type(args[0], type))
            throw std::runtime_error("expected " + type_text(type) + ", got " +
                                     std::string(object_type(args[0])));
        return std::move(args[0]);
    }
    case Opcode::As:
    case Opcode::UnsafeAs:
    {
        Type scratch;
        const auto &target = type_operand(args[1], scratch);
        auto &value = args[0];
        if (has_type(value, target)) return std::move(value);

        const bool unsafe = op == Opcode::UnsafeAs;
        const bool to_int = target == Type{"Int", {}};
        const bool to_real = target == Type{"Real", {}};
        const auto source = type_text(type_of_value(value));
        if (unsafe && (to_int || to_real || target == Type{"Number", {}}) &&
            has_type(value, {"String", {}}))
        {
            value = parse_number(string_bytes(value));
            if (is_number(value) && has_type(value, target)) return std::move(value);
        }
        if (const auto *real = value.get_if<Real>(); to_int && real)
            if (const auto integer = exact_integer(real->value); integer && has_type(Int{*integer}, target))
                return Int{*integer};
        if (const auto *integer = value.get_if<Int>(); to_real && integer)
        {
            const double real = static_cast<double>(integer->value);
            if (exact_integer(real) == integer->value && has_type(Real{real}, target))
                return Real{real};
        }
        throw std::runtime_error(std::string(unsafe ? "unsafe-as" : "as") + ": cannot cast " +
                                 source + " to " + type_text(target));
    }
    case Opcode::MakeEnvironment:
        return std::make_shared<Environment>();
    case Opcode::EnvironmentDefine:
    {
        auto scope = as<std::shared_ptr<Environment>>(args[0]);
        if (!scope) throw std::runtime_error("environment-define expects an environment");
        Object key;
        if (auto *symbol = args[1].get_if<Symbol>()) key = *symbol;
        else if (has_type(args[1], {"String", {}})) key = Symbol{string_bytes(args[1])};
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
        register_method(as<ClassRef>(args[0]), as<GenericRef>(args[1]), as<Callable>(args[2]));
        return Nothing{};
    }
    case Opcode::MakeStruct:
    {
        const auto &klass = as<ClassRef>(args[0]);
        const auto *fields = args[1].get_if<Record>();
        if (!fields || fields->namespace_record)
            throw std::runtime_error("struct expects a field record");
        if (klass->fields)
            for (const auto &[key, value] : fields->values)
                if (!declares_field(*klass, key))
                {
                    const auto *field = key.get_if<Symbol>();
                    throw std::runtime_error("undeclared field in class " + std::string(public_nominal_name(klass->name)) +
                                             ": " + (field ? field->name : std::string(object_type(key))));
                }
        if (klass->fields)
            for (const auto &field : *klass->fields)
            {
                const auto found = fields->values.find(field.name);
                if (found == fields->values.end())
                    throw std::runtime_error("missing field: " + field.name.name);
                if (field.annotation && !has_type(found->second, *field.annotation))
                    throw std::runtime_error("expected " + type_text(*field.annotation) +
                                             " for field " + field.name.name);
            }
        return std::move(args[1]);
    }
    case Opcode::Supports:
        return Boolean{supports_generic(args[0], as<GenericRef>(args[1]))};
    case Opcode::Record:
    {
        Record record;
        const auto &items = as<List>(args[0]).items;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (const auto *pair = items[i].get_if<Apply>(); pair && pair->ident == pair_value_tag)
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
        Apply pair{pair_value_tag, {}};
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
        const bool text_index = record && is_number(args[1]) && has_type(*receiver, {"String", {}});
        if (record && !text_index)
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
            tuple && tuple->ident == pair_value_tag && tuple->arguments.size() == 2)
            return item_at(tuple->arguments, offset, "tuple");
        if (const auto *string = receiver->get_if<String>(); string || text_index)
        {
            const auto materialized = string ? std::string{} : string_bytes(*receiver);
            std::string_view text = string ? string->text : materialized;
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
                if (__builtin_add_overflow(lhs, rhs, &result)) throw Fault("integer overflow");
                return Int{result};
            }
            if (op == Opcode::NumberSubtract)
            {
                if (__builtin_sub_overflow(lhs, rhs, &result)) throw Fault("integer overflow");
                return Int{result};
            }
            if (op == Opcode::NumberMultiply) return Int{multiply_integers(lhs, rhs)};
            if (op == Opcode::NumberRemainder || op == Opcode::NumberFloorDivide)
            {
                if (rhs == 0) throw Fault("integer division by zero");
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
        if (op == Opcode::NumberFloorDivide)
        {
            // Floor of the exact quotient, consistent with number-remainder:
            // lhs == quotient * rhs + remainder up to rounding.
            const auto remainder = std::fmod(lhs, rhs);
            if (!std::isfinite(remainder)) return Real{std::floor(lhs / rhs)};
            auto quotient = (lhs - remainder) / rhs;
            if (remainder != 0 && (remainder < 0) != (rhs < 0)) quotient -= 1;
            const auto floored = std::floor(quotient);
            return Real{quotient - floored > 0.5 ? floored + 1 : floored};
        }
        if (op == Opcode::RealPower) return Real{std::pow(lhs, rhs)};
        throw std::runtime_error("unknown primitive");
    }
    case Opcode::CaptureOutput:
    {
        CapturedConsole console{{}, args[1], captured_output};
        RedirectOutput redirect{&console.output};
        RedirectConsole redirect_console{&console};
        invoke(args[0], {});
        return String{std::move(console.output).str()};
    }
    case Opcode::TerminalSize:
        return terminal_size();
    case Opcode::TerminalWait:
    {
        return Boolean{wait_terminal_input(static_cast<std::int64_t>(as_real(args[0])),
                                           static_cast<std::int64_t>(as_real(args[1])))};
    }
    case Opcode::TerminalByte:
        return String{read_terminal_byte(truth(args[0]) ? 100 : -1)};
    case Opcode::TerminalLead:
    {
        const auto &text = string_bytes(args[0]);
        if (text.empty()) return Int{0};
        const auto lead = static_cast<unsigned char>(text.front());
        if (lead < 0xc2 || lead > 0xf4) return Int{0};
        return Int{lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3};
    }
    case Opcode::TerminalPaste:
        return read_terminal_paste();
    case Opcode::RoundedRectangleMesh:
        return rounded_rectangle_mesh(args[0], as<List>(args[1]), as<List>(args[2]));
    case Opcode::TerminalRaster:
        return terminal_raster(args[0], args[1], as<List>(args[2]));
    case Opcode::TerminalClipboardSequence:
        return String{terminal_clipboard_sequence(string_bytes(args[0]))};
    case Opcode::TerminalText:
        return String{terminal_text(string_bytes(args[0]))};
    case Opcode::PollHttpRepl:
        return Boolean{runtime_detail::poll_http_repl()};
    case Opcode::ServeHttpRepl:
    {
        auto handler = args[1];
        return Int{runtime_detail::start_http_repl(args[0], [handler](std::string source) {
            const auto result = invoke(handler, {String{std::move(source)}});
            const auto *success = result.template get_if<Boolean>();
            if (!success) throw std::runtime_error("HTTP REPL handler must return a Boolean");
            return success->truthy;
        })};
    }
    case Opcode::RemoteHttpRepl:
    {
        auto reply = runtime_detail::remote_http_eval(args[0], string_bytes(args[1]));
        Record result;
        result.values.emplace(Symbol{"ok"}, Boolean{reply.success});
        result.values.emplace(Symbol{"text"}, String{std::move(reply.text)});
        return result;
    }
    case Opcode::ReplModules:
    {
        List modules;
        for (auto &name : repl_module_names(repl_project_root()))
            modules.items.emplace_back(String{std::move(name)});
        return modules;
    }
    case Opcode::ReplModulePath:
    {
        const auto root = repl_project_root();
        const auto name = string_bytes(args[0]);
        std::error_code error;
        for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error))
            if (entry->path().extension() == ".owl" && capital_name(entry->path().stem().string()) == name)
                return String{entry->path().string()};
        return String{};
    }
    case Opcode::SourceDefinitions:
        return source_definitions(std::string(string_bytes(args[0])));
    case Opcode::ReplModuleArgument:
        return String{repl_module_argument(string_bytes(args[0]))};
    case Opcode::ReplIr:
    {
        const auto ir = std::exchange(last_repl_ir, {});
        return String{ir ? *ir : std::string{}};
    }
    case Opcode::ReplMappedIr:
        return String{mapped_ir(string_bytes(args[0]))};
    case Opcode::TerminalLines:
        return terminal_lines(string_bytes(args[0]), args[1]);
    case Opcode::TerminalComposite:
        return terminal_composite(as<List>(args[0]), as<List>(args[1]));
    case Opcode::TerminalDiff:
        return String{terminal_grid_diff(as<List>(args[0]), as<List>(args[1]), cell_coordinate(args[2]))};
    case Opcode::NativeLayout:
        return native_layout(args[0], args[1], as<List>(args[2]));
    case Opcode::MountedHasKey:
        return Boolean{native_mounted_has_key(args[0], args[1])};
    case Opcode::AppendRef:
    {
        const auto &ref = as<SharedRef>(args[0]);
        if (!ref.value) throw std::runtime_error("expected a live reference");
        ref.value->update([&](Object &list) {
            as<List>(list);
            list.append_copyable(std::move(args[1]));
        });
        return Nothing{};
    }
    case Opcode::SyntaxForm:
    case Opcode::SyntaxPair:
    {
        // Each part is a list of items, or a syntax list spliced with ~@.
        Node form{Node::Type::List, op == Opcode::SyntaxPair ? ":" : "", {}};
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
        // A parameter (name : default) carries its type on the name.
        auto node = syntax_node(args[0]);
        auto &target = node.lexeme == ":" && node.children.size() == 3 ? node.children[1] : node;
        const auto *literal = args[1].get_if<Node>();
        if (const auto *type = args[1].get_if<Type>()) target.annotation = std::make_shared<const Type>(*type);
        else if (literal && is_type_node(*literal)) target.annotation = literal->annotation;
        else throw std::runtime_error("syntax-annotate expects a type");
        return node;
    }
    case Opcode::FreshName:
    {
        // The reader splits names at '.', so no source text can spell these.
        std::string prefix;
        if (const auto *node = args[0].get_if<Node>(); node && node->type == Node::Type::Symbol) prefix = node->lexeme;
        else if (const auto *symbol = args[0].get_if<Symbol>()) prefix = symbol->name;
        else prefix = string_bytes(args[0]);
        return Node{Node::Type::Symbol, prefix + "." + std::to_string(fresh_names++), {}};
    }
    case Opcode::SyntaxKind:
    {
        const auto &syntax = as<Node>(args[0]);
        switch (syntax.type)
        {
        case Node::Type::List:
            return String{syntax.lexeme.empty() ? "list" : syntax.lexeme == ":" ? "pair" : "postfix"};
        case Node::Type::Number: return String{"number"};
        case Node::Type::Symbol: return String{"symbol"};
        case Node::Type::String: return String{"string"};
        case Node::Type::TypeLiteral: return String{"type"};
        case Node::Type::Char: return String{"char"};
        }
        break;
    }
    case Opcode::SyntaxType:
    {
        const auto &annotation = as<Node>(args[0]).annotation;
        if (!annotation) return Nothing{};
        return *annotation;
    }
    case Opcode::MakeType:
    {
        Type type{string_bytes(args[0]), {}};
        for (const auto &parameter : as<List>(args[1]).items) type.subclass.push_back(as<Type>(parameter));
        return type;
    }
    case Opcode::SyntaxAt:
    {
        auto node = syntax_node(args[0]);
        node.offset = as<Node>(args[1]).offset;
        return Object(std::move(node), args[1].syntax_source());
    }
    case Opcode::FfiCall:
        throw std::runtime_error("ffi-call needs literal library, symbol and signature text at the call");
    case Opcode::FfiText:
    {
        const auto *address = args[0].get_if<Int>();
        if (!address) throw std::runtime_error("ffi-text expects an address");
        if (!address->value) return Nothing{};
        return String{std::string(reinterpret_cast<const char *>(
            static_cast<std::uintptr_t>(address->value)))};
    }
    case Opcode::FfiBytes:
    {
        const auto *address = args[0].get_if<Int>();
        const auto *length = args[1].get_if<Int>();
        if (!address || !length) throw std::runtime_error("ffi-bytes expects an address and a length");
        if (length->value < 0) throw std::runtime_error("ffi-bytes expects a non-negative length");
        if (!address->value)
        {
            if (length->value) throw std::runtime_error("ffi-bytes has no data at that address");
            return String{""};
        }
        return String{std::string(reinterpret_cast<const char *>(
            static_cast<std::uintptr_t>(address->value)), static_cast<std::size_t>(length->value))};
    }
    case Opcode::FfiLoadUInt32:
    case Opcode::FfiLoadFloat:
    case Opcode::FfiStoreFloat:
    case Opcode::FfiStoreInt32:
    {
        const auto *address = args[0].get_if<Int>();
        if (!address || !address->value) throw std::runtime_error("FFI scalar access needs a non-null address");
        auto *memory = reinterpret_cast<void *>(static_cast<std::uintptr_t>(address->value));
        if (op == Opcode::FfiLoadUInt32)
        {
            std::uint32_t value;
            std::memcpy(&value, memory, sizeof(value));
            return Int{value};
        }
        if (op == Opcode::FfiStoreInt32)
        {
            const auto number = as_real(args[1]);
            if (!(number >= std::numeric_limits<std::int32_t>::min() &&
                  number <= std::numeric_limits<std::int32_t>::max()))
                throw std::runtime_error("ffi-store-i32 expects a signed 32-bit value");
            const auto value = static_cast<std::int32_t>(number);
            std::memcpy(memory, &value, sizeof(value));
            return Nothing{};
        }
        if (op == Opcode::FfiStoreFloat)
        {
            const float value = static_cast<float>(as_real(args[1]));
            std::memcpy(memory, &value, sizeof(value));
            return Nothing{};
        }
        float value;
        std::memcpy(&value, memory, sizeof(value));
        return Real{value};
    }
    case Opcode::FfiLoadPointer:
    {
        const auto *address = args[0].get_if<Int>();
        if (!address || !address->value) throw std::runtime_error("ffi-load-pointer needs a non-null address");
        std::int64_t bits;
        std::memcpy(&bits, reinterpret_cast<const void *>(static_cast<std::uintptr_t>(address->value)),
                    sizeof(bits));
        return Int{bits};
    }
    case Opcode::FfiErrno:
        return Int{ffi_errno()};
    case Opcode::PickleEncode:
        return String{owl::persist::encode(args[0], args[1])};
    case Opcode::PickleDecode:
    {
        const auto &text = string_bytes(args[0]);
        return owl::persist::decode(text, args[1]);
    }
    case Opcode::PickleSave:
    {
        owl::persist::save(args[0], string_bytes(args[1]), args[2]);
        return Boolean{true};
    }
    case Opcode::PickleLoad:
        return owl::persist::load(string_bytes(args[0]), args[1]);
    case Opcode::PickleOpen:
        return Int{owl::persist::open(string_bytes(args[0]))};
    case Opcode::PickleDescribe:
    {
        const auto *handle = args[0].get_if<Int>();
        if (!handle) throw std::runtime_error("pickle-describe expects a handle");
        return owl::persist::describe(handle->value);
    }
    case Opcode::PickleFetch:
    {
        const auto *handle = args[0].get_if<Int>();
        const auto *section = args[1].get_if<Int>();
        if (!handle || !section) throw std::runtime_error("pickle-fetch expects a handle and a section id");
        return owl::persist::fetch(handle->value, section->value, args[2]);
    }
    case Opcode::PickleClose:
    {
        const auto *handle = args[0].get_if<Int>();
        if (!handle) throw std::runtime_error("pickle-close expects a handle");
        return Boolean{owl::persist::close(handle->value)};
    }
    case Opcode::RetiredFieldSpecification:
    case Opcode::RetiredMakeClass:
    case Opcode::RetiredMakeFieldClass:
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

    if (primitive->opcode == static_cast<std::uint32_t>(Opcode::List))
    {
        Object list = List{};
        for (auto &item : args) list.push_item(std::move(item));
        return list;
    }
    if (primitive->opcode == static_cast<std::uint32_t>(Opcode::Pair)) return Apply{pair_value_tag, std::move(args)};
    std::array<Object *, 3> operands{};
    for (std::size_t i = 0; i < args.size(); ++i) operands[i] = &args[i];
    return execute_primitive(primitive->opcode, std::span(operands).first(args.size()));
}
}
