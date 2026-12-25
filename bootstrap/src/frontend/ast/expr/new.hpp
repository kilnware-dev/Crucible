#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/type/type.hpp"

#include <vector>

namespace frontend::ast::expr {

struct New {
    Type::ID type;
    std::vector<Expression::ID> arguments;
    Expression::ID storage;

};

}
