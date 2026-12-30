#pragma once

#include "core/identifier_table.hpp"
#include "frontend/token.hpp"
#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/type/type.hpp"
#include "frontend/ast/decl/function_instance.hpp"

#include <vector>
#include <string>

namespace frontend::ast {
class ast_builder;
}

namespace frontend::ast::expr {

struct Call {
    IdentifierTable::Symbol source_name;
    decl::FunctionInstance::ID callee;
    std::vector<Expression::ID> arguments;
    Expression::ID receiver;
    bool mutable_receiver{};
    Expression::ID callee_expression;
    IdentifierTable::Symbol unqualified_name;
    std::vector<Type::ID> explicit_arguments;
    bool explicit_template_list{};
    Type::ID type_owner;
    std::string lookup_scope;
    bool indirect_receiver{};
    SourceSpan lookup_span;
    Token::Kind execution_phase{Token::Kind::none};

};

} // namespace frontend::ast::expr
