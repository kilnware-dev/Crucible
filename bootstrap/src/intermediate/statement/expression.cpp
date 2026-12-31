#include "intermediate/statement_lowering.hpp"
#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/member_access.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/narrow_string.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/declaration.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "frontend/ast/stmt/expression.hpp"
#include "frontend/ast/stmt/conditional.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/loop_control.hpp"

namespace intermediate {

// Return/raise payload initialization may borrow from an argument temporary.
// Keep that temporary live until emit_return establishes the payload.
struct PayloadExpression {
    FunctionBuild& build;
    explicit PayloadExpression(FunctionBuild& state) : build(state) { ++build.expression_depth; }
    ~PayloadExpression() { --build.expression_depth; }
};

// Only an operation selected at the statement's root grants permission.
// A nested marked call might yield the same IR value (e.g. unary plus), and
// a raised call might yield a different IR value on success. Neither changes
// the identity of the source operation.
void ast_lowerer::record_discardable_operation(FunctionBuild& build, SourceSpan span, bool discardable) {
    if (!discardable) return;
    const auto root = build.temporary_scope_root;
    if (!root.kind || root.span.file != span.file || root.span.offset != span.offset || root.span.length != span.length)
        return;
    using namespace frontend::ast;
    if (root.kind == context.expressions.kind<expr::Call>() || root.kind == context.expressions.kind<expr::Binary>() ||
        root.kind == context.expressions.kind<expr::Unary>() || root.kind == context.expressions.kind<expr::Subscript>())
        build.discardable_root = true;
}

// The AST removes grouping parentheses; a nested marked call grants nothing.
core::Result<void> ast_lowerer::lower_unused_expression(FunctionBuild& build, frontend::ast::Expression::ID expression) {
    // A standalone call is a full-expression. Its materialized argument
    // temporaries belong to this scope, including on early failure returns.
    const auto previous = build.temporary_scope_root;
    const auto previous_discardable = build.discardable_root;
    build.temporary_scope_root = expression;
    build.discardable_root = false;
    build.scopes.emplace_back();
    const bool full = build.expression_depth++ == 0;
    auto lowered = lower_unused_expression_body(build, expression);
    --build.expression_depth;
    if (lowered && build.function.blocks.at(build.current_block.index()).terminator.kind ==
        Function::BasicBlock::Terminator::Kind::None) {
        if (full && !build.expression_temporaries.empty())
            lowered = cleanup_expression_temporaries(build, expression.span, true);
        if (lowered) lowered = lower_scope_destruction(build, build.scopes.size() - 1, expression.span);
    }
    build.scopes.pop_back();
    build.temporary_scope_root = previous;
    build.discardable_root = previous_discardable;
    return lowered;
}

core::Result<void> ast_lowerer::lower_unused_expression_body(FunctionBuild& build, frontend::ast::Expression::ID expression) {
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
        if (unary.operation == frontend::Token::Kind::punc_dollar) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "unused relocation result; use 'discard' to explicitly relinquish it"});
        }
    }
    auto value = lower_expression(build, expression);
    if (!value) return std::unexpected(value.error());
    if (!*value || is_void_type(build.value_types.at(*value))) return {};

    using K = frontend::Token::Kind;
    using namespace frontend::ast;
    if (expression.kind == context.expressions.kind<expr::AssociatedBlock>())
        return destroy_unused_value(build, *value, expression.span);
    if (expression.kind == context.expressions.kind<expr::New>()) return {};
    if (build.discardable_root) return destroy_unused_value(build, *value, expression.span);
    if (expression.kind == context.expressions.kind<expr::Unary>()) {
        const auto op = context.expressions.get<expr::Unary>(expression).operation;
        if (op == K::punc_plusplus || op == K::punc_minusminus)
            return destroy_unused_value(build, *value, expression.span);
    }
    if (expression.kind == context.expressions.kind<expr::Binary>()) {
        const auto op = context.expressions.get<expr::Binary>(expression).operation;
        switch (op) {
        case K::punc_equal: case K::punc_plusequal: case K::punc_minusequal:
        case K::punc_starequal: case K::punc_slashequal: case K::punc_percentequal:
        case K::punc_ampersandequal: case K::punc_pipeequal: case K::punc_caretequal:
        case K::punc_lchevron_lchevron_equal: case K::punc_rchevron_rchevron_equal:
            return destroy_unused_value(build, *value, expression.span);
        default: break;
        }
    }
    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
        "unused non-void result; use 'discard' to explicitly ignore it"});
}

