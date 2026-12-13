#include "persist.hpp"

#include "../envs.hpp"
#include "../reader.hpp"
#include "state.hpp"

#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_set>
#include <variant>

// Compiles restored code in the running program; present when it can eval.
extern "C" void *md_restore_eval(const char *text, std::uint64_t length, void *environment, std::uint8_t mode)
    __attribute__((weak));

// A binary snapshot of an owl value graph.
//
// The tree section holds tagged values. Mutable objects (references,
// environments, classes, generics) and shared immutable containers carry an
// identity id, so aliasing and cycles survive. Homogeneous lists and large
// strings live in raw run and blob sections that a reader can query alone.
//
// Code is saved as fragments: the functions of one module, or of one eval
// environment, together with the module-level names they read. Loading
// compiles each fragment once, natively, in an environment that binds those
// names, so restored functions share their globals and call each other
// directly. The standard library is never copied: its values are saved by
// their global names and resolve to the loading program's own.

namespace owl::persist
{
namespace
{
using runtime_detail::modules;

constexpr std::string_view magic = "MDP2";
constexpr std::uint8_t format_version = 2;
constexpr std::size_t header_length = 6;   // magic, version, flags
constexpr std::size_t trailer_length = 20; // footer length, checksum, magic
constexpr std::size_t max_depth = 4096;
constexpr std::size_t default_run_min = 16;
constexpr std::size_t default_blob_min = 512;
constexpr std::uint64_t max_count = 1ull << 28;

enum : std::uint8_t
{
    tag_nothing = 0,
    tag_boolean = 1,
    tag_integer = 2,
    tag_real = 3,
    tag_char = 4,
    tag_symbol = 5,
    tag_string = 6,
    tag_blob = 7,
    tag_list = 8,
    tag_run = 9,
    tag_record = 10,
    tag_apply = 11,
    tag_type = 12,
    tag_node = 13,
    tag_node_source = 14,
    tag_function = 15,
    tag_named = 16,
    tag_global = 17,
    tag_builtin_class = 18,
    tag_class = 19,
    tag_struct = 20,
    tag_generic = 21,
    tag_reference = 22,
    tag_environment = 23,
    tag_backref = 24,
    tag_diagnostic = 25,
    tag_generic_with_types = 26,
    tag_empty_record_class = 27,
};

enum : std::uint8_t
{
    reference_shared = 0,
    reference_unique = 1,
    reference_weak = 2,
    reference_dead_weak = 3,
    reference_empty_shared = 4,
    reference_empty_unique = 5,
};

// What a standard-library global name refers to.
enum : std::uint8_t
{
    global_slot = 0,
    global_function = 1,
    global_module = 2,
};

enum : std::uint8_t
{
    entry_function = 0,
    entry_lambda = 1,
};

enum : std::uint8_t
{
    fragment_module = 0,
    fragment_environment = 1,
};

enum : std::uint8_t
{
    section_tree = 1,
    section_run = 2,
    section_blob = 3,
    section_symbols = 4,
};

enum : std::uint8_t
{
    dtype_none = 0,
    dtype_integer = 1,
    dtype_real = 2,
    dtype_boolean = 3,
    dtype_char = 4,
    dtype_string = 5,
};

void put_byte(std::string &out, std::uint8_t byte) { out.push_back(static_cast<char>(byte)); }

void put_u32(std::string &out, std::uint32_t value)
{
    for (unsigned shift = 0; shift < 32; shift += 8) out.push_back(static_cast<char>((value >> shift) & 0xff));
}

void put_u64(std::string &out, std::uint64_t value)
{
    for (unsigned shift = 0; shift < 64; shift += 8) out.push_back(static_cast<char>((value >> shift) & 0xff));
}

void put_varint(std::string &out, std::uint64_t value)
{
    while (value >= 0x80)
    {
        put_byte(out, static_cast<std::uint8_t>(value) | 0x80);
        value >>= 7;
    }
    put_byte(out, static_cast<std::uint8_t>(value));
}

void put_zigzag(std::string &out, std::int64_t value)
{
    put_varint(out, (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63));
}

void put_lengthed(std::string &out, std::string_view text)
{
    put_varint(out, text.size());
    out.append(text);
}

class Scanner
{
public:
    explicit Scanner(std::string_view text) : text(text) {}

    bool more() const { return cursor < text.size(); }

    std::uint8_t byte()
    {
        if (cursor >= text.size()) throw std::runtime_error("pickle: document truncated");
        return static_cast<std::uint8_t>(text[cursor++]);
    }

    std::uint64_t varint()
    {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7)
        {
            const auto part = byte();
            if (shift == 63 && (part & 0x7e)) throw std::runtime_error("pickle: malformed varint");
            value |= static_cast<std::uint64_t>(part & 0x7f) << shift;
            if (!(part & 0x80)) return value;
        }
        throw std::runtime_error("pickle: malformed varint");
    }

    // A count of items that follow, each at least a byte long.
    std::uint64_t count()
    {
        const auto value = varint();
        if (value > max_count || value > text.size() - cursor)
            throw std::runtime_error("pickle: corrupt document: bad count");
        return value;
    }

    std::int64_t zigzag()
    {
        const auto encoded = varint();
        return static_cast<std::int64_t>(encoded >> 1) ^ -static_cast<std::int64_t>(encoded & 1);
    }

    std::uint32_t u32()
    {
        std::uint32_t value = 0;
        for (unsigned shift = 0; shift < 32; shift += 8) value |= static_cast<std::uint32_t>(byte()) << shift;
        return value;
    }

    std::uint64_t u64()
    {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 8) value |= static_cast<std::uint64_t>(byte()) << shift;
        return value;
    }

    std::string_view bytes(std::size_t count)
    {
        if (count > text.size() - cursor) throw std::runtime_error("pickle: document truncated");
        auto view = text.substr(cursor, count);
        cursor += count;
        return view;
    }

    std::string string() { return std::string(bytes(varint())); }

    std::size_t position() const { return cursor; }

private:
    std::string_view text;
    std::size_t cursor = 0;
};

std::uint32_t crc32(std::string_view data)
{
    static const auto table = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t index = 0; index < 256; ++index)
        {
            auto value = index;
            for (unsigned bit = 0; bit < 8; ++bit)
                value = (value >> 1) ^ (0xedb88320U & (~static_cast<std::uint32_t>(value & 1) + 1));
            values[index] = value;
        }
        return values;
    }();
    auto result = 0xffffffffU;
    for (const auto ch : data) result = (result >> 8) ^ table[(result ^ static_cast<std::uint8_t>(ch)) & 0xff];
    return ~result;
}

const Object *option(const Object &options, std::string_view key)
{
    const auto *record = options.get_if<Record>();
    if (!record) return nullptr;
    const auto found = record->values.find(key);
    return found == record->values.end() ? nullptr : &found->second;
}

std::int64_t integer_option(const Object &options, std::string_view key, std::int64_t fallback)
{
    const auto *entry = option(options, key);
    if (!entry) return fallback;
    if (const auto *integer = entry->get_if<Int>()) return integer->value;
    if (const auto *real = entry->get_if<Real>()) return static_cast<std::int64_t>(real->value);
    return fallback;
}

// Calls visit(name, value) for every value the :named option names, walking
// module namespace records so each member is named by its dotted path.
void each_named(const Object &options, const auto &visit)
{
    const auto *named = option(options, "named");
    if (!named || named->get_if<Nothing>()) return;
    const auto walk = [&](const auto &self, const Object &entry, const std::string &path) -> void {
        visit(path, entry);
        if (const auto *record = entry.get_if<Record>(); record && record->namespace_record)
            for (const auto &[key, value] : record->values)
                if (const auto *name = key.get_if<Symbol>()) self(self, value, path + "." + name->name);
    };
    const auto top = [&](const Object &entry) {
        const auto *record = entry.get_if<Record>();
        if (!record) throw std::runtime_error("pickle: :named must be a record of names");
        for (const auto &[key, value] : record->values)
            if (const auto *name = key.get_if<Symbol>()) walk(walk, value, name->name);
    };
    if (const auto *list = named->get_if<List>())
        for (const auto &entry : list->items) top(entry);
    else
        top(*named);
}

bool standard_module(std::string_view module) { return module.starts_with("owl:"); }

// owl:Os.path-exists reads as owl.Os.path-exists.
std::string qualified(std::string_view key)
{
    std::string text(key);
    if (const auto colon = text.find(':'); colon != text.npos) text[colon] = '.';
    return text;
}

// The module part of a module-level key such as owl:Os.path-exists.
std::string_view key_module(std::string_view key)
{
    const auto colon = key.find(':');
    return key.substr(0, key.find('.', colon == key.npos ? 0 : colon));
}

const Object *slot(std::string_view key)
{
    if (!modules) return nullptr;
    const auto found = modules->slots.find(key);
    return found == modules->slots.end() ? nullptr : &found->second.value;
}

struct Section
{
    std::uint64_t id = 0;
    std::uint8_t kind = section_tree;
    std::uint8_t dtype = dtype_none;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::uint64_t count = 0;
    bool has_stats = false;
    std::int64_t low = 0;
    std::int64_t high = 0;
};

struct Document
{
    std::string bytes;
    std::vector<Section> sections;
    std::unordered_map<std::uint64_t, std::size_t> index;

    const Section &at(std::uint64_t id) const
    {
        const auto found = index.find(id);
        if (found == index.end()) throw std::runtime_error("pickle: unknown section id");
        return sections[found->second];
    }

    std::string_view view(const Section &section) const
    {
        return std::string_view(bytes).substr(section.offset, section.length);
    }
};

