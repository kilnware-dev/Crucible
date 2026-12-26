#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

SourceSpan ast_builder::build_state::span_of(syntax_node::ID node_id) {
    const syntax_node& node = tree.get(node_id);
    const auto begin = tree.position(node.begin);
    const auto end = tree.position(node.end);
    const usize first = begin.token_index < tokens.size() ? tokens[begin.token_index].offset + begin.byte_offset : source.contents.size();
    const usize last = end.token_index < tokens.size() ? tokens[end.token_index].offset + end.byte_offset : source.contents.size();
    return SourceSpan{first, last >= first ? last - first : 0, source_id};
}

void ast_builder::build_state::mark_token(usize index, SK kind, bool declaration) {
    if (!sources.collect_semantic || index >= tokens.size()) return;
    const auto& token = tokens[index];
    if (token.kind == Token::Kind::identifier)
        sources.get(source_id).semantic.insert_or_assign(token.offset,
            core::SemanticHighlight{token.offset, token.length, kind, declaration});
}

void ast_builder::build_state::mark_child(const syntax_child& cap, SK kind, bool declaration) {
    if (!sources.collect_semantic) return;
    if (cap.is_token()) {
        mark_token(tree.position(cap.begin()).token_index, kind, declaration);
        return;
    }
    const auto& node = tree.get(cap.id);
    const auto begin = tree.position(node.begin).token_index;
    const auto end = tree.position(node.end).token_index;
    for (usize index = begin; index < end; ++index)
        mark_token(index, index + 1 == end ? kind : SK::namespace_name, declaration && index + 1 == end);
}

std::unexpected<core::Error> ast_builder::build_state::unsupported(syntax_node::ID node_id, const char* message) {
    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span_of(node_id), message});
}

IdentifierTable::Symbol ast_builder::build_state::qualified_symbol(syntax_node::ID node_id) {
    const syntax_node& node = tree.get(node_id);
    const usize begin = tree.position(node.begin).token_index;
    const usize end = tree.position(node.end).token_index;
    std::string spelling;
    for (usize index = begin; index < end && index < tokens.size(); ++index) {
        if (tokens[index].kind == Token::Kind::identifier) {
            spelling.append(sources.identifier_table().find(tokens[index].text));
        } else if (tokens[index].kind == Token::Kind::punc_coloncolon) {
            spelling += "::";
        } else {
            std::string name{frontend::token_name(tokens[index].kind)};
            if (name.starts_with("kw_")) {
                name.erase(0, 3);
            }
            spelling += name;
        }
    }
    return sources.identifier_table().intern(spelling);
}

IdentifierTable::Symbol ast_builder::build_state::qualify_symbol(IdentifierTable::Symbol name, const std::string& prefix) {
    const std::string_view spelling = sources.identifier_table().find(name);
    if (prefix.empty() || spelling.find("::") != std::string_view::npos) {
        return name;
    }
    return sources.identifier_table().intern(prefix + std::string(spelling));
}

IdentifierTable::Symbol ast_builder::build_state::local_type_name(IdentifierTable::Symbol name, SourceSpan use) {
    const std::string spelling(sources.identifier_table().find(name));
    const auto separator = spelling.find("::");
    const auto head = std::string_view(spelling).substr(0, separator);
    const LocalTypeName* selected = nullptr;
    for (const auto& local : local_types) {
        if (sources.identifier_table().find(local.name) != head || local.declaration.file != use.file ||
            use.offset < local.declaration.offset || use.offset < local.scope.offset ||
            use.offset - local.scope.offset >= local.scope.length) continue;
        if (!selected || local.scope.length < selected->scope.length) selected = &local;
    }
    if (!selected) return name;
    if (separator == std::string::npos) return selected->qualified;
    return sources.identifier_table().intern(std::string(sources.identifier_table().find(selected->qualified)) + spelling.substr(separator));
}

bool ast_builder::build_state::established_scope(std::string_view name) {
    if (name.starts_with("$local.")) return true;
    if (name.find("::") == std::string_view::npos) return true;
    const auto scope = name.substr(0, name.rfind("::"));
    // Primitive type-associated functions are supported by the bootstrap.
    for (const auto& entry : environment)
        if (entry.name == scope && (entry.namespace_declaration || entry.type_declaration)) return true;
    for (const auto builtin : {"i08", "i16", "i32", "i64", "i128", "u08", "u16", "u32", "u64", "u128", "usize", "ptrdiff", "char", "wchar", "dchar", "bool", "f32", "f64"})
        if (scope == builtin) return true;
    return false;
}

} // namespace frontend::ast
