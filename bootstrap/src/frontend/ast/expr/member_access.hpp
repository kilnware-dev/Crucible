#pragma once

#include "core/identifier_table.hpp"
#include "frontend/ast/expr/expression.hpp"

namespace frontend::ast::expr {

struct MemberAccess {
    Expression::ID object;
    IdentifierTable::Symbol member;
    bool indirect{};
    Expression::ID name_expression{};
};

struct Subscript {
    Expression::ID object;
    Expression::ID index;
};

} // namespace frontend::ast::expr