// The bytes a run of count items of dtype takes, or nullopt for a bad dtype.
std::optional<std::uint64_t> run_width(std::uint8_t dtype, std::uint64_t count)
{
    if (count > max_count) return std::nullopt;
    switch (dtype)
    {
    case dtype_integer:
    case dtype_real: return count * 8;
    case dtype_boolean: return (count + 7) / 8;
    case dtype_char: return count * 4;
    case dtype_string: return (count + 1) * 4;
    }
    return std::nullopt;
}

Document parse_document(std::string_view bytes)
{
    if (bytes.size() < header_length + trailer_length || !bytes.starts_with(magic))
        throw std::runtime_error("pickle: not a pickle document");
    if (bytes.substr(bytes.size() - magic.size()) != magic) throw std::runtime_error("pickle: document is truncated");
    if (static_cast<std::uint8_t>(bytes[4]) != format_version)
        throw std::runtime_error("pickle: unsupported format version");
    if (bytes[5] != 0) throw std::runtime_error("pickle: unsupported flags");
    const std::size_t body_end = bytes.size() - trailer_length;
    Scanner tail{bytes.substr(body_end, 16)};
    const auto footer_length = tail.u64();
    const auto recorded_crc = tail.u64();
    if (recorded_crc != crc32(bytes.substr(0, body_end + 8)))
        throw std::runtime_error("pickle: checksum mismatch: document is corrupt");
    if (footer_length > body_end - header_length) throw std::runtime_error("pickle: bad directory");
    Scanner footer{bytes.substr(body_end - footer_length, footer_length)};
    Document document;
    document.bytes = std::string(bytes);
    const auto count = footer.count();
    if (count == 0) throw std::runtime_error("pickle: bad directory");
    for (std::uint64_t index = 0; index < count; ++index)
    {
        Section section;
        section.id = footer.varint();
        section.kind = footer.byte();
        section.dtype = static_cast<std::uint8_t>(footer.varint());
        section.count = footer.varint();
        section.has_stats = footer.byte() != 0;
        section.low = static_cast<std::int64_t>(footer.u64());
        section.high = static_cast<std::int64_t>(footer.u64());
        document.sections.push_back(section);
    }
    const auto data_end = body_end - footer_length;
    for (std::size_t position = 0; auto &section : document.sections)
    {
        section.offset = footer.varint();
        section.length = footer.varint();
        if (section.id == 0 || section.offset < header_length || section.offset > data_end ||
            section.length > data_end - section.offset)
            throw std::runtime_error("pickle: bad section range");
        if (section.kind == section_run)
        {
            const auto width = run_width(section.dtype, section.count);
            if (!width || *width > section.length) throw std::runtime_error("pickle: bad run section");
        }
        if (!document.index.emplace(section.id, position++).second)
            throw std::runtime_error("pickle: duplicate section id");
    }
    if (document.sections.front().kind != section_tree)
        throw std::runtime_error("pickle: document is missing its tree section");
    return document;
}

// A function saved by its code rather than by a value: one of a module's
// functions, or with an empty name, the module's namespace.
struct FunctionRef
{
    std::string module;
    std::string name;
};

using Bound = std::variant<Object, FunctionRef>;

// The code of one module, or of one eval environment, and what it reads.
struct Fragment
{
    std::uint64_t id = 0;
    std::string module;
    std::shared_ptr<Environment> environment;
    struct Entry
    {
        std::uint8_t kind;
        std::shared_ptr<const CallableCode> code;
    };
    std::vector<Entry> entries;
    std::map<std::string, std::size_t, std::less<>> functions;
    std::map<const CallableCode *, std::size_t> lambdas;
    std::vector<std::pair<std::string, Bound>> globals;
    std::set<std::string, std::less<>> spellings;
};

bool named_function(const CallableCode &code) { return !code.name.empty() && code.parameters.empty(); }

// Section ids are their index plus one: the tree is 1, runs and blobs come
// next in creation order, the symbol table last.
class Encoder
{
public:
    Encoder(const Object &root, const Object &options)
        : run_min(std::max<std::size_t>(2, static_cast<std::size_t>(integer_option(
                                               options, "run-min", static_cast<std::int64_t>(default_run_min))))),
          blob_min(std::max<std::size_t>(16, static_cast<std::size_t>(integer_option(
                                                 options, "blob-min", static_cast<std::int64_t>(default_blob_min)))))
    {
        each_named(options, [&](const std::string &path, const Object &entry) {
            if (const auto key = identity_key(entry)) named.try_emplace(*key, path);
        });
        if (modules)
            for (const auto &[key, slot] : modules->slots)
                if (standard_module(key))
                {
                    if (const auto *generic = slot.value.get_if<GenericRef>(); generic && *generic)
                        globals.try_emplace(generic->get(), key);
                    if (const auto *klass = slot.value.get_if<ClassRef>(); klass && *klass)
                        globals.try_emplace(klass->get(), key);
                }
        tally(root, 0);
    }

    std::string finish(const Object &root)
    {
        value(root, 0);
        std::vector<Section> parts;
        std::vector<std::string> payloads;
        payloads.push_back(std::move(tree));
        parts.push_back(Section{1, section_tree});
        for (auto &[section, payload] : runs)
        {
            parts.push_back(section);
            payloads.push_back(std::move(payload));
        }
        for (auto &[id, payload] : blobs)
        {
            parts.push_back(Section{id, section_blob, dtype_none, 0, 0, payload.size()});
            payloads.push_back(std::move(payload));
        }
        std::string symbols;
        for (const auto &name : symbol_names) put_lengthed(symbols, name);
        parts.push_back(Section{next_section, section_symbols, dtype_none, 0, 0, symbol_names.size()});
        payloads.push_back(std::move(symbols));

        std::string out{magic};
        out += static_cast<char>(format_version);
        out += '\0';
        for (std::size_t index = 0; index < parts.size(); ++index)
        {
            if (index != 0)
                while (out.size() % 8) out.push_back('\0');
            parts[index].offset = out.size();
            parts[index].length = payloads[index].size();
            out.append(payloads[index]);
        }
        std::string footer;
        put_varint(footer, parts.size());
        for (const auto &part : parts)
        {
            put_varint(footer, part.id);
            put_byte(footer, part.kind);
            put_varint(footer, part.dtype);
            put_varint(footer, part.count);
            put_byte(footer, part.has_stats ? 1 : 0);
            put_u64(footer, static_cast<std::uint64_t>(part.low));
            put_u64(footer, static_cast<std::uint64_t>(part.high));
        }
        for (const auto &part : parts)
        {
            put_varint(footer, part.offset);
            put_varint(footer, part.length);
        }
        out.append(footer);
        put_u64(out, footer.size());
        put_u64(out, crc32(out));
        out.append(magic);
        return out;
    }

private:
    struct EnvironmentSnapshot
    {
        std::shared_ptr<Environment> parent;
        std::vector<std::pair<Object, Object>> bindings;
        Fragment *fragment = nullptr;
    };

    std::size_t run_min;
    std::size_t blob_min;
    std::string tree;
    std::vector<std::pair<Section, std::string>> runs;
    std::vector<std::pair<std::uint64_t, std::string>> blobs;
    std::uint64_t next_section = 2;
    std::unordered_map<std::string, std::uint64_t> symbol_ids;
    std::vector<std::string> symbol_names;

    // Names given by :named, by the identity of the value they name.
    std::map<std::string, std::string, std::less<>> named;
    // Standard-library generics and classes, by the global holding them.
    std::unordered_map<const void *, std::string> globals;

    // Visits of immutable containers: one seen twice is written once.
    std::unordered_map<const void *, std::size_t> visits;
    std::unordered_map<const void *, std::uint64_t> ids;
    std::uint64_t next_id = 1;

    // Mutable state is read once, by the tally pass, and the write pass
    // writes those snapshots, so the document is one consistent state.
    std::vector<std::shared_ptr<const void>> held;
    std::unordered_map<const void *, std::shared_ptr<const Object>> cells;
    std::unordered_set<const void *> strong_cells;
    std::unordered_map<const void *, EnvironmentSnapshot> environments;
    std::unordered_map<const void *, std::vector<TypedMethod>> generic_methods;
    struct TypeDeclarations
    {
        std::map<std::string, Type> aliases;
        std::map<std::string, ClassRef> classes;
    };
    std::unordered_map<const Generic *, TypeDeclarations> generic_declarations;
    std::unordered_map<const void *, std::vector<std::pair<GenericRef, Callable>>> class_methods;
    std::map<std::string, Object, std::less<>> slot_values;
    std::map<std::string, std::vector<std::pair<std::string, Bound>>, std::less<>> namespaces;
    std::map<std::pair<std::string, const void *>, std::unique_ptr<Fragment>> fragments;
    std::uint64_t next_fragment = 1;

