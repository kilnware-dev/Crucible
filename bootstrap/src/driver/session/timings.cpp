#include "intermediate/native_symbol.hpp"
#include "driver/compilation_session.hpp"
#include "frontend/library/interface.hpp"
#include "frontend/ast/builder.hpp"
#include "frontend/source_registration.hpp"
#include "frontend/token_name.hpp"
#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/ast_lowerer.hpp"

#include <algorithm>
#include <set>
#include <vector>
#include <atomic>
#include <exception>
#include <thread>

void CompilationPhaseTimings::print_phase(std::ostream& output, const char* name,
                                          std::chrono::nanoseconds duration) const {
    const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    output << "  " << name << ": " << microseconds << " us\n";
}

void CompilationPhaseTimings::print(std::ostream& output) const {
    output << "Compilation timings:\n"
           << "  configuration: " << build_variant << " (" << target_triple << ", " << optimization
           << ", debug=" << (debug ? "true" : "false") << ", "
           << (artifact_requested ? "artifact" : "semantic validation") << ")\n";
    print_phase(output, "input read", input_read);
    print_phase(output, "built-in registration", builtin_registration);
    print_phase(output, "lexing", lexing);
    print_phase(output, "preprocessing and dependency token preparation (overlaps other phases)", preprocessing);
    print_phase(output, "include and import registration", source_registration);
    print_phase(output, "library interface resolution", library_resolution);
    print_phase(output, "AST environment indexing", environment_indexing);
    print_phase(output, "parsing", parsing);
    output << "Parser statistics:\n";
    output << "  tokens: " << parser_statistics.tokens << '\n';
    output << "  handwritten files: " << parser_statistics.descent_files << '\n';
    output << "  handwritten syntax nodes: " << parser_statistics.descent_nodes << '\n';
    print_phase(output, "AST construction", ast_construction);
    print_phase(output, "intermediate lowering and instantiation", intermediate_lowering);
    print_phase(output, "semantic cache commit", semantic_cache_commit);
    print_phase(output, "LLVM setup", backend.llvm_setup);
    print_phase(output, "IR to LLVM lowering", backend.ir_lowering);
    print_phase(output, "LLVM verification", backend.verification);
    print_phase(output, "artifact emission", backend.artifact_emission);
    print_phase(output, "  external frontend", backend.foreign_frontend);
    print_phase(output, "  LLVM optimization", backend.optimization);
    print_phase(output, "  optimized IR verification", backend.optimized_verification);
    print_phase(output, "  native codegen (includes object writing)", backend.native_codegen);
    print_phase(output, "  native partition", backend.native_partition);
    print_phase(output, "  native_archive", backend.native_archive);
    print_phase(output, "  native dirty-unit worker wall time", backend.native_worker_wall);
    output << "  native_units_reused=" << backend.native_units_reused
           << " native_units_compiled=" << backend.native_units_compiled
           << " native_units_total=" << backend.native_units_total
           << " native_workers=" << backend.native_workers << '\n';
    output << "  native_units_materialized=" << backend.native_units_materialized
           << " native_replayed_bodies=" << backend.native_replayed_bodies
           << " native_projection_used=" << (backend.native_projection_used ? 1 : 0) << '\n';
    output << "  native_retained_ir_bytes=" << backend.native_retained_ir_bytes
           << " native_retained_fragment_bytes=" << backend.native_retained_fragment_bytes << '\n';
    if (resident_budget_limit) output << "  resident_budget_used=" << resident_budget_used
           << " resident_budget_limit=" << resident_budget_limit << '\n';
    if (!backend.native_fallback.empty()) output << "  native fallback: " << backend.native_fallback << '\n';
    if (backend.native_workers > 1) output << "  LLVM optimization/codegen times are aggregate worker durations\n";
    print_phase(output, "  output write/flush", backend.artifact_output);
    print_phase(output, "integer runtime emission", backend.integer_runtime_emission);
    print_phase(output, "linking", backend.linking);
    if (checking) print_phase(output, proofs_enabled ? "check (proofs enabled)" : "check (proofs disabled)", *checking);
    if (generation) print_phase(output, "artifact generation", *generation);
    print_phase(output, "total", total);
    output << "Session work:\n"
           << "  raw dependency token passes: " << raw_lexical_passes << "\n"
           << "  raw cached relex passes: " << raw_cached_relexes << "\n"
           << "  raw cached scanned tokens: " << raw_cached_scanned_tokens << "\n"
           << "  raw uncached passes: " << raw_uncached_passes << "\n"
           << "  final token cache hits: " << final_cached_hits << "\n"
           << "  final uncached passes: " << final_uncached_passes << "\n"
           << "  lexical cache enabled: " << (lexical_cache_enabled ? "yes" : "no") << "\n"
           << "  lexical cache entries before/after: " << lexical_cache_entries_before << "/" << lexical_cache_entries_after << "\n"
           << "  lexical cache bytes before/after: " << lexical_cache_bytes_before << "/" << lexical_cache_bytes_after << "\n"
           << "  lexical cache evictions: " << lexical_cache_evictions << "\n"
           << "  lexical cache clear: " << (lexical_cache_cleared ? "32 MiB retained limit" : "none") << "\n"
           << "  files lexed: " << files_lexed << "\n"
           << "  tokens lexed: " << tokens_lexed << "\n"
           << "  files parsed: " << files_parsed << "\n"
           << "  syntax trees reused: " << files_reused << "\n"
           << "  AST files built: " << ast_files_built << "\n"
           << "  AST files reused: " << ast_files_reused << "\n"
           << "  ast_cache_bytes=" << ast_cache_bytes << "\n"
           << "  intermediate passes: " << intermediate_passes << "\n"
           << "  semantic_bodies_reused=" << semantic_bodies_reused
           << " semantic_bodies_rebuilt=" << semantic_bodies_rebuilt
           << " semantic_replay_fallbacks=" << semantic_replay_fallbacks << "\n"
           << "  semantic_cache_retained=" << (semantic_cache_retained ? "yes" : "no")
           << " semantic_cache_bytes=" << semantic_cache_bytes << "\n"
           << "  backend passes: " << backend_passes << "\n"
           << "  interner symbols: " << interner_symbols << "\n"
           << "  interner bytes: " << interner_bytes << "\n"
           << "  interner reclaimed: " << (interner_reclaimed ? "yes" : "no") << "\n";
    if (!frontend_replay_failure.empty()) output << "  AST replay fallback: " << frontend_replay_failure << '\n';
    if (!semantic_replay_failure.empty()) output << "  semantic replay fallback: " << semantic_replay_failure << '\n';
}
