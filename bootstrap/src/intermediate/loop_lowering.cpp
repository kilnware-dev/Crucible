#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/loop_control.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/expression.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/member_access.hpp"
#include "frontend/ast/expr/new.hpp"

#include <utility>
#include <algorithm>

namespace intermediate {

// A canonical counted loop whose only operation is a trivial scalar lifetime
// transition has no observable native effect. Its induction establishes
// every index in [0, count) exactly once, including a zero-trip loop.
// Other loops follow ordinary lowering and must be proved separately.
core::Result<bool> ast_lowerer::lower_trivial_lifetime_range(FunctionBuild& build, frontend::ast::Statement::ID statement_id) {
    using namespace frontend::ast;
    using K = frontend::Token::Kind;
    const auto& loop = context.statements.get<stmt::For>(statement_id);
    const auto& expressions = context.expressions;
    const auto reference = [&](Expression::ID value) -> IdentifierTable::Symbol {
        return value.kind == expressions.kind<expr::Reference>()
            ? expressions.get<expr::Reference>(value).name : IdentifierTable::Symbol{};
    };
    if (!loop.variable_type || loop.initializer.kind != expressions.kind<expr::Integer>() ||
        sources.identifier_table().find(expressions.get<expr::Integer>(loop.initializer).digits) != "0" ||
        loop.condition.kind != expressions.kind<expr::Binary>() ||
        loop.increment.kind != expressions.kind<expr::Unary>()) return false;
    const auto& condition = expressions.get<expr::Binary>(loop.condition);
    const auto& increment = expressions.get<expr::Unary>(loop.increment);
    if (condition.operation != K::punc_lchevron || reference(condition.left) != loop.variable_name ||
        increment.operation != K::punc_plusplus || reference(increment.operand) != loop.variable_name) return false;
    const auto count_name = reference(condition.right);
    const auto direct_member = [&](Expression::ID value) -> bool {
        if (value.kind != expressions.kind<expr::MemberAccess>()) return false;
        const auto& member=expressions.get<expr::MemberAccess>(value);
        const auto root=reference(member.object);
        if (!root || sources.identifier_table().find(root)!="this" ||
            root==loop.variable_name || member.indirect || member.name_expression.kind) return false;
        const auto* local=lookup_local(build.scopes,build.lookup_scope_floor,root,LocalLookupMode::addressable);
        if (!local || !local->address || local->relocated || local->type.pointer_depth) return false;
        const auto* definition=program.find(local->type.class_type);
        return definition && std::any_of(definition->fields.begin(),definition->fields.end(),
            [&](const auto& field){return field.name==member.member && !field.base;});
    };
    if (count_name == loop.variable_name || (!count_name && condition.right.kind != expressions.kind<expr::Integer>() &&
        !direct_member(condition.right))) return false;
    const auto count_type = builtin_type(K::kw_usize);
    if (count_name) {
        const auto* local = lookup_local(build.scopes, build.lookup_scope_floor, count_name, LocalLookupMode::read);
        if (!local || local->type != count_type || local->relocated) return false;
    }
    auto body = loop.body;
    if (body.kind != context.statements.kind<stmt::Block>()) return false;
    const auto& block = context.statements.get<stmt::Block>(body);
    if (block.statements.size() != 1) return false;
    const auto statement = block.statements.front();
    Expression::ID base{}, index{};
    bool begin = false;
    Type object_type;
    const auto trivial_scalar=[&](Type type) {
        if (type.pointer_depth || type.reference_access) return false;
        const auto* cls=program.find(type.class_type);
        if (!cls) return false;
        switch (cls->builtin_type) {
        case K::kw_bool:case K::kw_char:case K::kw_wchar:case K::kw_dchar:
        case K::kw_i08:case K::kw_u08:case K::kw_i16:case K::kw_u16:
        case K::kw_i32:case K::kw_u32:case K::kw_i64:case K::kw_u64:
        case K::kw_i128:case K::kw_u128:case K::kw_usize:case K::kw_ptrdiff:
        case K::kw_f32:case K::kw_f64:return true;
        default:return false;
        }
    };
    if (statement.kind == context.statements.kind<stmt::Expression>()) {
        const auto expression = context.statements.get<stmt::Expression>(statement).expression;
        if (expression.kind != expressions.kind<expr::New>()) return false;
        const auto& construction = expressions.get<expr::New>(expression);
        if (construction.arguments.size() != 1 || !is_void_initializer(construction.arguments.front())) return false;
        auto type = resolve_body_type(build, construction.type, expression.span);
        if (!type) return std::unexpected(type.error());
        if (!trivial_scalar(*type)) return false;
        object_type=*type;
        const auto storage = construction.storage;
        if (storage.kind == expressions.kind<expr::Binary>()) {
            const auto& offset = expressions.get<expr::Binary>(storage);
            if (offset.operation != K::punc_plus) return false;
            base = offset.left; index = offset.right;
        } else if (storage.kind == expressions.kind<expr::Unary>()) {
            const auto& address = expressions.get<expr::Unary>(storage);
            if (address.operation != K::punc_ampersand || address.operand.kind != expressions.kind<expr::Subscript>()) return false;
            const auto& subscript = expressions.get<expr::Subscript>(address.operand);
            base = subscript.object; index = subscript.index;
        } else return false;
        begin = true;
    } else if (statement.kind == context.statements.kind<stmt::Discard>()) {
        const auto& discard = context.statements.get<stmt::Discard>(statement);
        if (discard.abandon || discard.expression.kind != expressions.kind<expr::Unary>()) return false;
        const auto& destroy = expressions.get<expr::Unary>(discard.expression);
        if (destroy.operation != K::punc_dollar || destroy.operand.kind != expressions.kind<expr::Subscript>()) return false;
        const auto& subscript = expressions.get<expr::Subscript>(destroy.operand);
        base = subscript.object; index = subscript.index;
    } else return false;
    const auto base_name = reference(base);
    if ((!base_name && !direct_member(base)) || base_name == loop.variable_name || reference(index) != loop.variable_name) return false;
    const auto* local = base_name ? lookup_local(build.scopes, build.lookup_scope_floor, base_name, LocalLookupMode::read) : nullptr;
    if (base_name && (!local || local->relocated)) return false;
    // Inspect field types without lowering arbitrary user expressions.
    const auto member_type=[&](Expression::ID value) -> Type {
        const auto& member=expressions.get<expr::MemberAccess>(value);
        const auto* root=lookup_local(build.scopes,build.lookup_scope_floor,reference(member.object),LocalLookupMode::addressable);
        const auto* definition=program.find(root->type.class_type);
        for (const auto& field:definition->fields) if (field.name==member.member) return field.type;
        return {};
    };
    const auto storage_type=base_name?local->type:member_type(base);
    if (storage_type.pointer_depth!=1 || storage_type.reference_access || !storage_type.mutable_pointee()) return false;
    auto element=storage_type;element.remove_pointers();element.reference_access=0;
    if (!trivial_scalar(element) || (begin && element!=object_type)) return false;
    object_type=element;
    if (direct_member(condition.right) && member_type(condition.right)!=count_type) return false;
    auto index_type = resolve_body_type(build, loop.variable_type, statement_id.span);
    if (!index_type) return std::unexpected(index_type.error());
    if (*index_type != count_type) return false;
    // The source operations carry semantic lifetime effects even with proofs
    // off. With proofs on, evaluate only the loop-invariant operands once.
    if (program.state_proofs) {
        // Observe the existing local slots directly in the proof engine.
        // Emitting otherwise-unused native loads here would be overhead at O0.
        Value::ID address;
        if (local) address=local->address ? local->address : local->value;
        else {
            auto field=lower_lvalue(build,base);
            if (!field) return std::unexpected(field.error());
            address=field->address;
        }
        if (!address) return false;
        Value::ID count;
        if (count_name) {
            const auto* binding=lookup_local(build.scopes,build.lookup_scope_floor,count_name,LocalLookupMode::read);
            count=binding->address ? binding->address : binding->value;
            if (!count) return false;
        } else if (direct_member(condition.right)) {
            auto field=lower_lvalue(build,condition.right);
            if (!field) return std::unexpected(field.error());
            count=field->address;
        } else {
            auto literal=lower_expression(build,condition.right,count_type);
            if (!literal) return std::unexpected(literal.error());
            count=*literal;
        }
        build.function.lifetime_transitions.push_back({build.current_block,
            build.function.blocks.at(build.current_block.index()).instructions.size(),
            address, count, object_type, statement_id.span, begin});
    }
    // Lifetime endpoints and transitions are processed at instruction
    // boundaries. A final pure loop must precede the enclosing scope's
    // cleanup, which otherwise lands at the same boundary. An unused IR
    // constant gives the two operations distinct ordering without emitting
    // a machine instruction or changing proof-on/off native semantics.
    Function::Instruction boundary{};
    boundary.kind=Function::Instruction::Kind::Integer;
    boundary.result=make_value(build,count_type,statement_id.span);
    boundary.type=count_type;boundary.integer="0";boundary.span=statement_id.span;
    append_instruction(build,std::move(boundary));
    return true;
}

core::Result<void> ast_lowerer::lower_for_statement(FunctionBuild& build, frontend::ast::Statement::ID statement_id) {
    auto lifetime_range = lower_trivial_lifetime_range(build, statement_id);
    if (!lifetime_range) return std::unexpected(lifetime_range.error());
    if (*lifetime_range) return {};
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