core::Result<void> ast_lowerer::emit_return(FunctionBuild& build, Value::ID value, SourceSpan span, usize failure_index) {
    for (const auto& associated : build.associated_scopes)
        if (!associated.permits_exit)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "return or failure propagation across a value-producing associated block is not supported"});
    auto copied = copy_for_value(build, value, span);
    if (!copied) return std::unexpected(copied.error());
    value = *copied;
    if (!build.failure_types.empty()) {
        const auto wrapped = make_value(build, build.function.return_type, span);
        Function::Instruction construct{};
        construct.kind = Function::Instruction::Kind::MakeResult;
        construct.result = wrapped;
        construct.type = build.function.return_type;
        construct.result_alternative_index = failure_index;
        construct.span = span;
        if (value) construct.arguments.push_back(value);
        append_instruction(build, std::move(construct));
        value = wrapped;
    }
    auto cleanup = lower_transfer_destruction(build, 0, 0, span);
    if (!cleanup) return cleanup;
    if (failure_index) {
        // Only subobjects whose initialization completed are alive on this
        // path. Never invoke the failed complete object's destructor.
        for (auto member = build.constructed_members.rbegin(); member != build.constructed_members.rend(); ++member) {
            auto destroyed = destroy_object(build, member->type, member->address, span);
            if (!destroyed) return destroyed;
        }
    }
    auto& terminator = build.function.blocks.at(build.current_block.index()).terminator;
    terminator.kind = Function::BasicBlock::Terminator::Kind::Return;
    terminator.value = value;
    terminator.span = span;
    build.function.has_return = true;
    return {};
}

