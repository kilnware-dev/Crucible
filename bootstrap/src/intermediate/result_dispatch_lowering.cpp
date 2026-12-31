#include "intermediate/result_dispatch_lowering.hpp"

#include <utility>

namespace intermediate {

core::Result<Value::ID> ast_lowerer::lower_result_payload(FunctionBuild& build, Value::ID result,
    Type result_type, usize alternative_index, SourceSpan span) {
    const ClassDefinition* definition = program.find(result_type.class_type);
    if (definition == nullptr || !definition->result_type || alternative_index >= definition->result_alternatives.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "result value has an invalid alternative"});
    }

    const Type payload_type = program.result_storage_type(result_type, alternative_index);
    if (is_void_type(payload_type)) {
        return Value::ID{};
    }

    const Value::ID payload = make_value(build, payload_type, span);
    Function::Instruction extract{};
    extract.kind = Function::Instruction::Kind::ResultPayload;
    extract.result = payload;
    extract.type = payload_type;
    extract.operand_type = result_type;
    extract.result_alternative_index = alternative_index;
    extract.arguments.push_back(result);
    extract.span = span;
    append_instruction(build, std::move(extract));
    if (auto found = build.designated_values.find(result); found != build.designated_values.end()) {
        auto source = found->second;
        Value::ID address{};
        if (source && !definition->failure_transport) {
            auto pointer = payload_type;
            ++pointer.pointer_depth;
            address = make_value(build, pointer, span);
            Function::Instruction field{};
            field.kind = Function::Instruction::Kind::FieldAddress;
            field.result = address; field.type = pointer; field.operand_type = result_type;
            field.field_index = alternative_index + 1; field.arguments = {source}; field.span = span;
            append_instruction(build, std::move(field));
        }
        build.designated_values.emplace(payload, address);
        if (build.readonly_designations.contains(result)) build.readonly_designations.insert(payload);
    }
    return payload;
}

core::Result<void> ast_lowerer::propagate_result_alternative(FunctionBuild& build, Value::ID result,
    Type result_type, usize alternative_index, SourceSpan span) {
    const ClassDefinition* source_definition = program.find(result_type.class_type);
    if (build.result_probe && source_definition && source_definition->result_type &&
        alternative_index < source_definition->result_alternatives.size()) {
        include_inferred_result(build, source_definition->result_alternatives[alternative_index]);
        auto payload = lower_result_payload(build, result, result_type, alternative_index, span);
        if (!payload) return std::unexpected(payload.error());
        return emit_return(build, *payload, span);
    }
    const ClassDefinition* function_result = program.find(build.ordinary_return_type.class_type);
    if (source_definition == nullptr || function_result == nullptr || !source_definition->result_type ||
        !function_result->result_type || alternative_index >= source_definition->result_alternatives.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "result propagation requires result types"});
    }

    const Type payload_type = source_definition->result_alternatives[alternative_index];
    usize destination_index = function_result->result_alternatives.size();
    for (usize index = 0; index < function_result->result_alternatives.size(); ++index) {
        if (function_result->result_alternatives[index] == payload_type) {
            if (destination_index != function_result->result_alternatives.size()) {
                return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                                   "propagated error matches multiple function result alternatives"});
            }
            destination_index = index;
        }
    }

    if (destination_index == function_result->result_alternatives.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "function result cannot propagate this error alternative"});
    }

    auto payload = lower_result_payload(build, result, result_type, alternative_index, span);
    if (!payload) {
        return std::unexpected(payload.error());
    }

    auto copied = copy_for_value(build, *payload, span);
    if (!copied) return std::unexpected(copied.error());
    const Value::ID wrapped = make_value(build, build.ordinary_return_type, span);
    Function::Instruction construct{};
    construct.kind = Function::Instruction::Kind::MakeResult;
    construct.result = wrapped;
    construct.type = build.ordinary_return_type;
    construct.result_alternative_index = destination_index;
    construct.span = span;
    if (*copied) {
        construct.arguments.push_back(*copied);
    }
    append_instruction(build, std::move(construct));

    return emit_return(build, wrapped, span);
}


