#pragma once

#include "core/identifier.hpp"
#include "core/source_span.hpp"

namespace frontend::ast {

struct Declaration {
    using Kind = identifier<struct DeclarationKindTag>;
    using Index = identifier<struct DeclarationIndexTag>;

    struct ID {
        Kind kind;
        Index index;
        SourceSpan span;
    };
};

} // namespace frontend::ast
