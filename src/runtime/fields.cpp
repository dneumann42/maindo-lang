#include "boxes.hpp"
#include "../primitives.hpp"

#include <optional>
#include <span>

using namespace maindo;
using namespace maindo::runtime_detail;

extern "C" Box *md_primitive(std::uint32_t opcode, Box *first, Box *second, Box *third);

namespace
{
const Record *record_fields(const Object &value)
{
    if (const auto *instance = value.get_if<Struct>()) return &instance->fields;
    return value.get_if<Record>();
}

bool reference_value(const Object &value)
{
    return value.get_if<BorrowedRef>() || value.get_if<SharedRef>() ||
           value.get_if<UniqueRef>() || value.get_if<WeakRef>();
}

void check_reference_replacement(const Object &target, const Object &value)
{
    if (!target.get_if<Nothing>() && !reference_value(target))
        throw std::runtime_error("reference replacement requires a reference slot");
    if (!value.get_if<Nothing>() && !reference_value(value))
        throw std::runtime_error("reference replacement requires a reference or nothing");
}

enum class FieldAssignment : std::uint64_t { Replace, Set, Rebind };

bool write_reference(Object &target, Object &value)
{
    if (target.get_if<BorrowedRef>() || target.get_if<SharedRef>() || target.get_if<UniqueRef>())
        maindo::write_reference(target, std::move(value));
    else if (target.get_if<WeakRef>())
        throw std::runtime_error("lock a weak reference before assigning through it");
    else return false;
    return true;
}

// Return the updated record, or no record for a write through a
// reference. A reference write can replace the binding containing target.
// Do not access the original path after that write.
std::optional<Object> update_field(const Object &target, std::span<const Object> path, Object value,
                                   FieldAssignment mode)
{
    const auto *instance = target.get_if<Struct>();
    const auto *record = record_fields(target);
    if (!record || record->namespace_record)
        throw std::runtime_error("field assignment requires a record");
    const auto &key = path.front();
    const auto &name = maindo::as<Symbol>(key).name;
    if (path.size() > 1)
    {
        const auto nested = record->values.find(key);
        if (nested == record->values.end())
            throw std::runtime_error("record key not found: " + name);
        auto inner = update_field(nested->second, path.subspan(1), std::move(value), mode);
        if (!inner) return std::nullopt;
        value = std::move(*inner);
    }
    else if (mode != FieldAssignment::Replace)
    {
        if (const auto found = record->values.find(key); found != record->values.end())
        {
            auto field = found->second;
            if (mode == FieldAssignment::Rebind) check_reference_replacement(field, value);
            else if (write_reference(field, value)) return std::nullopt;
        }
        else if (mode == FieldAssignment::Rebind)
            throw std::runtime_error("record key not found: " + name);
    }
    if (instance && instance->klass->fields && !maindo::declares_field(*instance->klass, key))
        throw std::runtime_error("undeclared field in class " + instance->klass->name + ": " + name);
    // Records are copyable values, so like `record [...]` they reject a live
    // unique reference. Copying throws "unique reference must be moved".
    (void)Object(value);

    auto updated = *record;
    updated.values.insert_or_assign(key, std::move(value));
    if (instance) return Struct{instance->klass, std::move(updated)};
    return updated;
}

}

// Native integer call sites cache generic resolutions until the dispatch
// generation changes. Replacing a generic value invalidates those resolutions.
static void forget_generic(const Box &slot)
{
    if (slot.value.get_if<GenericRef>()) invalidate_dispatch_cache();
}

extern "C" void md_set(Box *slot, Box *value)
{
    auto next = take(value);
    if (write_reference(slot->value, next)) return;
    forget_generic(*slot);
    slot->value = std::move(next);
}
extern "C" void md_rebind(Box *slot, Box *value)
{
    auto next = take(value);
    check_reference_replacement(slot->value, next);
    forget_generic(*slot);
    slot->value = std::move(next);
}

extern "C" void md_set_field(Box *slot, Box *path, Box *value, std::uint64_t mode)
{
    auto keys = take(path);
    const auto &fields = maindo::as<List>(keys).items;
    if (const auto *ref = slot->value.get_if<BorrowedRef>())
    {
        auto binding = maindo::live_binding(*ref);
        auto updated = update_field(binding->value, fields, take(value), static_cast<FieldAssignment>(mode));
        if (!updated) return;
        maindo::check_borrow_write(slot->value, *updated);
        binding->value = std::move(*updated);
        return;
    }
    auto updated = update_field(slot->value, fields, take(value), static_cast<FieldAssignment>(mode));
    if (updated) slot->value = std::move(*updated);
}
extern "C" Box *md_member(Box *receiver, const char *key, std::uint64_t length)
{
    const std::string_view field(key, length);
    if (!immediate(receiver))
    {
        if (const auto *record = record_fields(receiver->value))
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
extern "C" Box *md_member_slot(Box *slot, const char *key, std::uint64_t length)
{
    if (immediate(slot)) return md_member(slot, key, length);
    const auto *record = record_fields(slot->value);
    if (!record) return md_member(md_copy(slot), key, length);

    const auto found = record->values.find(std::string_view(key, length));
    if (found == record->values.end()) throw std::out_of_range("record key not found");
    if (auto *tagged = tagged_scalar(found->second)) return tagged;
    return box(found->second);
}
extern "C" Box *md_read_ref(Box *ref)
{
    Object scratch;
    return temporary(maindo::read_reference(inspect(ref, scratch)));
}
extern "C" void md_write_ref(Box *ref, Box *value)
{
    Object scratch;
    maindo::write_reference(inspect(ref, scratch), take(value));
}
