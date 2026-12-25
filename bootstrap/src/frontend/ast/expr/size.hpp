#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "core/identifier_table.hpp"
#include "frontend/ast/type/type.hpp"

namespace frontend::ast::expr {

struct CountOf {
    IdentifierTable::Symbol pack;
};

struct SizeOf {
    Type::ID type;

};

struct AlignOf {
    Type::ID type;

};

} // namespace frontend::ast::expr
