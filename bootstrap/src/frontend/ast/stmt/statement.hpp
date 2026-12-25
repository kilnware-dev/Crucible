#pragma once

#include "core/diagnostic.hpp"
#include "core/identifier.hpp"

namespace frontend::ast {

struct Statement {
    using Kind = identifier<struct StatementKindTag>;
    using Index = identifier<struct StatementIndexTag>;

    struct ID {
        Kind kind;
        Index index;
        SourceSpan span;
    };
};

} // namespace frontend::ast
