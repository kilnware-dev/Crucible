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
        if (std::find(build.failure_types.begin(), build.failure_types.end(), alternatives[index]) == build.failure_types.end())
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
    const auto continuation = add_block(build);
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

core::Result<Value::ID> ast_lowerer::lower_result_dispatch(FunctionBuild& build,
    const frontend::ast::expr::ResultDispatch& dispatch, SourceSpan span) {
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

    return dispatch_result(build, dispatch, *result, span);
}

core::Result<Value::ID> ast_lowerer::dispatch_result(FunctionBuild& build,
    const frontend::ast::expr::ResultDispatch& dispatch, Value::ID outcome, SourceSpan span) {
    // Keep the existing dispatch implementation shared by construction
    // expressions and declaration-site dispatch.
    const auto result = &outcome;
    if (!*result) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "dispatch operand has no result"});
    const bool failure = build.raised_outcomes.erase(*result) != 0;
    const bool mixed_arrow = build.mixed_arrow_outcomes.erase(*result) != 0;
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
    const usize missing = dispatch.branches.size();
    usize default_index = missing;
    bool reaches_continuation = failure && !mixed_arrow;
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
            if (default_index != missing)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, dispatch.branches[branch_index].span,
                    "duplicate default result dispatch branch"});
            default_index = branch_index;
            if (mixed_arrow) ordinary_dispatch.branches.push_back(dispatch.branches[branch_index]);
            continue;
        }
        auto branch_type = resolve_body_type(build, dispatch.branches[branch_index].type, dispatch.branches[branch_index].span);
        if (!branch_type) {
            return std::unexpected(branch_type.error());
        }

        usize alternative_index = alternatives.size();
        for (usize index = failure ? 1 : 0; index < alternatives.size(); ++index) {
            if (alternatives[index] == *branch_type) {
                alternative_index = index;
                break;
            }
        }
        const bool ordinary_match = mixed_arrow &&
            std::find(ordinary_alternatives.begin(), ordinary_alternatives.end(), *branch_type) != ordinary_alternatives.end();
        if (ordinary_match) ordinary_dispatch.branches.push_back(dispatch.branches[branch_index]);
        if (alternative_index == alternatives.size() && ordinary_match) continue;
        if (alternative_index == alternatives.size() || branch_for_alternative[alternative_index] != dispatch.branches.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, dispatch.branches[branch_index].span,
                                               "result dispatch branch is unknown or duplicated"});
        }
        branch_for_alternative[alternative_index] = branch_index;
    }

    for (usize alternative_index = 0; alternative_index < alternatives.size(); ++alternative_index) {
        const usize branch_index = branch_for_alternative[alternative_index] == missing ? default_index : branch_for_alternative[alternative_index];
        if (!(failure && alternative_index == 0) && branch_index == dispatch.branches.size()) {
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
        if (failure && alternative_index == 0) {
            if (mixed_arrow) {
                auto payload = lower_result_payload(build, *result, source_type, 0, span);
                if (!payload) return payload;
                auto lowered = dispatch_result(build, ordinary_dispatch, *payload, span);
                if (!lowered) return lowered;
                if (build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
                    reaches_continuation = true;
                    build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
                        .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
                }
            } else {
                build.function.blocks.at(matched.index()).terminator = Function::BasicBlock::Terminator{
                    .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = continuation, .span = span};
            }
            build.current_block = next;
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
                build.scopes.back().push_back(LocalBinding{branch_syntax.name, {}, *payload, payload_type, false, true});
            } else if (payload_type.reference_access) {
                bool readonly = payload_type.reference_access == 1;
                payload_type.reference_access = 0;
                --payload_type.pointer_depth;
                build.scopes.back().push_back(LocalBinding{branch_syntax.name, {}, *payload, payload_type, false, true, readonly});
            } else if (auto found = build.designated_values.find(*payload);
                       found != build.designated_values.end() && found->second) {
                auto& binding = build.scopes.back().emplace_back(LocalBinding{branch_syntax.name, {}, found->second, payload_type,
                    false, true, build.readonly_designations.contains(*payload)});
                binding.temporary_union_owner = temporary_union;
            } else {
                build.scopes.back().push_back(LocalBinding{branch_syntax.name, *payload, {}, payload_type, false, true});
            }
            describe_local(build.scopes.back().back(), branch_syntax.span, core::SemanticKind::variable);
        }

        if (branch_syntax.action == frontend::ast::expr::ResultDispatch::Compound) {
            auto lowered = lower_statement(build, branch_syntax.statement);
            if (!lowered) return std::unexpected(lowered.error());
            if (build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
                auto cleanup = lower_scope_destruction(build, build.scopes.size() - 1, branch_syntax.span);
                if (!cleanup) return std::unexpected(cleanup.error());
                auto& terminator = build.function.blocks.at(build.current_block.index()).terminator;
                if (construction)
                    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, branch_syntax.span,
                        "construction failure recovery requires a value-yield merge; use return or raise"});
                reaches_continuation = true;
                terminator.kind = Function::BasicBlock::Terminator::Kind::Branch;
                terminator.target = continuation;
                terminator.span = branch_syntax.span;
            }
        } else if (branch_syntax.action == frontend::ast::expr::ResultDispatch::Return) {
            auto returned = lower_return(build, branch_syntax.expression, branch_syntax.span);
            if (!returned) return std::unexpected(returned.error());
        } else if (branch_syntax.action == frontend::ast::expr::ResultDispatch::Raise) {
            auto raised = lower_raise(build, branch_syntax.expression, branch_syntax.span);
            if (!raised) return std::unexpected(raised.error());
        } else {
            if (construction || branch_syntax.expression.kind || (failure && !mixed_arrow && !is_void_type(alternatives.front()))) {
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, branch_syntax.span,
                    "dispatch yield values require a merge value; only yield of void is supported"});
            }
            auto cleanup = lower_scope_destruction(build, build.scopes.size() - 1, branch_syntax.span);
            if (!cleanup) return std::unexpected(cleanup.error());
            reaches_continuation = true;
            Function::BasicBlock::Terminator& terminator = build.function.blocks.at(build.current_block.index()).terminator;
            terminator.kind = Function::BasicBlock::Terminator::Kind::Branch;
            terminator.target = continuation;
            terminator.span = branch_syntax.span;
        }
        build.scopes = outer_scopes;
        if (has_following_alternative) {
            build.current_block = next;
        }
    }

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
    if (failure && !mixed_arrow) return lower_result_payload(build, *result, source_type, 0, span);
    return Value::ID{};
}

} // namespace intermediate
