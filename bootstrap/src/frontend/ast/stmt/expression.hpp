#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"

namespace frontend::ast::stmt {

struct Expression {
    ast::Expression::ID expression;
};

} // namespace frontend::ast::stmt