core::Result<Value::ID> ast_lowerer::finish_call(FunctionBuild& build, Value::ID value, Type transport, Type ordinary, SourceSpan span, Value::ID failed_storage) {
    if (transport == ordinary) return value;
    if (build.failure_capture.file == span.file && build.failure_capture.offset == span.offset &&
        build.failure_capture.length == span.length) {
        build.raised_outcomes.insert(value);
        return value;
    }
    const auto alternatives = program.find(transport.class_type)->result_alternatives;
    for (usize index = 1; index < alternatives.size(); ++index) {
        if (build.failure_probe) {
            auto included = include_inferred_failure(build, alternatives[index], span);
            if (!included) return std::unexpected(included.error());
        }
        if (!build.terminate_escaping_failure &&
            std::find(build.failure_types.begin(), build.failure_types.end(), alternatives[index]) == build.failure_types.end())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "unhandled raised failure requires compound dispatch or a declared failure type"});
    }
    const auto origin = build.current_block;
    const auto success = add_block(build);
    build.current_block = origin;
    for (usize index = 1; index < alternatives.size(); ++index) {
        const auto test = build.current_block;
        const auto matched = add_block(build);
        const auto next = index + 1 == alternatives.size() ? success : add_block(build);
        build.current_block = test;
        const auto condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
        Function::Instruction check{};
        check.kind = Function::Instruction::Kind::ResultAlternativeCheck;
        check.result = condition;
        check.type = builtin_type(frontend::Token::Kind::kw_bool);
        check.operand_type = transport;
        check.result_alternative_index = index;
        check.arguments = {value};
        check.span = span;
        append_instruction(build, std::move(check));
        build.function.blocks.at(test.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch, .condition = condition,
            .target = matched, .alternate_target = next, .span = span};
        build.current_block = matched;
        if (build.terminate_escaping_failure) {
            build.function.blocks.at(matched.index()).terminator = {
                .kind = Function::BasicBlock::Terminator::Kind::Terminate, .span = span};
            build.current_block = next;
            continue;
        }
        if (failed_storage) free_failure_storage(build, failed_storage, span);
        auto payload = lower_result_payload(build, value, transport, index, span);
        if (!payload) return payload;
        auto dest = std::find(build.failure_types.begin(), build.failure_types.end(), alternatives[index]);
        auto propagated = emit_return(build, *payload, span, static_cast<usize>(dest - build.failure_types.begin()) + 1);
        if (!propagated) return std::unexpected(propagated.error());
        build.current_block = next;
    }
    build.current_block = success;
    build.function.has_return = false;
    return lower_result_payload(build, value, transport, 0, span);
}

// A fallible overloaded arrow is an implicit call inside the dispatched
// expression. Continue lowering only its success path; defer its failures to
// the enclosing dispatch, alongside failures from the final explicit call.
core::Result<Value::ID> ast_lowerer::split_captured_arrow_outcome(FunctionBuild& build, Value::ID outcome, SourceSpan span) {
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    build.raised_outcomes.erase(outcome);
    const auto transport = build.value_types.at(outcome);
    const auto* definition = program.find(transport.class_type);
    if (!definition || !definition->failure_transport)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "invalid captured failure transport"});
    const auto alternatives = definition->result_alternatives;
    if (!build.arrow_capture_origin) build.arrow_capture_origin = build.current_block;
    for (usize index = 1; index < alternatives.size(); ++index) {
        const auto test = build.current_block;
        const auto failed = add_block(build);
        const auto next = add_block(build);
        build.current_block = test;
        const auto condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
        I check{};
        check.kind = I::Kind::ResultAlternativeCheck;
        check.result = condition; check.type = builtin_type(frontend::Token::Kind::kw_bool);
        check.operand_type = transport; check.result_alternative_index = index;
        check.arguments = {outcome}; check.span = span;
        append_instruction(build, std::move(check));
        build.function.blocks.at(test.index()).terminator = Term {
            .kind = Term::Kind::ConditionalBranch, .condition = condition,
            .target = failed, .alternate_target = next, .span = span};
        build.current_block = failed;
        auto payload = lower_result_payload(build, outcome, transport, index, span);
        if (!payload) return payload;
        build.captured_arrow_failures.push_back({alternatives[index], *payload, failed});
        build.current_block = next;
    }
    return lower_result_payload(build, outcome, transport, 0, span);
}

