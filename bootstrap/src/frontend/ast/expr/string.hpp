#pragma once

#include "core/identifier_table.hpp"
#include "frontend/ast/expr/expression.hpp"
#include <optional>
#include <string>

namespace frontend::ast::expr {

struct String {
    using ID = identifier<String>;

    IdentifierTable::Symbol value;
    std::optional<std::string> decoded;

};

} // namespace frontend::ast::expr