    // The key :named and standard globals identify a value by.
    static std::optional<std::string> identity_key(const Object &entry)
    {
        const auto pointer = [](const void *address) {
            return "@" + std::to_string(reinterpret_cast<std::uintptr_t>(address));
        };
        if (const auto *callable = entry.get_if<Callable>())
        {
            if (callable->source && !callable->source->captures && !callable->source->environment &&
                named_function(*callable->source->code))
                return callable->source->code->module + "." + callable->source->code->name;
            if (callable->value) return pointer(callable->value.get());
            if (callable->native) return pointer(reinterpret_cast<const void *>(callable->native));
        }
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass) return pointer(klass->get());
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic) return pointer(generic->get());
        return std::nullopt;
    }

    const std::string *named_as(const Object &entry) const
    {
        const auto key = identity_key(entry);
        if (!key) return nullptr;
        const auto found = named.find(*key);
        return found == named.end() ? nullptr : &found->second;
    }

    // The global that names a standard-library function, generic, or class.
    std::optional<std::pair<std::uint8_t, std::string>> standard_global(const Object &entry) const
    {
        if (const auto *callable = entry.get_if<Callable>())
        {
            if (!callable->source || callable->source->captures || callable->source->environment) return {};
            const auto &code = *callable->source->code;
            if (!named_function(code) || !standard_module(code.module)) return {};
            return std::pair{global_function, code.module + "." + code.name};
        }
        const void *pointer = nullptr;
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass) pointer = klass->get();
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic) pointer = generic->get();
        if (const auto found = globals.find(pointer); pointer && found != globals.end())
            return std::pair{global_slot, found->second};
        return {};
    }

    static std::optional<std::string> standard_namespace(const Record &record)
    {
        if (!record.namespace_record || !standard_module(record.module)) return {};
        return record.module;
    }

    bool first_visit(const void *pointer) { return ++visits[pointer] == 1; }

    bool marked(const void *pointer) const
    {
        const auto found = visits.find(pointer);
        return found != visits.end() && found->second > 1;
    }

    static const void *callable_identity(const Callable &callable)
    {
        return callable.value ? static_cast<const void *>(callable.value.get())
                              : reinterpret_cast<const void *>(callable.native);
    }


    void tally(const Object &entry, std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: value nests too deeply");
        if (const auto *list = entry.get_if<List>())
        {
            if (first_visit(list))
                for (const auto &item : list->items) tally(item, depth + 1);
            return;
        }
        if (const auto *record = entry.get_if<Record>())
        {
            if (standard_namespace(*record)) return;
            if (first_visit(record))
                for (const auto &[key, value] : record->values)
                {
                    tally(key, depth + 1);
                    tally(value, depth + 1);
                }
            return;
        }
        if (const auto *node = entry.get_if<Node>())
        {
            first_visit(node);
            return;
        }
        if (const auto *apply = entry.get_if<Apply>())
        {
            for (const auto &argument : apply->arguments) tally(argument, depth + 1);
            return;
        }
        if (const auto *shared = entry.get_if<SharedRef>(); shared && shared->value)
        {
            strong_cells.insert(shared->value.get());
            return tally_cell(shared->value, depth);
        }
        if (const auto *weak = entry.get_if<WeakRef>())
        {
            if (auto cell = weak->value.lock()) held.push_back(std::move(cell));
            return;
        }
        if (const auto *unique = entry.get_if<UniqueRef>(); unique && unique->value)
            return tally(*unique->value, depth + 1);
        if (entry.get_if<BorrowedRef>())
            throw std::runtime_error("pickle: a borrowed reference points into a running function and cannot "
                                     "be saved; save its value or a shared reference");
        if (const auto *environment = entry.get_if<std::shared_ptr<Environment>>(); environment && *environment)
            return tally_environment(*environment, depth);
        if (const auto *callable = entry.get_if<Callable>()) return tally_callable(*callable, depth);
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass)
        {
            if (named_as(entry) || standard_global(entry) || builtin_class((*klass)->name) == *klass) return;
            if (!first_visit(klass->get())) return;
            for (const auto &capability : (*klass)->capabilities) tally(Object{capability}, depth + 1);
            for (const auto &requirement : (*klass)->requirements) tally(Object{requirement}, depth + 1);
            auto &methods = class_methods[klass->get()];
            {
                std::lock_guard lock(method_mutation_mutex());
                methods.assign((*klass)->methods.begin(), (*klass)->methods.end());
            }
            for (const auto &[generic, method] : methods)
            {
                tally(Object{generic}, depth + 1);
                tally_callable(method, depth + 1);
            }
            return;
        }
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic)
        {
            if (named_as(entry) || standard_global(entry)) return;
            if (!first_visit(generic->get())) return;
            auto &methods = generic_methods[generic->get()];
            auto &declarations = generic_declarations[generic->get()];
            std::vector<ClassRef> receivers;
            {
                std::lock_guard lock(method_mutation_mutex());
                methods = (*generic)->methods;
                if ((*generic)->has_receiver_methods)
                    for (const auto &klass : declared_classes())
                        if (klass->methods.contains(*generic)) receivers.push_back(klass);
            }
            if ((*generic)->signature) collect_types(*(*generic)->signature, declarations);
            for (const auto &method : methods)
                for (const auto &parameter : method.types) collect_types(parameter, declarations);
            for (const auto &receiver : receivers) collect_types({receiver->name, {}}, declarations);
            for (const auto &[name, klass] : declarations.classes) tally(Object{klass}, depth + 1);
            for (const auto &method : methods) tally_callable(method.implementation, depth + 1);
        }
    }

    void collect_types(const Type &term, TypeDeclarations &declarations)
    {
        for (const auto &parameter : term.subclass) collect_types(parameter, declarations);
        if (!term.subclass.empty()) return;
        if (const auto *definition = named_type(term.name))
        {
            if (declarations.aliases.try_emplace(term.name, *definition).second)
                collect_types(*definition, declarations);
        }
        else if (const auto klass = declared_class(term.name))
        {
            if (!declarations.classes.try_emplace(term.name, klass).second) return;
            if (klass->fields)
                for (const auto &field : *klass->fields)
                    if (field.annotation) collect_types(*field.annotation, declarations);
        }
    }

    void tally_cell(const std::shared_ptr<SharedCell> &cell, std::size_t depth)
    {
        if (cells.contains(cell.get())) return;
        held.push_back(cell);
        const auto snapshot = cell->snapshot();
        cells.emplace(cell.get(), snapshot);
        tally(*snapshot, depth + 1);
    }

    void tally_callable(const Callable &callable, std::size_t depth)
    {
        const Object value{callable};
        if (named_as(value) || standard_global(value)) return;
        if (!callable.source)
            throw std::runtime_error("pickle: cannot save a host function; pass its name in :named");
        if (!first_visit(callable_identity(callable))) return;
        const auto &source = *callable.source;
        auto &fragment = fragment_for(source.code->module, source.environment, depth);
        add_entry(fragment, source.code, depth);
        if (source.captures)
            for (const auto &item : as<List>(*source.captures).items) tally(item, depth + 1);
    }

    void tally_environment(const std::shared_ptr<Environment> &environment, std::size_t depth)
    {
        if (environments.contains(environment.get())) return;
        held.push_back(environment);
        auto &snapshot = environments[environment.get()];
        snapshot.parent = environment->parent_environment();
        environment->visit_local([&](const Object &key, const Object &item) { snapshot.bindings.emplace_back(key, item); });
        if (snapshot.parent) tally_environment(snapshot.parent, depth + 1);
        for (const auto &[key, item] : snapshot.bindings)
        {
            tally(key, depth + 1);
            tally(item, depth + 1);
        }
        snapshot.fragment = &fragment_for({}, environment, depth);
    }

    Fragment &fragment_for(const std::string &module, const std::shared_ptr<Environment> &environment,
                           std::size_t depth)
    {
        if (environment && !environments.contains(environment.get())) tally_environment(environment, depth + 1);
        auto &slot = fragments[{environment ? std::string{} : module, environment.get()}];
        if (slot) return *slot;
        slot = std::make_unique<Fragment>();
        slot->module = module;
        slot->environment = environment;
        if (environment)
            // An environment's functions are restored with it, whole.
            for (const auto &[name, declaration] : *environment->declaration_snapshot())
            {
                const auto &kind = declaration.form.children.empty() ? std::string{}
                                                                     : declaration.form.children.front().lexeme;
                if (kind != "fun")
                    throw std::runtime_error("pickle: cannot save the command " + name +
                                             " that an environment declares");
                const auto found = modules->eval_functions.find(declaration.native_id);
                const auto *callable = found == modules->eval_functions.end()
                    ? nullptr : found->second.callable.get_if<Callable>();
                if (!callable || !callable->source)
                    throw std::runtime_error("pickle: the environment function " + name + " has no code");
                add_entry(*slot, callable->source->code, depth);
            }
        return *slot;
    }

    void add_entry(Fragment &fragment, const std::shared_ptr<const CallableCode> &code, std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: code nests too deeply");
        if (named_function(*code))
        {
            if (!fragment.functions.emplace(code->name, fragment.entries.size()).second) return;
            fragment.entries.push_back({entry_function, code});
        }
        else
        {
            if (!fragment.lambdas.emplace(code.get(), fragment.entries.size()).second) return;
            fragment.entries.push_back({entry_lambda, code});
        }
        for (const auto &global : code->globals) add_global(fragment, global, depth + 1);
    }

    std::shared_ptr<const CallableCode> function_code(const std::string &module, const std::string &name) const
    {
        auto code = module_function_code(module, name);
        if (!code) throw std::runtime_error("pickle: no code for " + qualified(module) + "." + name);
        return code;
    }

    void add_global(Fragment &fragment, const CallableGlobal &global, std::size_t depth)
    {
        using Kind = CallableGlobal::Kind;
        // A module's own functions compile together, calling each other directly.
        if (global.kind == Kind::Function && !fragment.environment && global.module == fragment.module)
            return add_entry(fragment, function_code(global.module, global.name), depth);
        if (!fragment.spellings.insert(global.spelling).second) return;
        if (global.kind == Kind::Function)
        {
            if (!standard_module(global.module))
                add_entry(fragment_for(global.module, nullptr, depth), function_code(global.module, global.name), depth);
            fragment.globals.emplace_back(global.spelling, FunctionRef{global.module, global.name});
            return;
        }
        if (global.kind == Kind::Module)
        {
            if (!standard_module(global.module)) tally_namespace(global.module, depth);
            fragment.globals.emplace_back(global.spelling, FunctionRef{global.module, {}});
            return;
        }
        auto value = slot_value(global.module + "." + global.name);
        tally(value, depth);
        fragment.globals.emplace_back(global.spelling, std::move(value));
    }

    Object slot_value(const std::string &key)
    {
        if (const auto found = slot_values.find(key); found != slot_values.end()) return found->second;
        const auto *value = slot(key);
        if (!value) throw std::runtime_error("pickle: " + qualified(key) + " has no value yet");
        return slot_values.emplace(key, *value).first->second;
    }

    // A project module's namespace is saved as its members.
    void tally_namespace(const std::string &module, std::size_t depth)
    {
        if (namespaces.contains(module)) return;
        auto &members = namespaces[module];
        const auto prefix = module + ".";
        std::vector<std::string> keys;
        for (auto found = modules->slots.lower_bound(prefix);
             found != modules->slots.end() && found->first.starts_with(prefix); ++found)
            keys.push_back(found->first);
        for (const auto &key : keys) members.emplace_back(key.substr(prefix.size()), slot_value(key));
        if (const auto table = modules->module_code.find(module); table != modules->module_code.end())
        {
            std::istringstream in{table->second};
            for (const auto metadata = owl::decode(in); const auto &entry : as<List>(metadata).items)
            {
                const auto &name = as<String>(as<List>(entry).items.at(0)).text;
                members.emplace_back(name, FunctionRef{module, name});
            }
        }
        for (const auto &[name, member] : members)
        {
            if (const auto *value = std::get_if<Object>(&member)) tally(*value, depth + 1);
            else add_entry(fragment_for(module, nullptr, depth), function_code(module, name), depth + 1);
        }
    }


    void symbol(std::string_view name)
    {
        const auto found = symbol_ids.find(std::string(name));
        if (found != symbol_ids.end()) return put_varint(tree, found->second);
        const auto id = symbol_names.size();
        symbol_ids.emplace(name, id);
        symbol_names.emplace_back(name);
        put_varint(tree, id);
    }

    void text(std::string_view content)
    {
        if (content.size() >= blob_min)
        {
            put_byte(tree, tag_blob);
            put_varint(tree, next_section);
            blobs.emplace_back(next_section++, std::string(content));
            return;
        }
        put_byte(tree, tag_string);
        put_lengthed(tree, content);
    }

    void type(const Type &entry)
    {
        put_lengthed(tree, entry.name);
        put_varint(tree, entry.subclass.size());
        for (const auto &parameter : entry.subclass) type(parameter);
    }

    void optional_type(const std::optional<Type> &entry)
    {
        put_byte(tree, entry ? 1 : 0);
        if (entry) type(*entry);
    }

    void node(const Node &entry, std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: syntax nests too deeply");
        put_byte(tree, static_cast<std::uint8_t>(entry.type));
        put_lengthed(tree, entry.lexeme);
        put_u32(tree, entry.offset);
        optional_type(entry.annotation ? std::optional{*entry.annotation} : std::nullopt);
        put_varint(tree, entry.children.size());
        for (const auto &child : entry.children) node(child, depth + 1);
    }

    // Writes a back-reference and answers nullopt for an object already
    // written; otherwise answers the id to write, zero when unshared.
    std::optional<std::uint64_t> identity(const void *pointer, bool always)
    {
        if (const auto written = ids.find(pointer); written != ids.end())
        {
            put_byte(tree, tag_backref);
            put_varint(tree, written->second);
            return std::nullopt;
        }
        if (!always && !marked(pointer)) return 0;
        const auto id = next_id++;
        ids.emplace(pointer, id);
        return id;
    }

    // A homogeneous list of at least run_min items becomes a raw section.
    bool try_run(const std::vector<Object> &items, std::pair<Section, std::string> &out)
    {
        if (items.size() < run_min) return false;
        Section info;
        info.kind = section_run;
        info.count = items.size();
        std::string payload;
        if (items.front().get_if<Int>())
        {
            auto minimum = std::numeric_limits<std::int64_t>::max();
            auto maximum = std::numeric_limits<std::int64_t>::min();
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<Int>();
                if (!entry || item.diagnostics) return false;
                minimum = std::min(minimum, entry->value);
                maximum = std::max(maximum, entry->value);
                put_u64(payload, static_cast<std::uint64_t>(entry->value));
            }
            info.dtype = dtype_integer;
            info.has_stats = true;
            info.low = minimum;
            info.high = maximum;
        }
        else if (items.front().get_if<Real>())
        {
            double minimum = std::numeric_limits<double>::max();
            double maximum = std::numeric_limits<double>::lowest();
            bool finite = true;
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<Real>();
                if (!entry || item.diagnostics) return false;
                if (std::isnan(entry->value)) finite = false;
                else
                {
                    minimum = std::min(minimum, entry->value);
                    maximum = std::max(maximum, entry->value);
                }
                put_u64(payload, std::bit_cast<std::uint64_t>(entry->value));
            }
            info.dtype = dtype_real;
            if (finite)
            {
                info.has_stats = true;
                info.low = std::bit_cast<std::int64_t>(minimum);
                info.high = std::bit_cast<std::int64_t>(maximum);
            }
        }
        else if (items.front().get_if<Boolean>())
        {
            std::uint8_t bits = 0;
            std::size_t index = 0;
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<Boolean>();
                if (!entry || item.diagnostics) return false;
                if (entry->truthy) bits |= static_cast<std::uint8_t>(1u << (index & 7));
                if ((++index & 7) == 0)
                {
                    payload.push_back(static_cast<char>(bits));
                    bits = 0;
                }
            }
            if (index & 7) payload.push_back(static_cast<char>(bits));
            info.dtype = dtype_boolean;
        }
        else if (items.front().get_if<Char>())
        {
            std::uint32_t minimum = 0x110000;
            std::uint32_t maximum = 0;
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<Char>();
                if (!entry || item.diagnostics) return false;
                minimum = std::min(minimum, static_cast<std::uint32_t>(entry->value));
                maximum = std::max(maximum, static_cast<std::uint32_t>(entry->value));
                put_u32(payload, static_cast<std::uint32_t>(entry->value));
            }
            info.dtype = dtype_char;
            info.has_stats = true;
            info.low = minimum;
            info.high = maximum;
        }
        else if (items.front().get_if<String>())
        {
            std::string data;
            std::vector<std::uint32_t> offsets{0};
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<String>();
                if (!entry || item.diagnostics) return false;
                data.append(entry->text);
                if (data.size() > 0xfffffffe) return false;
                offsets.push_back(static_cast<std::uint32_t>(data.size()));
            }
            for (const auto offset : offsets) put_u32(payload, offset);
            payload.append(data);
            info.dtype = dtype_string;
        }
        else
            return false;
        info.id = next_section++;
        out = {info, std::move(payload)};
        return true;
    }

    void value(const Object &entry, std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: value nests too deeply");
        if (entry.diagnostics)
        {
            put_byte(tree, tag_diagnostic);
            put_lengthed(tree, entry.diagnostics->message);
            put_lengthed(tree, entry.diagnostics->trace);
        }
        if (entry.get_if<Nothing>()) return put_byte(tree, tag_nothing);
        if (const auto *flag = entry.get_if<Boolean>())
        {
            put_byte(tree, tag_boolean);
            return put_byte(tree, flag->truthy ? 1 : 0);
        }
        if (const auto *number = entry.get_if<Int>())
        {
            put_byte(tree, tag_integer);
            return put_zigzag(tree, number->value);
        }
        if (const auto *number = entry.get_if<Real>())
        {
            put_byte(tree, tag_real);
            return put_u64(tree, std::bit_cast<std::uint64_t>(number->value));
        }
        if (const auto *character = entry.get_if<Char>())
        {
            put_byte(tree, tag_char);
            return put_varint(tree, static_cast<std::uint32_t>(character->value));
        }
        if (const auto *name = entry.get_if<Symbol>())
        {
            put_byte(tree, tag_symbol);
            return symbol(name->name);
        }
        if (const auto *string = entry.get_if<String>()) return text(string->text);
        if (const auto *list = entry.get_if<List>())
        {
            const auto id = identity(list, false);
            if (!id) return;
            std::pair<Section, std::string> section;
            if (try_run(list->items, section))
            {
                put_byte(tree, tag_run);
                put_varint(tree, *id);
                put_varint(tree, section.first.id);
                runs.push_back(std::move(section));
                return;
            }
            put_byte(tree, tag_list);
            put_varint(tree, *id);
            put_varint(tree, list->items.size());
            for (const auto &item : list->items) value(item, depth + 1);
            return;
        }
        if (const auto *record = entry.get_if<Record>())
        {
            if (const auto module = standard_namespace(*record)) return global(global_module, *module);
            const auto id = identity(record, false);
            if (!id) return;
            put_byte(tree, tag_record);
            put_varint(tree, *id);
            put_byte(tree, record->namespace_record ? 1 : 0);
            if (record->namespace_record) put_lengthed(tree, record->module);
            put_varint(tree, record->values.size());
            for (const auto &[key, item] : record->values)
            {
                value(key, depth + 1);
                value(item, depth + 1);
            }
            return;
        }
        if (const auto *apply = entry.get_if<Apply>())
        {
            put_byte(tree, tag_apply);
            put_lengthed(tree, apply->ident);
            put_varint(tree, apply->arguments.size());
            for (const auto &argument : apply->arguments) value(argument, depth + 1);
            return;
        }
        if (const auto *type_value = entry.get_if<Type>())
        {
            put_byte(tree, tag_type);
            return type(*type_value);
        }
        if (const auto *node_value = entry.get_if<Node>())
        {
            const auto id = identity(node_value, false);
            if (!id) return;
            const auto source = entry.syntax_source();
            put_byte(tree, source ? tag_node_source : tag_node);
            put_varint(tree, *id);
            if (source)
            {
                put_lengthed(tree, source->name);
                put_lengthed(tree, source->text);
            }
            return node(*node_value, depth);
        }
        if (const auto *shared = entry.get_if<SharedRef>())
        {
            put_byte(tree, tag_reference);
            if (!shared->value) return put_byte(tree, reference_empty_shared);
            put_byte(tree, reference_shared);
            return cell(shared->value.get(), depth);
        }
        if (const auto *weak = entry.get_if<WeakRef>())
        {
            put_byte(tree, tag_reference);
            const auto target = weak->value.lock();
            // A cell nothing in the document holds would be gone once loaded.
            if (!target || !strong_cells.contains(target.get())) return put_byte(tree, reference_dead_weak);
            put_byte(tree, reference_weak);
            return cell(target.get(), depth);
        }
        if (const auto *unique = entry.get_if<UniqueRef>())
        {
            put_byte(tree, tag_reference);
            if (!unique->value) return put_byte(tree, reference_empty_unique);
            put_byte(tree, reference_unique);
            return value(*unique->value, depth + 1);
        }
        if (const auto *environment = entry.get_if<std::shared_ptr<Environment>>(); environment && *environment)
            return write_environment(*environment, depth);
        if (const auto *callable = entry.get_if<Callable>()) return write_callable(*callable, depth);
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass) return write_class(*klass, depth);
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic)
            return write_generic(*generic, depth);
        throw std::runtime_error("pickle: cannot save a " + std::string(object_type(entry)));
    }

    void global(std::uint8_t kind, std::string_view key)
    {
        put_byte(tree, tag_global);
        put_byte(tree, kind);
        put_lengthed(tree, key);
    }

    bool write_name(const Object &entry)
    {
        if (const auto *name = named_as(entry))
        {
            put_byte(tree, tag_named);
            put_lengthed(tree, *name);
            return true;
        }
        if (const auto standard = standard_global(entry))
        {
            global(standard->first, standard->second);
            return true;
        }
        return false;
    }

    void cell(const void *pointer, std::size_t depth)
    {
        if (const auto written = ids.find(pointer); written != ids.end()) return put_varint(tree, written->second);
        const auto id = next_id++;
        ids.emplace(pointer, id);
        put_varint(tree, id);
        value(*cells.at(pointer), depth + 1);
    }

    void write_callable(const Callable &callable, std::size_t depth)
    {
        if (write_name(Object{callable})) return;
        const auto id = identity(callable_identity(callable), false);
        if (!id) return;
        const auto &source = *callable.source;
        put_byte(tree, tag_function);
        put_varint(tree, *id);
        const auto &fragment = fragment_reference(source.code->module, source.environment, depth);
        put_varint(tree, named_function(*source.code) ? fragment.functions.at(source.code->name)
                                                      : fragment.lambdas.at(source.code.get()));
        optional_type(callable.signature);
        const auto *captures = source.captures ? &as<List>(*source.captures).items : nullptr;
        put_varint(tree, captures ? captures->size() : 0);
        if (captures)
            for (const auto &item : *captures) value(item, depth + 1);
    }

    // Writes which fragment holds a function's code, and the fragment itself
    // where it first appears.
    const Fragment &fragment_reference(const std::string &module, const std::shared_ptr<Environment> &environment,
                                       std::size_t depth)
    {
        if (environment)
        {
            put_byte(tree, fragment_environment);
            write_environment(environment, depth + 1);
            return *environments.at(environment.get()).fragment;
        }
        put_byte(tree, fragment_module);
        auto &fragment = *fragments.at({module, nullptr});
        if (fragment.id)
        {
            put_varint(tree, fragment.id);
            return fragment;
        }
        fragment.id = next_fragment++;
        put_varint(tree, fragment.id);
        fragment_body(fragment, depth);
        return fragment;
    }

    void fragment_body(const Fragment &fragment, std::size_t depth)
    {
        put_varint(tree, fragment.entries.size());
        for (const auto &entry : fragment.entries)
        {
            put_byte(tree, entry.kind);
            put_lengthed(tree, entry.code->name);
            put_lengthed(tree, entry.code->expression);
            put_varint(tree, entry.code->parameters.size());
            for (const auto &parameter : entry.code->parameters) put_lengthed(tree, parameter);
        }
        put_varint(tree, fragment.globals.size());
        for (const auto &[spelling, bound] : fragment.globals)
        {
            put_lengthed(tree, spelling);
            write_bound(bound, depth + 1);
        }
    }

    void write_bound(const Bound &bound, std::size_t depth)
    {
        if (const auto *item = std::get_if<Object>(&bound)) return value(*item, depth);
        const auto &reference = std::get<FunctionRef>(bound);
        if (reference.name.empty())
        {
            if (standard_module(reference.module)) return global(global_module, reference.module);
            const auto &members = namespaces.at(reference.module);
            put_byte(tree, tag_record);
            put_varint(tree, 0);
            put_byte(tree, 1);
            put_lengthed(tree, reference.module);
            put_varint(tree, members.size());
            for (const auto &[name, member] : members)
            {
                put_byte(tree, tag_symbol);
                symbol(name);
                write_bound(member, depth + 1);
            }
            return;
        }
        if (standard_module(reference.module))
            return global(global_function, reference.module + "." + reference.name);
        put_byte(tree, tag_function);
        put_varint(tree, 0);
        const auto &fragment = fragment_reference(reference.module, nullptr, depth);
        put_varint(tree, fragment.functions.at(reference.name));
        optional_type(std::nullopt);
        put_varint(tree, 0);
    }

    void write_environment(const std::shared_ptr<Environment> &environment, std::size_t depth)
    {
        const auto id = identity(environment.get(), true);
        if (!id) return;
        const auto &snapshot = environments.at(environment.get());
        put_byte(tree, tag_environment);
        put_varint(tree, *id);
        if (snapshot.parent) value(Object{snapshot.parent}, depth + 1);
        else put_byte(tree, tag_nothing);
        put_varint(tree, snapshot.bindings.size());
        for (const auto &[key, item] : snapshot.bindings)
        {
            value(key, depth + 1);
            value(item, depth + 1);
        }
        fragment_body(*snapshot.fragment, depth);
    }

    void write_class(const ClassRef &klass, std::size_t depth)
    {
        if (write_name(Object{klass})) return;
        if (builtin_class(klass->name) == klass)
        {
            put_byte(tree, tag_builtin_class);
            return put_lengthed(tree, klass->name);
        }
        const auto id = identity(klass.get(), true);
        if (!id) return;
        put_byte(tree, klass->fields && klass->fields->empty() ? tag_empty_record_class : tag_class);
        put_varint(tree, *id);
        put_lengthed(tree, klass->name);
        put_byte(tree, klass->extensible ? 1 : 0);
        put_byte(tree, klass->fields ? 1 : 0);
        if (klass->fields)
        {
            put_varint(tree, klass->fields->size());
            for (const auto &field : *klass->fields)
            {
                put_lengthed(tree, field.name.name);
                optional_type(field.annotation);
            }
        }
        optional_type(klass->expression);
        put_varint(tree, klass->capabilities.size());
        for (const auto &capability : klass->capabilities) value(Object{capability}, depth + 1);
        put_varint(tree, klass->requirements.size());
        for (const auto &requirement : klass->requirements) value(Object{requirement}, depth + 1);
        const auto &methods = class_methods.at(klass.get());
        put_varint(tree, methods.size());
        for (const auto &[generic, method] : methods)
        {
            value(Object{generic}, depth + 1);
            value(Object{method}, depth + 1);
        }
    }

    void write_generic(const GenericRef &generic, std::size_t depth)
    {
        if (write_name(Object{generic})) return;
        const auto id = identity(generic.get(), true);
        if (!id) return;
        const auto &declarations = generic_declarations.at(generic.get());
        const bool linked = !declarations.aliases.empty() || !declarations.classes.empty();
        put_byte(tree, linked ? tag_generic_with_types : tag_generic);
        put_varint(tree, *id);
        put_lengthed(tree, generic->name);
        put_varint(tree, generic->arity);
        optional_type(generic->signature);
        if (linked)
        {
            put_varint(tree, declarations.aliases.size());
            for (const auto &[name, definition] : declarations.aliases)
            {
                put_lengthed(tree, name);
                type(definition);
            }
            put_varint(tree, declarations.classes.size());
            for (const auto &[name, klass] : declarations.classes) value(Object{klass}, depth + 1);
        }
        const auto &methods = generic_methods.at(generic.get());
        put_varint(tree, methods.size());
        for (const auto &method : methods)
        {
            put_varint(tree, method.types.size());
            for (const auto &parameter : method.types) type(parameter);
            value(Object{method.implementation}, depth + 1);
        }
    }
};

