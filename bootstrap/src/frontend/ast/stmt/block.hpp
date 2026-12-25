#pragma once

#include "frontend/ast/stmt/statement.hpp"

#include <vector>

namespace frontend::ast {

class ast_builder;
} // namespace frontend::ast

namespace frontend::ast::stmt {

struct Block {
    std::vector<Statement::ID> statements;

};

} // namespace frontend::ast::stmt
