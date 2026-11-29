#include "runtime.hpp"
#include "primitives.hpp"

namespace maindo
{
std::string_view object_type(const Object &value) noexcept
{
    if (value.get_if<Nothing>()) return "nothing";
    if (value.get_if<Number>()) return "number";
    if (value.get_if<Boolean>()) return "boolean";
    if (value.get_if<String>()) return "string";
    if (value.get_if<Symbol>()) return "symbol";
    if (value.get_if<Node>()) return "syntax";
    if (value.get_if<List>()) return "list";
    if (value.get_if<Record>()) return "record";
    if (value.get_if<Struct>()) return "struct";
    if (value.get_if<ClassRef>()) return "class";
    if (value.get_if<GenericRef>()) return "generic";
    if (value.get_if<Apply>()) return "tuple";
    if (value.get_if<SharedRef>()) return "shared reference";
    if (value.get_if<UniqueRef>()) return "unique reference";
    if (value.get_if<WeakRef>()) return "weak reference";
    if (value.get_if<Callable>()) return "callable";
    if (value.get_if<Type>()) return "type";
    return "environment";
}

std::span<const Primitive> primitives()
{
    static constexpr Primitive table[]{
        {"list", -1}, {"to-text", 1}, {"to-source", 1}, {"join-text", 2}, {"starts-with", 2}, {"write", 1}, {"read-input-line", 1},
        {"error-details", 1}, {"number", 1}, {"symbol", 1}, {"byte", 1}, {"fail", 1}, {"raise-value", 1},
        {"exec", 1},
        {"=", 2}, {"shared", 1}, {"unique", 1}, {"weak", 1},
        {"file-stream-operations", 2}, {"string-stream-operations", 1}, {"program-arguments", 0},
        {"lock", 1}, {"length", 1}, {"append", 2}, {"record", 1}, {"::", 2}, {".", 2},
        {"struct", 2}, {"class", 3}, {"class-of", 1}, {"class-name", 1}, {"class-capabilities", 1},
        {"generic", 2}, {"supports", 2},
        {"[]", 2}, {"+", 2}, {"-", 2}, {"*", 2}, {"/", 2}, {"<", 2}
    };
    return table;
}

std::optional<int> primitive_arity(std::string_view name)
{
    for (const auto &[primitive, arity] : primitives())
        if (primitive == name) return arity;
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
}

Object builtin(std::string_view name, std::vector<Object> args)
{
    const auto arity = primitive_arity(name);
    if (!arity) throw std::runtime_error("unknown primitive: " + std::string(name));
    if (*arity >= 0 && args.size() != static_cast<std::size_t>(*arity))
        throw std::runtime_error("wrong argument count for " + std::string(name));

    if (name == "file-stream-operations")
        return file_stream_operations(as<String>(args[0]).text, as<String>(args[1]).text);
    if (name == "string-stream-operations")
        return string_stream_operations(as<String>(args[0]).text);
    if (name == "program-arguments") return program_arguments();
    if (name == "list") return List{std::move(args)};
    if (name == "error-details")
    {
        const auto &error = args[0].diagnostics;
        if (!error) return Nothing{};
        return String{error->message + '\n' + error->trace};
    }
    if (name == "to-source") return String{display(args[0])};
    if (name == "to-text")
    {
        if (const auto *text = args[0].get_if<String>()) return *text;
        return String{display(args[0])};
    }
    if (name == "symbol") return Symbol{as<String>(args[0]).text};
    if (name == "join-text") return String{as<String>(args[0]).text + as<String>(args[1]).text};
    if (name == "starts-with")
        return Boolean{as<String>(args[0]).text.starts_with(as<String>(args[1]).text)};
    if (name == "write")
    {
        std::cout << as<String>(args[0]).text;
        std::cout.flush();
        if (!std::cout) throw std::runtime_error("write to stdout failed");
        return Nothing{};
    }
    if (name == "read-input-line")
        return read_input_line(as<String>(args[0]).text);
    if (name == "exec")
    {
        const auto &words = as<List>(args[0]).items;
        std::vector<std::string> command;
        command.reserve(words.size());
        for (const auto &word : words) command.push_back(as<String>(word).text);
        return exec_command(std::move(command));
    }
    if (name == "number")
    {
        const auto &text = as<String>(args[0]).text;
        std::size_t end = 0;
        try
        {
            auto number = std::stod(text, &end);
            if (end == text.size() && std::isfinite(number)) return Number{number};
        }
        catch (const std::logic_error &)
        {
        }
        return Nothing{};
    }
    if (name == "fail") raise_value(as<String>(args[0]));
    if (name == "raise-value") raise_value(std::move(args[0]));
    if (name == "byte")
    {
        const double number = as<Number>(args[0]).value;
        if (!(number >= 0 && number <= 255 && number == std::floor(number)))
            throw std::runtime_error("byte expects an integer from 0 to 255");
        return String{std::string(1, static_cast<char>(static_cast<unsigned char>(number)))};
    }
    if (name == "=") return Boolean{args[0] == args[1]};
    if (name == "shared") return SharedRef{std::make_shared<Object>(std::move(args[0]))};
    if (name == "unique") return UniqueRef{std::make_unique<Object>(std::move(args[0]))};
    if (name == "weak")
    {
        if (args[0].get_if<Nothing>()) return WeakRef{};
        return WeakRef{as<SharedRef>(args[0]).value};
    }
    if (name == "lock")
    {
        if (args[0].get_if<Nothing>()) return Nothing{};
        auto owner = as<WeakRef>(args[0]).value.lock();
        if (!owner) return Nothing{};
        return SharedRef{std::move(owner)};
    }
    if (name == "length")
    {
        if (auto *list = args[0].get_if<List>()) return Number{double(list->items.size())};
        if (auto *node = args[0].get_if<Node>()) return Number{double(node->children.size())};
        return Number{double(as<String>(args[0]).text.size())};
    }
    if (name == "append")
    {
        auto *list = args[0].get_if<List>();
        if (!list) throw std::runtime_error("append expects a list");
        list->items.push_back(std::move(args[1]));
        return std::move(*list);
    }
    if (name == "class-of") return class_of(args[0]);
    if (name == "class-name") return String{as<ClassRef>(args[0])->name};
    if (name == "class-capabilities")
    {
        const auto &capabilities = as<ClassRef>(args[0])->capabilities;
        return List{{capabilities.begin(), capabilities.end()}};
    }
    if (name == "generic")
    {
        const auto &label = as<String>(args[0]).text;
        const auto count = as<Number>(args[1]).value;
        if (!(count >= 1 && count <= std::numeric_limits<int>::max() && count == std::floor(count)))
            throw std::runtime_error("generic arity must be a positive integer");
        return std::make_shared<const Generic>(Generic{label, static_cast<std::size_t>(count)});
    }
    if (name == "class")
    {
        const auto &label = as<String>(args[0]).text;
        if (label.empty() || !reads_as(label, Node{Node::Type::Symbol, label, {}}))
            throw std::runtime_error("class name must be a single symbol");
        Class klass{label, {}, {}};
        for (const auto &capability : as<List>(args[1]).items)
            klass.capabilities.push_back(as<ClassRef>(capability));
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
    if (name == "struct")
    {
        const auto &klass = as<ClassRef>(args[0]);
        const auto *fields = args[1].get_if<Record>();
        if (!fields || fields->namespace_record)
            throw std::runtime_error("struct expects a field record");
        return Struct{klass, *fields};
    }
    if (name == "supports")
        return Boolean{find_method(*class_of(args[0]), as<GenericRef>(args[1])) != nullptr};
    if (name == "record")
    {
        Record record;
        const auto &items = as<List>(args[0]).items;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (const auto *pair = items[i].get_if<Apply>(); pair && pair->ident == "::")
            {
                if (pair->arguments.size() != 2) throw std::runtime_error("record entry must be a pair");
                record.values.insert_or_assign(pair->arguments[0], pair->arguments[1]);
            }
            else
                record.values.insert_or_assign(Number{double(i)}, items[i]);
        }
        return record;
    }
    if (name == "::") return Apply{"::", std::move(args)};
    if (name == "[]" || name == ".")
    {
        const auto *record = args[0].get_if<Record>();
        if (const auto *instance = args[0].get_if<Struct>()) record = &instance->fields;
        if (record)
        {
            const auto field = record->values.find(args[1]);
            if (field == record->values.end()) throw std::out_of_range("record key not found");
            return field->second;
        }
        auto index = as<Number>(args[1]).value;
        if (!std::isfinite(index) || index < 0 || index != std::floor(index) ||
            index >= std::ldexp(1.0, std::numeric_limits<std::size_t>::digits))
            throw std::runtime_error("invalid index: expected a non-negative integer");
        const auto offset = static_cast<std::size_t>(index);
        if (const auto *node = args[0].get_if<Node>())
            return Object(item_at(node->children, offset, "syntax"), args[0].syntax_source());
        if (const auto *tuple = args[0].get_if<Apply>(); tuple && tuple->ident == "::")
            return item_at(tuple->arguments, offset, "tuple");
        if (const auto *list = args[0].get_if<List>()) return item_at(list->items, offset, "list");
        throw std::runtime_error("indexing expects a list, tuple, record, struct, or syntax");
    }
    if (name == "+") return dispatch(addition(), std::move(args));
    const auto lhs = as<Number>(args[0]).value;
    const auto rhs = as<Number>(args[1]).value;
    if (name == "-") return Number{lhs - rhs};
    if (name == "*") return Number{lhs * rhs};
    if (name == "/") return Number{lhs / rhs};
    if (name == "<") return Boolean{lhs < rhs};
    throw std::runtime_error("unknown primitive");
}

}
