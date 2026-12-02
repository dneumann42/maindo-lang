#include "lowering.hpp"
#include "../value_abi.hpp"

namespace maindo::lowering_detail
{
bool Lowering::integer_definition(const Definition &definition)
{
    const auto &result = definition.body->annotation;
    return (!result || exact_int(result) || *result == Type{"Number", {}}) &&
           std::ranges::all_of(definition.parameters, [](const Parameter &parameter) {
               return parameter.annotation && !parameter.fallback &&
                   (exact_int(parameter.annotation) || *parameter.annotation == Type{"Number", {}});
           });
}

bool Lowering::integer_signature(const Entry *entry)
{
    return entry && entry->function && integer_definition(*entry->definition);
}

std::optional<IntPlan> Lowering::plan_integer_function(const Scope &scope, const Definition &definition,
                                                       const IntPlan::Names &parameters, const Entry *self,
                                                       bool settled)
{
    // A redefinition replaces a live function's cell, so native code may
    // call directly only into the function itself.
    const auto resolve_call = [&](std::string_view name, std::size_t arity) -> const Function * {
        const auto *callee = resolve(scope, name);
        const bool callable = native_call_name(name) && integer_signature(callee) &&
            callee->space == scope.space && (!live(*callee) || callee == self) &&
            callee->definition->parameters.size() == arity;
        return callable && (!settled || integer_functions.contains(callee->function)) ? callee->function : nullptr;
    };
    const auto available = [&](std::string_view name, IntegerBinding binding) {
        const auto *target = resolve(scope, name);
        if (binding == IntegerBinding::Primitive) return !target;
        return core && target && target == own(*core, name);
    };
    // The method a generic selects is only known at run time, so the call
    // goes through a site that the region's entry check fills.
    const auto resolve_generic = [&](std::string_view name, std::size_t arity) -> std::optional<unsigned> {
        const auto *target = resolve(scope, name);
        if (!native_call_name(name) || !target || !generic_entry(*target) || arity == 0 ||
            arity > max_scalar_shape_arguments)
            return std::nullopt;
        for (unsigned i = 0; i < integer_sites.size(); ++i)
            if (integer_sites[i].generic == target && integer_sites[i].arity == arity) return i;
        integer_sites.push_back({target, arity});
        return static_cast<unsigned>(integer_sites.size() - 1);
    };
    auto plan = IntPlan::analyze(*definition.body, parameters, resolve_call, available, resolve_generic);
    if (plan && settled)
        for (const auto &[node, callee] : plan->calls)
        {
            const auto &called = integer_functions.at(callee).plan;
            plan->operators |= called.operators;
            plan->sites.insert(called.sites.begin(), called.sites.end());
        }
    return plan;
}

void Lowering::plan_integer_method(const Scope &scope, const Definition &definition, const Function &function)
{
    if (!integer_definition(definition)) return;
    IntPlan::Names parameters;
    for (const auto &parameter : definition.parameters) parameters.push_back(parameter.name);
    if (auto plan = plan_integer_function(scope, definition, parameters, nullptr, true))
        integer_functions.emplace(&function, IntegerFunction{&definition, std::move(parameters), std::move(*plan)});
}

void Lowering::prepare_integer_functions()
{
    core = find_module("maindo", "Core");
    for (const auto &space : spaces)
    {
        Scope scope;
        scope.space = &space;
        for (const auto &[name, entry] : space.entries)
        {
            if (space.already_linked || !integer_signature(&entry)) continue;
            IntPlan::Names parameters;
            for (const auto &parameter : entry.definition->parameters)
                parameters.push_back(parameter.name);
            if (auto plan = plan_integer_function(scope, *entry.definition, parameters, &entry, false))
                integer_functions.emplace(entry.function, IntegerFunction{
                    &*entry.definition, std::move(parameters), std::move(*plan)});
        }
    }

    // Drop callers of boxed-only functions and collect the operator guards
    // required by the whole native call graph, including recursive calls.
    bool changed;
    do
    {
        changed = false;
        for (auto it = integer_functions.begin(); it != integer_functions.end();)
        {
            auto &plan = it->second.plan;
            if (std::ranges::any_of(plan.calls, [&](const auto &call) {
                    return !integer_functions.contains(call.second);
                }))
            {
                it = integer_functions.erase(it);
                changed = true;
                continue;
            }
            auto operators = plan.operators;
            auto sites = plan.sites;
            for (const auto &[node, callee] : plan.calls)
            {
                const auto &called = integer_functions.at(callee).plan;
                operators |= called.operators;
                sites.insert(called.sites.begin(), called.sites.end());
            }
            changed |= operators != plan.operators || sites != plan.sites;
            plan.operators = operators;
            plan.sites = std::move(sites);
            ++it;
        }
    } while (changed);
}

void Lowering::finish_integer_functions()
{
    for (const auto &[boxed, entry] : integer_functions)
        if (entry.native)
            entry.plan.emit(*entry.native, *entry.definition->body, entry.names,
                            [&](const Function *callee) -> const Function & {
                                return *integer_functions.at(callee).native;
                            },
                            [&](unsigned site) { return integer_site_target(site); },
                            native_emission ? entry.definition->document : nullptr);

    for (const auto &[operators, guard] : integer_guards)
    {
        auto *block = &guard->add_block();
        auto allowed = Value::boolean(true);
        if (numeric_aliases_possible)
            allowed = *block->call(module.declare("md_native_int_types", IRType::integer(1)));
        for (unsigned i = 0; i < integer_methods.size(); ++i)
        {
            if (!(operators & (1u << i))) continue;
            const auto name = core->key + "." + std::string(integer_generic(static_cast<IntegerOperator>(i)));
            const auto valid = [&] {
                if (native_emission)
                {
                    auto &test = module.declare("md_native_int_operator_at", IRType::integer(1),
                                                {ptr(), ptr(), i64()});
                    return *block->call(test, {literal_bytes(core->key), literal_bytes(name), size(i)});
                }
                if (!integer_methods[i]) return Value::boolean(false);
                auto &test = module.declare("md_native_int_operator", IRType::integer(1), {ptr(), ptr(), ptr()});
                return *block->call(test, {literal_bytes(core->key), literal_bytes(name),
                                          integer_methods[i]->address()});
            }();
            allowed = block->binary(llvm_ir::IntOp::And, allowed, valid);
        }
        block->ret(allowed);
    }
}

void Lowering::native_integer_entry(Code &code, const Scope &scope)
{
    auto found = integer_functions.find(&code.function);
    if (found == integer_functions.end()) return;
    auto &entry = found->second;
    std::vector<IRType> args(entry.names.size(), i64());
    args.push_back(ptr());
    entry.native = &module.declare("maindo.native-int." + std::to_string(next_integer_function++),
                                   i64(), std::move(args));
    entry.native->make_local();
    auto &guard = integer_guards[entry.plan.operators];
    if (!guard)
    {
        guard = &module.declare("maindo.native-int.guard." + std::to_string(entry.plan.operators),
                                IRType::integer(1));
        guard->make_local();
    }

    auto &fast = code.function.add_block();
    auto &boxed = code.function.add_block();
    auto allowed = *code.block->call(*guard);
    for (auto name : entry.names)
    {
        const auto is_int = *call(code, "md_native_int_argument", IRType::integer(1),
                                   {scope.slots.find(name)->second});
        allowed = code.block->binary(llvm_ir::IntOp::And, allowed, is_int);
    }
    for (const auto site : entry.plan.sites)
    {
        const auto &generic = *integer_sites[site].generic;
        const auto ready = *call(code, "md_resolution_int_ready", IRType::integer(1), {
            integer_site_cell(site), literal_bytes(generic.space->storage_key),
            literal_bytes(generic.space->storage_key + "." + generic.name),
            size(integer_sites[site].arity), integer_site_target(site)});
        allowed = code.block->binary(llvm_ir::IntOp::And, allowed, ready);
    }
    code.block->branch(allowed, fast, boxed);
    code.block = &fast;
    std::vector<Value> values;
    for (auto name : entry.names)
        values.push_back(*call(code, "md_unbox_integer", i64(), {scope.slots.find(name)->second}));
    auto failed = fast.stack_slot(IRType::integer(1));
    fast.store(Value::boolean(false), failed);
    values.push_back(failed.pointer());
    auto result = *fast.call(*entry.native, values);
    // A native region has no observable effects. Replay on failure to
    // report the original error and its source stack through the boxed path.
    auto &success = code.function.add_block();
    fast.branch(fast.load(failed), boxed, success);
    code.block = &success;
    auto value = runtime(code, "md_integer", {result});
    cleanup(code, 0);
    trace_leave(success);
    success.ret(value);
    code.block = &boxed;
}

Function *Lowering::integer_primitive(const Primitive &primitive)
{
    if constexpr (sizeof(std::uintptr_t) != 8) return nullptr;
    using llvm_ir::IntOp;
    using llvm_ir::IntPredicate;
    using namespace value_abi;
    const auto name = primitive.name;
    const bool compare = name == "<" || name == "number-less-or-equal" || name == "==";
    if (!compare && name != "number-add" && name != "number-subtract" && name != "number-multiply")
        return nullptr;
    auto &cached = integer_primitives[primitive.opcode];
    if (cached) return cached;
    auto &function = module.declare("maindo.integer." + std::to_string(primitive.opcode),
                                    ptr(), {ptr(), ptr()});
    cached = &function;
    function.inline_locally();
    auto &entry = function.add_block();
    auto &fast = function.add_block();
    auto &slow = function.add_block();
    const auto a = function.parameter(0);
    const auto b = function.parameter(1);
    const auto lhs = entry.pointer_cast(a, i64());
    const auto rhs = entry.pointer_cast(b, i64());
    const auto tag = [&](Value bits) {
        return entry.compare(IntPredicate::Eq, entry.binary(IntOp::And, bits, size(tag_mask)), size(integer_tag));
    };
    entry.branch(entry.binary(IntOp::And, tag(lhs), tag(rhs)), fast, slow);
    auto &fallback = module.declare("md_primitive", ptr(), {IRType::integer(32), ptr(), ptr(), ptr()});
    slow.ret(*slow.call(fallback, {Value::unsigned_int(IRType::integer(32), primitive.opcode),
                                  a, b, null()}));
    if (compare)
    {
        const auto predicate = name == "==" ? IntPredicate::Eq :
                               name == "<" ? IntPredicate::Slt : IntPredicate::Sle;
        const auto result = fast.select(fast.compare(predicate, lhs, rhs), size(small(2)), size(small(1)));
        fast.ret(fast.pointer_cast(result, ptr()));
        return cached;
    }
    auto left = fast.binary(IntOp::AShr, lhs, size(tag_bits));
    auto right = fast.binary(IntOp::AShr, rhs, size(tag_bits));
    auto *ready = &fast;
    Value result = size(0);
    if (name == "number-multiply")
    {
        const auto wide = IRType::integer(128);
        const auto extend = [&](const Value &value) {
            return fast.integer_cast(llvm_ir::IntCast::SignExtend, value, wide);
        };
        const auto product = fast.binary(IntOp::Mul, extend(left), extend(right));
        result = fast.integer_cast(llvm_ir::IntCast::Truncate, product, i64());
        ready = &function.add_block();
        fast.branch(fast.compare(IntPredicate::Eq, product, extend(result)), *ready, slow);
    }
    else
        result = fast.binary(name == "number-add" ? IntOp::Add : IntOp::Sub, left, right);

    // A signed 62-bit result can stay in the value ABI. Larger results
    // use the full-width integer representation.
    const auto shifted = ready->binary(IntOp::Shl, result, size(tag_bits));
    auto &immediate = function.add_block();
    auto &boxed = function.add_block();
    ready->branch(ready->compare(IntPredicate::Eq, result, ready->binary(IntOp::AShr, shifted, size(tag_bits))),
                  immediate, boxed);
    immediate.ret(immediate.pointer_cast(immediate.binary(IntOp::Or, shifted, size(integer_tag)), ptr()));
    auto &make_integer = module.declare("md_integer", ptr(), {i64()});
    boxed.ret(*boxed.call(make_integer, {result}));
    return cached;
}

Value Lowering::primitive_call(Code &code, const Primitive &primitive, const std::vector<Value> &operands)
{
    if (auto *native = integer_primitive(primitive))
    {
        trace_site(code);
        return *emit_call(code, *native, operands);
    }
    check(operands.size() <= 3, "fixed arity primitive exceeds three arguments");
    std::vector<Value> args{Value::unsigned_int(IRType::integer(32), primitive.opcode)};
    args.insert(args.end(), operands.begin(), operands.end());
    args.resize(4, null());
    return runtime(code, "md_primitive", std::move(args));
}
}
