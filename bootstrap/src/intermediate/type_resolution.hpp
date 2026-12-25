#pragma once

#include "frontend/ast/context.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include <span>

namespace intermediate {

struct TypeSubstitution {
    std::span<const instantiation::TemplateArgument> arguments;
    std::span<const frontend::ast::TemplateParameterList::Parameter> parameters;
    frontend::ast::decl::Class::ID owner_class;
    std::span<const std::pair<IdentifierTable::Symbol, bool>> mutabilities;
};

} // namespace intermediate