// Evaluates a standard-library name, or with environment, compiles code.
Object restore_eval(const std::string &source, const std::shared_ptr<Environment> &environment = nullptr,
                    Restoring mode = Restoring::Nothing)
{
    if (!md_restore_eval)
        throw std::runtime_error("pickle: restoring functions needs eval, and this program was built without it");
    auto *scope = environment ? runtime_detail::box(Object{environment}) : nullptr;
    return runtime_detail::take(static_cast<runtime_detail::Box *>(
        md_restore_eval(source.data(), source.size(), scope, static_cast<std::uint8_t>(mode))));
}

// Stands for a function whose code is still compiling when a value that
// holds it is decoded: a cycle between code and data.
struct Stub
{
    std::shared_ptr<Object> target = std::make_shared<Object>();
    Callable callable;
};

Stub make_stub(std::optional<Type> signature)
{
    Stub stub;
    stub.callable.value = std::make_shared<const std::function<Object(std::vector<Object>)>>(
        [target = stub.target](std::vector<Object> args) {
            if (!target->get_if<Callable>()) throw std::runtime_error("pickle: function called before it was restored");
            return invoke(*target, std::move(args));
        });
    stub.callable.signature = std::move(signature);
    return stub;
}

struct DecodedFragment
{
    std::shared_ptr<Environment> environment;
    // An eval environment a program made, rather than one for a module's code.
    bool user_environment = false;
    struct Entry
    {
        std::uint8_t kind;
        std::string name;
        std::string expression;
        std::vector<std::string> parameters;
    };
    std::vector<Entry> entries;
    std::vector<Object> built;
    bool ready = false;
    struct Pending
    {
        std::size_t entry;
        std::vector<Object> captures;
        std::optional<Type> signature;
        std::shared_ptr<Object> target;
    };
    std::vector<Pending> pending;
};

