#include "persist.hpp"

#include "../diagnostics.hpp"

#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <unordered_set>

// A binary snapshot format for Maindo values. Containers carry an optional
// identity id so shared structure and cycles survive the round trip; run
// and blob sections hold homogeneous lists and large strings as raw bytes,
// and the footer directory describes every section so a reader can fetch or
// slice one without materializing the document. Functions pickle their
// source plus capture values: the load side rebuilds them by evaluating
// that source in an environment of the decoded captures, inside the running
// program, so the restored value is a freshly compiled closure.

namespace maindo::persist
{
namespace
{
constexpr std::string_view magic = "MDP1";
constexpr std::uint8_t format_version = 1;
constexpr std::size_t header_length = 6; // magic, version, flags
constexpr std::size_t trailer_length = 20; // footer length, checksum, magic
constexpr std::size_t max_depth = 4096;
constexpr std::size_t default_run_min = 16;
constexpr std::size_t default_blob_min = 512;

// Tags start every encoded value. A tagged container names its identity id
// first: 0 for a value written once, a fresh id on its first full write, or
// tag_backref alone when the same container appears again.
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
    tag_module = 11,
    tag_apply = 12,
    tag_type = 13,
    tag_node = 14,
    tag_node_source = 15,
    tag_closure = 16,
    tag_named = 17,
    tag_class = 18,
    tag_struct = 19,
    tag_generic = 20,
    tag_reference = 21,
    tag_backref = 22,
    tag_diagnostic = 23,
};

enum : std::uint8_t
{
    reference_shared = 0,
    reference_unique = 1,
    reference_dead_weak = 4,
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
    for (unsigned shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<char>((value >> shift) & 0xff));
}

void put_u64(std::string &out, std::uint64_t value)
{
    for (unsigned shift = 0; shift < 64; shift += 8)
        out.push_back(static_cast<char>((value >> shift) & 0xff));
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
            value |= static_cast<std::uint64_t>(part & 0x7f) << shift;
            if (!(part & 0x80)) return value;
        }
        throw std::runtime_error("pickle: malformed varint");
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
        if (cursor + count > text.size()) throw std::runtime_error("pickle: document truncated");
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
    for (const auto ch : data)
        result = (result >> 8) ^ table[(result ^ static_cast<std::uint8_t>(ch)) & 0xff];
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

bool flag_option(const Object &options, std::string_view key)
{
    const auto *entry = option(options, key);
    return entry && truth(*entry);
}

void set_field(Record &entry, std::string_view key, Object value)
{
    entry.values.insert_or_assign(Symbol{std::string(key)}, std::move(value));
}

Record placeholder(const char *kind)
{
    Record entry;
    entry.values.emplace(Symbol{"kind"}, String{kind});
    // Every placeholder carries the full schema so the type checker sees
    // one record shape regardless of which branch consumes it.
    entry.values.emplace(Symbol{"name"}, String{});
    entry.values.emplace(Symbol{"expression"}, String{});
    entry.values.emplace(Symbol{"parameters"}, List{});
    entry.values.emplace(Symbol{"captures"}, List{});
    entry.values.emplace(Symbol{"fields"}, List{});
    entry.values.emplace(Symbol{"methods"}, List{});
    entry.values.emplace(Symbol{"arity"}, Int{0});
    entry.values.emplace(Symbol{"result"}, Nothing{});
    entry.values.emplace(Symbol{"signature"}, Nothing{});
    entry.values.emplace(Symbol{"module"}, Boolean{false});
    return entry;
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
    std::unordered_map<std::uint64_t, std::size_t> index; // section id -> position

    const Section &at(std::uint64_t id) const
    {
        const auto found = index.find(id);
        if (found == index.end()) throw std::runtime_error("pickle: unknown section id");
        return sections[found->second];
    }

    std::string_view view(const Section &section) const
    {
        if (section.offset + section.length > bytes.size())
            throw std::runtime_error("pickle: document truncated");
        return std::string_view(bytes).substr(section.offset, section.length);
    }
};

std::vector<std::string> parse_symbols(std::string_view data)
{
    Scanner scan{data};
    std::vector<std::string> names;
    while (scan.more()) names.push_back(scan.string());
    return names;
}

Document parse_document(std::string_view bytes)
{
    if (bytes.size() < header_length + trailer_length)
        throw std::runtime_error("pickle: not a pickle document");
    if (!bytes.starts_with(magic)) throw std::runtime_error("pickle: not a pickle document");
    if (bytes.substr(bytes.size() - magic.size()) != magic)
        throw std::runtime_error("pickle: document is truncated");
    if (static_cast<std::uint8_t>(bytes[4]) != format_version)
        throw std::runtime_error("pickle: unsupported format version");
    const std::size_t body_end = bytes.size() - trailer_length;
    Scanner tail{bytes.substr(body_end, 16)};
    const auto footer_length = tail.u64();
    const auto recorded_crc = tail.u64();
    if (crc32(bytes.substr(0, body_end + 8)) != static_cast<std::uint32_t>(recorded_crc))
        throw std::runtime_error("pickle: checksum mismatch: document is corrupt");
    if (footer_length > body_end - header_length)
        throw std::runtime_error("pickle: bad directory");
    Scanner footer{bytes.substr(body_end - footer_length, footer_length)};
    Document document;
    document.bytes = std::string(bytes);
    const auto count = footer.varint();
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
    for (std::size_t position = 0; auto &section : document.sections)
    {
        section.offset = footer.varint();
        section.length = footer.varint();
        if (section.offset < header_length || section.offset + section.length > body_end)
            throw std::runtime_error("pickle: bad section range");
        document.index.emplace(section.id, position++);
    }
    if (document.sections.front().kind != section_tree)
        throw std::runtime_error("pickle: document is missing its tree section");
    return document;
}

// Section ids are their index plus one: the tree is 1, runs and blobs come
// next in creation order, the symbol table last.
class Encoder
{
public:
    Encoder(const Object &entry, const Object &options)
        : run_min(std::max<std::size_t>(2, static_cast<std::size_t>(
              integer_option(options, "run-min", static_cast<std::int64_t>(default_run_min))))),
          blob_min(std::max<std::size_t>(16, static_cast<std::size_t>(
              integer_option(options, "blob-min", static_cast<std::int64_t>(default_blob_min)))))
    {
        if (const auto *named = option(options, "named"))
        {
            if (const auto *list = named->get_if<List>())
                for (const auto &entry : list->items) collect_named(entry, {});
            else collect_named(*named, {});
        }
        tally(entry, 0);
    }

