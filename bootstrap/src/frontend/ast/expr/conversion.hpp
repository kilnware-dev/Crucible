#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/type/type.hpp"

namespace frontend::ast::expr {

enum class ConversionKind : u08 {
    Identity,
    NumericPromotion,
    Explicit
};

struct Conversion {
    Type::ID target;
    Expression::ID operand;
    ConversionKind kind;
};

} // namespace frontend::ast::expr
