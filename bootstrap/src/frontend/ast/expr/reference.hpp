#pragma once

#include "core/identifier_table.hpp"
#include "frontend/ast/expr/expression.hpp"

namespace frontend::ast {
class ast_builder;
}

namespace frontend::ast::expr {

struct Reference {
    IdentifierTable::Symbol name;

};

} // namespace frontend::ast::expr
