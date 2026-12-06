#include "lowering.hpp"

#include "../ffi.hpp"

namespace maindo::lowering_detail
{
namespace
{
// The LLVM type a signature kind passes or returns in the C ABI.
IRType foreign_type(ffi::Kind kind)
{
    switch (kind)
    {
    case ffi::Kind::Int32: case ffi::Kind::UInt32: return IRType::integer(32);
    case ffi::Kind::Int64: case ffi::Kind::UInt64: return IRType::integer(64);
    case ffi::Kind::Pointer: case ffi::Kind::Borrowed: case ffi::Kind::Owned:
        return IRType::pointer();
    case ffi::Kind::Bool: return IRType::integer(1);
    case ffi::Kind::Float: return IRType::f32();
    case ffi::Kind::Real: return IRType::f64();
    case ffi::Kind::Void: return IRType::void_type();
    case ffi::Kind::Text: case ffi::Kind::Bytes: break;
    }
    return IRType::pointer(); // arguments of these kinds report their own type below.
}
}

// (ffi-call library symbol signature arguments...) calls the named C
// function directly with its true ABI. The three descriptors must be
// literal text, which the Ffi module's bind command supplies. The symbol
// resolves on first use and caches its address in a module-private global,
// so the JIT, an evaluated call and a linked program all work the same.
// String arguments cross as temporary boxes the call itself releases, so
// foreign code never owns Maindo memory.
Value Lowering::ffi_call(Code &code, Scope &scope, const std::vector<Node> &parts)
{
    check(!compile_time, "a command runs while compiling, so it cannot make a foreign call");
    check(parts.size() >= 4, "ffi-call expects a library, a symbol, a signature and arguments");
    for (std::size_t i = 1; i <= 3; ++i)
        check(parts[i].type == Node::Type::String,
              "ffi-call needs its library, symbol and signature as literal text");
    const std::string library = parts[1].lexeme;
    const std::string symbol = parts[2].lexeme;
    check(!symbol.empty() && symbol.find('\0') == std::string::npos &&
          library.find('\0') == std::string::npos, "invalid foreign library or symbol name");
    const auto signature = ffi::parse(parts[3].lexeme);
    check(signature.has_value(), "invalid foreign signature: " + parts[3].lexeme);
    const auto &kinds = signature->arguments;
    check(kinds.size() == parts.size() - 4, "wrong argument count for foreign call to " + symbol);
    // Length-prefix the fields so distinct descriptors cannot share a cache key.
    const auto slot_name = "maindo.ffi." + std::to_string(library.size()) + ":" + library + symbol;
    const auto slot = module.pointer_global(slot_name);

    std::vector<Value> arguments;
    std::vector<Value> temps; // text copies released once the call returns
    for (std::size_t i = 0; i < kinds.size(); ++i)
    {
        const auto kind = kinds[i];
        auto value = expression(code, scope, parts[4 + i]);
        if (ffi::accepts_text(kind))
        {
            auto text = runtime(code, "md_ffi_temp_text",
                                {value, Value::boolean(kind == ffi::Kind::Text)});
            arguments.push_back(runtime(code, "md_ffi_text_data", {text}));
            if (kind == ffi::Kind::Bytes)
                arguments.push_back(*call(code, "md_ffi_text_size", i64(), {text}));
            temps.push_back(text);
        }
        else if (kind == ffi::Kind::Float)
            arguments.push_back(*call(code, "md_ffi_float", IRType::f32(), {value}));
        else if (kind == ffi::Kind::Real)
            arguments.push_back(*call(code, "md_ffi_real", IRType::f64(), {value}));
        else
        {
            auto number = *call(code, "md_ffi_integer", i64(), {value});
            if (kind == ffi::Kind::Int32 || kind == ffi::Kind::UInt32)
                number = code.block->integer_cast(llvm_ir::IntCast::Truncate, number, IRType::integer(32));
            if (kind == ffi::Kind::Pointer)
                number = code.block->pointer_cast(number, ptr());
            arguments.push_back(number);
        }
        effect(code, "md_drop", {value});
    }

    trace_site(code);
    auto target = runtime(code, "md_ffi_address", {slot, literal_bytes(library), literal_bytes(symbol)});
    const auto result = signature->result;
    auto raw = Value::null_pointer();
    if (result == ffi::Kind::Void)
        code.block->call_pointer_void(target, arguments);
    else
        raw = code.block->call_pointer(target, foreign_type(result), arguments);
    effect(code, "md_ffi_save_errno", {});

    // A borrowed result can point into one of the argument buffers.
    if (result == ffi::Kind::Borrowed)
        raw = runtime(code, "md_ffi_borrow_text", {raw});
    for (auto &text : temps) effect(code, "md_drop", {text});
    switch (result)
    {
    case ffi::Kind::Int32:
        raw = code.block->integer_cast(llvm_ir::IntCast::SignExtend, raw, i64());
        return runtime(code, "md_integer", {raw});
    case ffi::Kind::Bool: case ffi::Kind::UInt32:
        raw = code.block->integer_cast(llvm_ir::IntCast::ZeroExtend, raw, i64());
        return runtime(code, "md_integer", {raw});
    case ffi::Kind::Int64: case ffi::Kind::UInt64:
        return runtime(code, "md_integer", {raw});
    case ffi::Kind::Pointer:
        return runtime(code, "md_integer", {code.block->pointer_cast(raw, i64())});
    case ffi::Kind::Float:
        return runtime(code, "md_ffi_box_float", {raw});
    case ffi::Kind::Real:
        return runtime(code, "md_real", {raw});
    case ffi::Kind::Borrowed:
        return raw;
    case ffi::Kind::Owned:
        return runtime(code, "md_ffi_take_text", {raw});
    case ffi::Kind::Void: return constant(code, Nothing{});
    case ffi::Kind::Text: case ffi::Kind::Bytes: break;
    }
    throw std::runtime_error("invalid foreign result kind");
}
}
