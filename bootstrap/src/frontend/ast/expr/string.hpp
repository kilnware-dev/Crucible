#pragma once

#include "core/identifier_table.hpp"
#include "frontend/ast/expr/expression.hpp"

namespace frontend::ast::expr {

struct String {
    using ID = identifier<String>;

    IdentifierTable::Symbol value;

};

} // namespace frontend::ast::expr
