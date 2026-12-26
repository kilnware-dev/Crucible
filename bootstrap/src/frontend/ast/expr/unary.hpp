#pragma once

#include "frontend/ast/expr/expression.hpp"

namespace frontend::ast::expr {

struct Unary {
    Token::Kind operation{Token::Kind::none};
    Expression::ID operand;
    bool postfix {};

};

}
