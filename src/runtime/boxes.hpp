#pragma once

#include "../eval_internal.hpp"
#include "../runtime.hpp"
#include "../value_abi.hpp"

#include <deque>

namespace maindo::runtime_detail
{
struct Box
{
    Object value;
    Box *previous = nullptr;
    Box *next = nullptr;
    std::unique_ptr<maindo::Bindings> bindings;
    std::shared_ptr<BorrowedBinding> borrow{};
};
// Stable addresses for live slots, with immediate reuse of released storage.
class Boxes
{
public:
    Box *push(Object value)
    {
        auto *entry = free ? std::exchange(free, free->next) : &storage.emplace_back();
        entry->value = std::move(value);
        entry->previous = last;
        entry->next = nullptr;
        if (last) last->next = entry;
        last = entry;
        return entry;
    }

    void erase(Box *entry)
    {
        if (entry->previous) entry->previous->next = entry->next;
        if (entry->next) entry->next->previous = entry->previous;
        else last = entry->previous;
        *entry = Box{};
        entry->next = std::exchange(free, entry);
    }

    void rewind(Box *mark)
    {
        while (mark->next) erase(mark->next);
    }

private:
    std::deque<Box> storage;
    Box *last = nullptr;
    Box *free = nullptr;
};

extern thread_local Boxes *arena;

inline Box *box(Object value)
{
    return arena->push(std::move(value));
}
// Zero remains the missing-argument ABI. Slots and unwind marks have storage.
static_assert(alignof(Box) > value_abi::tag_mask);

inline bool immediate(Box *value)
{
    return reinterpret_cast<std::uintptr_t>(value) & value_abi::tag_mask;
}
Box **stack_arguments(Box *value);
Object unpack(Box *value);
Box *tagged_scalar(const Object &value);
Box *temporary(Object value);
const Object &inspect(Box *value, Object &scratch);
void clear_box_metadata(Box &entry);
Object take(Box *entry);
void assign(Box &slot, Box *value);
const Object &compiled_constant(const char *data, std::uint64_t size);
}


extern "C" void md_drop(maindo::runtime_detail::Box *value);
extern "C" maindo::runtime_detail::Box *md_copy(maindo::runtime_detail::Box *value);
extern "C" maindo::runtime_detail::Box *md_slot(maindo::runtime_detail::Box *value);
extern "C" void md_rewind(maindo::runtime_detail::Box *mark);
