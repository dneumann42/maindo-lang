#include "state.hpp"
#include "../classes/detail.hpp"
#include "../primitives.hpp"

#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <sstream>

using namespace owl;
using namespace owl::runtime_detail;

extern "C" Box *md_builtin(const char *name, Box *args)
{
    auto value = take(args);
    return box(owl::builtin(name, std::move(value.edit_list())));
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
    auto result = owl::execute_primitive(opcode, std::span(arguments).first(count));
    if (auto *tagged = tagged_scalar(result)) return tagged;
    if (!first || immediate(first)) return box(std::move(result));
    first->value = std::move(result);
    operands.boxes.front() = nullptr;
    return first;
}
std::shared_ptr<const CallableCode> owl::decode_callable_code(std::string_view bytes)
{
    std::istringstream in{std::string(bytes)};
    const auto metadata = decode(in);
    const auto &parts = owl::as<List>(metadata).items;
    auto code = std::make_shared<CallableCode>();
    code->expression = owl::as<String>(parts.at(0)).text;
    for (const auto &parameter : owl::as<List>(parts.at(1)).items)
        code->parameters.push_back(owl::as<String>(parameter).text);
    code->module = owl::as<String>(parts.at(2)).text;
    code->name = owl::as<String>(parts.at(3)).text;
    for (const auto &entry : owl::as<List>(parts.at(4)).items)
    {
        const auto &fields = owl::as<List>(entry).items;
        const auto *kind = fields.at(1).get_if<Int>();
        if (!kind) throw std::runtime_error("bad function metadata");
        code->globals.push_back({owl::as<String>(fields.at(0)).text, static_cast<CallableGlobal::Kind>(kind->value),
                                 owl::as<String>(fields.at(2)).text, owl::as<String>(fields.at(3)).text});
    }
    return code;
}

extern "C" void md_register_module_code(const char *key, std::uint64_t key_length, const char *table,
                                        std::uint64_t length)
{
    const auto entry = modules->module_code.insert_or_assign(std::string(key, key_length),
                                                            std::string(table, length)).first;
    modules->module_functions.erase(entry->first);
}

std::shared_ptr<const CallableCode> owl::module_function_code(std::string_view module, std::string_view name)
{
    if (!modules) return nullptr;
    auto decoded = modules->module_functions.find(module);
    if (decoded == modules->module_functions.end())
    {
        const auto table = modules->module_code.find(module);
        if (table == modules->module_code.end()) return nullptr;
        std::istringstream in{table->second};
        std::map<std::string, std::shared_ptr<const CallableCode>, std::less<>> functions;
        for (const auto metadata = decode(in); const auto &entry : owl::as<List>(metadata).items)
        {
            const auto &fields = owl::as<List>(entry).items;
            functions.emplace(owl::as<String>(fields.at(0)).text,
                              decode_callable_code(owl::as<String>(fields.at(1)).text));
        }
        decoded = modules->module_functions.emplace(std::string(module), std::move(functions)).first;
    }
    const auto found = decoded->second.find(name);
    return found == decoded->second.end() ? nullptr : found->second;
}

extern "C" Box *md_closure(NativeProcedure procedure, Box *captures, Box *signature, const char *metadata,
                           std::uint64_t metadata_length, void *native_int, std::uint64_t environment)
{
    pin_running_image();
    auto type = owl::as<Type>(take(signature));
    auto captured = captures ? std::make_shared<Object>(take(captures)) : nullptr;
    auto &code = modules->callable_code[ConstantKey{metadata, metadata_length}];
    if (!code) code = decode_callable_code(std::string_view(metadata, metadata_length));
    auto source = std::make_shared<CallableSource>();
    source->code = code;
    source->captures = captured;
    if (environment) source->environment = defining_environment(environment);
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
            if (!state) forget_released_addresses(*modules);
            if (!state || (modules == state.get() && arena)) return call();
            Boxes values;
            Installed installed(state.get(), &values);
            return call();
        }), std::move(type), std::move(source), captured ? nullptr : procedure,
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
        try { return owl::prepare_dispatch(generic, args->value.get_if<List>()->items); }
        catch (...) { md_drop(args); md_drop(callable); throw; }
    }();
    md_drop(callable);
    return invoke_boxed(target.implementation, args);
}
}