core::Result<Value::ID> ast_lowerer::merge_captured_arrow_outcomes(FunctionBuild& build, Value::ID ordinary, SourceSpan span) {
    using I = Function::Instruction;
    using Term = Function::BasicBlock::Terminator;
    if (ordinary && build.raised_outcomes.contains(ordinary)) {
        auto split = split_captured_arrow_outcome(build, ordinary, span);
        if (!split) return split;
        ordinary = *split;
    }
    std::vector<Type> alternatives{ordinary ? build.value_types.at(ordinary) : builtin_type(frontend::Token::Kind::kw_void)};
    for (const auto& failure : build.captured_arrow_failures)
        if (std::find(alternatives.begin() + 1, alternatives.end(), failure.type) == alternatives.end())
            alternatives.push_back(failure.type);
    const auto name = sources.identifier_table().intern("$failure." + std::to_string(program.classes.size()));
    const Type transport{program.register_result_type(alternatives, name, true), 0};
    auto pointer = transport;
    ++pointer.pointer_depth;
    const auto address = make_value(build, pointer, span);
    I allocate{};
    allocate.kind = I::Kind::Allocate; allocate.result = address; allocate.type = pointer;
    allocate.operand_type = transport; allocate.span = span;
    // The earliest capture dominates all success/failure paths. The allocation
    // must be there, not in the final success block whose type is now known.
    build.function.blocks.at(build.arrow_capture_origin.index()).instructions.push_back(std::move(allocate));
    const auto success = build.current_block;
    const auto continuation = add_block(build);
    build.current_block = success;
    const auto emit = [&](usize index, Value::ID payload) {
        const auto wrapped = make_value(build, transport, span);
        I construct{};
        construct.kind = I::Kind::MakeResult; construct.result = wrapped; construct.type = transport;
        construct.result_alternative_index = index; construct.span = span;
        if (payload) construct.arguments.push_back(payload);
        append_instruction(build, std::move(construct));
        I store{};
        store.kind = I::Kind::Store; store.type = transport; store.arguments = {address, wrapped}; store.span = span;
        append_instruction(build, std::move(store));
        build.function.blocks.at(build.current_block.index()).terminator = Term {
            .kind = Term::Kind::Branch, .target = continuation, .span = span};
    };
    if (ordinary) {
        auto copied = copy_for_value(build, ordinary, span);
        if (!copied) return copied;
        ordinary = *copied;
    }
    emit(0, ordinary);
    for (const auto& failure : build.captured_arrow_failures) {
        build.current_block = failure.block;
        const auto index = std::find(alternatives.begin() + 1, alternatives.end(), failure.type) - alternatives.begin();
        emit(static_cast<usize>(index), failure.payload);
    }
    build.current_block = continuation;
    const auto result = make_value(build, transport, span);
    I load{};
    load.kind = I::Kind::Load; load.result = result; load.type = transport; load.arguments = {address}; load.span = span;
    append_instruction(build, std::move(load));
    build.raised_outcomes.insert(result);
    const auto* ordinary_definition = program.find(alternatives.front().class_type);
    if (!alternatives.front().pointer_depth && ordinary_definition && ordinary_definition->result_type &&
        !ordinary_definition->failure_transport) build.mixed_arrow_outcomes.insert(result);
    return result;
}

core::Result<void> ast_lowerer::lower_yield(FunctionBuild& build,
    frontend::ast::Expression::ID expression, SourceSpan span) {
    if (build.dispatch_targets.empty())
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "yield requires an enclosing dispatch"});
    const auto target = build.dispatch_targets.back();
    if (target.construction)
        return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span, "construction failure recovery is not supported"});
    // The yield's result must be established before destroying objects used
    // to produce it. This is a separate full expression in the handler.
    struct YieldExpression {
        FunctionBuild& build;
        explicit YieldExpression(FunctionBuild& state) : build(state) { ++build.expression_depth; }
        ~YieldExpression() { --build.expression_depth; }
    } receiving_expression(build);
    Value::ID value {};
    if (expression.kind) {
        auto result = lower_expression(build, expression, target.has_expected ? target.type : Type {});
        if (!result) return std::unexpected(result.error());
        value = *result;
    }
    return emit_dispatch_yield(build, value, span, true);
}

core::Result<void> ast_lowerer::emit_dispatch_yield(FunctionBuild& build, Value::ID value, SourceSpan span, bool finish_expression) {
    auto& target = build.dispatch_targets.back();
    auto type = value ? build.value_types.at(value) : builtin_type(frontend::Token::Kind::kw_void);
    if (value && type.reference_access && target.has_expected && !target.type.reference_access) {
        auto loaded = read_designation(build, value, span);
        if (!loaded) return std::unexpected(loaded.error());
        value = *loaded;
        type = build.value_types.at(value);
    }
    if (target.type == Type{}) target.type = type;
    if (target.type != type) {
        if (!target.has_expected || !value || is_void_type(target.type))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "dispatch yields disagree on result type"});
        auto converted = target.type.reference_access && type.reference_access
            ? qualify_reference(build, value, target.type, span)
            : convert_implicit(build, value, target.type, span);
        if (!converted) return std::unexpected(converted.error());
        value = *converted;
    }
    if (value) {
        if (!target.storage) {
            auto pointer = target.type;
            ++pointer.pointer_depth;
            pointer.reference_access = 0;
            target.storage = make_value(build, pointer, span);
            Function::Instruction allocation {};
            allocation.kind = Function::Instruction::Kind::Allocate;
            allocation.result = target.storage;
            allocation.type = pointer;
            allocation.operand_type = target.type;
            allocation.span = span;
            build.function.blocks.at(target.origin.index()).instructions.push_back(std::move(allocation));
        }
        auto copied = copy_for_value(build, value, span);
        if (!copied) return std::unexpected(copied.error());
        Function::Instruction store {};
        store.kind = Function::Instruction::Kind::Store;
        store.type = target.type;
        store.arguments = {target.storage, *copied};
        store.span = span;
        append_instruction(build, std::move(store));
    }
    if (finish_expression) {
        auto temporaries = cleanup_expression_temporaries(build, span, true);
        if (!temporaries) return temporaries;
    }
    auto cleanup = lower_scope_destruction(build, target.scope_depth, span);
    if (!cleanup) return cleanup;
    target.reached = true;
    build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator {
        .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = target.continuation, .span = span};
    build.function.has_return = true;
    return {};
}