    std::string finish(const Object &entry)
    {
        value(entry, 0);
        std::vector<Section> parts;
        std::vector<std::string> payloads;
        payloads.push_back(std::move(tree));
        parts.push_back(Section{1, section_tree, dtype_none, 0, 0, 0});
        for (auto &section : runs)
        {
            parts.push_back(section.first);
            payloads.push_back(std::move(section.second));
        }
        for (auto &blob : blobs)
        {
            parts.push_back(Section{blob.first, section_blob, dtype_none, 0, 0, blob.second.size()});
            payloads.push_back(std::move(blob.second));
        }
        std::string symbols;
        for (const auto &name : symbol_names) put_lengthed(symbols, name);
        parts.push_back(Section{next_section, section_symbols, dtype_none, 0, 0, symbol_names.size()});
        payloads.push_back(std::move(symbols));

        std::string out{magic};
        out += static_cast<char>(format_version);
        out += '\0'; // flags
        for (std::size_t index = 0; index < parts.size(); ++index)
        {
            if (index != 0) while (out.size() % 8) out.push_back('\0');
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
    std::size_t run_min;
    std::size_t blob_min;
    std::string tree;
    std::vector<std::pair<Section, std::string>> runs;
    std::vector<std::pair<std::uint64_t, std::string>> blobs;
    std::unordered_map<std::uintptr_t, std::string> names;
    std::unordered_map<const void *, std::size_t> visits;
    std::unordered_map<const void *, std::uint64_t> ids;
    std::unordered_map<std::string, std::uint64_t> symbol_ids;
    std::vector<std::string> symbol_names;
    std::uint64_t next_id = 1;
    std::uint64_t next_section = 2; // the tree is section 1

    void collect_named(const Object &entry, const std::string &path)
    {
        if (path.empty())
        {
            const auto *record = entry.get_if<Record>();
            if (!record) throw std::runtime_error("pickle: :named must be a record of names");
            for (const auto &[key, value] : record->values)
                if (const auto *name = key.get_if<Symbol>()) collect_named(value, name->name);
            return;
        }
        if (const auto *callable = entry.get_if<Callable>())
        {
            if (callable->value) names[reinterpret_cast<std::uintptr_t>(callable->value.get())] = path;
            if (callable->native) names[reinterpret_cast<std::uintptr_t>(callable->native)] = path;
        }
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass)
            names[reinterpret_cast<std::uintptr_t>(klass->get())] = path;
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic)
            names[reinterpret_cast<std::uintptr_t>(generic->get())] = path;
        if (const auto *record = entry.get_if<Record>())
            if (record->namespace_record)
                for (const auto &[key, value] : record->values)
                    if (const auto *name = key.get_if<Symbol>()) collect_named(value, path + "." + name->name);
    }

    const std::string *named_callable(const Callable &callable) const
    {
        if (callable.value)
            if (const auto found = names.find(reinterpret_cast<std::uintptr_t>(callable.value.get()));
                found != names.end()) return &found->second;
        if (callable.native)
            if (const auto found = names.find(reinterpret_cast<std::uintptr_t>(callable.native));
                found != names.end()) return &found->second;
        return nullptr;
    }

    // True the first time a container is seen; repeats count for marking.
    bool first_visit(const void *pointer) { return ++visits[pointer] == 1; }