core::Result<void> ast_lowerer::lower_raise(FunctionBuild& build, frontend::ast::Expression::ID expression, SourceSpan span) {
    if (build.function.abstract_contract) {
        if (expression.kind != context.expressions.kind<frontend::ast::expr::String>())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "abstract contract raise requires a diagnostic string literal"});
        const auto& literal = context.expressions.get<frontend::ast::expr::String>(expression);
        auto message = literal.decoded ? literal.decoded : frontend::decode_narrow_string(sources.identifier_table().find(literal.value));
        if (!message)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "abstract contract diagnostic requires a narrow string"});
        auto& term = build.function.blocks.at(build.current_block.index()).terminator;
        term.kind = Function::BasicBlock::Terminator::Kind::Unreachable;
        term.span = span;
        term.abstract_diagnostic = std::move(*message);
        return {};
    }
    PayloadExpression full_expression(build);
    const auto saved = build.raise_operand;
    build.raise_operand = expression.span;
    std::optional<LValue> named;
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Reference>() ||
        expression.kind == context.expressions.kind<frontend::ast::expr::MemberAccess>() ||
        expression.kind == context.expressions.kind<frontend::ast::expr::Subscript>()) {
        auto location = lower_lvalue(build, expression);
        if (location) named = *location;
    }
    auto value = named ? core::Result<Value::ID>{Value::ID{}} : lower_expression(build, expression);
    build.raise_operand = saved;
    if (!value) return std::unexpected(value.error());
    if (!named && !*value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "raise requires a payload"});
    const auto type = named ? named->type : build.value_types.at(*value);
    if (build.failure_probe) {
        auto included = include_inferred_failure(build, type, span);
        if (!included) return included;
    }
    const auto it = std::find(build.failure_types.begin(), build.failure_types.end(), type);
    const bool terminate = build.terminate_escaping_failure;
    if (terminate && (is_void_type(type) || type.reference_access))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "raise requires an owned nonvoid payload"});
    if (!terminate && it == build.failure_types.end())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "raised payload is not in the enclosing function failure set"});
    const auto index = terminate ? usize{0} : static_cast<usize>(it - build.failure_types.begin()) + 1;
    auto storage_type = type;
    if (terminate) ++storage_type.pointer_depth;
    else storage_type = program.result_storage_type(build.function.return_type, index);
    const auto escape = [&](Value::ID payload) -> core::Result<void> {
        if (!terminate) return emit_return(build, payload, span, index);
        build.function.blocks.at(build.current_block.index()).terminator = {
            .kind = Function::BasicBlock::Terminator::Kind::Terminate, .span = span};
        build.function.has_return = true;
        return {};
    };
    if (storage_type != type) {
        auto found = build.construction_storage.find(*value);
        if (found != build.construction_storage.end() && build.failure_storage.contains(found->second)) {
            consume_associated_value(build, *value, span);
            return escape(found->second);
        }
        const auto address = make_value(build, storage_type, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = address;
        allocation.type = storage_type;
        allocation.operand_type = type;
        allocation.boolean = true;
        allocation.span = span;
        append_instruction(build, std::move(allocation));
        if (named && !type.pointer_depth && builtin_kind(type) == frontend::Token::Kind::none) {
            auto allowed = implicit_copyable(type, span);
            if (!allowed) return std::unexpected(allowed.error());
            if (!*allowed) return std::unexpected(core::Error {core::ErrorCode::SemanticError, span,
                "raising a named class payload requires explicit construction or relocation"});
            auto copied = copy_object(build, type, address, named->address, span, true);
            if (!copied) return std::unexpected(copied.error());
            return escape(address);
        }
        auto copied = copy_for_value(build, *value, span);
        if (!copied) return std::unexpected(copied.error());
        value = *copied;
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type;
        if (named) {
            const auto loaded = make_value(build, type, span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load;
            load.result = loaded;
            load.type = type;
            load.arguments = {named->address};
            load.span = span;
            append_instruction(build, std::move(load));
            value = loaded;
        }
        store.arguments = {address, *value};
        store.span = span;
        append_instruction(build, std::move(store));
        return escape(address);
    }
    if (named) {
        const auto loaded = make_value(build, type, span);
        Function::Instruction load {};
        load.kind = Function::Instruction::Kind::Load; load.result = loaded; load.type = type;
        load.span = span; load.arguments = {named->address};
        append_instruction(build, std::move(load));
        build.designated_values.emplace(loaded, named->address);
        value = loaded;
    }
    return escape(*value);
}

core::Result<void> ast_lowerer::lower_return(FunctionBuild& build, frontend::ast::Expression::ID expression, SourceSpan span) {
    PayloadExpression full_expression(build);
    if (build.result_probe) {
        Value::ID value {};
        if (expression.kind && expression.index) {
            if (expression.kind == context.expressions.kind<frontend::ast::expr::Integer>())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "inferred return literal requires a semantic type"});
            auto lowered = lower_expression(build, expression);
            if (!lowered) return std::unexpected(lowered.error());
            value = *lowered;
        }
        Type type = value ? build.value_types.at(value) : builtin_type(frontend::Token::Kind::kw_void);
        if (type.reference_access == 3) { type.remove_pointers(); type.reference_access = 0; }
        include_inferred_result(build, type);
        return emit_return(build, value, span);
    }
    if (build.deduce_lambda_result) {
        Value::ID value {};
        if (expression.kind && expression.index) {
            auto lowered = lower_expression(build, expression);
            if (!lowered) return std::unexpected(lowered.error());
            value = *lowered;
        }
        const Type result = value ? build.value_types.at(value) : builtin_type(frontend::Token::Kind::kw_void);
        build.deduced_lambda_result = true;
        build.ordinary_return_type = result;
        build.function.return_type = result;
        return emit_return(build, value, span);
    }
    const ClassDefinition* result_definition = program.find(build.ordinary_return_type.class_type);
    if (result_definition != nullptr && result_definition->result_type) {
        const std::vector<Type> result_alternatives = result_definition->result_alternatives;
        usize alternative_index = result_alternatives.size();
        Value::ID operand{};

        if (expression.kind && expression.index) {
            // Prefer a reference alternative only for a matching designation. The
            // ordinary value alternative is still selected by its semantic type.
            Type reference_target{};
            LValue designation{};
            const bool has_reference_alternative = std::any_of(result_alternatives.begin(), result_alternatives.end(), [](Type type) { return type.reference_access != 0; });
            bool marked_reference = false;
            if (has_reference_alternative && expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
                const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
                if (unary.operation == frontend::Token::Kind::punc_at) {
                    auto location = lower_lvalue(build, unary.operand);
                    if (!location) return std::unexpected(location.error());
                    designation = *location;
                    marked_reference = true;
                }
            }
            if (!marked_reference && has_reference_alternative && expression.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
                auto info = inspect_argument(build, expression);
                if (!info) return std::unexpected(info.error());
                designation = info->location;
            } else if (has_reference_alternative && (expression.kind == context.expressions.kind<frontend::ast::expr::Subscript>() ||
                       expression.kind == context.expressions.kind<frontend::ast::expr::MemberAccess>())) {
                auto location = lower_lvalue(build, expression);
                if (!location) return std::unexpected(location.error());
                designation = *location;
            }
            if (designation.address) {
                for (Type candidate : result_alternatives) {
                    if (!candidate.reference_access) continue;
                    Type designated = candidate;
                    designated.remove_pointers();
                    designated.reference_access = 0;
                    // A marker can also supply a read-only reference, but cannot upgrade access.
                    if (designated != designation.type ||
                        (candidate.reference_access == 2 && (!marked_reference || designation.readonly))) continue;
                    if (reference_target.reference_access)
                        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, expression.span, "designation matches multiple reference result alternatives"});
                    reference_target = candidate;
                }
            }
            core::Result<Value::ID> value;
            if (reference_target.reference_access) {
                value = qualify_reference(build, designation.address, reference_target, expression.span);
            } else if (designation.address) {
                if (marked_reference)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "no matching mutable reference result alternative"});
                // A designation already evaluated above must not be evaluated again.
                const auto loaded = make_value(build, designation.type, expression.span);
                Function::Instruction load{};
                load.kind = Function::Instruction::Kind::Load;
                load.type = designation.type; load.result = loaded;
                load.arguments = {designation.address}; load.span = expression.span;
                append_instruction(build, std::move(load));
                build.designated_values.emplace(loaded, designation.address);
                value = loaded;
            } else {
                value = lower_expression(build, expression);
            }
            if (!value) {
                return std::unexpected(value.error());
            }

            const Type value_type = build.value_types.at(*value);
            if (value_type == build.ordinary_return_type) return emit_return(build, *value, span);
            for (usize index = 0; index < result_alternatives.size(); ++index) {
                if (result_alternatives[index] == value_type) {
                    if (alternative_index != result_alternatives.size()) {
                        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax,
                            expression.span, "returned value matches multiple result alternatives"});
                    }
                    alternative_index = index;
                }
            }
            auto copied = copy_for_value(build, *value, expression.span);
            if (!copied) return std::unexpected(copied.error());
            operand = *copied;
        } else {
            for (usize index = 0; index < result_alternatives.size(); ++index) {
                if (is_void_type(result_alternatives[index])) {
                    if (alternative_index != result_alternatives.size()) {
                        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                                           "void matches multiple result alternatives"});
                    }
                    alternative_index = index;
                }
            }
        }

        if (alternative_index == result_alternatives.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "returned value does not select an alternative of the function result type"});
        }

        const Value::ID result = make_value(build, build.ordinary_return_type, span);
        Function::Instruction construct{};
        construct.kind = Function::Instruction::Kind::MakeResult;
        construct.result = result;
        construct.type = build.ordinary_return_type;
        construct.span = span;
        construct.result_alternative_index = alternative_index;
        if (operand) {
            construct.arguments.push_back(operand);
        }
        append_instruction(build, std::move(construct));

        return emit_return(build, result, span);
    }

    if (!expression.kind || !expression.index) {
        if (!is_void_type(build.ordinary_return_type)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "return value required here"});
        }

        return emit_return(build, {}, span);
    }
    if (is_void_type(build.ordinary_return_type)) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "void function cannot return a value"});
    }

    if (build.ordinary_return_type.reference_access == 2 &&
        (expression.kind != context.expressions.kind<frontend::ast::expr::Unary>() ||
         context.expressions.get<frontend::ast::expr::Unary>(expression).operation != frontend::Token::Kind::punc_at))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span,
            "mutable reference return requires an explicit @ marker"});
    auto value = lower_expression(build, expression, build.ordinary_return_type);
    if (!value) {
        return std::unexpected(value.error());
    }

    const Type returned_type = build.value_types.at(*value);
    if (returned_type != build.ordinary_return_type) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "returned value has the wrong type: expected " + diagnostic_type(build.ordinary_return_type) + ", got " + diagnostic_type(returned_type)});
    }

    return emit_return(build, *value, span);
}

} // namespace intermediate
