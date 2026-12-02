#include "state.hpp"
#include "../primitives.hpp"

#include <deque>
#include <mutex>

using namespace maindo;
using namespace maindo::runtime_detail;

extern "C" Box *md_builtin(const char *name, Box *args)
{
    auto value = take(args);
    return box(maindo::builtin(name, std::move(value.edit_list())));
}
extern "C" Box *md_primitive(std::uint32_t opcode, Box *first, Box *second, Box *third)
{
    // Generated operands are owned temporaries. Return the result in the
    // first operand's box and release all other boxes on both exit paths.
    struct Operands
    {
        std::array<Box *, 3> boxes;
        ~Operands()
        {
            for (auto *operand : boxes)
                if (operand) md_drop(operand);
        }
    } operands{{first, second, third}};

    std::array<std::optional<Object>, 3> scratch;
    std::array<Object *, 3> arguments;
    std::size_t count = 0;
    for (auto *operand : operands.boxes)
        if (operand)
        {
            if (immediate(operand))
            {
                arguments[count] = &scratch[count].emplace(unpack(operand));
            }
            else
            {
                clear_box_metadata(*operand);
                arguments[count] = &operand->value;
            }
            ++count;
        }
    auto result = maindo::execute_primitive(opcode, std::span(arguments).first(count));
    if (auto *tagged = tagged_scalar(result)) return tagged;
    if (!first || immediate(first)) return box(std::move(result));
    first->value = std::move(result);
    operands.boxes.front() = nullptr;
    return first;
}
extern "C" Box *md_closure(NativeProcedure procedure, Box *captures, Box *signature, Box *source,
                           void *native_int)
{
    auto type = maindo::as<Type>(take(signature));
    auto captured = captures ? std::make_shared<Object>(take(captures)) : nullptr;
    auto source_parts = take(source);
    const auto &parts = maindo::as<List>(source_parts).items;
    auto metadata = std::make_shared<CallableSource>();
    metadata->expression = maindo::as<String>(parts.front()).text;
    metadata->captures = captured;
    for (std::size_t i = 1; i < parts.size(); ++i)
        metadata->parameters.push_back(maindo::as<String>(parts[i]).text);
    return box(Callable{std::make_shared<const std::function<Object(std::vector<Object>)>>(
        // Procedure addresses from eval remain live for as long as any closure uses them.
        [procedure, captured, code = modules->code,
         program = modules->weak_from_this()](std::vector<Object> args)
        {
            const auto call = [&] {
                return take(static_cast<Box *>(procedure(box(List{std::move(args)}),
                                                         captured ? box(*captured) : nullptr)));
            };
            // Reinstall a live program before accessing its module slots.
            // A detached closure can still run in the caller's active program.
            const auto state = program.lock();
            if (!state && (!modules || !arena))
                throw std::runtime_error("function called after its program ended");
            ExecutionLock execution(state ? state.get() : modules);
            if (!state || (modules == state.get() && arena)) return call();
            Boxes values;
            Installed installed(state.get(), &values);
            return call();
        }), std::move(type), std::move(metadata), captured ? nullptr : procedure,
        modules->weak_from_this(), captured ? nullptr : native_int});
}
namespace
{
Box *invoke_boxed(const Callable &callable, Box *args)
{
    if (callable.native && can_call_native(callable.program))
        return static_cast<Box *>(callable.native(args, nullptr));
    auto values = take(args);
    return box((*callable.value)(std::move(values.edit_list())));
}

Box *invoke_dispatch(Box *callable, Box *args, const GenericRef &generic)
{
    auto target = [&] {
        try { return maindo::prepare_dispatch(generic, args->value.get_if<List>()->items); }
        catch (...) { md_drop(args); md_drop(callable); throw; }
    }();
    md_drop(callable);
    return invoke_boxed(target.implementation, args);
}
}

