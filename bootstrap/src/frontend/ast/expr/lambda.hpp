#pragma once

#include "core/identifier_table.hpp"
#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/stmt/statement.hpp"
#include "frontend/ast/type/type.hpp"

#include <vector>

namespace frontend::ast::expr {

struct Lambda {
    enum class CaptureKind : u08 { Copy, Reference, Relocate, Initialize };
    struct Capture {
        IdentifierTable::Symbol name;
        CaptureKind kind{};
        Expression::ID initializer;
        SourceSpan span;
    };
    struct Parameter {
        IdentifierTable::Symbol name;
        Type::ID type;
        SourceSpan span;
    };
    std::vector<Capture> captures;
    std::vector<Parameter> parameters;
    TemplateParameterList::ID template_parameters;
    Type::ID result;
    bool deduce_result{};
    Statement::ID body;
};

} // namespace frontend::ast::expr