namespace
{
// Cached method resolution for one scalar argument shape at a generic
// call site. A change that could affect dispatch increments the generation
// and invalidates the cached target.
//
// Executable code, shared command images, and the base library can run
// in several programs on different threads. The cell uses a seqlock.
// Readers fall back to regular dispatch during a refill. Concurrent
// refills skip updating a cell that already has a writer.
struct ResolutionCell
{
    std::atomic<std::uint32_t> sequence{0};
    std::atomic<std::uint64_t> generation{0};
    std::atomic<std::uint64_t> generic{0};
    std::atomic<const ModuleState *> program{nullptr};
    std::atomic<std::uint32_t> shape{0};
    std::atomic<NativeProcedure> target{nullptr};
    std::atomic<void *> int_target{nullptr};
    // Class identities behind a class-shaped entry; unused for scalar shapes.
    std::array<std::atomic<const Class *>, max_scalar_shape_arguments> classes{};
};

struct Resolution
{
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

// The shape of an argument tuple by runtime class: scalar arguments keep
// their kind, everything else contributes its class pointer. Call sites may
// cache a resolution under this shape only when the generic's method choice
// is class-stable, that is, no type check looks inside a value.
std::uint32_t class_argument_shape(Box *const *args, std::uint64_t count,
                                   std::array<const Class *, max_scalar_shape_arguments> &classes)
{
    if (count > max_scalar_shape_arguments) return 0;
    std::uint32_t shape = 1;
    classes.fill(nullptr);
    for (std::uint64_t i = 0; i < count; ++i)
    {
        if (immediate(args[i]) || (reinterpret_cast<std::uintptr_t>(args[i]) & value_abi::tag_mask) ==
                                      value_abi::integer_tag)
        {
            const auto kind = (reinterpret_cast<std::uintptr_t>(args[i]) & value_abi::tag_mask) ==
                    value_abi::integer_tag
                ? std::optional{0u} : scalar_kind(unpack(args[i]));
            if (kind) shape = add_scalar_kind(shape, *kind);
            else shape = add_scalar_kind(shape, 7), classes[i] = class_of(unpack(args[i])).get();
            continue;
        }
        if (const auto kind = scalar_kind(args[i]->value))
        {
            shape = add_scalar_kind(shape, *kind);
            continue;
        }
        if (args[i]->value.get_if<Record>()) return 0;  // Record membership inspects the fields.
        shape = add_scalar_kind(shape, 7);
        classes[i] = class_of(args[i]->value).get();
    }
    return shape;
}

Resolution refill(ResolutionCell &cell, const GenericRef &generic, Box *const *args,
                  std::uint64_t count, std::uint32_t shape, bool cacheable = true,
                  const std::array<const Class *, max_scalar_shape_arguments> &classes = {})
{
    std::vector<Object> values;
    values.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i)
        values.push_back(immediate(args[i]) ? unpack(args[i]) : args[i]->value);
    const auto generation = current_dispatch_generation();
    // The regular dispatch path reports ambiguous or missing methods with
    // the original call arguments.
    auto target = [&]() -> std::optional<DispatchTarget> {
        try { return prepare_dispatch(generic, values); }
        catch (const std::exception &) { return std::nullopt; }
    }();
    // A cached null target routes this argument shape through regular dispatch.
    const bool direct = cacheable && target && target->implementation.native &&
                        can_call_native(target->implementation.program);
    const Resolution resolution{direct ? target->implementation.native : nullptr,
                                direct ? target->implementation.native_int : nullptr};
    auto sequence = cell.sequence.load(std::memory_order_relaxed);
    if (sequence & 1 || !cell.sequence.compare_exchange_strong(sequence, sequence + 1, std::memory_order_relaxed))
        return resolution;
    std::atomic_thread_fence(std::memory_order_release);
    cell.generation.store(generation, std::memory_order_relaxed);
    cell.generic.store(generic->identity, std::memory_order_relaxed);
    cell.program.store(modules, std::memory_order_relaxed);
    cell.shape.store(shape, std::memory_order_relaxed);
    cell.target.store(resolution.target, std::memory_order_relaxed);
    cell.int_target.store(resolution.int_target, std::memory_order_relaxed);
    for (std::size_t i = 0; i < max_scalar_shape_arguments; ++i)
        cell.classes[i].store(classes[i], std::memory_order_relaxed);
    cell.sequence.store(sequence + 2, std::memory_order_release);
    return resolution;
}

ResolutionCell &cell_at(ResolutionCell **slot)
{
    const std::atomic_ref<ResolutionCell *> published(*slot);
    if (auto *cell = published.load(std::memory_order_acquire)) return *cell;
    // Cells outlive every image that refers to them, as retained code does.
    static std::mutex mutex;
    static std::deque<ResolutionCell> cells;
    const std::lock_guard lock(mutex);
    auto *cell = published.load(std::memory_order_relaxed);
    if (!cell)
    {
        cell = &cells.emplace_back();
        published.store(cell, std::memory_order_release);
    }
    return *cell;
}

// The cell's choice when it still applies to this call.
std::optional<Resolution> current(const ResolutionCell &cell, const GenericRef &generic, std::uint32_t shape,
                                  const std::array<const Class *, max_scalar_shape_arguments> &classes = {})
{
    const auto sequence = cell.sequence.load(std::memory_order_acquire);
    if (sequence & 1) return std::nullopt;
    bool same = cell.shape.load(std::memory_order_relaxed) == shape &&
                cell.generic.load(std::memory_order_relaxed) == generic->identity &&
                cell.program.load(std::memory_order_relaxed) == modules &&
                cell.generation.load(std::memory_order_relaxed) == current_dispatch_generation();
    if (same)
        for (std::size_t i = 0; i < classes.size(); ++i)
            if (cell.classes[i].load(std::memory_order_relaxed) != classes[i])
            {
                same = false;
                break;
            }
    const Resolution resolution{cell.target.load(std::memory_order_relaxed),
                                cell.int_target.load(std::memory_order_relaxed)};
    std::atomic_thread_fence(std::memory_order_acquire);
    if (!same || cell.sequence.load(std::memory_order_relaxed) != sequence) return std::nullopt;
    return resolution;
}
}

