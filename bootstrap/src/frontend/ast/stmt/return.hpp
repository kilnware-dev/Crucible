#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"

namespace frontend::ast {

class ast_builder;
} // namespace frontend::ast

namespace frontend::ast::stmt {

struct Return {
    frontend::ast::Expression::ID expression;
    bool raised{};

};

} // namespace frontend::ast::stmt
