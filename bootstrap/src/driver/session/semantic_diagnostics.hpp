#pragma once

#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/boolean.hpp"

#include <algorithm>
#include <deque>
#include <unordered_set>

namespace driver {

// A failed instance may leave incomplete class layouts and executable slots.
// Never continue that registry. Recheck ordinary function roots and eligible
// statements in fresh registries, and never publish probe IR or editor data.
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
    const auto direct_failure = [&](const Instantiator& registry, const core::Error& error) -> std::optional<InstanceKey> {
        for (const auto& entry : registry.requests()) {
            if (entry.state != State::Failed || !ordinary_root(entry)) continue;
            const auto span = declarations.at(entry.key.declaration.index.index()).span;
            const auto location = error.span();
            if (location.file == span.file && location.offset >= span.offset &&
                location.offset - span.offset < span.length) return entry.key;
        }
        return {};
    };

    if (diagnostics.errors.empty()) return;
    const auto first = direct_failure(primary, diagnostics.errors.back());
    if (!first) return;
    using frontend::ast::Statement;
    struct StatementWork {
        InstanceKey root;
        std::vector<Statement::ID> failed;
        core::Error original;
    };
    std::deque<StatementWork> statement_work;
    const auto direct_statement = [&](const InstanceKey& root, const core::Error& error) -> std::optional<Statement::ID> {
        const auto body = declarations.at(root.declaration.index.index()).body;
        if (body.kind != context.statements.kind<frontend::ast::stmt::Block>()) return {};
        const auto location = error.span();
        std::optional<Statement::ID> found;
        for (auto child : context.statements.get<frontend::ast::stmt::Block>(body).statements) {
            const auto span = child.span;
            if (span.file != location.file || !location.length || location.offset < span.offset ||
                location.offset - span.offset >= span.length ||
                location.length > span.length - (location.offset - span.offset)) continue;
            if (found) return {};
            found = child;
        }
        return found;
    };
    const auto queue_statements = [&](const InstanceKey& root, const core::Error& error) {
        const auto child = direct_statement(root, error);
        const auto body = declarations.at(root.declaration.index.index()).body;
        if (!child) {
            diagnostics.information.push_back({error.span(),
                "additional statements in this function were not checked; diagnostic recovery could not identify an independent statement"});
            return;
        }
        const auto& children = context.statements.get<frontend::ast::stmt::Block>(body).statements;
        // A terminal ordinary return has no later sibling to recover.
        if (!children.empty() && child->kind == context.statements.kind<frontend::ast::stmt::Return>() &&
            child->index == children.back().index && child->kind == children.back().kind) {
            const auto& returned = context.statements.get<frontend::ast::stmt::Return>(*child);
            const auto expression = returned.expression;
            if (!returned.raised && !returned.yielded && (!expression.kind ||
                expression.kind == context.expressions.kind<frontend::ast::expr::Reference>() ||
                expression.kind == context.expressions.kind<frontend::ast::expr::Integer>() ||
                expression.kind == context.expressions.kind<frontend::ast::expr::Boolean>())) return;
        }
        statement_work.push_back({root, {*child}, error});
    };
    queue_statements(*first, diagnostics.errors.back());
    std::unordered_set<Index, Index::Hash> remaining;
    for (const auto& entry : primary.requests())
        if (entry.state == State::Queued && ordinary_root(entry)) remaining.insert(entry.key.declaration.index);
    if (remaining.empty() && statement_work.empty()) return;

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
    usize work = 1; // count the original failing compilation
    bool prefer_statements = true;
    const auto append_distinct = [&](const core::Error& error) {
        const auto duplicate = std::any_of(diagnostics.errors.begin(), diagnostics.errors.end(), [&](const auto& prior) {
            return prior.code() == error.code() && prior.message() == error.message() &&
                prior.span().file == error.span().file && prior.span().offset == error.span().offset;
        });
        if (!duplicate) diagnostics.errors.push_back(error);
    };
    for (; work < max_semantic_diagnostics && diagnostics.errors.size() < max_semantic_diagnostics &&
           (!remaining.empty() || !statement_work.empty()) && !stop.stop_requested(); ++work) {
        const bool statements = !statement_work.empty() && (remaining.empty() || prefer_statements);
        prefer_statements = !statements;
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
            if (statements) {
                auto pending = std::move(statement_work.front());
                statement_work.pop_front();
                ast_lowerer::DiagnosticReplay replay{pending.root, pending.failed, pending.original};
                probe.set_diagnostic_replay(replay);
                auto result = probe.lower(stop, [&](const Program& candidate, const InstanceKey& key) {
                    return key == pending.root && (!retain_root || retain_root(candidate, key));
                });
                using Outcome = ast_lowerer::DiagnosticReplay::Outcome;
                if (stop.stop_requested() || replay.outcome == Outcome::cancelled) return;
                if (!result && replay.outcome == Outcome::error && replay.error) {
                    const auto identified = direct_statement(pending.root, *replay.error);
                    if (identified && identified->kind == replay.statement.kind &&
                        identified->index == replay.statement.index &&
                        std::none_of(pending.failed.begin(), pending.failed.end(), [&](auto prior) {
                            return prior.kind == identified->kind && prior.index == identified->index;
                        })) {
                        append_distinct(*replay.error);
                        pending.failed.push_back(*identified);
                        const auto body = declarations.at(pending.root.declaration.index.index()).body;
                        const auto& children = context.statements.get<frontend::ast::stmt::Block>(body).statements;
                        if (children.back().kind != identified->kind || children.back().index != identified->index) {
                            statement_work.push_back(std::move(pending));
                        }
                        continue;
                    }
                }
                if (result || replay.outcome != Outcome::complete) {
                    diagnostics.information.push_back({replay.statement.span.file ? replay.statement.span : pending.original.span(),
                        "additional statements in this function were not checked; diagnostic recovery reached an unsupported or dependent boundary"});
                }
                continue;
            }
            const auto selected = [&](const Program& candidate, const InstanceKey& key) {
                return remaining.contains(key.declaration.index) && (!retain_root || retain_root(candidate, key));
            };
            auto result = probe.lower(stop, selected);
            if (stop.stop_requested()) return;
            if (result) {
                remaining.clear();
                continue;
            }
            auto failed = direct_failure(probe_registry, result.error());
            if (!failed || !remaining.contains(failed->declaration.index)) {
                diagnostics.information.push_back({diagnostics.errors.back().span(),
                    "additional function roots were not checked; diagnostic recovery could not establish independence"});
                remaining.clear();
                continue;
            }
            append_distinct(result.error());
            queue_statements(*failed, result.error());
            const auto before = remaining.size();
            for (const auto& entry : probe_registry.requests()) {
                if (ordinary_root(entry) && (entry.state == State::Complete || entry.state == State::Failed)) {
                    remaining.erase(entry.key.declaration.index);
                }
            }
            if (remaining.size() == before) return;
        } catch (const std::exception&) {
            // A best-effort diagnostic retry must not replace the original
            // compiler diagnostic with an exception from its recovery work.
            diagnostics.information.push_back({diagnostics.errors.back().span(),
                "additional semantic diagnostics could not be collected"});
            return;
        }
    }
    if (!stop.stop_requested() && (!remaining.empty() || !statement_work.empty())) {
        diagnostics.information.push_back({diagnostics.errors.back().span(),
            statement_work.empty() ? "semantic diagnostic limit reached; remaining function roots were not checked" :
                "semantic diagnostic limit reached; remaining function roots or statements were not checked"});
    }
}

} // namespace driver
