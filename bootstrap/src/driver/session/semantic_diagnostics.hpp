#pragma once

#include "intermediate/ast_lowerer.hpp"

#include <algorithm>
#include <unordered_set>

namespace driver {

// A failed instance may leave incomplete class layouts and executable slots.
// Never continue that registry. Recheck only previously unprocessed ordinary
// function roots in a fresh registry, and never publish probe IR or editor data.
inline void recover_independent_semantic_errors(frontend::ast::ast_context& context,
    frontend::SourceFileTable& sources, core::Diagnostics& diagnostics,
    const intermediate::Instantiator& primary, const intermediate::Program& primary_program,
    const intermediate::ast_lowerer::RootFilter& retain_root, std::stop_token stop) {
    using namespace intermediate;
    using State = InstanceRequest::State;
    using Index = frontend::ast::Declaration::Index;
    const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
    const auto ordinary_root = [&](const InstanceRequest& entry) {
        if (entry.parent || entry.key.declaration.kind != kind ||
            !entry.key.template_arguments.empty() || !entry.key.owner_arguments.empty()) return false;
        const auto& declaration = declarations.at(entry.key.declaration.index.index());
        return !declaration.owner_class && !declaration.external && !declaration.infer_results &&
            !declaration.infer_failures && declaration.body.kind;
    };
    const auto direct_failure = [&](const Instantiator& registry, const core::Error& error) -> std::optional<Index> {
        for (const auto& entry : registry.requests()) {
            if (entry.state != State::Failed || !ordinary_root(entry)) continue;
            const auto span = declarations.at(entry.key.declaration.index.index()).span;
            const auto location = error.span();
            if (location.file == span.file && location.offset >= span.offset &&
                location.offset - span.offset < span.length) return entry.key.declaration.index;
        }
        return {};
    };

    if (diagnostics.errors.empty() || !direct_failure(primary, diagnostics.errors.back())) return;
    std::unordered_set<Index, Index::Hash> remaining;
    for (const auto& entry : primary.requests())
        if (entry.state == State::Queued && ordinary_root(entry)) remaining.insert(entry.key.declaration.index);
    if (remaining.empty()) return;

    struct HighlightGuard {
        frontend::SourceFileTable& sources;
        bool previous;
        ~HighlightGuard() { sources.collect_semantic = previous; }
    } guard{sources, sources.collect_semantic};
    sources.collect_semantic = false;

    // A successful original compilation pays nothing for these probes.
    // AST lowering only appends synthesized nodes to the shared AST; copy it
    // for each diagnostic retry so those nodes and IR cannot leak between retries.
    // Bound failed-root probes, including the primary diagnostic, so an
    // invalid project cannot cause unbounded compiler work. Do not silently
    // imply that the remaining function roots were successfully checked.
    constexpr usize max_semantic_diagnostics = 32;
    for (; diagnostics.errors.size() < max_semantic_diagnostics &&
           !remaining.empty() && !stop.stop_requested();) {
        try {
            auto probe_context = context;
            Program probe_program{sources.identifier_table()};
            probe_program.library_name = primary_program.library_name;
            probe_program.optimization = primary_program.optimization;
            probe_program.target_triple = primary_program.target_triple;
            probe_program.target_layout = primary_program.target_layout;
            probe_program.linux_link = primary_program.linux_link;
            probe_program.native_links = primary_program.native_links;
            probe_program.native_include_paths = primary_program.native_include_paths;
            probe_program.runtime_libraries = primary_program.runtime_libraries;
            Instantiator probe_registry;
            core::Diagnostics probe_diagnostics;
            ast_lowerer probe{probe_context, sources, probe_diagnostics, probe_registry, probe_program};
            const auto selected = [&](const Program& candidate, const InstanceKey& key) {
                return remaining.contains(key.declaration.index) && (!retain_root || retain_root(candidate, key));
            };
            auto result = probe.lower(stop, selected);
            if (stop.stop_requested() || result) return;
            auto failed = direct_failure(probe_registry, result.error());
            if (!failed || !remaining.contains(*failed)) return;

            const auto duplicate = std::any_of(diagnostics.errors.begin(), diagnostics.errors.end(), [&](const auto& prior) {
                return prior.code() == result.error().code() && prior.message() == result.error().message() &&
                    prior.span().file == result.error().span().file && prior.span().offset == result.error().span().offset;
            });
            if (!duplicate) diagnostics.errors.push_back(std::move(result.error()));
            const auto before = remaining.size();
            for (const auto& entry : probe_registry.requests())
                if (ordinary_root(entry) && (entry.state == State::Complete || entry.state == State::Failed))
                    remaining.erase(entry.key.declaration.index);
            if (remaining.size() == before) return;
        } catch (const std::exception&) {
            // A best-effort diagnostic retry must not replace the original
            // compiler diagnostic with an exception from its recovery work.
            return;
        }
    }
    if (!stop.stop_requested() && !remaining.empty() &&
        diagnostics.errors.size() >= max_semantic_diagnostics) {
        diagnostics.information.push_back({diagnostics.errors.back().span(),
            "semantic diagnostic limit reached; remaining function roots were not checked"});
    }
}

} // namespace driver