namespace
{
// A call site's memory of the method its generic last selected for arguments
// of one scalar shape. Any change that could alter that choice bumps the
// dispatch generation, which retires the cell until its next refill.
struct ResolutionCell
{
    std::uint64_t generation = 0;
    std::weak_ptr<const Generic> generic;
    std::uint32_t shape = 0;
    NativeProcedure target = nullptr;
    void *int_target = nullptr;
};

std::uint32_t argument_shape(Box *const *args, std::uint64_t count)
{
    if (count > max_scalar_shape_arguments) return 0;
    std::uint32_t shape = 1;
    for (std::uint64_t i = 0; i < count; ++i)
    {
        const auto word = reinterpret_cast<std::uintptr_t>(args[i]);
        std::optional<unsigned> kind;
        if ((word & value_abi::tag_mask) == value_abi::integer_tag) kind = 0;
        else if (immediate(args[i])) kind = scalar_kind(unpack(args[i]));
        else kind = scalar_kind(args[i]->value);
        if (!kind) return 0;
        shape = add_scalar_kind(shape, *kind);
    }
    return shape;
}

bool same_generic(const std::weak_ptr<const Generic> &cached, const GenericRef &generic)
{
    return !cached.owner_before(generic) && !generic.owner_before(cached);
}

NativeProcedure refill(ResolutionCell &cell, const GenericRef &generic, Box *const *args,
                       std::uint64_t count, std::uint32_t shape)
{
    std::vector<Object> values;
    values.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i)
        values.push_back(immediate(args[i]) ? unpack(args[i]) : args[i]->value);
    const auto generation = current_dispatch_generation();
    // Errors such as an ambiguous or missing method surface on the
    // regular path, which reports them with the call's own arguments.
    auto target = [&]() -> std::optional<DispatchTarget> {
        try { return prepare_dispatch(generic, values); }
        catch (const std::exception &) { return std::nullopt; }
    }();
    // A null target remembers that this shape takes the regular path.
    const bool direct = target && target->implementation.native &&
                        can_call_native(target->implementation.program);
    cell = {generation, generic, shape, direct ? target->implementation.native : nullptr,
            direct ? target->implementation.native_int : nullptr};
    return cell.target;
}

ResolutionCell &cell_at(ResolutionCell **slot)
{
    if (!*slot)
    {
        // Cells outlive every image that refers to them, as retained code does.
        static std::mutex mutex;
        static std::deque<ResolutionCell> cells;
        const std::lock_guard lock(mutex);
        if (!*slot) *slot = &cells.emplace_back();
    }
    return **slot;
}

bool current(const ResolutionCell &cell, const GenericRef &generic, std::uint32_t shape)
{
    return cell.shape == shape && cell.generation == current_dispatch_generation() &&
           same_generic(cell.generic, generic);
}
}

// The native method a generic call can run directly, or null when the call
// must take md_invoke. *slot caches the call site's cell for its image.
extern "C" NativeProcedure md_resolution_target(ResolutionCell **slot, Box *callable, Box *const *args,
                                                std::uint64_t count)
{
    const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>();
    if (!generic || count != (*generic)->arity) return nullptr;
    const auto shape = argument_shape(args, count);
    if (!shape) return nullptr;
    auto &cell = cell_at(slot);
    if (current(cell, *generic, shape)) return cell.target;
    return refill(cell, *generic, args, count, shape);
}

// Whether a native integer region may call the generic in module slot name
// with count Int arguments, storing the method's unboxed entry in *target.
// A region checks this once on entry: nothing it runs can change methods.
extern "C" bool md_resolution_int_ready(ResolutionCell **slot, const char *space, const char *name,
                                        std::uint64_t count, void **target)
{
    // An uninitialized module is left to the boxed path, which initializes it.
    if (!modules->initialized_fast.contains(space) && !modules->initialized.contains(space)) return false;
    auto &cache = modules->globals_fast;
    auto found = cache.find(name);
    if (found == cache.end())
    {
        const auto global = modules->slots.find(name);
        if (global == modules->slots.end()) return false;
        found = cache.emplace(name, &global->second).first;
    }
    const auto *generic = found->second->value.get_if<GenericRef>();
    if (!generic || count != (*generic)->arity) return false;
    std::uint32_t shape = 1;
    for (std::uint64_t i = 0; i < count; ++i) shape = add_scalar_kind(shape, *scalar_kind(Int{0}));
    auto &cell = cell_at(slot);
    if (!current(cell, *generic, shape))
    {
        std::vector<Box *> samples(count, reinterpret_cast<Box *>(value_abi::integer(0)));
        refill(cell, *generic, samples.data(), count, shape);
    }
    *target = cell.int_target;
    return cell.int_target;
}

extern "C" Box *md_invoke(Box *callable, Box *args)
{
    if (const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>())
        return invoke_dispatch(callable, args, *generic);
    auto function = take(callable);
    if (const auto *target = function.get_if<Callable>())
        return invoke_boxed(*target, args);
    auto values = take(args);
    return box(maindo::invoke(function, std::move(values.edit_list())));
}

