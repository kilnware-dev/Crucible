#pragma once

#include "core/resident_budget.hpp"

#include "backend/llvm/backend.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/completion.hpp"
#include "frontend/parser/parser.hpp"
#include "driver/document_store.hpp"
#include "driver/test_evidence.hpp"

#include <chrono>
#include <functional>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <set>

namespace backend { class NativeBuildCache; }

struct CompilationPhaseTimings {
    std::string target_triple;
    std::string build_variant;
    std::string optimization;
    bool debug{};
    bool artifact_requested{};
    std::chrono::nanoseconds input_read{};
    std::chrono::nanoseconds builtin_registration{};
    std::chrono::nanoseconds lexing{};
    std::chrono::nanoseconds source_registration{};
    std::chrono::nanoseconds library_resolution{}, environment_indexing{};
    std::chrono::nanoseconds parsing{};
    frontend::ParserStatistics parser_statistics{};
    std::chrono::nanoseconds ast_construction{};
    std::chrono::nanoseconds intermediate_lowering{};
    backend::CompilationTimings backend;
    // Wall time of a fresh check and, if requested after that check,
    // artifact generation. Absent for unattempted phases/cached receipts.
    std::optional<std::chrono::nanoseconds> checking, generation;
    bool proofs_enabled{};
    std::chrono::nanoseconds total{};

    usize raw_lexical_passes{};
    usize raw_cached_relexes{};
    usize raw_cached_scanned_tokens{};
    usize raw_uncached_passes{};
    usize final_cached_hits{};
    usize final_uncached_passes{};
    std::chrono::nanoseconds preprocessing{};
    bool lexical_cache_enabled{};
    bool lexical_cache_cleared{};
    usize lexical_cache_entries_before{};
    usize lexical_cache_bytes_before{};
    usize lexical_cache_entries_after{};
    usize lexical_cache_bytes_after{};
    usize lexical_cache_evictions{};
    usize files_lexed{};
    usize tokens_lexed{};
    usize files_parsed{};
    usize files_reused{};
    usize ast_files_built{}, ast_files_reused{}, ast_cache_bytes{};
    usize resident_budget_limit{}, resident_budget_used{};
    usize intermediate_passes{};
    usize semantic_bodies_reused{}, semantic_bodies_rebuilt{}, semantic_replay_fallbacks{}, semantic_cache_bytes{};
    bool semantic_cache_retained{};
    std::string frontend_replay_failure, semantic_replay_failure;
    std::chrono::nanoseconds semantic_cache_commit{};
    usize backend_passes{};
    usize interner_symbols{};
    usize interner_bytes{};
    bool interner_reclaimed{};

    void print_phase(std::ostream& output, const char* name, std::chrono::nanoseconds duration) const;
    void print(std::ostream& output) const;
};

