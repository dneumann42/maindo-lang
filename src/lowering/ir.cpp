#include "lowering.hpp"

namespace maindo::lowering_detail
{
std::optional<Value> Lowering::emit_call(Code &code, const Function &function, const std::vector<Value> &args)
{
    if (!code.unwind) return code.block->call(function, args);
    auto &next = code.function.add_block();
    auto result = code.block->invoke(function, args, next, *code.unwind);
    code.block = &next;
    return result;
}

Value Lowering::emit_call_pointer(Code &code, Value target, const std::vector<Value> &args)
{
    if (!code.unwind) return code.block->call_pointer(target, ptr(), args);
    auto &next = code.function.add_block();
    auto result = code.block->invoke_pointer(target, ptr(), args, next, *code.unwind);
    code.block = &next;
    return result;
}

std::optional<Value> Lowering::call(Code &code, std::string_view name, IRType type, std::vector<Value> args)
{
    std::vector<IRType> types;
    for (const auto &arg : args) types.push_back(arg.type());
    if (name == "md_primitive" || name == "md_member" || name == "md_member_slot" ||
        name == "md_invoke" || name == "md_invoke_named" || name == "md_eval_source" || name == "md_repl_input" ||
        name == "md_read" || name == "md_global" || name == "md_initialize" || name == "md_copy" ||
        name == "md_set" || name == "md_rebind" || name == "md_global_set" || name == "md_read_ref" || name == "md_write_ref" || name == "md_set_field")
        trace_site(code);
    return emit_call(code, module.declare(name, type, std::move(types)), args);
}

const std::vector<Value> &Lowering::document_args(const SourceText *document)
{
    auto [item, inserted] = documents.try_emplace(document);
    if (inserted)
    {
        const auto name = document && !document->name.empty() ? document->name : "<input>";
        const auto text = document ? std::string_view(document->text) : std::string_view{};
        item->second = {module.bytes(name), module.bytes(text), size(text.size())};
    }
    return item->second;
}

void Lowering::trace_enter(Code &code, std::string_view name, const SourceText *document)
{
    auto args = document_args(document);
    args.insert(args.begin(), module.bytes(name));
    emit_call(code, module.declare("md_trace_enter", IRType::void_type(),
                                  {ptr(), ptr(), ptr(), i64()}), args);
}

void Lowering::trace_site(Code &code)
{
    if (!code.document || code.document->name.empty() || code.offset == no_offset) return;
    auto args = document_args(code.document);
    const auto i32 = IRType::integer(32);
    args.push_back(Value::unsigned_int(i32, code.offset));
    // The tracing functions do not raise Maindo values.
    code.block->call(module.declare("md_trace_site", IRType::void_type(),
                                   {ptr(), ptr(), i64(), i32}), args);
}

void Lowering::trace_leave(Block &end)
{
    end.call(module.declare("md_trace_leave", IRType::void_type()));
}

Value Lowering::runtime(Code &code, std::string_view name, std::vector<Value> args)
{
    return *call(code, name, ptr(), std::move(args));
}

void Lowering::effect(Code &code, std::string_view name, std::vector<Value> args)
{
    if (name == "md_drop" && args.front().constant_pointer_bits()) return;
    call(code, name, IRType::void_type(), std::move(args));
}

Value Lowering::boolean(Code &code, Value value)
{
    if (const auto bits = value.constant_pointer_bits())
        return Value::boolean(bits != value_abi::small(0) && bits != value_abi::small(1));
    return *call(code, "md_truth", IRType::integer(1), {value});
}

Value Lowering::literal_bytes(std::string_view text)
{
    if (auto found = literal_data.find(text); found != literal_data.end())
        return found->second;
    auto data = module.bytes(text);
    literal_data.emplace(text, data);
    return data;
}

bool Lowering::can_share_constant(const Object &value)
{
    // Record equality can observe backing-store identity when a field
    // is non-reflexive, such as a Real NaN. Keep fresh records.
    if (value.get_if<Record>()) return false;
    if (const auto *list = value.get_if<List>())
        return std::ranges::all_of(list->items, can_share_constant);
    if (const auto *pair = value.get_if<Apply>())
        return std::ranges::all_of(pair->arguments, can_share_constant);
    return true;
}

Value Lowering::constant(Code &code, const Object &value)
{
    if (!value.diagnostics)
    {
        if (value.get_if<Nothing>()) return Value::pointer_bits(value_abi::small(0));
        if (const auto *boolean = value.get_if<Boolean>())
            return Value::pointer_bits(value_abi::small(1 + boolean->truthy));
        if (const auto *integer = value.get_if<Int>())
        {
            const auto bits = value_abi::integer(integer->value);
            return bits ? Value::pointer_bits(bits)
                        : runtime(code, "md_integer", {Value::signed_int(i64(), integer->value)});
        }
        if (const auto *real = value.get_if<Real>())
        {
            const auto bits = value_abi::real(real->value);
            return bits ? Value::pointer_bits(bits)
                        : runtime(code, "md_real", {Value::floating(IRType::f64(), real->value)});
        }
        if (const auto *character = value.get_if<Char>())
            if (character->value <= 0x10ffff)
                return Value::pointer_bits(value_abi::small(3 + character->value));
        if (const auto *string = value.get_if<String>())
        {
            if (const auto bits = value_abi::text(string->text, false)) return Value::pointer_bits(bits);
            return runtime(code, "md_string", {literal_bytes(string->text), size(string->text.size())});
        }
        if (const auto *symbol = value.get_if<Symbol>())
        {
            if (const auto bits = value_abi::text(symbol->name, true)) return Value::pointer_bits(bits);
            return runtime(code, "md_symbol", {literal_bytes(symbol->name), size(symbol->name.size())});
        }
    }
    std::ostringstream out;
    encode(out, value);
    auto text = out.str();
    return runtime(code, can_share_constant(value) ? "md_constant" : "md_const",
                   {literal_bytes(text), size(text.size())});
}
}