std::string_view head_symbol(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() && node.children.front().type == Node::Type::Symbol
        ? std::string_view(node.children.front().lexeme) : std::string_view{};
}

class Decoder
{
public:
    Decoder(const Document &document, const Object &options)
        : document(document), in(document.view(document.sections.front()))
    {
        for (const auto &section : document.sections)
            if (section.kind == section_symbols)
            {
                Scanner scan{document.view(section)};
                while (scan.more()) symbols.push_back(scan.string());
            }
        each_named(options, [&](const std::string &path, const Object &entry) { named.try_emplace(path, entry); });
    }

    Object root()
    {
        auto result = value(0);
        if (in.more()) throw std::runtime_error("pickle: trailing bytes in the tree section");
        return result;
    }

    Object section_value(std::uint64_t id, std::int64_t start, std::int64_t finish)
    {
        const auto &section = document.at(id);
        switch (section.kind)
        {
        case section_tree: return root();
        case section_run: return materialize(section, start, finish);
        case section_blob:
        {
            const auto data = document.view(section);
            const auto from = clamp_index(start, data.size());
            const auto to = std::max(from, finish < 0 ? data.size() : clamp_index(finish, data.size()));
            return String{std::string(data.substr(from, to - from))};
        }
        case section_symbols:
        {
            List items;
            const auto from = clamp_index(start, symbols.size());
            const auto to = std::max(from, finish < 0 ? symbols.size() : clamp_index(finish, symbols.size()));
            for (std::size_t index = from; index < to; ++index) items.items.emplace_back(String{symbols[index]});
            return items;
        }
        }
        throw std::runtime_error("pickle: unknown section kind");
    }

private:
    const Document &document;
    Scanner in;
    std::vector<std::string> symbols;
    std::map<std::string, Object, std::less<>> named;
    std::map<std::string, Object, std::less<>> resolved_globals;
    std::unordered_map<std::uint64_t, Object> resolved;
    std::unordered_map<std::uint64_t, std::shared_ptr<DecodedFragment>> fragments;
    std::unordered_map<const Environment *, std::shared_ptr<DecodedFragment>> environment_fragments;
    // Functions being decoded, and the stubs that stand for one meanwhile.
    std::unordered_set<std::uint64_t> pending_functions;
    std::unordered_map<std::uint64_t, Stub> function_stubs;