// The native method a generic call can run directly, or null when the call
// must take md_invoke. *slot caches the call site's cell for its image.
extern "C" NativeProcedure md_resolution_target(ResolutionCell **slot, Box *callable, Box *const *args,
                                                std::uint64_t count)
{
    const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>();
    if (!generic || count != (*generic)->arity) return nullptr;
    auto &cell = cell_at(slot);
    std::array<const Class *, max_scalar_shape_arguments> classes{};
    auto shape = argument_shape(args, count);
    if (!shape)
    {
        // Reference arguments: fall back to the class identities, and only
        // when the generic's checks cannot look inside a value.
        if (!class_detail::generic_class_stable(*generic)) return nullptr;
        shape = class_argument_shape(args, count, classes);
        if (!shape) return nullptr;
    }
    if (const auto cached = current(cell, *generic, shape, classes)) return cached->target;
    return refill(cell, *generic, args, count, shape, true, classes).target;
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
    auto resolution = current(cell, *generic, shape);
    if (!resolution)
    {
        std::vector<Box *> samples(count, reinterpret_cast<Box *>(value_abi::integer(0)));
        resolution = refill(cell, *generic, samples.data(), count, shape);
    }
    // The method's entry checks its own operators and sites, so a region
    // reaching it through this site runs only code valid right now.
    *target = resolution->int_target ? reinterpret_cast<void *(*)()>(resolution->int_target)() : nullptr;
    return *target;
}

namespace
{
struct IntegerCheck
{
    std::uint64_t *checked;
    std::uint64_t generation;
};
thread_local std::vector<IntegerCheck> integer_checks;
// The outermost check that an inner one assumed valid to break a cycle.
thread_local std::size_t assumed_check = SIZE_MAX;
}

// Whether a native method's entry checks can be skipped: they passed in the
// current dispatch generation, or they are already running on this thread
// further up, which then decides for both.
extern "C" bool md_native_int_check_begin(std::uint64_t *checked)
{
    const auto generation = current_dispatch_generation();
    if (std::atomic_ref(*checked).load(std::memory_order_acquire) == generation) return true;
    for (std::size_t i = 0; i < integer_checks.size(); ++i)
        if (integer_checks[i].checked == checked)
        {
            assumed_check = std::min(assumed_check, i);
            return true;
        }
    integer_checks.push_back({checked, generation});
    return false;
}

// Records the result of the checks md_native_int_check_begin started.
// Skip caching results that depend on an unfinished outer check.
extern "C" bool md_native_int_check_end(std::uint64_t *checked, bool valid)
{
    const auto generation = integer_checks.back().generation;
    integer_checks.pop_back();
    if (assumed_check < integer_checks.size()) return valid;
    assumed_check = SIZE_MAX;
    if (valid) std::atomic_ref(*checked).store(generation, std::memory_order_release);
    return valid;
}

extern "C" Box *md_invoke(Box *callable, Box *args)
{
    if (const auto *generic = immediate(callable) ? nullptr : callable->value.get_if<GenericRef>())
        return invoke_dispatch(callable, args, *generic);
    auto function = take(callable);
    if (const auto *target = function.get_if<Callable>())
        return invoke_boxed(*target, args);
    auto values = take(args);
    return box(owl::invoke(function, std::move(values.edit_list())));
}

// A call that names arguments. Only a fun or lambda binds them; any other
// callable would receive the private markers as values.
extern "C" Box *md_invoke_named(Box *callable, Box *args)
{
    const auto *function = immediate(callable) ? nullptr : callable->value.get_if<Callable>();
    if (!function || !function->source)
    {
        md_drop(args);
        md_drop(callable);
        throw std::runtime_error("only a function defined with fun or lambda takes named arguments");
    }
    return md_invoke(callable, args);
}

