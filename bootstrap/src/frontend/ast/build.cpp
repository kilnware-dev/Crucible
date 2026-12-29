#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

core::Result<std::vector<Declaration::ID>> ast_builder::build(const syntax_tree& tree,
    syntax_node::ID root, SourceFile::ID source_id) {
    auto& source = sources.get(source_id);
    source.warning_suppressions.clear();
    for (const auto& entry : tree.warning_suppressions) {
        const auto& token = source.tokens[entry.identifier_token];
        const auto identifier = sources.identifier_table().find(token.text);
        if (!core::known_warning_code(identifier))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError,
                SourceSpan {token.offset, token.length, source_id},
                "unknown warning identifier: " + std::string(identifier)});
        const auto begin = source.tokens[entry.begin_token].offset;
        const auto& last = source.tokens[entry.end_token - 1];
        source.warning_suppressions.push_back({std::string(identifier), begin, last.offset + last.length});
    }
    build_state state{context, sources, diagnostics, environment, tree, source_id, source, source.tokens};
    auto planned = state.parse_declarations(root);
    if (!planned) {
        return std::unexpected(planned.error());
    }
    auto declarations = state.materialize();
    if (auto attributes = state.check_attributes(); !attributes)
        return std::unexpected(attributes.error());
    return declarations;
}

core::Result<Statement::ID> ast_builder::rebuild_ordinary_body(const syntax_tree& tree,
    syntax_node::ID block, SourceFile::ID source_id,const decl::Function& function) {
    auto& source=sources.get(source_id);
    build_state state{context,sources,diagnostics,environment,tree,source_id,source,source.tokens};
    if (!function.id || function.id.index()>=context.function_body_scopes.size())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,function.span,"missing retained body construction scope"});
    state.active_namespace_prefix=context.function_body_scopes[function.id.index()];
    state.active_type_scope=state.active_namespace_prefix;
    auto planned=state.plan_block(block);
    if (!planned) return std::unexpected(planned.error());
    // The dependency certificate forbids attributes and declaration-shaping
    // constructs in the changed ordinary body. No signatures or other
    // declarations are recreated by this operation.
    auto body=state.build_block(state.span_of(block),*planned);
    if (state.attribute_error) return std::unexpected(*state.attribute_error);
    return body;
}

} // namespace frontend::ast
