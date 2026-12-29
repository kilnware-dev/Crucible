#pragma once

#include "core/identifier.hpp"
#include "core/identifier_table.hpp"
#include "frontend/ast/decl/declaration.hpp"
#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/type/type.hpp"

#include <vector>

namespace frontend::ast {

class ast_builder;
} // namespace frontend::ast

namespace frontend::ast::decl {

struct Variable {
    using ID = identifier<Variable>;

    IdentifierTable::Symbol name;
    Type::ID type;
    Expression::ID initializer;
    std::vector<Expression::ID> constructor_arguments;
    bool has_constructor_initializer{};
    bool shared{};
    Expression::ID constructor_dispatch;
    bool thread_local_storage{};
    bool readonly_inferred{};

};

} // namespace frontend::ast::decl
