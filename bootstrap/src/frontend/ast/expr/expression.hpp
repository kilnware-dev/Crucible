#pragma once

#include "core/diagnostic.hpp"
#include "core/identifier.hpp"

namespace frontend::ast {

struct Expression {
    using Kind = identifier<struct ExpressionKindTag>;
    using Index = identifier<struct ExpressionIndexTag>;

    struct ID {
        Kind kind;
        Index index;
        SourceSpan span;
    };
};

} // namespace frontend::ast
