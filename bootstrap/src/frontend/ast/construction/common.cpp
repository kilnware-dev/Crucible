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

IdentifierTable::Symbol ast_builder::build_state::attribute_scope() const {
    // The evaluator strips the terminal declaration component when looking
    // up an unqualified name. A synthetic final component retains this scope.
    return tree.attributes.empty() ? IdentifierTable::Symbol{} : sources.identifier_table().intern(active_type_scope + "$attribute");
}

void ast_builder::build_state::attach_attributes(EntitySite target,
    IdentifierTable::Symbol enclosing, TemplateParameterList::ID parameters) {
    if (tree.attributes.empty() || attribute_error) return;
    if (attribute_consumed.empty()) attribute_consumed.resize(tree.attributes.size());
    for (usize index = 0; index < tree.attributes.size(); ++index) {
        const auto& attribute = tree.attributes[index];
        const auto target_span = span_of(attribute.target);
        if (attribute_consumed[index] || target_span.offset != target.span.offset ||
            target_span.length != target.span.length || target_span.file != target.span.file) continue;
        // An inline opaque class declaration synthesized from an alias
        // shares its source span. It is not the alias's annotated entity.
        if (target.kind == EntitySite::Kind::Class &&
            tree.get(attribute.target).kind == syntax_kind::type_alias) continue;
        attribute_consumed[index] = true;
        const auto supported = [&](auto&& self, syntax_node::ID id) -> bool {
            using R = syntax_kind;
            const auto children = tree.children(id);
            switch (tree.get(id).kind) {
            case R::integer: case R::string_literal: case R::boolean_literal:
            case R::null_literal: case R::reference: case R::countof_expression:
                return true;
            case R::parenthesized_expression: case R::prefix_expression:
                return self(self, children.at(1).id);
            case R::cast_expression:
                return self(self, children.at(3).id);
            case R::binary_expression:
                return self(self, children.at(0).id) && self(self, children.at(2).id);
            default:
                return false;
            }
        };
        const auto valid_scalar=[&](syntax_node::ID id)->bool {
            if (!supported(supported,id)) {
                attribute_error=core::Error{core::ErrorCode::UnsupportedFeature,span_of(id),"attribute compile-time object or expression form is not implemented"};
                return false;
            }
            auto checked=validate_expression(id);
            if (!checked) {attribute_error=checked.error();return false;}
            return true;
        };
        using Entry=AttributeOccurrence::TableEntry;
        const auto build_table=[&](auto&& self,syntax_node::ID id)->std::optional<std::vector<Entry>> {
            std::vector<Entry> entries;
            const auto children=tree.children(id);
            for (usize i=1;i+1<children.size();++i) {
                const auto pair=tree.children(children.at(i).id);
                const auto key=pair.at(0).id,value=pair.at(2).id;
                if (!valid_scalar(key)) return {};
                Entry entry;entry.key=build_expression(key);
                if (tree.get(value).kind==syntax_kind::attribute_table) {
                    auto nested=self(self,value);if (!nested) return {};
                    entry.table=std::move(*nested);
                } else {
                    if (!valid_scalar(value)) return {};
                    entry.value=build_expression(value);
                }
                entries.push_back(std::move(entry));
            }
            return entries;
        };
        if (!valid_scalar(attribute.key)) return;
        std::optional<std::vector<Entry>> table;
        Expression::ID value;
        if (attribute.value) {
            if (tree.get(attribute.value).kind==syntax_kind::attribute_table) {
                table=build_table(build_table,attribute.value);if (!table) return;
            } else {
                if (!valid_scalar(attribute.value)) return;
                value=build_expression(attribute.value);
            }
        }
        std::vector<IdentifierTable::Symbol> dependent_names;
        for (const auto& parameter : active_type_parameters)
            dependent_names.push_back(parameter.name);
        context.attributes.push_back({target, build_expression(attribute.key),value,
            enclosing, span_of(attribute.syntax), parameters,
            attribute_runtime_names, std::move(dependent_names),std::move(table)});
    }
}

void ast_builder::build_state::attach_template_attributes(EntitySite owner,
    const std::vector<planned_template_parameter>& parameters, usize first,
    IdentifierTable::Symbol enclosing, TemplateParameterList::ID list) {
    for (usize i = first; i < parameters.size(); ++i) {
        auto site = owner;
        site.owner_kind = owner.kind;
        site.owner_index = owner.index;
        site.kind = EntitySite::Kind::TemplateParameter;
        site.index = i - first;
        site.name = parameters[i].name;
        site.span = parameters[i].span;
        attach_attributes(site, enclosing, list);
    }
}

void ast_builder::build_state::discard_attributes_in(SourceSpan span) {
    if (tree.attributes.empty()) return;
    if (attribute_consumed.empty()) attribute_consumed.resize(tree.attributes.size());
    for (usize index = 0; index < tree.attributes.size(); ++index) {
        const auto site = span_of(tree.attributes[index].target);
        if (site.file == span.file && site.offset >= span.offset &&
            site.offset + site.length <= span.offset + span.length)
            attribute_consumed[index] = true;
    }
}

core::Result<void> ast_builder::build_state::check_attributes() {
    if (attribute_error) return std::unexpected(*attribute_error);
    for (usize i = 0; i < tree.attributes.size(); ++i)
        if (attribute_consumed.empty() || !attribute_consumed[i])
            return unsupported(tree.attributes[i].syntax, "attribute attachment on this entity is not implemented");
    return {};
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
