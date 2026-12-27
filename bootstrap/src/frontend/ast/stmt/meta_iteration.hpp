#pragma once

#include "frontend/ast/stmt/statement.hpp"
#include "core/identifier_table.hpp"

namespace frontend::ast::stmt {

struct MetaIteration {
    IdentifierTable::Symbol binding;
    IdentifierTable::Symbol pack;
    Statement::ID body;
};

// Retains the declaration's source location until an expansion is lowered.
// A zero-element sequence must not attempt to instantiate local declarations.
struct MetaLocalType {};

} // namespace frontend::ast::stmt
