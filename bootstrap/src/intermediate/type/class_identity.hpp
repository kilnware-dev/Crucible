#pragma once

#include "frontend/ast/context.hpp"
#include "frontend/source_registration.hpp"

namespace intermediate {

// A nominal declaration belongs to its producer target. Cross-target type
// completion is explicit: a declaration of the incomplete type must be visible
// at the matching declaration, not just share a spelling with another CBI.
inline core::Result<std::vector<frontend::ast::decl::Class::ID>> nominal_class_identities(
    const frontend::ast::ast_context& context, const frontend::SourceFileTable& sources) {
    using ID = frontend::ast::decl::Class::ID;
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    std::vector<usize> parents(classes.size());
    for (usize i = 0; i < parents.size(); ++i) parents[i] = i;
    const auto root = [&](usize i) {
        while (parents[i] != i) {
            parents[i] = parents[parents[i]];
            i = parents[i];
        }
        return i;
    };
    const auto owner = [&](const auto& decl) -> std::string_view {
        if (!sources.contains(decl.span.file)) return {};
        return sources.get(decl.span.file).library_owner;
    };
    const auto completes = [&](const auto& forward, const auto& other) {
        return forward.incomplete && frontend::declaration_visible_at(
            sources, forward.span, forward.exported, other.span, true);
    };
    std::unordered_map<IdentifierTable::Symbol, std::vector<usize>, IdentifierTable::Symbol::Hash> preceding;
    for (usize i = 0; i < classes.size(); ++i) {
        const auto& a = classes[i];
        if (a.specialization) continue;
        auto& candidates = preceding[a.name];
        for (usize j : candidates) {
            const auto& b = classes[j];
            if (owner(a) != owner(b) && !completes(a, b) && !completes(b, a)) continue;
            parents[root(i)] = root(j);
        }
        candidates.push_back(i);
    }

    // Every merged identity has at most one complete definition, even when
    // separate implementations both claim an imported opaque declaration.
    const auto absent = classes.size();
    std::vector<usize> canonical(classes.size(), absent);
    for (usize i = 0; i < classes.size(); ++i) {
        const auto& next = classes[i];
        if (next.specialization) continue;
        auto& current = canonical[root(i)];
        if (current == absent) {
            current = i;
            continue;
        }
        const auto& prior = classes[current];
        if (prior.enum_base != next.enum_base || prior.unscoped_enum != next.unscoped_enum)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, next.span,
                "conflicting type declarations"});
        if (!prior.incomplete && !next.incomplete) {
            core::Error error{core::ErrorCode::SemanticError, next.span,
                "multiple definitions of " + std::string(next.enum_base == frontend::Token::Kind::none ? "class '" : "enum '") +
                std::string(sources.identifier_table().find(next.name)) + "'"};
            error.add_label(prior.span, "previous definition");
            return std::unexpected(std::move(error));
        }
        if (prior.incomplete && !next.incomplete) current = i;
    }
    std::vector<ID> result;
    result.reserve(classes.size());
    for (usize i = 0; i < classes.size(); ++i)
        result.push_back(classes[i].specialization ? classes[i].id : classes[canonical[root(i)]].id);
    return result;
}

} // namespace intermediate
