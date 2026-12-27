#include "intermediate/ast_lowerer.hpp"

namespace intermediate {

core::Result<std::vector<Type>> ast_lowerer::default_construction_failures(Type type, SourceSpan span) {
    std::vector<Type> failures;
    if (type.pointer_depth || builtin_kind(type) != frontend::Token::Kind::none ||
        initializer_list_element(type).class_type) {
        return failures;
    }
    if (const auto* closure = find_lambda(type)) {
        if (closure->captures.empty()) return failures;
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "capturing closure has no default constructor"});
    }
    const auto* definition = program.find(type.class_type);
    if (definition && definition->array_element.class_type) {
        if (!definition->array_count) return failures;
        return default_construction_failures(definition->array_element, span);
    }
    if (!definition || !definition->declaration.index || definition->result_type || definition->function_signature) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "type cannot be default-constructed"});
    }
    if (!definition->layout_complete) {
        auto completed = complete_class(type, span);
        if (!completed) {
            return std::unexpected(completed.error());
        }
        definition = program.find(type.class_type);
    }
    if (definition->untagged_union)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "untagged union default construction is unavailable"});
    const auto stable_definition = *definition;
    definition = &stable_definition;
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(definition->declaration.index.index());
    const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    bool has_constructor = false;
    for (auto id : definition->methods) {
        const auto& method = function(id);
        const auto& ordinary_parameters = context.parameter_lists.at(method.parameters.index());
        if (method.kind == frontend::ast::decl::Function::Kind::Constructor) {
            bool special = false;
            if (ordinary_parameters.types.size() == 1) {
                auto source = resolve_type(ordinary_parameters.types.front(),
                    {definition->template_arguments, parameters, owner.id}, method.span);
                if (source) special = source->class_type == type.class_type && source->pointer_depth == 1 &&
                    (source->reference_access == 1 || source->reference_access == 3);
            }
            if (!special) has_constructor = true;
        }
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor ||
            (!ordinary_parameters.types.empty() && (ordinary_parameters.defaults.size() != ordinary_parameters.types.size() || !ordinary_parameters.defaults.front().kind)) ||
            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) {
            continue;
        }
        const auto ordinary = builtin_type(frontend::Token::Kind::kw_void);
        auto transport = resolve_transport(method, ordinary, {definition->template_arguments, parameters, owner.id}, span);
        if (!transport) {
            return std::unexpected(transport.error());
        }
        if (*transport != ordinary) {
            const auto& alternatives = program.find(transport->class_type)->result_alternatives;
            failures.assign(alternatives.begin() + 1, alternatives.end());
        }
        return failures;
    }
    if (has_constructor)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "class has no default constructor"});
    // Recursive failure-type resolution may grow the class table.
    const auto fields = definition->fields;
    for (const auto& member : fields) {
        auto nested = default_construction_failures(member.type, member.span);
        if (!nested) {
            return nested;
        }
        for (auto failure : *nested) {
            if (std::find(failures.begin(), failures.end(), failure) == failures.end()) {
                failures.push_back(failure);
            }
        }
    }
    return failures;
}

