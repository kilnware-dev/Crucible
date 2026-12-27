#pragma once

#include "frontend/ast/expr/expression.hpp"
#include <vector>

namespace frontend::ast::expr {

struct InitializerList {
    std::vector<Expression::ID> elements;
};

} // namespace frontend::ast::expr
