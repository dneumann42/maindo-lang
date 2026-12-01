#include "state.hpp"
#include "../primitives.hpp"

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
extern "C" Box *md_closure(NativeProcedure procedure, Box *captures, Box *signature, Box *source)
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
        modules->weak_from_this()});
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

Box *invoke_dispatch(Box *callable, Box *args, const GenericRef &generic, NativeProcedure candidate)
{
    auto target = [&] {
        try { return maindo::prepare_dispatch(generic, args->value.get_if<List>()->items, candidate); }
        catch (...) { md_drop(args); md_drop(callable); throw; }
    }();
    if (target.direct) return nullptr;
    md_drop(callable);
    return invoke_boxed(target.implementation, args);
}
}

extern "C" Box *md_invoke(Box *callable, Box *args)
{
    if (const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>())
        return invoke_dispatch(callable, args, *generic, nullptr);
    auto function = take(callable);
    if (const auto *target = function.get_if<Callable>())
        return invoke_boxed(*target, args);
    auto values = take(args);
    return box(maindo::invoke(function, std::move(values.edit_list())));
}

// A null result hands the original arguments to the direct IR call.
extern "C" Box *md_dispatch_prepare(Box *callable, Box *args, NativeProcedure candidate)
{
    if (const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>())
        return invoke_dispatch(callable, args, *generic, candidate);
    return md_invoke(callable, args);
}

extern "C" Box *md_dispatch_finish(Box *callable, Box *result)
{
    md_drop(callable);
    return result;
}