core::Result<Value::ID> ast_lowerer::lower_generated_default(FunctionBuild& build, Type type, SourceSpan span) {
    auto failures = default_construction_failures(type, span);
    if (!failures) {
        return std::unexpected(failures.error());
    }
    const auto fields = program.find(type.class_type)->fields;
    const auto ordinary = builtin_type(frontend::Token::Kind::kw_void);
    Type transport = ordinary;
    if (!failures->empty()) {
        auto alternatives = *failures;
        alternatives.insert(alternatives.begin(), ordinary);
        auto name = sources.identifier_table().intern("$failure." + std::to_string(program.classes.size()));
        transport = Type{program.register_result_type(std::move(alternatives), name, true), 0};
    }

    auto allocate = [&](Type object) {
        Type pointer = object;
        ++pointer.pointer_depth;
        const auto result = make_value(build, pointer, span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::Allocate;
        instruction.result = result;
        instruction.type = pointer;
        instruction.operand_type = object;
        instruction.span = span;
        if (object == type && span.file == build.raise_operand.file &&
            span.offset == build.raise_operand.offset && span.length == build.raise_operand.length) {
            instruction.boolean = true;
            build.failure_storage.insert(result);
        }
        append_instruction(build, std::move(instruction));
        return result;
    };
    auto store = [&](Type object, Value::ID address, Value::ID value) {
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::Store;
        instruction.type = object;
        instruction.arguments = {address, value};
        instruction.span = span;
        append_instruction(build, std::move(instruction));
    };
    auto load = [&](Type object, Value::ID address) {
        const auto result = make_value(build, object, span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::Load;
        instruction.type = object;
        instruction.result = result;
        instruction.arguments = {address};
        instruction.span = span;
        append_instruction(build, std::move(instruction));
        return result;
    };
    const auto address = allocate(type);
    Value::ID outcome_address{};
    Function::BasicBlock::ID continuation{};
    if (transport != ordinary) {
        outcome_address = allocate(transport);
        const auto origin = build.current_block;
        continuation = add_block(build);
        build.current_block = origin;
    }
    auto complete_outcome = [&](usize index, Value::ID payload) {
        const auto value = make_value(build, transport, span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::MakeResult;
        instruction.result = value;
        instruction.type = transport;
        instruction.result_alternative_index = index;
        instruction.span = span;
        if (payload) {
            instruction.arguments = {payload};
        }
        append_instruction(build, std::move(instruction));
        store(transport, outcome_address, value);
        build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
    };

    std::vector<FunctionBuild::ConstructedMember> constructed;
    for (usize index = 0; index < fields.size(); ++index) {
        const auto& field = fields[index];
        Type pointer = field.type;
        ++pointer.pointer_depth;
        const auto member_address = make_value(build, pointer, field.span);
        Function::Instruction access{};
        access.kind = Function::Instruction::Kind::FieldAddress;
        access.result = member_address;
        access.type = pointer;
        access.operand_type = type;
        access.field_index = index;
        access.arguments = {address};
        access.span = field.span;
        append_instruction(build, std::move(access));

        const auto saved_capture = build.failure_capture;
        build.failure_capture = field.span;
        auto initial = lower_value_initialization(build, field.type, field.span);
        build.failure_capture = saved_capture;
        if (!initial) {
            return initial;
        }
        if (build.raised_outcomes.erase(*initial)) {
            const auto inner = build.constructor_outcomes.at(*initial);
            build.constructor_outcomes.erase(*initial);
            const auto inner_type = build.value_types.at(*initial);
            const auto alternatives = program.find(inner_type.class_type)->result_alternatives;
            for (usize alternative = 1; alternative < alternatives.size(); ++alternative) {
                const auto test = build.current_block;
                const auto failure = add_block(build);
                const auto next = add_block(build);
                build.current_block = test;
                const auto condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
                Function::Instruction check{};
                check.kind = Function::Instruction::Kind::ResultAlternativeCheck;
                check.result = condition;
                check.type = builtin_type(frontend::Token::Kind::kw_bool);
                check.operand_type = inner_type;
                check.result_alternative_index = alternative;
                check.arguments = {*initial};
                check.span = span;
                append_instruction(build, std::move(check));
                build.function.blocks.at(test.index()).terminator = Function::BasicBlock::Terminator{
                    .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = condition,
                    .target = failure, .alternate_target = next, .span = span};
                build.current_block = failure;
                for (auto member = constructed.rbegin(); member != constructed.rend(); ++member) {
                    auto destroyed = destroy_object(build, member->type, member->address, span);
                    if (!destroyed) {
                        return std::unexpected(destroyed.error());
                    }
                }
                auto payload = lower_result_payload(build, *initial, inner_type, alternative, span);
                if (!payload) {
                    return payload;
                }
                const auto found = std::find(failures->begin(), failures->end(), alternatives[alternative]);
                if (found == failures->end()) {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "inconsistent generated constructor failure set"});
                }
                complete_outcome(static_cast<usize>(found - failures->begin()) + 1, *payload);
                build.current_block = next;
            }
            initial = load(field.type, inner.address);
        }
        store(field.type, member_address, *initial);
        constructed.push_back({field.type, member_address});
    }

    auto slots = initialize_virtual_slots(build, type, address, span);
    if (!slots) return std::unexpected(slots.error());
    if (transport != ordinary) {
        complete_outcome(0, {});
        build.current_block = continuation;
        const auto outcome = load(transport, outcome_address);
        auto finished = finish_call(build, outcome, transport, ordinary, span, build.failure_storage.contains(address) ? address : Value::ID{});
        if (!finished) {
            return finished;
        }
        if (build.raised_outcomes.contains(outcome)) {
            build.constructor_outcomes.emplace(outcome, FunctionBuild::ConstructorOutcome{type, address, false});
            return outcome;
        }
    }
    const auto value = load(type, address);
    build.construction_storage.emplace(value, address);
    return value;
}

} // namespace intermediate