    static std::size_t clamp_index(std::int64_t index, std::uint64_t size)
    {
        if (index < 0) return 0;
        return static_cast<std::size_t>(std::min<std::uint64_t>(static_cast<std::uint64_t>(index), size));
    }

    Object materialize(const Section &section, std::int64_t start, std::int64_t finish)
    {
        const auto data = document.view(section);
        const auto total = static_cast<std::int64_t>(section.count);
        const auto from = std::clamp<std::int64_t>(start < 0 ? 0 : start, 0, total);
        const auto to = std::clamp<std::int64_t>(finish < 0 ? total : finish, from, total);
        List items;
        items.items.reserve(static_cast<std::size_t>(to - from));
        Scanner scan{data};
        switch (section.dtype)
        {
        case dtype_integer:
            scan.bytes(static_cast<std::size_t>(from) * 8);
            for (auto index = from; index < to; ++index)
                items.items.emplace_back(Int{static_cast<std::int64_t>(scan.u64())});
            break;
        case dtype_real:
            scan.bytes(static_cast<std::size_t>(from) * 8);
            for (auto index = from; index < to; ++index) items.items.emplace_back(Real{std::bit_cast<double>(scan.u64())});
            break;
        case dtype_boolean:
            for (auto index = from; index < to; ++index)
            {
                const auto position = static_cast<std::size_t>(index);
                items.items.emplace_back(Boolean{((static_cast<std::uint8_t>(data[position >> 3]) >> (position & 7)) & 1) != 0});
            }
            break;
        case dtype_char:
            scan.bytes(static_cast<std::size_t>(from) * 4);
            for (auto index = from; index < to; ++index)
            {
                const auto code = scan.u32();
                if (!utf8::is_scalar(code)) throw std::runtime_error("pickle: bad character in a run");
                items.items.emplace_back(Char{static_cast<char32_t>(code)});
            }
            break;
        case dtype_string:
        {
            std::vector<std::uint32_t> offsets(static_cast<std::size_t>(section.count) + 1);
            for (auto &offset : offsets) offset = scan.u32();
            const auto base = data.substr(scan.position());
            for (std::size_t index = 0; index + 1 < offsets.size(); ++index)
                if (offsets[index] > offsets[index + 1] || offsets[index + 1] > base.size())
                    throw std::runtime_error("pickle: bad string run");
            for (auto index = from; index < to; ++index)
                items.items.emplace_back(
                    String{std::string(base.substr(offsets[index], offsets[index + 1] - offsets[index]))});
            break;
        }
        default:
            throw std::runtime_error("pickle: section " + std::to_string(section.id) + " is not a typed run");
        }
        return items;
    }

