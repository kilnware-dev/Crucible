#pragma once

#include "core/identifier_table.hpp"
#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/type/type.hpp"
#include "frontend/ast/stmt/statement.hpp"

#include <vector>

namespace frontend::ast::expr {

struct ResultDispatch {
    enum Kind : u08 { Alternative, Branches };
    enum Action : u08 { Yield, Raise, Return, Compound };

    struct Branch {
        Type::ID type;
        IdentifierTable::Symbol name;
        Expression::ID expression;
        SourceSpan span;
        Action action{Yield};
        Statement::ID statement;
        enum class Channel : u08 { Both, Ordinary, Raised };
        Channel channel {Channel::Both};
    };

    Kind kind{Alternative};
    Expression::ID operand;
    Type::ID target;
    std::vector<Branch> branches;
};

} // namespace frontend::ast::expr
