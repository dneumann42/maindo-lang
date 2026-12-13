#include "lowering.hpp"

namespace owl::lowering_detail
{
bool Lowering::compiler_form(std::string_view name)
{
    static constexpr std::string_view forms[]{
        ".", "do", "quote", "read",
        "eval", "$repl-input", "$repl-module-exports", "return", "$if", "$while", "catch-raised",
        "lambda", "read-ref", "@", "write-ref", "ref", "&",
        "move", "fun", "$bind", "$set", "$rebind", "$set-field", "$local"
    };
    return directive(name) || is_command_declaration(name) ||
           std::ranges::find(forms, name) != std::end(forms);
}

Value Lowering::primitive_argument(Code &code, Scope &scope, const std::vector<Node> &parts, std::size_t index)
{
    const auto &argument = parts[index];
    if (index == 3 && head(argument) == "lambda" && symbol(parts.front()) == "register-typed-method")
    {
        const auto &callee = parts[1];
        const auto name = symbol(callee);
        const auto *entry = name.empty() ? member(scope, callee) : resolve(scope, name);
        if (const auto method = generic_binding(scope, callee, entry))
            return closure(code, scope, argument, method);
    }
    return expression(code, scope, argument);
}

void Lowering::push_arguments(Code &code, Scope &scope, Value args, const std::vector<Node> &parts)
{
    // Named arguments are call syntax, so they travel as markers that no
    // value can imitate; every other argument fills the next positional slot.
    for (std::size_t i = 1; i < parts.size(); ++i)
    {
        if (const auto name = argument_name(parts[i]); !name.empty())
            effect(code, "md_push_named", {args, literal_bytes(name), size(name.size()),
                                           expression(code, scope, parts[i].children[2])});
        else
            effect(code, "md_push", {args, expression(code, scope, parts[i])});
    }
}

Value Lowering::direct_arguments(Code &code, Scope &scope, const std::vector<Node> &parts,
                                 std::size_t arity)
{
    // Stack arguments are positional only, so the callee binds them as they are.
    if (parts.size() != arity + 1 || has_named_arguments(parts))
    {
        auto args = runtime(code, "md_args");
        push_arguments(code, scope, args, parts);
        return args;
    }

    return tag_arguments(code, stack_arguments(code, scope, parts));
}

llvm_ir::Address Lowering::stack_arguments(Code &code, Scope &scope, const std::vector<Node> &parts)
{
    const auto arity = parts.size() - 1;
    const auto storage = code.block->entry_slots(ptr(), std::max<std::size_t>(arity, 1));
    for (std::size_t i = 0; i < arity; ++i)
    {
        // Lowering an argument can move code.block, so read it afterwards.
        auto value = expression(code, scope, parts[i + 1]);
        code.block->store(value, code.block->offset(storage, size(i)));
    }
    return storage;
}

Value Lowering::tag_arguments(Code &code, const llvm_ir::Address &storage)
{
    auto address = code.block->pointer_cast(storage.pointer(), i64());
    return code.block->pointer_cast(
        code.block->binary(llvm_ir::IntOp::Or, address, size(value_abi::arguments_tag)), ptr());
}

Value Lowering::expression(Code &code, Scope &scope, const Node &node)
{
    struct RestoreSite
    {
        Code &code;
        const SourceText *document;
        std::uint32_t offset;
        ~RestoreSite() { code.document = document; code.offset = offset; }
    } restore{code, code.document, code.offset};
    if (node.offset != no_offset && scope.document)
    {
        code.document = scope.document;
        code.offset = node.offset;
    }
    try
    {
        Function::SourceScope source(code.function, native_emission ? ir_source_note(scope.document, node) : "");
        return lower_expression(code, scope, node);
    }
    catch (const Diagnostic &) { throw; }
    catch (const std::exception &error)
    {
        if (!code.document || code.document->name.empty()) throw;
        throw Diagnostic(error.what(), source_trace(*code.document, code.offset, code.function_name),
                         std::current_exception());
    }
}

Value Lowering::local_initializer(Code &code, Scope &scope, std::string_view name, const Node &node)
{
    if (scope.local_reference_candidates && scope.local_reference_candidates->contains(name) &&
        node.children.size() == 2 &&
        (core_primitive(scope, node.children.front()) == "&+" ||
         (head(node) == "&+" && !scope.slots.contains("&+") && !resolve(scope, "&+"))))
    {
        // Every use is a direct read or write within this procedure. Keep
        // only the referent, with a slot if the procedure writes to it.
        auto value = expression(code, scope, node.children[1]);
        scope.local_references.emplace(name);
        return value;
    }
    return expression(code, scope, node);
}

Value Lowering::lower_expression(Code &code, Scope &scope, const Node &node)
{
    if (node.type != Node::Type::List)
    {
        auto name = symbol(node);
        if (auto slot = scope.slots.find(name); slot != scope.slots.end())
            return runtime(code, "md_copy", {slot->second});
        if (auto slot = environment_slot(code, scope, name))
            return runtime(code, "md_copy", {*slot});
        if (is_type_node(node) && node.annotation->subclass.empty())
        {
            if (auto *entry = resolve(scope, "$type-" + std::string(public_nominal_name(node.annotation->name))))
                ensure(code, scope, *entry->space);
            return primitive_call(code, *find_primitive("$type-value"),
                                  {constant(code, *node.annotation)});
        }
        if (auto value = literal(node)) return constant(code, *value);
        if (auto *entry = resolve(scope, name)) return entry_value(code, scope, *entry);
        if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
        if (auto library = foreign(scope, node); !library.empty()) return library_value(code, scope, library);
        throw std::runtime_error("unknown name: " + node.lexeme);
    }

    const auto &p = node.children;
    auto op = head(node);
    if (op.empty() && !p.empty() && p.front().type == Node::Type::TypeLiteral &&
        p.front().annotation && p.front().annotation->subclass.empty())
        op = public_nominal_name(p.front().annotation->name);
    const auto count = p.empty() ? 0 : p.size() - 1;
    auto arity = [&](std::size_t n) { check(count == n, "wrong argument count for " + std::string(op)); };
    if (p.empty()) return constant(code, List{});
    if (op == "do") return sequence(code, scope, p, false);
    if (directive(op)) throw std::runtime_error("module directives belong at file scope");
    if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
    const Space *owner = nullptr;
    if (auto *entry = member(scope, node, &owner))
    {
        if (owner != entry->space) ensure(code, scope, *owner);
        return entry_value(code, scope, *entry);
    }
    if (op == "quote")
    {
        arity(1);
        if (compile_time)
        {
            // Syntax a command builds reports at the place the command is called.
            auto syntax = p[1];
            const auto unlocate = [](const auto &self, Node &node) -> void {
                node.offset = no_offset;
                for (auto &child : node.children) self(self, child);
            };
            unlocate(unlocate, syntax);
            return constant(code, syntax);
        }
        auto quoted = constant(code, p[1]);
        if (!scope.document || scope.document->name.empty()) return quoted;
        auto args = document_args(scope.document);
        args.insert(args.begin(), quoted);
        return runtime(code, "md_quote", std::move(args));
    }
    if (op == "read")
    {
        arity(1);
        check(!compile_time, "a command runs while compiling, so it cannot use read; it receives syntax already");
        check(eval_enabled, "dynamic read is disabled");
        auto text = expression(code, scope, p[1]);
        auto active = source->entry;
        if (scope.space && scope.space->source)
            active = static_cast<std::size_t>(scope.space - spaces.data());
        const auto &[data, length] = eval_source();
        return runtime(code, "md_read", {text, data, length, size(active)});
    }
    if (op == "$repl-module-exports")
    {
        arity(1);
        check(!compile_time && eval_enabled, "the REPL compiler is disabled");
        return runtime(code, "md_repl_module_exports", {expression(code, scope, p[1])});
    }
    if (op == "$repl-input")
    {
        arity(2);
        check(!compile_time && eval_enabled, "the REPL compiler is disabled");
        auto input = expression(code, scope, p[1]);
        auto environment = expression(code, scope, p[2]);
        return runtime(code, "md_repl_input", {input, environment});
    }
    if (op == "eval")
    {
        check(count == 1 || count == 2, "wrong argument count for eval");
        check(!compile_time, "a command runs while compiling, so it cannot use eval; return syntax with a ` template instead");
        check(eval_enabled, "dynamic eval is disabled");
        auto value = expression(code, scope, p[1]);
        auto environment = count == 2 ? expression(code, scope, p[2]) : null();
        auto context = runtime(code, "md_context");
        for (const auto &[name, slot] : scope.slots)
            effect(code, "md_bind", {context, module.bytes(name), slot});
        auto active = source->entry;
        if (scope.space && scope.space->source)
            active = static_cast<std::size_t>(scope.space - spaces.data());
        const auto &[data, length] = eval_source();
        return runtime(code, "md_eval_source", {value, context, data, length, size(active), environment});
    }
    if (op == "$local")
    {
        // A new binding in this block, even when an outer one has the name.
        arity(2);
        const std::string name(symbol(p[1]));
        check(!name.empty(), "$local requires a name");
        check_bindable(name);
        auto value = local_initializer(code, scope, name, p[2]);
        if (scope.needs_slot(name)) value = runtime(code, "md_slot", {value});
        scope.slots.insert_or_assign(name, value);
        scope.annotations.erase(name);
        scope.imported_types.erase(name);
        code.locals.push_back(value);
        return constant(code, Nothing{});
    }
    if (op == "$set-field" || ((op == "$set" || op == "$rebind") && count == 2 && head(p[1]) == "."))
    {
        arity(2);
        check(head(p[1]) == ".", "$set-field requires a field path");
        List path;
        auto *root = &p[1];
        while (head(*root) == ".")
        {
            check(root->children.size() == 3 && !symbol(root->children[2]).empty(),
                  "field assignment requires a field name");
            path.items.emplace_back(Symbol{root->children[2].lexeme});
            root = &root->children[1];
        }
        const auto name = symbol(*root);
        check(!name.empty(), "field assignment requires a record binding");
        std::ranges::reverse(path.items);
        const auto slot = binding_slot(code, scope, name);
        check(slot.has_value(), "unknown record binding: " + std::string(name));

        auto value = expression(code, scope, p[2]);
        const auto mode = op == "$rebind" ? 2 : op == "$set" ? 1 : 0;
        effect(code, "md_set_field", {*slot, constant(code, std::move(path)), value, size(mode)});
        write_environment_slot(code, scope, name, *slot);
        if (scope.environment && (!scope.slots.contains(name) || scope.environment_names.contains(name)))
            effect(code, "md_env_define", {*scope.environment, module.bytes(name), *slot});
        return constant(code, Nothing{});
    }
    if (op == "$set" || op == "$rebind")
    {
        arity(2);
        const auto name = symbol(p[1]);
        const auto slot = binding_slot(code, scope, name);
        check(slot.has_value(), "unknown assignment target: " + std::string(name));
        auto value = expression(code, scope, p[2]);
        effect(code, scope.local_references.contains(name) ? "md_assign" :
                     op == "$set" ? "md_set" : "md_rebind", {*slot, value});
        write_environment_slot(code, scope, name, *slot);
        if (scope.environment && (!scope.slots.contains(name) || scope.environment_names.contains(name)))
            effect(code, "md_env_define", {*scope.environment, module.bytes(name), *slot});
        return constant(code, Nothing{});
    }
    if (op == "$bind")
    {
        arity(2);
        const std::string name(symbol(p[1]));
        check(!name.empty(), "assignment requires a name");
        check_bindable(name);
        check(scope.definitions.emplace(name).second, "duplicate definition: " + name);
        auto value = local_initializer(code, scope, name, p[2]);
        scope.annotations.erase(name);
        if (p[1].annotation) scope.annotations.emplace(name, *p[1].annotation);
        if (const auto *entry = scope.top_level ? module_binding(scope, name) : nullptr)
            effect(code, "md_global_set", {literal_bytes(entry->space->storage_key + "." + entry->name), value});
        else
        {
            if (scope.needs_slot(name)) value = runtime(code, "md_slot", {value});
            scope.slots.insert_or_assign(name, value);
            scope.imported_types.erase(name);
            code.locals.push_back(value);
            if (scope.environment && scope.top_level)
            {
                effect(code, "md_env_define", {*scope.environment, module.bytes(name), value});
                effect(code, "md_track_eval_binding", {module.bytes(name), value});
                scope.environment_names.emplace(name);
            }
            else if (!scope.top_level)
                scope.environment_names.erase(name);
        }
        return constant(code, Nothing{});
    }
    if (op == "return")
    {
        arity(1);
        scope.target->explicit_return = true;
        auto value = expression(code, scope, p[1]);
        effect(code, "md_assign", {scope.target->result, value});
        cleanup(code, scope.target->depth);
        effect(code, "md_rewind", {scope.target->result});
        code.block->jump(scope.target->block);
        code.block = &code.function.add_block();
        code.returned = true;
        return constant(code, Nothing{});
    }
    if (op == "$if")
    {
        // ($if condition then) has no else: its value is then's or nothing.
        check(count == 2 || count == 3, "wrong argument count for $if");
        return branch(code, scope, p[1], p[2], count == 3 ? &p[3] : nullptr);
    }
    if (op == "$while")
    {
        arity(2);
        auto &test = code.function.add_block();
        auto &body = code.function.add_block();
        auto &end = code.function.add_block();
        code.block->jump(test);
        code.block = &test;
        auto condition = scoped(code, scope, p[1]);
        const bool condition_returned = code.returned;
        auto truthy = boolean(code, condition);
        code.block->branch(truthy, body, end);
        code.block = &body;
        effect(code, "md_drop", {scoped(code, scope, p[2])});
        code.block->jump(test);
        code.block = &end;
        code.returned = condition_returned;
        return constant(code, Nothing{});
    }
    if (op == "catch-raised")
    {
        arity(3);
        return catch_raised(code, scope, p);
    }
    if (op == "lambda") return closure(code, scope, node);
    const bool read_ref = op == "read-ref" || op == "@";
    const bool write_ref = op == "write-ref";
    const bool borrow = op == "ref" || op == "&";
    if (op == "move" || borrow || read_ref || write_ref)
    {
        arity(write_ref ? 2 : 1);
        if (op == "move" || borrow)
        {
            // Only this module's code may empty or alias its bindings.
            const auto slot = binding_slot(code, scope, symbol(p[1]));
            check(slot.has_value(), std::string(op) + " requires a binding of this module");
            // The code that runs eval relies on the types of its bindings.
            if (const auto imported = scope.imported_types.find(symbol(p[1]));
                borrow && imported != scope.imported_types.end())
                return runtime(code, "md_borrow_typed", {*slot, constant(code, imported->second)});
            return runtime(code, op == "move" ? "md_move" : "md_borrow", {*slot});
        }
        if (scope.local_references.contains(symbol(p[1])))
        {
            const auto slot = scope.slots.find(symbol(p[1]))->second;
            if (read_ref) return runtime(code, "md_copy", {slot});
            effect(code, "md_assign", {slot, expression(code, scope, p[2])});
            return constant(code, Nothing{});
        }
        // Reading or writing through a reference leaves the binding as it
        // is, so any module value works; the slot keeps its annotation.
        auto slot = scope.slots.find(symbol(p[1]));
        std::optional<Value> borrowed;
        if (slot != scope.slots.end()) borrowed = slot->second;
        else if (auto *entry = resolve(scope, symbol(p[1])); entry && entry->is_value())
            borrowed = global_slot(code, scope, *entry);
        else if (auto *entry = member(scope, p[1]); entry && entry->is_value())
            borrowed = global_slot(code, scope, *entry);
        const bool temporary = !borrowed;
        auto ref = temporary ? expression(code, scope, p[1]) : *borrowed;
        auto value = constant(code, Nothing{});
        if (read_ref)
        {
            effect(code, "md_drop", {value});
            value = runtime(code, "md_read_ref", {ref});
        }
        else
        {
            auto next = expression(code, scope, p[2]);
            effect(code, "md_write_ref", {ref, next});
        }
        if (temporary) effect(code, "md_drop", {ref});
        return value;
    }
    if (op == "fun" || is_command_declaration(op))
        throw std::runtime_error("definitions belong at program scope");
    const Entry *target = nullptr;
    if (const auto primitive = op.empty() ? core_primitive(scope, p.front()) : std::string_view{};
        !primitive.empty())
        op = primitive;
    else
        target = op.empty() ? member(scope, p.front(), &owner) : resolve(scope, op);
    // Expansion replaced every command call before lowering began.
    check(!target || !target->is_command(), "command " + std::string(op) + " was not expanded");

    if (target && target->function)
    {
        auto args = direct_arguments(code, scope, p, target->definition->parameters.size());
        if (owner && owner != target->space && !compile_time) ensure(code, scope, *owner);
        reach(code, scope, *target);
        trace_site(code);
        return *emit_call(code, live(*target) ? live_trampoline(*target) : *target->function, {args, null()});
    }

    if (op == ":")
    {
        // Both sides evaluate, like (pair left right). Record entries with
        // a bare name never reach here: the record command in owl.Core
        // rewrites them to (pair (symbol "name") value) during expansion.
        check(node.lexeme == ":", ": requires postfix pair syntax (key : value)");
        arity(2);
        return primitive_call(code, *find_primitive("pair"),
                              {expression(code, scope, p[1]), expression(code, scope, p[2])});
    }
    if (const auto *primitive = find_primitive(op))
    {
        if (op == "ffi-call") return ffi_call(code, scope, p);
        if (primitive->arity < 0)
        {
            // Only list is variadic: its arguments are the list's items.
            auto args = runtime(code, "md_args");
            for (std::size_t i = 1; i < p.size(); ++i)
                effect(code, "md_push_item", {args, expression(code, scope, p[i])});
            return args;
        }
        arity(static_cast<std::size_t>(primitive->arity));
        // (char "a") with a one-scalar literal is a constant.
        if (op == "char" && p[1].type == Node::Type::String && !p[1].lexeme.empty())
            if (const auto rune = utf8::decode(p[1].lexeme); rune.valid && rune.size == p[1].lexeme.size())
                return constant(code, Char{rune.value});
        if (op == "class-of")
        {
            check(!compile_time && restoring == Restoring::Nothing, "class-of requires a checked expression");
            const auto inferred = inferred_types.find(&p[1]);
            const auto type = inferred == inferred_types.end() ? Type{"Never", {}} : inferred->second;
            if (type.subclass.empty())
                if (const auto *entry = resolve(scope, "$class-" + std::string(public_nominal_name(type.name)));
                    entry && entry->form && head(*entry->form) == "$bind" && entry->form->children.size() == 3)
                {
                    const auto &initializer = entry->form->children[2];
                    if (head(initializer) == "declare-class" && initializer.children.size() == 4 &&
                        initializer.children[1].annotation &&
                        initializer.children[1].annotation->name == type.name)
                        return entry_value(code, scope, *entry);
                }
            return primitive_call(code, *primitive, {constant(code, type)});
        }
        if (op == "declare-type")
        {
            // Direct type literals can only declare their own name. A
            // computed name could change even built-in numeric membership.
            const auto name = term_name(p[1]);
            numeric_aliases_possible |= p[1].type != Node::Type::TypeLiteral ||
                name == "Int" || name == "Real" || name == "Number";
        }
        if (op == ".")
        {
            if (!p[1].annotation)
                if (auto slot = scope.slots.find(symbol(p[1])); slot != scope.slots.end())
                    return runtime(code, "md_member_slot", {slot->second, literal_bytes(p[2].lexeme),
                        size(p[2].lexeme.size())});
            auto receiver = expression(code, scope, p[1]);
            return runtime(code, "md_member", {receiver, literal_bytes(p[2].lexeme),
                                               size(p[2].lexeme.size())});
        }
        std::vector<Value> operands;
        for (std::size_t i = 1; i < p.size(); ++i)
            operands.push_back(primitive_argument(code, scope, p, i));
        return primitive_call(code, *primitive, operands);
    }
    auto callable = null();
    if (target && op.empty())
    {
        // A module member, such as owl.Core.+: load it directly rather
        // than building the module's record to look it up.
        if (owner && owner != target->space) ensure(code, scope, *owner);
        callable = entry_value(code, scope, *target);
    }
    else
        callable = expression(code, scope, p.front());
    const bool named = has_named_arguments(p);
    if (generic_binding(scope, p.front(), target))
    {
        check(!named, "a generic takes no named arguments");
        if (p.size() > 1 && p.size() - 1 <= max_scalar_shape_arguments)
            return cached_generic_call(code, scope, node, callable);
    }
    auto args = runtime(code, "md_args");
    push_arguments(code, scope, args, p);
    return runtime(code, named ? "md_invoke_named" : "md_invoke", {callable, args});
}
}
