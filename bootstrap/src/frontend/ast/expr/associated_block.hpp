#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"

namespace frontend::ast::expr {

struct AssociatedBlock {
    Expression::ID operand;
    Statement::ID body;
};

} // namespace frontend::ast::expr
