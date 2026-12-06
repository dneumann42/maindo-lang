#include "state.hpp"

#include <sstream>

namespace maindo::runtime_detail
{
using namespace maindo::value_abi;

static std::uintptr_t bits(Box *value) { return reinterpret_cast<std::uintptr_t>(value); }

Box **stack_arguments(Box *value)
{
    const auto word = bits(value);
    return (word & tag_mask) == arguments_tag ? reinterpret_cast<Box **>(word & ~tag_mask) : nullptr;
}

static Box *integer_value(std::int64_t value)
{
    if (const auto word = maindo::value_abi::integer(value)) return reinterpret_cast<Box *>(word);
    return box(Int{value});
}

static Box *small_value(unsigned payload) { return reinterpret_cast<Box *>(small(payload)); }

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
    slot.value = take(value);
}
}

using namespace maindo;
using namespace maindo::runtime_detail;

namespace
{
Object decode_constant(const char *data, std::uint64_t size)
{
    std::istringstream in(std::string(data, size));
    return decode(in);
}
}

extern "C" Box *md_const(const char *data, std::uint64_t size)
{
    return box(decode_constant(data, size));
}

const Object &maindo::runtime_detail::compiled_constant(const char *data, std::uint64_t size)
{
    auto &constants = modules->constants;
    const ConstantKey key{data, size};
    if (auto found = constants.find(key); found != constants.end()) return found->second;
    return constants.try_emplace(key, decode_constant(data, size)).first->second;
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
extern "C" Box *md_copy(Box *value)
{
    if (immediate(value)) return value;
    if (auto *tagged = tagged_scalar(value->value)) return tagged;
    return box(value->value);
}
extern "C" Box *md_borrow(Box *slot)
{
    if (!slot->borrow) slot->borrow = std::make_shared<BorrowedBinding>(BorrowedBinding{slot->value});
    return box(BorrowedRef{slot->borrow, modules->weak_from_this()});
}
extern "C" Box *md_borrow_typed(Box *slot, Box *type)
{
    auto constraint = std::make_shared<const Type>(maindo::as<Type>(take(type)));
    if (!slot->borrow) slot->borrow = std::make_shared<BorrowedBinding>(BorrowedBinding{slot->value});
    return box(BorrowedRef{slot->borrow, modules->weak_from_this(), std::this_thread::get_id(), std::move(constraint)});
}
extern "C" Box *md_move(Box *value)
{
    return temporary(maindo::move_from(value->value));
}
extern "C" void md_assign(Box *slot, Box *value) { assign(*slot, value); }
extern "C" bool md_truth(Box *value)
{
    if (immediate(value)) return bits(value) != small(0) && bits(value) != small(1);
    return maindo::truth(take(value));
}
void *md_box(Object &&value) { return box(std::move(value)); }
Object md_take(void *value) { return take(static_cast<Box *>(value)); }