    Type read_type(std::size_t depth = 0)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: type nests too deeply");
        Type entry{in.string(), {}};
        const auto count = in.count();
        for (std::uint64_t index = 0; index < count; ++index) entry.subclass.push_back(read_type(depth + 1));
        return entry;
    }

    std::optional<Type> read_optional_type()
    {
        if (!in.byte()) return std::nullopt;
        return read_type();
    }

    Node read_node(std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: syntax nests too deeply");
        const auto kind = in.byte();
        if (kind > static_cast<std::uint8_t>(Node::Type::TypeLiteral)) throw std::runtime_error("pickle: bad syntax kind");
        auto lexeme = in.string();
        Node entry{static_cast<Node::Type>(kind), std::move(lexeme), {}, in.u32()};
        if (auto annotation = read_optional_type()) entry.annotation = std::make_shared<const Type>(std::move(*annotation));
        const auto count = in.count();
        for (std::uint64_t index = 0; index < count; ++index) entry.children.push_back(read_node(depth + 1));
        return entry;
    }

    Object value(std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: value nests too deeply");
        auto tag = in.byte();
        std::shared_ptr<ErrorDetails> diagnostics;
        if (tag == tag_diagnostic)
        {
            auto message = in.string();
            diagnostics = std::make_shared<ErrorDetails>(ErrorDetails{std::move(message), in.string()});
            tag = in.byte();
        }
        auto result = payload(tag, depth);
        if (diagnostics) result.diagnostics = std::move(diagnostics);
        return result;
    }

    Object register_id(std::uint64_t id, Object entry)
    {
        if (id && !resolved.emplace(id, entry).second) throw std::runtime_error("pickle: corrupt document: duplicate id");
        return entry;
    }

    Object backref(std::uint64_t id)
    {
        if (const auto found = resolved.find(id); found != resolved.end()) return found->second;
        if (pending_functions.contains(id))
        {
            auto &stub = function_stubs[id];
            if (!stub.callable.value) stub = make_stub(std::nullopt);
            return Object{stub.callable};
        }
        throw std::runtime_error("pickle: corrupt document: unknown identity id");
    }

    Object global(std::uint8_t kind, std::string key)
    {
        // Version 2 snapshots made before the rename use the old library prefix.
        constexpr std::string_view old_prefix = "maindo:";
        if (key.starts_with(old_prefix)) key.replace(0, old_prefix.size(), "owl:");
        if (const auto found = resolved_globals.find(key); found != resolved_globals.end()) return found->second;
        if (!standard_module(key)) throw std::runtime_error("pickle: corrupt document: bad global " + key);
        Object result;
        if (kind == global_slot)
        {
            // Naming the module initializes it, which fills its slots.
            if (!slot(key)) restore_eval(qualified(key_module(key)));
            const auto *found = slot(key);
            if (!found) throw std::runtime_error("pickle: this program has no " + qualified(key));
            result = *found;
        }
        else if (kind == global_function || kind == global_module)
            result = restore_eval(qualified(key));
        else
            throw std::runtime_error("pickle: corrupt document: bad global kind");
        return resolved_globals.emplace(key, std::move(result)).first->second;
    }

    Object payload(std::uint8_t tag, std::size_t depth)
    {
        switch (tag)
        {
        case tag_nothing: return Nothing{};
        case tag_boolean: return Boolean{in.byte() != 0};
        case tag_integer: return Int{in.zigzag()};
        case tag_real: return Real{std::bit_cast<double>(in.u64())};
        case tag_char:
        {
            const auto code = in.varint();
            if (code > 0x10ffff || !utf8::is_scalar(static_cast<char32_t>(code)))
                throw std::runtime_error("pickle: bad character");
            return Char{static_cast<char32_t>(code)};
        }
        case tag_symbol:
        {
            const auto id = in.varint();
            if (id >= symbols.size()) throw std::runtime_error("pickle: symbol table is corrupt");
            return Symbol{symbols[id]};
        }
        case tag_string: return String{in.string()};
        case tag_blob:
        {
            const auto &section = document.at(in.varint());
            if (section.kind != section_blob) throw std::runtime_error("pickle: corrupt document: not a blob");
            return String{std::string(document.view(section))};
        }
        case tag_run:
        {
            const auto id = in.varint();
            const auto &section = document.at(in.varint());
            if (section.kind != section_run) throw std::runtime_error("pickle: corrupt document: not a run");
            return register_id(id, materialize(section, 0, -1));
        }
        case tag_list:
        {
            const auto id = in.varint();
            const auto count = in.count();
            List items;
            items.items.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t index = 0; index < count; ++index)
            {
                auto item = value(depth + 1);
                if (item.get_if<Nothing>()) throw std::runtime_error("pickle: corrupt document: a list holds nothing");
                items.items.push_back(std::move(item));
            }
            return register_id(id, Object{std::move(items)});
        }
        case tag_record:
        {
            const auto id = in.varint();
            Record entry;
            entry.namespace_record = in.byte() != 0;
            if (entry.namespace_record) entry.module = in.string();
            const auto count = in.count();
            for (std::uint64_t index = 0; index < count; ++index)
            {
                auto key = value(depth + 1);
                entry.values.insert_or_assign(std::move(key), value(depth + 1));
            }
            return register_id(id, Object{std::move(entry)});
        }
        case tag_apply:
        {
            Apply entry{in.string(), {}};
            const auto count = in.count();
            for (std::uint64_t index = 0; index < count; ++index) entry.arguments.push_back(value(depth + 1));
            return entry;
        }
        case tag_type: return read_type();
        case tag_node:
        {
            const auto id = in.varint();
            return register_id(id, Object{read_node(depth)});
        }
        case tag_node_source:
        {
            const auto id = in.varint();
            auto name = in.string();
            auto source = std::make_shared<SourceText>(SourceText{std::move(name), in.string()});
            return register_id(id, Object(read_node(depth), std::move(source)));
        }
        case tag_function: return function(depth);
        case tag_named:
        {
            const auto name = in.string();
            const auto found = named.find(name);
            if (found == named.end())
                throw std::runtime_error("pickle: the document names " + name + "; pass it in :named");
            return found->second;
        }
        case tag_global:
        {
            const auto kind = in.byte();
            return global(kind, in.string());
        }
        case tag_builtin_class:
        {
            const auto name = in.string();
            auto klass = builtin_class(name);
            if (!klass) throw std::runtime_error("pickle: unknown built-in class " + name);
            return Object{std::move(klass)};
        }
        case tag_class: return class_value(depth, false);
        case tag_empty_record_class: return class_value(depth, true);
        case tag_struct:
        {
            const auto id = in.varint();
            const auto klass = value(depth + 1);
            const auto *owner = klass.get_if<ClassRef>();
            if (!owner || !*owner) throw std::runtime_error("pickle: corrupt document: a struct without a class");
            Record fields;
            const auto count = in.count();
            for (std::uint64_t index = 0; index < count; ++index)
            {
                auto key = value(depth + 1);
                fields.values.insert_or_assign(std::move(key), value(depth + 1));
            }
            return register_id(id, Object{std::move(fields)});
        }
        case tag_generic: return generic_value(depth, false);
        case tag_generic_with_types: return generic_value(depth, true);
        case tag_reference: return reference(depth);
        case tag_environment: return environment_value(depth);
        case tag_backref: return backref(in.varint());
        }
        throw std::runtime_error("pickle: corrupt document: bad tag");
    }

    Object reference(std::size_t depth)
    {
        const auto kind = in.byte();
        switch (kind)
        {
        case reference_dead_weak: return WeakRef{};
        case reference_empty_shared: return SharedRef{};
        case reference_empty_unique: return UniqueRef{nullptr};
        case reference_unique: return UniqueRef{std::make_unique<Object>(value(depth + 1))};
        case reference_shared:
        case reference_weak:
        {
            const auto id = in.varint();
            if (id == 0) throw std::runtime_error("pickle: corrupt document: a reference without an id");
            Object handle;
            if (const auto found = resolved.find(id); found != resolved.end()) handle = found->second;
            else
            {
                auto cell = std::make_shared<SharedCell>(Nothing{});
                handle = register_id(id, SharedRef{cell});
                cell->store(value(depth + 1));
            }
            const auto *shared = handle.get_if<SharedRef>();
            if (!shared) throw std::runtime_error("pickle: corrupt document: not a reference");
            if (kind == reference_weak) return WeakRef{shared->value};
            return handle;
        }
        }
        throw std::runtime_error("pickle: corrupt document: bad reference kind");
    }

    std::shared_ptr<DecodedFragment> fragment_entries(std::shared_ptr<Environment> environment)
    {
        auto fragment = std::make_shared<DecodedFragment>();
        fragment->user_environment = environment != nullptr;
        fragment->environment = environment ? std::move(environment) : std::make_shared<Environment>();
        const auto count = in.count();
        for (std::uint64_t index = 0; index < count; ++index)
        {
            DecodedFragment::Entry entry;
            entry.kind = in.byte();
            if (entry.kind != entry_function && entry.kind != entry_lambda)
                throw std::runtime_error("pickle: corrupt document: bad code entry");
            entry.name = in.string();
            entry.expression = in.string();
            const auto parameters = in.count();
            for (std::uint64_t parameter = 0; parameter < parameters; ++parameter)
                entry.parameters.push_back(in.string());
            fragment->entries.push_back(std::move(entry));
        }
        return fragment;
    }

    void fragment_globals(DecodedFragment &fragment, std::size_t depth)
    {
        const auto count = in.count();
        for (std::uint64_t index = 0; index < count; ++index)
        {
            const Object name{Symbol{in.string()}};
            auto bound = value(depth + 1);
            // An environment's own binding of a name stays.
            bool present = false;
            fragment.environment->visit_local([&](const Object &key, const Object &) { present = present || key == name; });
            if (!present) fragment.environment->define_local(name, std::move(bound));
        }
    }

    // Compiles a fragment as one eval: its functions as declarations, which
    // call each other natively and share the environment's bindings, and
    // each lambda as a factory that takes the captured values.
    void build(DecodedFragment &fragment)
    {
        std::string program;
        std::string results = "[";
        for (std::size_t index = 0; index < fragment.entries.size(); ++index)
        {
            const auto &entry = fragment.entries[index];
            auto form = Read(entry.expression, "<pickle>");
            if (head_symbol(form) == "do" && form.children.size() == 2) form = Node(form.children[1]);
            if (head_symbol(form) != "lambda") throw std::runtime_error("pickle: saved code is not a function");
            if (entry.kind == entry_function)
            {
                form.children.front().lexeme = "fun";
                form.children.insert(form.children.begin() + 1, Read(entry.name, "<pickle>"));
                if (head_symbol(form.children[1]) == "do" && form.children[1].children.size() == 2)
                    form.children[1] = Node(form.children[1].children[1]);
                program += syntax_text(form, true) + "\n";
                // A capitalized name reads as a type, so only its calls reach it.
                results += form.children[1].type == Node::Type::Symbol ? " " + entry.name : " false";
                continue;
            }
            const auto name = "$pickle-" + std::to_string(index);
            program += "fun " + name;
            for (const auto &parameter : entry.parameters) program += " " + parameter;
            program += " { " + syntax_text(form, true) + " }\n";
            results += " " + name;
        }
        program += results + " ]\n";
        const auto built = restore_eval(program, fragment.environment,
                                        fragment.user_environment ? Restoring::Environment : Restoring::Module);
        fragment.built = as<List>(built).items;
        if (fragment.built.size() != fragment.entries.size())
            throw std::runtime_error("pickle: restored code answered the wrong number of functions");
        fragment.ready = true;
        for (auto &pending : fragment.pending)
            *pending.target = instantiate(fragment, pending.entry, std::move(pending.captures), pending.signature);
        fragment.pending.clear();
    }

    Object instantiate(const DecodedFragment &fragment, std::size_t index, std::vector<Object> captures,
                       const std::optional<Type> &signature)
    {
        const auto &entry = fragment.entries.at(index);
        auto result = fragment.built.at(index);
        if (entry.kind == entry_function)
        {
            if (!captures.empty()) throw std::runtime_error("pickle: corrupt document: a function with captures");
            if (!result.get_if<Callable>()) throw std::runtime_error("pickle: " + entry.name + " is not a function value");
        }
        else
        {
            if (captures.size() != entry.parameters.size())
                throw std::runtime_error("pickle: corrupt document: wrong number of captured values");
            result = invoke(result, std::move(captures));
        }
        // The saved signature holds; fresh compilation may infer a wider one.
        if (signature)
            if (auto *callable = result.get_if<Callable>()) callable->signature = signature;
        return result;
    }

    std::shared_ptr<DecodedFragment> fragment_reference(std::size_t depth)
    {
        const auto kind = in.byte();
        if (kind == fragment_environment)
        {
            const auto environment = value(depth + 1);
            const auto *scope = environment.get_if<std::shared_ptr<Environment>>();
            const auto found = scope && *scope ? environment_fragments.find(scope->get()) : environment_fragments.end();
            if (found == environment_fragments.end())
                throw std::runtime_error("pickle: corrupt document: a function of an unknown environment");
            return found->second;
        }
        if (kind != fragment_module) throw std::runtime_error("pickle: corrupt document: bad fragment");
        const auto id = in.varint();
        if (const auto found = fragments.find(id); found != fragments.end()) return found->second;
        auto fragment = fragment_entries(nullptr);
        fragments.emplace(id, fragment);
        fragment_globals(*fragment, depth);
        build(*fragment);
        return fragment;
    }

    Object function(std::size_t depth)
    {
        const auto id = in.varint();
        if (id) pending_functions.insert(id);
        const auto fragment = fragment_reference(depth);
        const auto index = in.varint();
        if (index >= fragment->entries.size()) throw std::runtime_error("pickle: corrupt document: bad code entry");
        auto signature = read_optional_type();
        std::vector<Object> captures;
        const auto count = in.count();
        for (std::uint64_t capture = 0; capture < count; ++capture) captures.push_back(value(depth + 1));
        Object result;
        if (fragment->ready) result = instantiate(*fragment, index, std::move(captures), signature);
        else
        {
            auto stub = make_stub(signature);
            fragment->pending.push_back({index, std::move(captures), signature, stub.target});
            result = Object{stub.callable};
        }
        if (!id) return result;
        pending_functions.erase(id);
        if (const auto stub = function_stubs.find(id); stub != function_stubs.end())
        {
            *stub->second.target = std::move(result);
            result = Object{stub->second.callable};
        }
        return register_id(id, std::move(result));
    }

    Object environment_value(std::size_t depth)
    {
        const auto id = in.varint();
        auto environment = std::make_shared<Environment>();
        register_id(id, Object{environment});
        const auto parent = value(depth + 1);
        if (const auto *scope = parent.get_if<std::shared_ptr<Environment>>(); scope && *scope)
            environment->restore_parent(*scope);
        else if (!parent.get_if<Nothing>())
            throw std::runtime_error("pickle: corrupt document: an environment's parent is not an environment");
        const auto count = in.count();
        for (std::uint64_t index = 0; index < count; ++index)
        {
            auto key = value(depth + 1);
            environment->define_local(key, value(depth + 1));
        }
        auto fragment = fragment_entries(environment);
        environment_fragments.emplace(environment.get(), fragment);
        fragment_globals(*fragment, depth);
        if (fragment->entries.empty()) fragment->ready = true;
        else build(*fragment);
        return Object{environment};
    }

    Object class_value(std::size_t depth, bool empty_record_class)
    {
        const auto id = in.varint();
        const auto shell = std::make_shared<Class>();
        auto &klass = *shell;
        klass.name = in.string();
        klass.extensible = in.byte() != 0;
        if (in.byte())
        {
            const auto count = in.count();
            // Before structural constructors, an empty field list imposed
            // no record requirement. Newly saved empty record classes carry
            // their own tag so old capability classes retain their meaning.
            if (count || empty_record_class) klass.fields.emplace();
            for (std::uint64_t index = 0; index < count; ++index)
            {
                Symbol name{in.string()};
                klass.fields->push_back({std::move(name), read_optional_type()});
            }
        }
        klass.expression = read_optional_type();
        // A required generic can refer to this class in its signature.
        // Make the reference available before reading those generics.
        const auto existing = declared_class(klass.name);
        const ClassRef result = existing ? existing : ClassRef{shell};
        register_id(id, Object{result});
        auto count = in.count();
        for (std::uint64_t index = 0; index < count; ++index)
        {
            const auto capability = value(depth + 1);
            const auto *entry = capability.get_if<ClassRef>();
            if (!entry || !*entry) throw std::runtime_error("pickle: corrupt document: a capability is not a class");
            klass.capabilities.push_back(*entry);
        }
        count = in.count();
        for (std::uint64_t index = 0; index < count; ++index)
        {
            const auto requirement = value(depth + 1);
            const auto *entry = requirement.get_if<GenericRef>();
            if (!entry || !*entry) throw std::runtime_error("pickle: corrupt document: a requirement is not a generic");
            klass.requirements.push_back(*entry);
        }
        // A program that already declares the class keeps its own methods.
        if (!existing) declare_class(result);
        count = in.count();
        for (std::uint64_t index = 0; index < count; ++index)
        {
            const auto generic = value(depth + 1);
            const auto method = value(depth + 1);
            const auto *key = generic.get_if<GenericRef>();
            const auto *callable = method.get_if<Callable>();
            if (!key || !*key || !callable) throw std::runtime_error("pickle: corrupt document: bad class method");
            if (existing) continue;
            register_method(result, *key, *callable);
        }
        return Object{result};
    }

    Object generic_value(std::size_t depth, bool linked)
    {
        const auto id = in.varint();
        auto name = in.string();
        const auto arity = in.varint();
        auto generic = std::make_shared<Generic>();
        generic->name = std::move(name);
        generic->arity = static_cast<std::size_t>(arity);
        generic->signature = read_optional_type();
        register_id(id, Object{GenericRef{generic}});
        if (linked)
        {
            auto count = in.count();
            for (std::uint64_t index = 0; index < count; ++index)
            {
                const Type name{in.string(), {}};
                auto definition = read_type();
                if (!named_type(name.name)) declare_named_type(name, definition);
            }
            count = in.count();
            for (std::uint64_t index = 0; index < count; ++index)
                if (!value(depth + 1).get_if<ClassRef>())
                    throw std::runtime_error("pickle: corrupt document: a type declaration is not a class");
        }
        const auto count = in.count();
        std::vector<TypedMethod> methods;
        for (std::uint64_t index = 0; index < count; ++index)
        {
            TypedMethod method;
            const auto width = in.count();
            for (std::uint64_t parameter = 0; parameter < width; ++parameter) method.types.push_back(read_type());
            const auto implementation = value(depth + 1);
            const auto *callable = implementation.get_if<Callable>();
            if (!callable) throw std::runtime_error("pickle: corrupt document: a method is not a function");
            method.implementation = *callable;
            methods.push_back(std::move(method));
        }
        {
            std::lock_guard lock(method_mutation_mutex());
            generic->methods = std::move(methods);
        }
        invalidate_dispatch_cache();
        return Object{GenericRef{generic}};
    }
};