    void tally(const Object &entry, std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: value nests too deeply");
        if (entry.get_if<std::shared_ptr<Environment>>())
            throw std::runtime_error("pickle: environments cannot be pickled");
        if (const auto *list = entry.get_if<List>())
        {
            if (!first_visit(list)) return;
            for (const auto &item : list->items) tally(item, depth + 1);
            return;
        }
        if (const auto *record = entry.get_if<Record>())
        {
            if (record->namespace_record && resolvable_namespace(*record)) return;
            if (!first_visit(record)) return;
            for (const auto &[key, value] : record->values)
            {
                tally(key, depth + 1);
                tally(value, depth + 1);
            }
            return;
        }
        if (const auto *shared = entry.get_if<SharedRef>(); shared && shared->value)
            return tally_cell(shared->value.get(), depth);
        if (const auto *unique = entry.get_if<UniqueRef>(); unique && unique->value)
            return tally(*unique->value, depth + 1);
        if (const auto *weak = entry.get_if<WeakRef>())
        {
            if (const auto cell = weak->value.lock()) tally_cell(cell.get(), depth);
            return;
        }
        if (const auto *borrow = entry.get_if<BorrowedRef>())
            return tally(live_binding(*borrow)->value, depth + 1);
        if (const auto *callable = entry.get_if<Callable>())
            return tally_callable(*callable, depth);
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass)
        {
            if (names.contains(reinterpret_cast<std::uintptr_t>(klass->get()))) return;
            if (!first_visit(klass->get())) return;
            for (const auto &[generic, method] : (*klass)->methods) tally_callable(method, depth);
            return;
        }
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic)
        {
            if (names.contains(reinterpret_cast<std::uintptr_t>(generic->get()))) return;
            if (!first_visit(generic->get())) return;
            for (const auto &method : (*generic)->methods) tally_callable(method.implementation, depth);
            return;
        }
        if (const auto *instance = entry.get_if<Struct>())
        {
            if (!first_visit(instance)) return;
            for (const auto &[key, value] : instance->fields.values)
            {
                tally(key, depth + 1);
                tally(value, depth + 1);
            }
            return;
        }
        if (const auto *node = entry.get_if<Node>()) { first_visit(node); return; }
        if (const auto *apply = entry.get_if<Apply>())
        {
            for (const auto &argument : apply->arguments) tally(argument, depth + 1);
            return;
        }
    }

    void tally_cell(const void *cell, std::size_t depth)
    {
        if (!first_visit(cell)) return;
        // Snapshot once: the write pass reads the same published value.
        const auto value = static_cast<const SharedCell *>(cell)->snapshot();
        tally(*value, depth + 1);
    }

    void tally_callable(const Callable &callable, std::size_t depth)
    {
        if (named_callable(callable)) return;
        if (!callable.source) return; // reported by the write pass
        if (!first_visit(callable.source.get())) return;
        if (!callable.source->captures) return;
        if (const auto *items = callable.source->captures->get_if<List>())
            for (const auto &item : items->items) tally(item, depth + 1);
    }

    bool marked(const void *pointer) const
    {
        const auto found = visits.find(pointer);
        return found != visits.end() && found->second > 1;
    }

    // A namespace record saves by name: either its own pointer is named or a
    // member's qualified name identifies it. Returns nullopt when unknown.
    std::optional<std::string> namespace_name(const Record &record) const
    {
        const auto found = names.find(reinterpret_cast<std::uintptr_t>(&record));
        if (found != names.end()) return found->second;
        for (const auto &[key, member] : record.values)
        {
            const auto *symbol = key.get_if<Symbol>();
            const auto *callable = member.get_if<Callable>();
            if (!symbol || !callable) continue;
            const auto *name = named_callable(*callable);
            if (!name) continue;
            const std::string suffix = "." + symbol->name;
            if (name->size() <= suffix.size() || !name->ends_with(suffix)) continue;
            return name->substr(0, name->size() - suffix.size());
        }
        return {};
    }

    bool resolvable_namespace(const Record &record) const { return bool(namespace_name(record)); }

    // Emits the identity prefix of a container: a back-reference and nullopt
    // for a repeat visit, or the id (zero when unshared) to write inline.
    std::optional<std::uint64_t> identity(const void *pointer)
    {
        const auto written = ids.find(pointer);
        if (written != ids.end())
        {
            put_byte(tree, tag_backref);
            put_varint(tree, written->second);
            return {};
        }
        if (!marked(pointer)) return 0;
        const auto id = next_id++;
        ids[pointer] = id;
        return id;
    }

    std::uint64_t cell_identity(const void *pointer)
    {
        const auto written = ids.find(pointer);
        if (written != ids.end())
        {
            put_byte(tree, tag_backref);
            put_varint(tree, written->second);
            return SIZE_MAX;
        }
        const auto id = next_id++;
        ids[pointer] = id;
        return id;
    }

    void symbol(std::string_view name)
    {
        const auto found = symbol_ids.find(std::string(name));
        if (found != symbol_ids.end()) { put_varint(tree, found->second); return; }
        const auto id = symbol_names.size();
        symbol_ids.emplace(name, id);
        symbol_names.push_back(std::string(name));
        put_varint(tree, id);
    }

    void text(std::string_view content)
    {
        if (content.size() >= blob_min)
        {
            put_byte(tree, tag_blob);
            put_varint(tree, next_section);
            blobs.push_back({next_section, std::string(content)});
            ++next_section;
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

    void node(const Node &entry, std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: syntax nests too deeply");
        put_byte(tree, static_cast<std::uint8_t>(entry.type));
        put_lengthed(tree, entry.lexeme);
        put_u32(tree, entry.offset);
        put_byte(tree, entry.annotation ? 1 : 0);
        if (entry.annotation) type(*entry.annotation);
        put_varint(tree, entry.children.size());
        for (const auto &child : entry.children) node(child, depth + 1);
    }

    // A homogeneous list of at least run_min items becomes a raw section.
    // Returns false, leaving payloads untouched, when the items differ.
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
                if (!entry) return false;
                minimum = std::min(minimum, entry->value);
                maximum = std::max(maximum, entry->value);
                put_u64(payload, static_cast<std::uint64_t>(entry->value));
            }
            info.dtype = dtype_integer;
            info.has_stats = true; info.low = minimum; info.high = maximum;
        }
        else if (items.front().get_if<Real>())
        {
            double minimum = std::numeric_limits<double>::max();
            double maximum = std::numeric_limits<double>::lowest();
            bool finite = true;
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<Real>();
                if (!entry) return false;
                if (std::isnan(entry->value)) finite = false;
                else
                {
                    minimum = std::min(minimum, entry->value);
                    maximum = std::max(maximum, entry->value);
                }
                put_u64(payload, std::bit_cast<std::uint64_t>(entry->value));
            }
            info.dtype = dtype_real;
            if (finite) { info.has_stats = true; info.low = std::bit_cast<std::int64_t>(minimum); info.high = std::bit_cast<std::int64_t>(maximum); }
        }
        else if (items.front().get_if<Boolean>())
        {
            std::uint8_t bits = 0;
            std::size_t index = 0;
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<Boolean>();
                if (!entry) return false;
                if (entry->truthy) bits |= static_cast<std::uint8_t>(1u << (index & 7));
                if ((++index & 7) == 0) { payload.push_back(static_cast<char>(bits)); bits = 0; }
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
                if (!entry) return false;
                minimum = std::min(minimum, static_cast<std::uint32_t>(entry->value));
                maximum = std::max(maximum, static_cast<std::uint32_t>(entry->value));
                put_u32(payload, static_cast<std::uint32_t>(entry->value));
            }
            info.dtype = dtype_char;
            info.has_stats = true; info.low = minimum; info.high = maximum;
        }
        else if (items.front().get_if<String>())
        {
            std::string data;
            std::vector<std::uint32_t> offsets;
            offsets.reserve(items.size() + 1);
            offsets.push_back(0);
            for (const auto &item : items)
            {
                const auto *entry = item.get_if<String>();
                if (!entry) return false;
                data.append(entry->text);
                if (data.size() > 0xfffffffe) return false; // falls back to per-string blobs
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
        if (entry.get_if<Nothing>()) { put_byte(tree, tag_nothing); return; }
        if (const auto *flag = entry.get_if<Boolean>())
        {
            put_byte(tree, tag_boolean); put_byte(tree, flag->truthy ? 1 : 0);
            return;
        }
        if (const auto *number = entry.get_if<Int>())
        {
            put_byte(tree, tag_integer); put_zigzag(tree, number->value);
            return;
        }
        if (const auto *number = entry.get_if<Real>())
        {
            put_byte(tree, tag_real); put_u64(tree, std::bit_cast<std::uint64_t>(number->value));
            return;
        }
        if (const auto *character = entry.get_if<Char>())
        {
            put_byte(tree, tag_char); put_varint(tree, static_cast<std::uint32_t>(character->value));
            return;
        }
        if (const auto *name = entry.get_if<Symbol>())
        {
            put_byte(tree, tag_symbol); symbol(name->name);
            return;
        }
        if (const auto *string = entry.get_if<String>())
        {
            text(string->text);
            return;
        }
        if (const auto *list = entry.get_if<List>())
        {
            const auto id = identity(list);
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
            if (record->namespace_record)
            {
                const auto name = namespace_name(*record);
                if (!name)
                    throw std::runtime_error("pickle: a module namespace must be named in :named");
                put_byte(tree, tag_module);
                put_lengthed(tree, *name);
                return;
            }
            const auto id = identity(record);
            if (!id) return;
            put_byte(tree, tag_record);
            put_varint(tree, *id);
            record_pairs(*record, depth + 1);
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
            type(*type_value);
            return;
        }
        if (const auto *node_value = entry.get_if<Node>())
        {
            const auto id = identity(node_value);
            if (!id) return;
            const auto source = entry.syntax_source();
            put_byte(tree, source ? tag_node_source : tag_node);
            put_varint(tree, *id);
            if (source)
            {
                put_lengthed(tree, source->name);
                put_lengthed(tree, source->text);
            }
            node(*node_value, depth);
            return;
        }
        if (const auto *shared = entry.get_if<SharedRef>(); shared && shared->value)
        {
            const auto id = cell_identity(shared->value.get());
            if (id == SIZE_MAX) return;
            put_byte(tree, tag_reference);
            put_varint(tree, reference_shared);
            put_varint(tree, id);
            value(*shared->value->snapshot(), depth + 1);
            return;
        }
        if (const auto *unique = entry.get_if<UniqueRef>())
        {
            if (!unique->value) { put_byte(tree, tag_nothing); return; }
            put_byte(tree, tag_reference);
            put_varint(tree, reference_unique);
            put_varint(tree, 0);
            value(*unique->value, depth + 1);
            return;
        }
        if (const auto *weak = entry.get_if<WeakRef>())
        {
            const auto cell = weak->value.lock();
            if (!cell)
            {
                put_byte(tree, tag_reference);
                put_varint(tree, reference_dead_weak);
                return;
            }
            const auto id = cell_identity(cell.get());
            if (id == SIZE_MAX) return;
            put_byte(tree, tag_reference);
            put_varint(tree, reference_shared); // a restored weak reads as a shared reference
            put_varint(tree, id);
            value(*cell->snapshot(), depth + 1);
            return;
        }
        if (const auto *borrow = entry.get_if<BorrowedRef>())
            return value(live_binding(*borrow)->value, depth + 1);
        if (const auto *callable = entry.get_if<Callable>())
        {
            if (const auto *name = named_callable(*callable))
            {
                put_byte(tree, tag_named);
                put_lengthed(tree, *name);
                return;
            }
            if (!callable->source)
                throw std::runtime_error(
                    "pickle: cannot save a host function; pass its qualified name in :named");
            const auto id = identity(callable->source.get());
            if (!id) return;
            const auto &source = *callable->source;
            put_byte(tree, tag_closure);
            put_varint(tree, *id);
            put_lengthed(tree, source.expression);
            put_varint(tree, source.parameters.size());
            for (const auto &parameter : source.parameters) put_lengthed(tree, parameter);
            put_byte(tree, callable->signature ? 1 : 0);
            if (callable->signature) type(*callable->signature);
            const std::vector<Object> *captures =
                source.captures ? &as<List>(*source.captures).items : nullptr;
            put_varint(tree, captures ? captures->size() : 0);
            if (captures)
                for (const auto &item : *captures) value(item, depth + 1);
            return;
        }
        if (const auto *klass = entry.get_if<ClassRef>(); klass && *klass)
        {
            if (const auto found = names.find(reinterpret_cast<std::uintptr_t>(klass->get()));
                found != names.end())
            {
                put_byte(tree, tag_named);
                put_lengthed(tree, found->second);
                return;
            }
            const auto id = identity(klass->get());
            if (!id) return;
            put_byte(tree, tag_class);
            put_varint(tree, *id);
            put_lengthed(tree, std::string(public_nominal_name((*klass)->name)));
            put_lengthed(tree, (*klass)->name);
            return;
        }
        if (const auto *generic = entry.get_if<GenericRef>(); generic && *generic)
        {
            if (const auto found = names.find(reinterpret_cast<std::uintptr_t>(generic->get()));
                found != names.end())
            {
                put_byte(tree, tag_named);
                put_lengthed(tree, found->second);
                return;
            }
            const auto id = identity(generic->get());
            if (!id) return;
            put_byte(tree, tag_generic);
            put_varint(tree, *id);
            put_lengthed(tree, (*generic)->name);
            put_varint(tree, (*generic)->arity);
            put_byte(tree, (*generic)->signature ? 1 : 0);
            if ((*generic)->signature) type(*(*generic)->signature);
            put_varint(tree, (*generic)->methods.size());
            for (const auto &method : (*generic)->methods)
            {
                put_varint(tree, method.types.size());
                for (const auto &parameter : method.types) type(parameter);
                value(Object{method.implementation}, depth + 1);
            }
            return;
        }
        if (const auto *instance = entry.get_if<Struct>())
        {
            const auto id = identity(instance);
            if (!id) return;
            put_byte(tree, tag_struct);
            put_varint(tree, *id);
            put_lengthed(tree, std::string(public_nominal_name((*instance).klass->name)));
            put_lengthed(tree, (*instance).klass->name);
            // Fields inline: the struct's own identity covers repeat visits.
            const auto &fields = (*instance).fields;
            put_varint(tree, fields.values.size());
            for (const auto &[key, value_field] : fields.values)
            {
                value(key, depth + 1);
                value(value_field, depth + 1);
            }
            return;
        }
        if (entry.get_if<std::shared_ptr<Environment>>())
            throw std::runtime_error("pickle: environments cannot be pickled");
        throw std::runtime_error("pickle: cannot save a " + std::string(object_type(entry)));
    }

    void record_pairs(const Record &record, std::size_t depth)
    {
        put_varint(tree, record.values.size());
        for (const auto &[key, entry] : record.values)
        {
            value(key, depth + 1);
            value(entry, depth + 1);
        }
    }
};

