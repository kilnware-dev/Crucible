#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include "intermediate/program.hpp"
#include <string>
#include <vector>

namespace driver {

// Tool convention, not a language attribute: presence of the string key "test".
// Directly compiled free fn() -> void tests may declare typed raised failures.
// The environment selector is reserved to the Crucible executable launcher.
inline constexpr char test_launch_environment[] = "CRUCIBLE_CHECK";
inline constexpr char library_test_entry[] = "__crucible_library_tests_v1";

bool is_test_root(const intermediate::Program& program,
    const frontend::ast::ast_context& context,
    const intermediate::instantiation::InstanceKey& root);

struct NativeTest {
    intermediate::Function::ID function;
    std::string name;
    SourceSpan span;
    intermediate::Function::ID status_function;
    std::vector<std::string> raised_types;
};

core::Result<std::vector<NativeTest>> discover_native_tests(const intermediate::Program& program,
    const frontend::ast::ast_context& context, const frontend::SourceFileTable& sources,
    const IdentifierTable& identifiers);

core::Result<void> install_test_entry(intermediate::Program& program,
    intermediate::Function::ID application, const std::vector<NativeTest>& tests,
    const frontend::SourceFileTable& sources, IdentifierTable& identifiers, bool library = false,
    std::string_view library_symbol = library_test_entry);

} // namespace driver
