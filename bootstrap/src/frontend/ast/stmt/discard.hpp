#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"

namespace frontend::ast::stmt {

struct Discard {
    frontend::ast::Expression::ID expression;
    bool abandon{};

};

}
