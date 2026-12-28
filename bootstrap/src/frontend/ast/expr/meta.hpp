#pragma once

#include "frontend/ast/expr/expression.hpp"
#include "frontend/token.hpp"
#include <vector>

namespace frontend::ast::expr {
struct LiteralInvocation { IdentifierTable::Symbol prefix, spelling; };
struct MetaIntrinsic { Token::Kind operation; std::vector<Expression::ID> arguments; };
}
