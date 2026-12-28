#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include "intermediate/program.hpp"

namespace driver {

// Tool convention, not a language attribute: presence of the string key "test".
// Only directly compiled free functions with signature fn() -> bool qualify.
// The environment selector is reserved to the Crucible executable launcher.
inline constexpr char test_launch_environment[] = "CRUCIBLE_CHECK";
inline constexpr char library_test_entry[] = "__crucible_library_tests_v1";

bool is_test_root(const intermediate::Program& program,
    const frontend::ast::ast_context& context,
    const intermediate::instantiation::InstanceKey& root);

core::Result<void> install_test_entry(intermediate::Program& program,
    intermediate::Function::ID application,
    const frontend::ast::ast_context& context, const frontend::SourceFileTable& sources,
    IdentifierTable& identifiers, bool library = false);

} // namespace driver
