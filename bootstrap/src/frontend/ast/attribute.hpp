#pragma once

#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/decl/declaration.hpp"
#include "frontend/ast/expr/expression.hpp"
#include "frontend/ast/stmt/statement.hpp"
#include <optional>
#include <vector>

namespace frontend::ast {

// A lexical declaration occurrence, independently of its canonical semantic
// identity. Structural child entities use the owner's stable AST ID and
// ordinal, never an address into an AST vector or a spelling-only identity.
struct EntitySite {
    enum class Kind : u08 {
        None, Function, Class, Variable, Field, Enumerator, Parameter,
        TemplateParameter, TypeAlias, Concept, Constant, Namespace, Module,
        Lambda, LambdaCapture, Base, Receiver, ForVariable
    };
    Kind kind{};
    Declaration::ID declaration;
    usize index{};
    IdentifierTable::Symbol name;
    SourceSpan span;
    Expression::ID expression;
    Statement::ID statement;
    // Alias/concept template parameters have a vector-index parent rather than
    // a Declaration::ID. For those children index is the parameter ordinal.
    Kind owner_kind{};
    usize owner_index{};
};

struct AttributeOccurrence {
    EntitySite target;
    Expression::ID key;
    Expression::ID value; // No expression (invalid ID) for an omitted value.
    IdentifierTable::Symbol enclosing;
    SourceSpan span;
    TemplateParameterList::ID parameters;
    std::vector<IdentifierTable::Symbol> runtime_names;
    std::vector<IdentifierTable::Symbol> dependent_names;
    struct TableEntry {
        Expression::ID key, value;
        std::optional<std::vector<TableEntry>> table;
    };
    std::optional<std::vector<TableEntry>> table;
};

} // namespace frontend::ast
