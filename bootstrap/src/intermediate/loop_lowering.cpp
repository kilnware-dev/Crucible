#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/loop_control.hpp"

#include <utility>

namespace intermediate {

core::Result<void> ast_lowerer::lower_for_statement(FunctionBuild& build, frontend::ast::Statement::ID statement_id) {
    const auto& loop = context.statements.get<frontend::ast::stmt::For>(statement_id);
    build.scopes.emplace_back();

    if (loop.variable_type) {
        auto variable_type = resolve_body_type(build, loop.variable_type, statement_id.span);
        if (!variable_type) {
            build.scopes.pop_back();
            return std::unexpected(variable_type.error());
        }

        // A declared for initializer establishes its object before ending
        // the initializer's full expression.
        struct InitializerExpression {
            FunctionBuild& build;
            bool full;
            explicit InitializerExpression(FunctionBuild& state) : build(state), full(state.expression_depth++ == 0) {}
            ~InitializerExpression() { --build.expression_depth; }
        } receiving_expression(build);
        auto initial_value = lower_expression(build, loop.initializer, *variable_type);
        if (!initial_value) {
            build.scopes.pop_back();
            return std::unexpected(initial_value.error());
        }

        auto local = allocate_local(build, loop.variable_name, *variable_type, *initial_value, statement_id.span);
        if (!local) {
            build.scopes.pop_back();
            return std::unexpected(local.error());
        }
        if (receiving_expression.full && !build.expression_temporaries.empty() &&
            build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
            auto cleanup = cleanup_expression_temporaries(build, statement_id.span, true);
            if (!cleanup) {
                build.scopes.pop_back();
                return cleanup;
            }
        }

    } else if (loop.initializer.kind) {
        auto initial = lower_unused_expression(build, loop.initializer);
        if (!initial) {
            build.scopes.pop_back();
            return initial;
        }
    }

    const Function::BasicBlock::ID origin = build.current_block;
    const Function::BasicBlock::ID condition_block = add_block(build);
    const Function::BasicBlock::ID body_block = add_block(build);
    const Function::BasicBlock::ID increment_block = add_block(build);
    const Function::BasicBlock::ID exit_block = add_block(build);
    build.function.blocks.at(origin.index()).terminator = Function::BasicBlock::Terminator{
        .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = condition_block, .span = statement_id.span};

    build.current_block = condition_block;
    core::Result<Value::ID> condition = Value::ID{};
    if (loop.condition.kind) condition = lower_expression(build, loop.condition, builtin_type(frontend::Token::Kind::kw_bool));
    if (!condition) {
        build.scopes.pop_back();
        return std::unexpected(condition.error());
    }
    if (*condition && build.value_types.at(*condition) != builtin_type(frontend::Token::Kind::kw_bool)) {
        build.scopes.pop_back();
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, loop.condition.span,
                                           "for condition must have type bool"});
    }

    // The condition can itself introduce control flow (e.g. short-circuit operators).
    build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
        .kind = *condition ? Function::BasicBlock::Terminator::Kind::ConditionalBranch : Function::BasicBlock::Terminator::Kind::Branch,
        .condition = *condition, .target = body_block, .alternate_target = exit_block, .span = statement_id.span};

    build.loop_targets.push_back({exit_block, increment_block, build.scopes.size(), false, {}, build.expression_temporaries.size()});
    build.current_block = body_block;
    build.function.has_return = false;
    auto body_result = lower_statement(build, loop.body);
    if (!body_result) {
        build.loop_targets.pop_back();
        build.scopes.pop_back();
        return body_result;
    }
    if (build.function.blocks.at(build.current_block.index()).terminator.kind ==
        Function::BasicBlock::Terminator::Kind::None) {
        build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = increment_block, .span = statement_id.span};
    }

    build.current_block = increment_block;
    core::Result<void> increment {};
    if (loop.increment.kind) increment = lower_unused_expression(build, loop.increment);
    if (!increment) {
        build.loop_targets.pop_back();
        build.scopes.pop_back();
        return std::unexpected(increment.error());
    }
    if (build.function.blocks.at(build.current_block.index()).terminator.kind ==
        Function::BasicBlock::Terminator::Kind::None) {
        build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = condition_block, .span = statement_id.span};
    }

    build.loop_targets.pop_back();
    build.current_block = exit_block;
    auto cleanup = lower_scope_destruction(build, build.scopes.size() - 1, statement_id.span);
    if (!cleanup) {
        return cleanup;
    }
    build.scopes.pop_back();
    build.function.has_return = false;
    return {};
}

core::Result<void> ast_lowerer::lower_while_statement(FunctionBuild& build, frontend::ast::Statement::ID statement_id) {
    const auto& loop = context.statements.get<frontend::ast::stmt::While>(statement_id);
    const Function::BasicBlock::ID origin = build.current_block;
    const Function::BasicBlock::ID condition_block = add_block(build);
    const Function::BasicBlock::ID body_block = add_block(build);
    const Function::BasicBlock::ID exit_block = add_block(build);
    build.function.blocks.at(origin.index()).terminator = Function::BasicBlock::Terminator{
        .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = loop.post_test ? body_block : condition_block, .span = statement_id.span};

    build.current_block = condition_block;
    auto condition = lower_expression(build, loop.condition, builtin_type(frontend::Token::Kind::kw_bool));
    if (!condition) {
        return std::unexpected(condition.error());
    }
    if (build.value_types.at(*condition) != builtin_type(frontend::Token::Kind::kw_bool)) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, loop.condition.span,
                                           "while condition must have type bool"});
    }

    // The condition can itself introduce control flow (e.g. short-circuit operators).
    build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
        .kind = Function::BasicBlock::Terminator::Kind::ConditionalBranch,
        .condition = *condition, .target = body_block, .alternate_target = exit_block, .span = statement_id.span};
    build.loop_targets.push_back({exit_block, condition_block, build.scopes.size(), false, {}, build.expression_temporaries.size()});
    build.current_block = body_block;
    build.function.has_return = false;
    auto body_result = lower_statement(build, loop.body);
    if (!body_result) {
        build.loop_targets.pop_back();
        return body_result;
    }
    if (build.function.blocks.at(build.current_block.index()).terminator.kind ==
        Function::BasicBlock::Terminator::Kind::None) {
        build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
            .kind = Function::BasicBlock::Terminator::Kind::Branch, .target = condition_block, .span = statement_id.span};
    }

    build.loop_targets.pop_back();
    build.current_block = exit_block;
    build.function.has_return = false;
    return {};
}

}
