#pragma once

#include "intermediate/function_instance.hpp"

namespace intermediate {

class ast_lowerer;

struct lifetime_lowering {
    static core::Result<void> lower_scope_destruction(ast_lowerer& lowerer, FunctionBuild& build,
                                                       usize first_scope, SourceSpan span);
};

} // namespace intermediate
