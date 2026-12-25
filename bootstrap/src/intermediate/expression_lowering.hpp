#pragma once

#include "frontend/ast/decl/function.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include <vector>

namespace intermediate {

struct CandidateMatch {
    frontend::ast::decl::Function::ID declaration;
    std::vector<instantiation::TemplateArgument> arguments;
    std::vector<usize> ranks;
    std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
    frontend::ast::decl::Function::ID default_declaration;
};

} // namespace intermediate