namespace driver {

// Native builds preserve the existing defaults. Same-architecture x86-64
// Windows/MSVC and Linux/GNU cross-target objects are supported; selecting
// another CPU, features or custom ABI/layout is not yet supported.
struct TargetSettings {
    std::string triple{"host"};
    std::string cpu{"host"};
    std::string features;
    std::string abi{"target-default"};
    std::string data_layout{"target-default"};
    std::string optimization{"backend-default"};
    bool debug{};
    bool operator==(const TargetSettings&) const = default;
};

struct ProjectSettings {
    std::filesystem::path entry;
    std::vector<std::filesystem::path> source_paths, sources, include_paths;
    std::string build_variant{"host-default"};
    TargetSettings target;
    std::optional<intermediate::LinuxLinkSettings> linux_link;
    frontend::GlobalDefines defines = frontend::native_defines();
    std::size_t interner_byte_limit{32 * 1024 * 1024};
    std::size_t interner_symbol_limit{262144};
    std::vector<std::filesystem::path> library_paths;
    std::vector<std::filesystem::path> provider_paths;
    std::vector<frontend::library::Provider> providers;
    std::map<std::string, std::filesystem::path> project_libraries, project_contracts;
    std::map<std::string, std::string> frontends;
    std::map<std::string, std::string> interface_generators;
    std::string library_name;
    std::vector<std::filesystem::path> native_links;
    // Internal generated-interface inputs, validated and retained as immutable object snapshots.
    std::vector<std::shared_ptr<const std::string>> native_objects;
    std::filesystem::path foreign_link;
    std::filesystem::path foreign_runtime;
    std::map<std::string, frontend::library::ProjectSource> editor_projects;
    bool editor_only{};
    // Shared by native and read-only editor sessions; generated products are not source inputs.
    std::filesystem::path generated_interface_cache;
    std::optional<backend::ArtifactKind> editor_target;
    // Unspecified preserves ordinary compilation; profiles can explicitly include/exclude test roots.
    std::optional<bool> tests;
    // Every ordinary build and source check verifies state unless a caller
    // explicitly requests the legacy, non-verifying mode.
    bool state_proofs{true};
};

enum class CompilationStatus { success, diagnostics_error, input_error, cancelled };

enum class CompilationStage {
    reading_inputs, resolving_dependencies, parsing, semantic_analysis,
    building_interface, emitting_native, finalizing
};
using CompilationProgress = std::function<void(CompilationStage)>;

inline std::string_view compilation_stage_name(CompilationStage stage) {
    switch (stage) {
    case CompilationStage::reading_inputs: return "Reading inputs";
    case CompilationStage::resolving_dependencies: return "Resolving includes and imports";
    case CompilationStage::parsing: return "Parsing and constructing AST";
    case CompilationStage::semantic_analysis: return "Lowering and validating semantics";
    case CompilationStage::building_interface: return "Validating CBI interface";
    case CompilationStage::emitting_native: return "Emitting native artifact";
    case CompilationStage::finalizing: return "Finalizing artifact";
    }
    return "Compiling";
}

struct ParseCacheEntry {
    std::string contents;
    frontend::parse_result parsed;
    std::size_t retained_bytes() const {
        const auto& tree = parsed.tree;
        return contents.capacity() +
            tree.nodes.capacity() * sizeof(frontend::syntax_node) +
            tree.edges.capacity() * sizeof(frontend::syntax_node::ID) +
            tree.split_positions.capacity() * sizeof(frontend::split_position) +
            tree.warning_suppressions.capacity() * sizeof(frontend::syntax_tree::WarningSuppression) +
            tree.attributes.capacity() * sizeof(frontend::syntax_tree::Attribute) +
            parsed.roots.capacity() * sizeof(frontend::syntax_node::ID);
    }
};
using ParseCache = RetainedCache<ParseCacheEntry>;

class SemanticGraph;
struct CompileRequest {
    core::DiagnosticOptions diagnostics;
    std::optional<backend::ArtifactKind> artifact;
    std::filesystem::path output;
    std::stop_token cancellation;
    bool validate_intermediate{};
    bool semantic_highlighting{};
    frontend::SourceFileTable::LexicalCaches* lexical_caches{};
    ParseCache* parse_cache{};
    // The target being checked, without requesting artifact emission.
    std::optional<backend::ArtifactKind> validation_target;
    // Observes real phase transitions; never controls compilation.
    CompilationProgress progress;
    // Explicit build/check or save-triggered build, never background analysis.
    bool run_external_tools{};
    // Resident, target-local native cache; non-owning for this serialized pass.
    backend::NativeBuildCache* native_cache{};
    SemanticGraph* semantic_cache{};
    core::ReclaimResident reclaim_resident;
};

struct StaticTestPlan {
    std::string library_name, target_triple;
    std::vector<std::filesystem::path> native_links, runtime_libraries;
};

struct CompilationResult {
    RevisionID revision{};
    CompilationStatus status{CompilationStatus::input_error};
    // Set after semantic validation, before artifact-specific work.
    bool validated{};
    // Required external work was deferred by analysis or could not complete.
    bool external_work_deferred{};
    std::string validation_diagnostics, validation_structured_diagnostics;
    std::vector<DocumentSnapshot> inputs;
    std::optional<ProjectSettings> settings;
    std::map<std::filesystem::path, std::vector<core::SemanticHighlight>> semantic;
    // Directly compiled source, rather than a projected library interface.
    std::set<std::filesystem::path> direct_semantic;
    std::shared_ptr<const frontend::CompletionIndex> completion;
    struct Location { std::filesystem::path path; usize offset{}, length{}; };
    struct Navigation { usize offset{}, length{}; std::optional<Location> definition, type_definition; bool allow_type_fallback{}; };
    std::map<std::filesystem::path, std::vector<Navigation>> navigation;
    std::string diagnostics;
    std::string structured_diagnostics; // Snapshot locations, independent of console rendering.
    std::string state_proofs; // Revision-owned, experimental proof facts and obligations.
    std::string message;
    std::optional<std::filesystem::path> artifact;
    std::vector<std::filesystem::path> companions;
    std::optional<StaticTestPlan> static_test_plan;
    std::vector<TestEvidence> test_evidence;
    bool test_selective_runner{};
    CompilationPhaseTimings timings;
    int exit_code() const noexcept {
        switch (status) {
        case CompilationStatus::success: return 0;
        case CompilationStatus::diagnostics_error: return 1;
        case CompilationStatus::input_error: return 2;
        case CompilationStatus::cancelled: return 3;
        }
        return 2;
    }
};

using ArtifactEmitter = decltype(&backend::compile);

// One project per session, one writer. All public operations serialize.
// Only immutable, owning editor snapshots escape a compilation.
class CompilationSession {
public:
    explicit CompilationSession(ArtifactEmitter emitter = nullptr);
    RevisionID open_project(ProjectSettings settings);
    RevisionID update_document(const std::filesystem::path& path, std::string contents);
    RevisionID remove_document(const std::filesystem::path& path);
    RevisionID close_document(const std::filesystem::path& path);
    void close_project();
    RevisionID revision() const;
    CompilationResult compile(CompileRequest request = {});
    CompilationResult check(core::DiagnosticOptions diagnostics = {}, std::stop_token cancellation = {});
    // With state proofs enabled (default), check and validate both run
    // semantic/IR lowering. validate also runs it in explicit legacy mode.
    CompilationResult validate(core::DiagnosticOptions diagnostics = {}, std::stop_token cancellation = {});
    CompilationResult request_artifact(backend::ArtifactKind artifact, std::filesystem::path output = {},
                                       core::DiagnosticOptions diagnostics = {}, std::stop_token cancellation = {});

private:
    mutable std::mutex mutex;
    std::optional<ProjectSettings> project;
    DocumentStore documents;
    std::shared_ptr<IdentifierTable> identifiers;
    ArtifactEmitter emitter;
};

} // namespace driver