std::mutex &registry_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::int64_t, std::shared_ptr<const Document>> &registry()
{
    static std::unordered_map<std::int64_t, std::shared_ptr<const Document>> documents;
    return documents;
}

std::string read_entire(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("pickle: cannot open " + path);
    std::string text{std::istreambuf_iterator<char>(file), {}};
    if (file.bad()) throw std::runtime_error("pickle: cannot read " + path);
    return text;
}

std::shared_ptr<const Document> handle_document(std::int64_t handle)
{
    const std::lock_guard lock(registry_mutex());
    const auto found = registry().find(handle);
    if (found == registry().end()) throw std::runtime_error("pickle: unknown handle " + std::to_string(handle));
    return found->second;
}
} // namespace

std::string encode(const Object &value, const Object &options)
{
    Encoder encoder(value, options);
    return encoder.finish(value);
}

Object decode(std::string_view bytes, const Object &options)
{
    const auto document = parse_document(bytes);
    Decoder decoder(document, options);
    return decoder.root();
}

void save(const Object &value, const std::string &path, const Object &options)
{
    const auto text = encode(value, options);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) throw std::runtime_error("pickle: cannot write " + path);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    file.close();
    if (!file) throw std::runtime_error("pickle: cannot write " + path);
}

Object load(const std::string &path, const Object &options) { return decode(read_entire(path), options); }

std::int64_t open(const std::string &path)
{
    static std::atomic<std::int64_t> next_handle{0};
    auto document = std::make_shared<const Document>(parse_document(read_entire(path)));
    const auto handle = ++next_handle;
    const std::lock_guard lock(registry_mutex());
    registry().emplace(handle, std::move(document));
    return handle;
}

Object describe(std::int64_t handle)
{
    const auto document = handle_document(handle);
    List sections;
    for (const auto &section : document->sections)
    {
        Record entry;
        entry.values.emplace(Symbol{"id"}, Int{static_cast<std::int64_t>(section.id)});
        entry.values.emplace(Symbol{"kind"}, Symbol{section.kind == section_tree   ? "tree"
                                                    : section.kind == section_run  ? "run"
                                                    : section.kind == section_blob ? "blob"
                                                                                   : "symbols"});
        std::string_view dtype = section.kind == section_blob ? "bytes" : "none";
        if (section.kind == section_run)
            switch (section.dtype)
            {
            case dtype_integer: dtype = "int"; break;
            case dtype_real: dtype = "real"; break;
            case dtype_boolean: dtype = "boolean"; break;
            case dtype_char: dtype = "char"; break;
            case dtype_string: dtype = "string"; break;
            }
        entry.values.emplace(Symbol{"dtype"}, Symbol{std::string(dtype)});
        entry.values.emplace(Symbol{"count"}, Int{static_cast<std::int64_t>(section.count)});
        entry.values.emplace(Symbol{"length"}, Int{static_cast<std::int64_t>(section.length)});
        if (section.has_stats)
        {
            const auto bound = [&](std::int64_t bits) {
                return section.dtype == dtype_real
                    ? Object{Real{std::bit_cast<double>(static_cast<std::uint64_t>(bits))}}
                    : Object{Int{bits}};
            };
            entry.values.emplace(Symbol{"min"}, bound(section.low));
            entry.values.emplace(Symbol{"max"}, bound(section.high));
        }
        sections.items.emplace_back(std::move(entry));
    }
    Record result;
    result.values.emplace(Symbol{"version"}, Int{format_version});
    result.values.emplace(Symbol{"size"}, Int{static_cast<std::int64_t>(document->bytes.size())});
    result.values.emplace(Symbol{"sections"}, std::move(sections));
    return result;
}

Object fetch(std::int64_t handle, std::int64_t section, const Object &options)
{
    if (section < 1) throw std::runtime_error("pickle: sections are numbered from 1");
    const auto document = handle_document(handle);
    const auto start = integer_option(options, "start", 0);
    const auto width = integer_option(options, "count", -1);
    const auto finish = width < 0 ? -1 : start + width;
    Decoder decoder(*document, options);
    return decoder.section_value(static_cast<std::uint64_t>(section), start, finish);
}

bool close(std::int64_t handle)
{
    const std::lock_guard lock(registry_mutex());
    return registry().erase(handle) != 0;
}
} // namespace owl::persist