class Decoder
{
public:
    Decoder(const Document &entry, const Object &options)
        : document(entry), in(document.view(entry.sections.front()))
    {
        for (const auto &section : entry.sections)
            if (section.kind == section_symbols) symbols = parse_symbols(entry.view(section));
        if (const auto *reconstruct = option(options, "reconstruct"))
            if (reconstruct->get_if<Callable>()) this->reconstruct = *reconstruct;
        raw = flag_option(options, "raw");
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
            const auto to = finish < 0 ? data.size() : clamp_index(finish, data.size());
            return String{std::string(data.substr(from, to - from))};
        }
        case section_symbols:
        {
            List items;
            const auto from = clamp_index(start, symbols.size());
            const auto to = finish < 0 ? symbols.size() : clamp_index(finish, symbols.size());
            for (std::size_t index = from; index < to; ++index)
                items.items.emplace_back(String{symbols[index]});
            return items;
        }
        }
        throw std::runtime_error("pickle: unknown section kind");
    }

private:
    static std::size_t clamp_index(std::int64_t index, std::uint64_t size)
    {
        if (index < 0) return 0;
        return static_cast<std::size_t>(std::min<std::uint64_t>(static_cast<std::uint64_t>(index), size));
    }

    const Document &document;
    Scanner in;
    std::vector<std::string> symbols;
    Object reconstruct;
    bool raw = false;
    std::unordered_map<std::uint64_t, Object> resolved;
    std::unordered_set<std::uint64_t> pending;

    Object restore(Object entry)
    {
        if (raw) return entry;
        if (!reconstruct.get_if<Callable>())
            throw std::runtime_error("pickle: this document holds a function, module, or class: "
                                     "decode it with a :reconstruct callable or with :raw");
        const auto *record = entry.get_if<Record>();
        const auto kind = string_bytes(record->values.at(Symbol{"kind"}));
        try
        {
            return invoke(reconstruct, {std::move(entry)});
        }
        catch (const std::exception &error)
        {
            throw std::runtime_error("pickle: cannot restore " + kind + ": " + error.what());
        }
    }

    ClassRef resolve_class(const std::string &public_name, const std::string &internal)
    {
        if (auto klass = declared_class(internal)) return klass;
        if (auto klass = declared_class(public_name)) return klass;
        if (auto klass = builtin_class(public_name)) return klass;
        return {};
    }

    Object class_placeholder(const std::string &public_name, const std::string &internal,
                             List fields)
    {
        // The class is absent from this program: declare its shape so
        // structs that name it, and any later decode, resolve it. Methods
        // come from the library that defines the class, not from data.
        std::vector<FieldSpec> entries;
        for (const auto &entry : fields.items)
            if (const auto *pair = entry.get_if<List>(); pair && pair->items.size() == 2)
                if (const auto *name = pair->items[0].get_if<Symbol>())
                    entries.push_back(FieldSpec{*name, {}});
        std::optional<std::vector<FieldSpec>> specs;
        if (!entries.empty()) specs = std::move(entries);
        auto declared = std::make_shared<const Class>(
            Class{public_name.empty() ? internal : public_name, {}, {}, std::move(specs), true});
        return declare_class(declared);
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
            for (auto index = from; index < to; ++index)
                items.items.emplace_back(Real{std::bit_cast<double>(scan.u64())});
            break;
        case dtype_boolean:
        {
            const auto bit = [&](std::int64_t index) {
                const std::size_t position = static_cast<std::size_t>(index);
                return (static_cast<std::uint8_t>(data[position >> 3]) >> (position & 7)) & 1;
            };
            for (auto index = from; index < to; ++index)
                items.items.emplace_back(Boolean{bit(index) != 0});
            break;
        }
        case dtype_char:
            scan.bytes(static_cast<std::size_t>(from) * 4);
            for (auto index = from; index < to; ++index)
                items.items.emplace_back(Char{static_cast<char32_t>(scan.u32())});
            break;
        case dtype_string:
        {
            const auto entries = static_cast<std::size_t>(section.count) + 1;
            std::vector<std::uint32_t> offsets(entries);
            for (std::size_t index = 0; index < entries; ++index) offsets[index] = scan.u32();
            const auto base = data.substr(scan.position());
            for (auto index = from; index < to; ++index)
                items.items.emplace_back(String{std::string(
                    base.substr(offsets[index], offsets[index + 1] - offsets[index]))});
            break;
        }
        default: throw std::runtime_error("pickle: section " + std::to_string(section.id) +
                                         " (kind " + std::to_string(section.kind) + ") is not a typed run");
        }
        return items;
    }

    Type read_type()
    {
        Type entry{in.string(), {}};
        const auto count = in.varint();
        if (count > (1ull << 24)) throw std::runtime_error("pickle: bad type");
        for (std::uint64_t index = 0; index < count; ++index)
            entry.subclass.push_back(read_type());
        return entry;
    }

    Node read_node(std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: syntax nests too deeply");
        const auto kind = in.byte();
        if (kind > 5) throw std::runtime_error("pickle: bad syntax kind");
        Node entry{static_cast<Node::Type>(kind), in.string(), {}, in.u32()};
        if (in.byte()) entry.annotation = std::make_shared<const Type>(read_type());
        const auto count = in.varint();
        if (count > (1ull << 28)) throw std::runtime_error("pickle: bad node");
        for (std::uint64_t index = 0; index < count; ++index)
            entry.children.push_back(read_node(depth + 1));
        return entry;
    }

    Object value(std::size_t depth)
    {
        if (depth > max_depth) throw std::runtime_error("pickle: value nests too deeply");
        std::optional<ErrorDetails> diagnostics;
        for (;;)
        {
            const auto tag = in.byte();
            if (tag == tag_diagnostic)
            {
                ErrorDetails entry{in.string(), in.string()};
                diagnostics = std::move(entry);
                continue;
            }
            auto result = payload(tag, depth);
            if (diagnostics) result.diagnostics = std::make_shared<ErrorDetails>(std::move(*diagnostics));
            return result;
        }
    }

    // Registers a materialized value under its identity id, returning it.
    Object register_id(std::uint64_t id, Object entry)
    {
        if (id) resolved[id] = entry;
        return entry;
    }

    Object backref(std::uint64_t id)
    {
        const auto found = resolved.find(id);
        if (found != resolved.end()) return found->second;
        if (pending.contains(id))
            throw std::runtime_error("pickle: a function cannot capture data that contains it");
        throw std::runtime_error("pickle: corrupt document: unknown identity id");
    }

    Object payload(std::uint8_t tag, std::size_t depth)
    {
        switch (tag)
        {
        case tag_nothing: return Nothing{};
        case tag_boolean: return Boolean{in.byte() != 0};
        case tag_integer: return Int{in.zigzag()};
        case tag_real: return Real{std::bit_cast<double>(in.u64())};
        case tag_char: return Char{static_cast<char32_t>(in.varint())};
        case tag_symbol:
        {
            const auto id = in.varint();
            if (id >= symbols.size()) throw std::runtime_error("pickle: symbol table is corrupt");
            return Symbol{symbols[id]};
        }
        case tag_string: return String{in.string()};
        case tag_blob:
            return String{std::string(document.view(document.at(in.varint())))};
        case tag_run:
        {
            const auto id = in.varint();
            const auto section_id = in.varint();
            return register_id(id, materialize(document.at(section_id), 0, -1));
        }
        case tag_list:
        {
            const auto id = in.varint();
            const auto count = in.varint();
            if (count > (1ull << 28)) throw std::runtime_error("pickle: bad list");
            List items;
            items.items.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t index = 0; index < count; ++index)
                items.items.push_back(value(depth + 1));
            return register_id(id, Object{std::move(items)});
        }
        case tag_record:
        {
            const auto id = in.varint();
            const auto count = in.varint();
            if (count > (1ull << 28)) throw std::runtime_error("pickle: bad record");
            Record entry;
            for (std::uint64_t index = 0; index < count; ++index)
            {
                auto key = value(depth + 1);
                auto mapped = value(depth + 1);
                entry.values.insert_or_assign(std::move(key), std::move(mapped));
            }
            return register_id(id, Object{std::move(entry)});
        }
        case tag_module:
        {
            auto entry = placeholder("name");
            set_field(entry, "name", String{in.string()});
            set_field(entry, "module", Boolean{true});
            return restore(Object{std::move(entry)});
        }
        case tag_apply:
        {
            Apply entry{in.string(), {}};
            const auto count = in.varint();
            if (count > (1ull << 28)) throw std::runtime_error("pickle: bad tuple");
            for (std::uint64_t index = 0; index < count; ++index)
                entry.arguments.push_back(value(depth + 1));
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
            auto source = std::make_shared<SourceText>(SourceText{in.string(), in.string()});
            return register_id(id, Object(read_node(depth), std::move(source)));
        }
        case tag_closure:
        {
            const auto id = in.varint();
            if (id) pending.insert(id);
            auto entry = placeholder("closure");
            set_field(entry, "expression", String{in.string()});
            List parameters;
            const auto count = in.varint();
            if (count > (1ull << 24)) throw std::runtime_error("pickle: bad closure");
            for (std::uint64_t index = 0; index < count; ++index)
                parameters.items.emplace_back(String{in.string()});
            set_field(entry, "parameters", std::move(parameters));
            std::optional<Type> signature;
            if (in.byte())
            {
                signature = read_type();
                set_field(entry, "signature", Object{*signature});
            }
            List captures;
            const auto values = in.varint();
            if (values > (1ull << 24)) throw std::runtime_error("pickle: bad closure");
            for (std::uint64_t index = 0; index < values; ++index)
                captures.items.push_back(value(depth + 1));
            set_field(entry, "captures", std::move(captures));
            auto result = restore(Object{std::move(entry)});
            // The original static signature survives the round trip even when
            // fresh compilation could only infer a wider type.
            if (signature)
                if (auto *callable = result.get_if<Callable>())
                {
                    callable->signature = std::move(signature);
                    result = Object{std::move(*callable)};
                }
            pending.erase(id);
            return register_id(id, std::move(result));
        }
        case tag_named:
        {
            auto entry = placeholder("name");
            set_field(entry, "name", String{in.string()});
            return restore(Object{std::move(entry)});
        }
        case tag_class:
        {
            const auto id = in.varint();
            const auto public_name = in.string();
            const auto internal = in.string();
            if (const auto klass = resolve_class(public_name, internal)) return register_id(id, Object{klass});
            return register_id(id, class_placeholder(public_name, internal, List{}));
        }
        case tag_struct:
        {
            const auto id = in.varint();
            const auto public_name = in.string();
            const auto internal = in.string();
            const auto count = in.varint();
            if (count > (1ull << 28)) throw std::runtime_error("pickle: bad struct");
            Record fields;
            for (std::uint64_t index = 0; index < count; ++index)
            {
                auto key = value(depth + 1);
                auto mapped = value(depth + 1);
                fields.values.insert_or_assign(std::move(key), std::move(mapped));
            }
            auto klass = resolve_class(public_name, internal);
            if (!klass)
            {
                List field_specs;
                for (const auto &[key, mapped] : fields.values)
                {
                    if (!key.get_if<Symbol>()) continue;
                    field_specs.items.emplace_back(List{{key, Nothing{}}});
                }
                klass = as<ClassRef>(class_placeholder(public_name, internal, std::move(field_specs)));
            }
            return register_id(id, Object{Struct{klass, std::move(fields)}});
        }
        case tag_generic:
        {
            const auto id = in.varint();
            auto entry = placeholder("generic");
            set_field(entry, "name", String{in.string()});
            set_field(entry, "arity", Int{static_cast<std::int64_t>(in.varint())});
            if (in.byte())
            {
                // Split the stored Function signature into Maindo-visible parts.
                auto signature = read_type();
                List parameters;
                for (std::size_t index = 0; index + 1 < signature.subclass.size(); ++index)
                    parameters.items.emplace_back(signature.subclass[index]);
                set_field(entry, "parameters", std::move(parameters));
                if (signature.subclass.empty()) set_field(entry, "result", Nothing{});
                else set_field(entry, "result", Object{std::move(signature.subclass.back())});
            }
            else
            {
                set_field(entry, "parameters", List{});
                set_field(entry, "result", Nothing{});
            }
            List methods;
            const auto count = in.varint();
            if (count > (1ull << 24)) throw std::runtime_error("pickle: bad generic");
            for (std::uint64_t index = 0; index < count; ++index)
            {
                const auto width = in.varint();
                if (width > (1ull << 24)) throw std::runtime_error("pickle: bad generic");
                List types;
                for (std::uint64_t entry_index = 0; entry_index < width; ++entry_index)
                    types.items.emplace_back(read_type());
                List method;
                method.items.push_back(std::move(types));
                method.items.push_back(value(depth + 1));
                methods.items.push_back(std::move(method));
            }
            set_field(entry, "methods", std::move(methods));
            return register_id(id, restore(Object{std::move(entry)}));
        }
        case tag_reference:
        {
            const auto kind = in.varint();
            if (kind == reference_dead_weak) return WeakRef{};
            const auto id = in.varint();
            if (kind == reference_unique)
            {
                auto content = value(depth + 1);
                return UniqueRef{std::make_unique<Object>(std::move(content))};
            }
            auto cell = std::make_shared<SharedCell>(Nothing{});
            Object handle{SharedRef{cell}};
            if (id)
            {
                if (resolved.contains(id)) return resolved[id];
                resolved[id] = handle;
            }
            auto content = value(depth + 1);
            cell->store(std::move(content));
            return handle;
        }
        case tag_backref: return backref(in.varint());
        }
        throw std::runtime_error("pickle: corrupt document: bad tag");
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

