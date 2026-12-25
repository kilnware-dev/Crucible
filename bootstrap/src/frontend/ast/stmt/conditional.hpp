#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"

namespace frontend::ast {

class ast_builder;

}

namespace frontend::ast::stmt {

struct Conditional {
    frontend::ast::Expression::ID condition;
    Statement::ID then_branch;
    Statement::ID else_branch;

};

}
