#pragma once
#include "frontend/numeric_literal.hpp"
#include "frontend/ast/context.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/binary.hpp"

namespace frontend::ast {
inline bool is_meta_numeric(const ast_context& context, Expression::ID id) {
    if (id.kind == context.expressions.kind<expr::Integer>()) return true;
    if (id.kind == context.expressions.kind<expr::Unary>()) {
        const auto& u = context.expressions.get<expr::Unary>(id);
        return numeric_unary(u.operation) && is_meta_numeric(context,u.operand);
    }
    if (id.kind == context.expressions.kind<expr::Binary>()) {
        const auto& b = context.expressions.get<expr::Binary>(id);
        return numeric_binary(b.operation) && is_meta_numeric(context,b.left) && is_meta_numeric(context,b.right);
    }
    return false;
}
inline NumericLiteral evaluate_meta_numeric(const ast_context& context, const IdentifierTable& names, Expression::ID id) {
    if (id.kind == context.expressions.kind<expr::Integer>())
        return NumericLiteral::parse(std::string(names.find(context.expressions.get<expr::Integer>(id).digits)));
    if (id.kind == context.expressions.kind<expr::Unary>()) {
        const auto& u = context.expressions.get<expr::Unary>(id);
        return evaluate_meta_numeric(context,names,u.operand).unary(u.operation);
    }
    const auto& b = context.expressions.get<expr::Binary>(id);
    return evaluate_meta_numeric(context,names,b.left).binary(b.operation,evaluate_meta_numeric(context,names,b.right));
}
}