std::int64_t next_handle()
{
    static std::int64_t counter = 0;
    return ++counter;
}

std::shared_ptr<const Document> handle_document(std::int64_t handle)
{
    const std::lock_guard lock(registry_mutex());
    const auto found = registry().find(handle);
    if (found == registry().end()) throw std::runtime_error("pickle: unknown handle " + std::to_string(handle));
    return found->second;
}

std::string read_entire(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("pickle: cannot open " + path);
    std::string text{std::istreambuf_iterator<char>(file), {}};
    if (file.bad()) throw std::runtime_error("pickle: cannot read " + path);
    return text;
}
}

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

Object load(const std::string &path, const Object &options)
{
    const auto text = read_entire(path);
    return decode(text, options);
}

std::int64_t open(const std::string &path)
{
    auto document = std::make_shared<Document>(parse_document(read_entire(path)));
    const auto handle = next_handle();
    const std::lock_guard lock(registry_mutex());
    registry().emplace(handle, std::move(document));
    return handle;
}

Object describe(std::int64_t handle)
{
    const auto document = handle_document(handle);
    List sections;
    for (std::size_t index = 0; index < document->sections.size(); ++index)
    {
        const auto &section = document->sections[index];
        Record entry;
        entry.values.emplace(Symbol{"id"}, Int{static_cast<std::int64_t>(section.id)});
        entry.values.emplace(Symbol{"kind"}, Symbol{section.kind == section_tree ? "tree" :
            section.kind == section_run ? "run" : section.kind == section_blob ? "blob" : "symbols"});
        std::string_view dtype = "none";
        switch (section.dtype)
        {
        case dtype_integer: dtype = "int"; break;
        case dtype_real: dtype = "real"; break;
        case dtype_boolean: dtype = "boolean"; break;
        case dtype_char: dtype = "char"; break;
        case dtype_string: dtype = "string"; break;
        }
        if (section.kind != section_run) dtype = section.kind == section_blob ? "bytes" : "none";
        entry.values.emplace(Symbol{"dtype"}, Symbol{std::string(dtype)});
        entry.values.emplace(Symbol{"count"}, Int{static_cast<std::int64_t>(section.count)});
        entry.values.emplace(Symbol{"length"}, Int{static_cast<std::int64_t>(section.length)});
        if (section.has_stats)
        {
            entry.values.emplace(Symbol{"min"}, section.dtype == dtype_real ?
                Object{Real{std::bit_cast<double>(static_cast<std::uint64_t>(section.low))}} :
                Object{Int{section.low}});
            entry.values.emplace(Symbol{"max"}, section.dtype == dtype_real ?
                Object{Real{std::bit_cast<double>(static_cast<std::uint64_t>(section.high))}} :
                Object{Int{section.high}});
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
    const auto &entry = document->at(static_cast<std::uint64_t>(section));
    auto start = integer_option(options, "start", 0);
    const auto width = integer_option(options, "count", -1);
    const auto finish = width < 0 ? -1 : start + width;
    if (entry.kind == section_blob)
        start = integer_option(options, "byte-start", start);
    Decoder decoder(*document, options);
    return decoder.section_value(static_cast<std::uint64_t>(section), start, finish);
}

bool close(std::int64_t handle)
{
    const std::lock_guard lock(registry_mutex());
    return registry().erase(handle) != 0;
}
}