core::Result<Value::ID> ast_lowerer::lower_result_dispatch(FunctionBuild& build,
    const frontend::ast::expr::ResultDispatch& dispatch, SourceSpan span, Type expected) {
    const auto saved_capture = build.failure_capture;
    const bool saved_arrow_dispatch = build.arrow_dispatch_active;
    build.arrow_dispatch_active = true;
    auto saved_failures = std::move(build.captured_arrow_failures);
    const auto saved_origin = build.arrow_capture_origin;
    build.captured_arrow_failures.clear();
    build.arrow_capture_origin = {};
    build.failure_capture = dispatch.operand.span;
    auto result = lower_expression(build, dispatch.operand);
    if (result && !build.captured_arrow_failures.empty())
        result = merge_captured_arrow_outcomes(build, *result, span);
    build.failure_capture = saved_capture;
    build.arrow_dispatch_active = saved_arrow_dispatch;
    build.captured_arrow_failures = std::move(saved_failures);
    build.arrow_capture_origin = saved_origin;
    if (!result) {
        return std::unexpected(result.error());
    }

    return dispatch_result(build, dispatch, *result, span, expected);
}

core::Result<Value::ID> ast_lowerer::dispatch_result(FunctionBuild& build,
    const frontend::ast::expr::ResultDispatch& dispatch, Value::ID outcome, SourceSpan span, Type expected) {
    // Keep the existing dispatch implementation shared by construction
    // expressions and declaration-site dispatch.
    const auto result = &outcome;
    if (!*result) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "dispatch operand has no result"});
    const bool failure = build.raised_outcomes.erase(*result) != 0;
    bool mixed_arrow = build.mixed_arrow_outcomes.erase(*result) != 0;
    std::optional<FunctionBuild::ConstructorOutcome> construction;
    if (auto found = build.constructor_outcomes.find(*result); found != build.constructor_outcomes.end()) {
        construction = found->second;
        build.constructor_outcomes.erase(found);
    }
    const Type source_type = build.value_types.at(*result);
    const ClassDefinition* source_definition = program.find(source_type.class_type);
    if (source_type.pointer_depth != 0 || source_definition == nullptr || !source_definition->result_type) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "result dispatch requires a result value"});
    }

    const std::vector<Type> alternatives = source_definition->result_alternatives;
    if (alternatives.empty()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "result type has no alternatives"});
    }

    const Function::BasicBlock::ID origin = build.current_block;
    const Function::BasicBlock::ID continuation = add_block(build);
    build.current_block = origin;

    if (dispatch.kind == frontend::ast::expr::ResultDispatch::Alternative) {
        if (failure) return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "raised failures require compound dispatch"});
        auto target = resolve_body_type(build, dispatch.target, span);
        if (!target) {
            return std::unexpected(target.error());
        }

        usize target_index = alternatives.size();
        for (usize index = 0; index < alternatives.size(); ++index) {
            if (alternatives[index] == *target) {
                if (target_index != alternatives.size()) {
                    return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                                       "result dispatch target matches multiple alternatives"});
                }
                target_index = index;
            }
        }
        if (target_index == alternatives.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                               "result dispatch target is not an alternative"});
        }

        for (usize index = 0; index < alternatives.size(); ++index) {
            if (index + 1 == alternatives.size()) {
                if (index == target_index) {
                    break;
                }
                auto propagated = propagate_result_alternative(build, *result, source_type, index, span);
                if (!propagated) {
                    return std::unexpected(propagated.error());
                }
                break;
            }

            const Function::BasicBlock::ID test = build.current_block;
            const Function::BasicBlock::ID matched = add_block(build);
            const Function::BasicBlock::ID next = add_block(build);
            build.current_block = test;
            const Value::ID condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
            Function::Instruction check{};
            check.kind = Function::Instruction::Kind::ResultAlternativeCheck;
            check.result = condition;
            check.type = builtin_type(frontend::Token::Kind::kw_bool);
            check.operand_type = source_type;
            check.result_alternative_index = index;
            check.arguments.push_back(*result);
            check.span = span;
            append_instruction(build, std::move(check));
            Function::BasicBlock::Terminator& branch = build.function.blocks.at(test.index()).terminator;
            branch.kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch;
            branch.condition = condition;
            branch.target = matched;
            branch.alternate_target = next;
            branch.span = span;

            build.current_block = matched;
            if (index == target_index) {
                build.function.blocks.at(matched.index()).terminator.kind = Function::BasicBlock::Terminator::Kind::Branch;
                build.function.blocks.at(matched.index()).terminator.target = continuation;
                build.function.blocks.at(matched.index()).terminator.span = span;
            } else {
                auto propagated = propagate_result_alternative(build, *result, source_type, index, span);
                if (!propagated) {
                    return std::unexpected(propagated.error());
                }
            }
            build.current_block = next;
        }

        if (target_index == alternatives.size() - 1) {
            build.function.blocks.at(build.current_block.index()).terminator.kind = Function::BasicBlock::Terminator::Kind::Branch;
            build.function.blocks.at(build.current_block.index()).terminator.target = continuation;
            build.function.blocks.at(build.current_block.index()).terminator.span = span;
        }

        build.current_block = continuation;
        build.function.has_return = false;
        return lower_result_payload(build, *result, source_type, target_index, span);
    }

    // A compound dispatch over a temporary union owns the union for the
    // duration of the selected branch. A case binding designates its actual
    // payload; it is not an independent object.
    Value::ID temporary_union{};
    if (!failure && !build.designated_values.contains(*result)) {
        auto pointer = source_type;
        ++pointer.pointer_depth;
        temporary_union = make_value(build, pointer, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = temporary_union;
        allocation.type = pointer;
        allocation.operand_type = source_type;
        allocation.span = span;
        append_instruction(build, std::move(allocation));
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = source_type;
        store.arguments = {temporary_union, *result};
        store.span = span;
        append_instruction(build, std::move(store));
        build.designated_values.emplace(*result, temporary_union);
        consume_associated_value(build, *result, span);
    }
    if (failure && !construction) {
        const auto* ordinary = program.find(alternatives.front().class_type);
        if (ordinary && ordinary->result_type && !ordinary->failure_transport && !alternatives.front().pointer_depth)
            mixed_arrow = true;
    }
    if (dispatch.target) {
        auto explicit_type = resolve_body_type(build, dispatch.target, span);
        if (!explicit_type) return std::unexpected(explicit_type.error());
        expected = *explicit_type;
    }
    const usize missing = dispatch.branches.size();
    using Channel = frontend::ast::expr::ResultDispatch::Branch::Channel;
    usize default_index = missing;
    usize ordinary_default = missing, raised_default = missing;
    // A final tagged-union result remains an ordinary union even if evaluating
    // its receiver raised failures. Apply the same case/default clauses to
    // each result domain without confusing ordinary payloads with raised ones.
    auto ordinary_dispatch = dispatch;
    ordinary_dispatch.branches.clear();
    std::vector<Type> ordinary_alternatives;
    if (mixed_arrow) ordinary_alternatives = program.find(alternatives.front().class_type)->result_alternatives;
    std::vector<usize> branch_for_alternative(alternatives.size(), missing);
    for (usize branch_index = 0; branch_index < dispatch.branches.size(); ++branch_index) {
        if (!dispatch.branches[branch_index].type) {
            const auto& branch = dispatch.branches[branch_index];
            if (branch.channel != Channel::Raised) {
                if (ordinary_default != missing)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, branch.span, "duplicate ordinary default result dispatch branch"});
                ordinary_default = branch_index;
                if (mixed_arrow) ordinary_dispatch.branches.push_back(branch);
            }
            if (branch.channel != Channel::Ordinary) {
                if (raised_default != missing)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, branch.span, "duplicate raised default result dispatch branch"});
                raised_default = branch_index;
            }
            continue;
        }
        auto branch_type = resolve_body_type(build, dispatch.branches[branch_index].type, dispatch.branches[branch_index].span);
        if (!branch_type) {
            return std::unexpected(branch_type.error());
        }

        bool matched = false;
        // Transport slot zero contains the entire ordinary result. Raised
        // slots remain separate even when a typed case matches both channels.
        for (usize index = failure && (mixed_arrow || construction) ? 1 : 0; index < alternatives.size(); ++index) {
            if (alternatives[index] != *branch_type) continue;
            if (branch_for_alternative[index] != missing)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, dispatch.branches[branch_index].span,
                    "result dispatch branch is unknown or duplicated"});
            branch_for_alternative[index] = branch_index;
            matched = true;
        }
        const bool ordinary_match = mixed_arrow &&
            std::find(ordinary_alternatives.begin(), ordinary_alternatives.end(), *branch_type) != ordinary_alternatives.end();
        if (ordinary_match) ordinary_dispatch.branches.push_back(dispatch.branches[branch_index]);
        if (!matched && !ordinary_match)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, dispatch.branches[branch_index].span,
                "result dispatch branch is unknown or duplicated"});
    }

    // A channel-qualified ordinary default explicitly handles even a
    // scalar ordinary result. The unqualified default on a failure-only
    // scalar dispatch retains its existing raised-only fallback behavior.
    if (failure && !mixed_arrow && !construction && branch_for_alternative.front() == missing &&
        ordinary_default != missing && dispatch.branches[ordinary_default].channel == Channel::Ordinary)
        branch_for_alternative.front() = ordinary_default;

    const bool implicit_success = failure && !mixed_arrow && branch_for_alternative.front() == missing;
    bool reaches_continuation = implicit_success;
    // An ordinary scalar result not covered by a typed case passes through.
    if (implicit_success && !construction && expected == Type{}) expected = alternatives.front();
    const auto depth = build.dispatch_targets.size();
    build.dispatch_targets.push_back({origin, continuation, build.scopes.size(), expected, {}, expected != Type{}, false, construction.has_value()});
    struct TargetGuard {
        FunctionBuild& build;
        usize depth;
        ~TargetGuard() { build.dispatch_targets.resize(depth); }
    } target_guard {build, depth};

    // A statically typed trivial join slot is private scratch storage for
    // this full expression. Its allocation dominates every handler, including
    // those that return or continue without yielding a value. Register it
    // before handlers are lowered, so their nonlocal transfers end its
    // lifetime, while ordinary yields preserve it until the continuation
    // loads the value. No class or reference payload ownership is changed.
    const auto expected_kind = builtin_kind(expected);
    const bool registered_join_storage = program.state_proofs && !construction &&
        expected != Type{} && !expected.reference_access &&
        (expected.pointer_depth || (expected_kind != frontend::Token::Kind::none &&
                                    expected_kind != frontend::Token::Kind::kw_void));
    if (registered_join_storage) {
        auto& target = build.dispatch_targets.back();
        auto pointer = expected;
        ++pointer.pointer_depth;
        pointer.reference_access = 0;
        target.storage = make_value(build, pointer, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = target.storage;
        allocation.type = pointer;
        allocation.operand_type = expected;
        allocation.span = span;
        build.function.blocks.at(origin.index()).instructions.push_back(std::move(allocation));
        build.expression_temporaries.push_back({expected, target.storage, {}, build.scopes.size(),
            build.scopes.empty() ? usize{0} : build.scopes.back().size()});
    }

    default_index = failure ? raised_default : ordinary_default;
    for (usize alternative_index = 0; alternative_index < alternatives.size(); ++alternative_index) {
        const bool ordinary_slot = failure && alternative_index == 0;
        const usize branch_index = branch_for_alternative[alternative_index] == missing
            ? (ordinary_slot ? missing : default_index) : branch_for_alternative[alternative_index];
        if (!failure && branch_index == dispatch.branches.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                               "result dispatch is missing an alternative"});
        }

        const Function::BasicBlock::ID test = build.current_block;
        const bool has_following_alternative = alternative_index + 1 < alternatives.size();
        const Function::BasicBlock::ID matched = has_following_alternative ? add_block(build) : test;
        const Function::BasicBlock::ID next = has_following_alternative ? add_block(build) : Function::BasicBlock::ID{};
        if (alternative_index + 1 < alternatives.size()) {
            build.current_block = test;
            const Value::ID condition = make_value(build, builtin_type(frontend::Token::Kind::kw_bool), span);
            Function::Instruction check{};
            check.kind = Function::Instruction::Kind::ResultAlternativeCheck;
            check.result = condition;
            check.type = builtin_type(frontend::Token::Kind::kw_bool);
            check.operand_type = source_type;
            check.result_alternative_index = alternative_index;
            check.arguments.push_back(*result);
            check.span = span;
            append_instruction(build, std::move(check));
            Function::BasicBlock::Terminator& branch = build.function.blocks.at(test.index()).terminator;
            branch.kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch;
            branch.condition = condition;
            branch.target = matched;
            branch.alternate_target = next;
            branch.span = span;
        }

        build.current_block = matched;
        if (ordinary_slot && branch_index == missing) {
            if (mixed_arrow) {
                auto payload = lower_result_payload(build, *result, source_type, 0, span);
                if (!payload) return payload;
                auto lowered = ordinary_dispatch.branches.empty() ? payload : dispatch_result(build, ordinary_dispatch, *payload, span, expected);
                if (!lowered) return lowered;
                if (build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
                    auto yielded = emit_dispatch_yield(build, *lowered, span);
                    if (!yielded) return std::unexpected(yielded.error());
                }
            } else if (construction) {
                build.function.blocks.at(matched.index()).terminator = Function::BasicBlock::Terminator {
                    .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
            } else {
                auto payload = lower_result_payload(build, *result, source_type, 0, span);
                if (!payload) return payload;
                auto yielded = emit_dispatch_yield(build, *payload, span);
                if (!yielded) return std::unexpected(yielded.error());
                // The implicit success is lowered before any raised handler.
                // Its scalar join slot is scratch storage for this full
                // expression; even a handler that continues the outer loop
                // must end it before the site is evaluated again.
                const auto& target=build.dispatch_targets.back();
                const auto kind=builtin_kind(target.type);
                if (program.state_proofs && !registered_join_storage && target.storage &&
                    (target.type.pointer_depth || (kind!=frontend::Token::Kind::none && kind!=frontend::Token::Kind::kw_void)))
                    build.expression_temporaries.push_back({target.type, target.storage, {}, build.scopes.size(),
                        build.scopes.empty() ? usize{0} : build.scopes.back().size()});
            }
            build.current_block = next;
            continue;
        }
        if (failure && branch_index == missing) {
            if (build.terminate_escaping_failure) {
                build.function.blocks.at(matched.index()).terminator = {
                    .kind = Function::BasicBlock::Terminator::Kind::Terminate, .span = span};
                if (has_following_alternative) build.current_block = next;
                continue;
            }
            const auto payload_type = alternatives[alternative_index];
            if (build.failure_probe) {
                auto included = include_inferred_failure(build, payload_type, span);
                if (!included) return std::unexpected(included.error());
            }
            const auto destination = std::find(build.failure_types.begin(), build.failure_types.end(), payload_type);
            if (destination == build.failure_types.end())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "unhandled raised failure requires a declared failure type"});
            auto payload = lower_result_payload(build, *result, source_type, alternative_index, span);
            if (!payload) return payload;
            auto propagated = emit_return(build, *payload, span, static_cast<usize>(destination - build.failure_types.begin()) + 1);
            if (!propagated) return std::unexpected(propagated.error());
            if (has_following_alternative) build.current_block = next;
            continue;
        }
        const auto& branch_syntax = dispatch.branches[branch_index];
        auto payload = lower_result_payload(build, *result, source_type, alternative_index, branch_syntax.span);
        if (!payload) {
            return std::unexpected(payload.error());
        }
        if (branch_syntax.name && !*payload) return std::unexpected(core::Error{core::ErrorCode::SemanticError, branch_syntax.span, "cannot bind a void dispatch alternative"});
        const auto outer_scopes = build.scopes;
        build.scopes.emplace_back();
        if (temporary_union)
            build.scopes.back().push_back(LocalBinding{{}, {}, temporary_union, source_type});
        const auto alternative_type = alternatives[alternative_index];
        // An ordinary payload in slot zero is a value, not the pointer-owned
        // raised payload representation. Materialize its designation for the
        // handler, with branch-local ownership unless explicitly relocated.
        // An ordinary reference already designates its original object.
        Value::ID local_ordinary_owner{};
        if (ordinary_slot && *payload && !alternative_type.reference_access) {
            auto pointer = alternative_type;
            ++pointer.pointer_depth;
            local_ordinary_owner = make_value(build, pointer, branch_syntax.span);
            Function::Instruction allocation{};
            allocation.kind = Function::Instruction::Kind::Allocate;
            allocation.result = local_ordinary_owner;
            allocation.type = pointer;
            allocation.operand_type = alternative_type;
            allocation.span = branch_syntax.span;
            append_instruction(build, std::move(allocation));
            Function::Instruction store{};
            store.kind = Function::Instruction::Kind::Store;
            store.type = alternative_type;
            store.arguments = {local_ordinary_owner, *payload};
            store.span = branch_syntax.span;
            append_instruction(build, std::move(store));
            consume_associated_value(build, *payload, branch_syntax.span);
            build.designated_values.insert_or_assign(*payload, local_ordinary_owner);
            build.scopes.back().push_back(LocalBinding{{}, {}, local_ordinary_owner, alternative_type});
        }
        const bool owning_payload = failure && alternative_index != 0 &&
            program.result_storage_type(source_type, alternative_index) != alternatives[alternative_index];
        if (owning_payload) {
            // The anonymous owner is destroyed on every branch exit; the
            // optional source-level binding merely borrows its designation.
            LocalBinding owner{{}, {}, *payload, alternatives[alternative_index]};
            owner.owns_failure_storage = true;
            build.scopes.back().push_back(owner);
        }
        if (branch_syntax.name && *payload) {
            Type payload_type = alternatives[alternative_index];
            if (owning_payload) {
                auto& binding = build.scopes.back().emplace_back(LocalBinding{branch_syntax.name, {}, *payload, payload_type, false, true});
                binding.temporary_union_owner = *payload;
            } else if (payload_type.reference_access) {
                bool readonly = payload_type.reference_access == 1;
                payload_type.reference_access = 0;
                payload_type.remove_pointers();
                build.scopes.back().push_back(LocalBinding{branch_syntax.name, {}, *payload, payload_type, false, true, readonly});
            } else if (auto found = build.designated_values.find(*payload);
                       found != build.designated_values.end() && found->second) {
                auto& binding = build.scopes.back().emplace_back(LocalBinding{branch_syntax.name, {}, found->second, payload_type,
                    false, true, build.readonly_designations.contains(*payload)});
                binding.temporary_union_owner = local_ordinary_owner ? local_ordinary_owner : temporary_union;
            } else {
                build.scopes.back().push_back(LocalBinding{branch_syntax.name, *payload, {}, payload_type, false, true});
            }
            describe_local(build.scopes.back().back(), branch_syntax.span, core::SemanticKind::variable);
        }

        // Each statement in a dispatch handler has its own full expression.
        // Keep the enclosing expression's registered objects available for a
        // return, raise, or loop transfer, but outside normal handler cleanup.
        struct HandlerExpressions {
            FunctionBuild& build;
            usize depth;
            usize floor;
            usize boundary;
            explicit HandlerExpressions(FunctionBuild& state)
                : build(state), depth(state.expression_depth), floor(state.expression_temporary_floor),
                  boundary(state.expression_temporaries.size()) {
                build.expression_depth = 0;
                build.expression_temporary_floor = boundary;
            }
            ~HandlerExpressions() {
                // Every handler path explicitly transfers control. Its
                // temporaries are already discharged on that path; sibling
                // handlers do not inherit their compile-time registry entries.
                if (build.expression_temporaries.size() > boundary)
                    build.expression_temporaries.resize(boundary);
                build.expression_depth = depth;
                build.expression_temporary_floor = floor;
            }
        } handler_expressions(build);
        if (branch_syntax.action == frontend::ast::expr::ResultDispatch::Compound) {
            auto lowered = lower_statement(build, branch_syntax.statement);
            if (!lowered) return std::unexpected(lowered.error());
            if (build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, branch_syntax.span,
                    "dispatch branch must explicitly transfer control"});
            }
        } else if (branch_syntax.action == frontend::ast::expr::ResultDispatch::Return) {
            auto returned = lower_return(build, branch_syntax.expression, branch_syntax.span);
            if (!returned) return std::unexpected(returned.error());
        } else if (branch_syntax.action == frontend::ast::expr::ResultDispatch::Raise) {
            auto raised = lower_raise(build, branch_syntax.expression, branch_syntax.span);
            if (!raised) return std::unexpected(raised.error());
        } else {
            if (construction)
                return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, branch_syntax.span,
                    "construction failure recovery is not supported"});
            auto yielded = lower_yield(build, branch_syntax.expression, branch_syntax.span);
            if (!yielded) return std::unexpected(yielded.error());
        }
        build.scopes = outer_scopes;
        if (has_following_alternative) {
            build.current_block = next;
        }
    }

    const auto target = build.dispatch_targets.back();
    reaches_continuation = reaches_continuation || target.reached;
    build.current_block = continuation;
    build.function.has_return = !reaches_continuation;
    if (!reaches_continuation) {
        auto& terminator = build.function.blocks.at(continuation.index()).terminator;
        terminator.kind = Function::BasicBlock::Terminator::Kind::Unreachable;
        terminator.span = span;
    }
    if (construction) {
        // Only the success branch can reach here: recovery-yield is rejected
        // above rather than exposing storage whose construction failed.
        if (construction->placement) return construction->address;
        const auto value = make_value(build, construction->type, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.result = value;
        load.type = construction->type;
        load.span = span;
        load.arguments = {construction->address};
        append_instruction(build, std::move(load));
        build.construction_storage.emplace(value, construction->address);
        return value;
    }
    if (target.storage && reaches_continuation) {
        auto value = make_value(build, target.type, span);
        Function::Instruction load {};
        load.kind = Function::Instruction::Kind::Load;
        load.result = value;
        load.type = target.type;
        load.arguments = {target.storage};
        load.span = span;
        append_instruction(build, std::move(load));
        if (!target.type.pointer_depth && builtin_kind(target.type) == frontend::Token::Kind::none)
            build.construction_storage.emplace(value, target.storage);
        return value;
    }
    return Value::ID{};
}

} // namespace intermediate
