#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace intermediate { struct Program; }
namespace frontend { class SourceFileTable; }
class IdentifierTable;

namespace driver {
struct NativeTest;

// Immutable evidence from the *resolved* semantic program, not source-file
// timestamps or the entire linked artifact's hash. Ineligible tests still
// expose their known dependencies for tooling; their verdict is never reused.
struct TestEvidence {
    std::string identity, name, dependency_digest, unavailable_reason;
    std::vector<std::string> dependencies;
    bool reusable{};
};
std::vector<TestEvidence> build_test_evidence(const intermediate::Program&,
    const std::vector<NativeTest>&, const frontend::SourceFileTable&, const IdentifierTable&);

// The process runner must bind these decisions to the exact published
// executable/runner configuration and verify structured completion. This
// owner never accepts arbitrary stdout or a stale artifact as a pass.
class TestVerdictCache {
public:
    struct Plan {
        std::string artifact_digest, execution_context;
        std::uint64_t epoch{};
        bool valid{};
        std::vector<std::string> run, reused;
        std::map<std::string,TestEvidence> evidence;
    };
    Plan select(const std::vector<TestEvidence>&,std::string artifact_digest,std::string execution_context);
    // COMPLETE set of selected test identities with true/false outcomes from
    // a trusted runner. A failed/incomplete invocation records no passes.
    bool record(const Plan&,std::string_view launched_digest,std::string_view execution_context,
                const std::map<std::string,bool>& verdicts,bool completed_successfully);
    void clear() { passes.clear(); ++epoch; }
private:
    struct Pass { std::string dependency_digest, execution_context, artifact_digest; };
    std::map<std::string,Pass> passes;
    std::uint64_t epoch{};
};
} // namespace driver
