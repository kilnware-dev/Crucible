#pragma once

#include "intermediate/program.hpp"
#include "intermediate/object_layout.hpp"
#include "frontend/source.hpp"
#include <stop_token>
#include <set>

namespace intermediate::proof {

struct Verification {
    std::vector<core::Error> diagnostics;
    std::string report;
    std::map<usize,ScalarContract> scalar_contracts;
    std::map<usize,ByteContract> byte_contracts;
    std::map<usize,std::string> record_contracts;
    std::map<usize,ThreadContract> thread_contracts;
    std::set<usize> deferred_source_roots; // source-only unresolved caller obligations, no native binding
    std::set<usize> verified_source_roots; // independent optional inference succeeded; preserve native binding
    bool cancelled{};
};

// Generated proof-only test runner boundaries. These describe no runtime
// operation; the verifier observes the same constructor/test/teardown paths.
// The only excluded identity is the runner's private result accumulator.
struct HarnessBoundary {
    Function::BasicBlock::ID block;
    usize before_instruction{};
    usize group{};
    bool begin{};
    intermediate::Value::ID bookkeeping;
    SourceSpan span;
};

// Issued only by native test-runner generation after validating its private
// reporting ABI. The slot is its synthetic diagnostic-state storage; neither
// arbitrary native declarations nor user state attributes can grant this effect.
struct TestDiagnosticProjection {
    std::set<usize> reporters;
    std::optional<usize> slot;
};

// Compiler-generated immutable storage evidence, produced exclusively by
// validating a captured data-only native object (not by source attributes).
// A slot designates the actual linked backing object of these exact bytes.
using ImmutableNativeStorage = std::map<usize, std::shared_ptr<const std::string>>;

// Compute the ordinary source-provider bodies outside every retained root's
// complete direct/address reference closure. Native emission must omit these
// definitions after successful verification, never publish them as proved.
std::set<usize> unreachable_provider_functions(const Program&, const frontend::SourceFileTable&,
    const IdentifierTable&, Function::ID test_entry);

// Experimental, fail-closed proof profile. No codegen instructions or
// runtime checks are added. Unsupported operations are diagnosed.
Verification verify(const Program& program, const frontend::SourceFileTable& sources,
                    const IdentifierTable& identifiers, const ObjectLayouts& layouts, std::stop_token stop = {}, bool static_contracts = false, Function::ID test_entry = {},
                    const std::set<usize>& preserving_tests = {},
                    const std::vector<HarnessBoundary>& harness_boundaries = {},
                    const TestDiagnosticProjection& test_diagnostics = {},
                    bool executable_target = false, const std::set<usize>& disconnected_providers = {},
                    const ImmutableNativeStorage& immutable_storage = {}, bool shared_library_target = false);

} // namespace intermediate::proof
