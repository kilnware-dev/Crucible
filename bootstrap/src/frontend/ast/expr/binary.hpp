#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/token.hpp"

namespace frontend::ast {
class ast_builder;
}

namespace frontend::ast::expr {

struct Binary {
    Expression::ID left;
    Expression::ID right;
    Token::Kind operation;

};

} // namespace frontend::ast::expr
