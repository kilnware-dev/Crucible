#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"

namespace frontend::ast::stmt {

struct Switch {
    frontend::ast::Expression::ID selector;
    Statement::ID body;
};

struct SwitchLabel {
    frontend::ast::Expression::ID value;
};

struct Break {
    bool fallthrough {};
};

struct Continue {
};

struct While {
    frontend::ast::Expression::ID condition;
    Statement::ID body;
    bool post_test {};

};

}
