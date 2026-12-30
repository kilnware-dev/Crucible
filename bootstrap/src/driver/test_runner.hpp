#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source.hpp"
#include "intermediate/program.hpp"
#include "intermediate/proof/state_proof.hpp"
#include <string>
#include <vector>

namespace driver {

// Tool convention, not a language attribute: presence of the string key "test".
// Standalone and explicit-receiver harness tests may declare typed returned or raised failures.
// The environment selector is reserved to the Crucible executable launcher.
inline constexpr char test_launch_environment[] = "CRUCIBLE_CHECK";
// The proof-closed selective entry validates every bit of its input; only
// successful return from the generated entry emits this completion code.
inline constexpr char test_selection_prefix = 'S';
inline constexpr char test_selection_receipt_environment[] = "CRUCIBLE_CHECK_RECEIPT";
inline constexpr char test_selection_receipt_header[] = "cinnabar-selective-v1\n";
inline constexpr char test_selection_receipt_footer[] = "\ncomplete\n";
inline constexpr int test_selection_completed = 73;
inline constexpr usize max_selective_tests = 1024;
inline constexpr char library_test_entry[] = "__crucible_library_tests_v1";

bool is_test_root(const intermediate::Program& program,
    const frontend::ast::ast_context& context,
    const intermediate::instantiation::InstanceKey& root);

struct NativeHarness {
    intermediate::Class::ID type;
    std::string name;
    SourceSpan span;
    intermediate::Function::ID initialize, destroy;
};

struct NativeTest {
    intermediate::Function::ID function;
    std::string name;
    SourceSpan span;
    intermediate::Function::ID status_function;
    std::vector<std::string> raised_types;
    std::vector<NativeHarness> harnesses;
    bool independently_reusable{};
};

core::Result<std::vector<NativeTest>> discover_native_tests(const intermediate::Program& program,
    const frontend::ast::ast_context& context, const frontend::SourceFileTable& sources,
    const IdentifierTable& identifiers);

core::Result<void> install_test_entry(intermediate::Program& program,
    intermediate::Function::ID application, const std::vector<NativeTest>& tests,
    const frontend::SourceFileTable& sources, IdentifierTable& identifiers, bool library = false,
    std::string_view library_symbol = library_test_entry, bool selective = false, bool proof_only = false,
    std::vector<intermediate::proof::HarnessBoundary>* proof_boundaries = nullptr,
    intermediate::proof::TestDiagnosticProjection* proof_diagnostics = nullptr);

} // namespace driver
