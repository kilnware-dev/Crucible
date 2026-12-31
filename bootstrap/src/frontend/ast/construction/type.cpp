#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

core::Result<planned_type> ast_builder::build_state::template_argument(const syntax_child& argument) {
    if (!argument.is_token()) {
        if (tree.get(argument.id).kind == syntax_kind::argument_pack_expansion) {
            planned_type result{};
            result.span = span_of(argument.id);
            result.pack_expansion = true;
            result.value_pattern = tree.children(argument.id).front().id;
            if (auto valid = validate_expression(result.value_pattern); !valid) return std::unexpected(valid.error());
            return result;
        }
        return token_type(argument.id);
    }
    const auto index = tree.position(argument.begin()).token_index;
    planned_type result{};
    result.kind = tokens[index].kind;
    result.name = tokens[index].text;
    result.span = SourceSpan{tokens[index].offset, tokens[index].length, source_id};
    return result;
}

core::Result<std::vector<planned_type>> ast_builder::build_state::template_arguments(syntax_node::ID node_id) {
    std::vector<planned_type> result;
    for (auto argument : tree.children(node_id)) {
        auto type = template_argument(argument);
        if (!type) return std::unexpected(type.error());
        result.push_back(std::move(*type));
    }
    return result;
}

core::Result<planned_type> ast_builder::build_state::token_type(syntax_node::ID node_id) {
    auto type = tree.children(node_id);
    if (type.empty()) return unsupported(node_id, "expected a type");
    if (type.size() == 2 && !type.at(1).is_token() &&
        tree.get(type.at(1).id).kind == syntax_kind::function_failure) {
        planned_type result {};
        result.kind = Token::Kind::punc_exclamation;
        result.union_type = true;
        result.span = span_of(node_id);
        auto ordinary = token_type(type.front().id);
        if (!ordinary) return std::unexpected(ordinary.error());
        result.template_arguments.push_back(std::move(*ordinary));
        auto failure = tree.children(type.at(1).id);
        auto append = [&](syntax_child item) -> core::Result<void> {
            if (item.is_token()) return unsupported(item.id, "function type requires concrete failure types");
            auto payload = token_type(item.id);
            if (!payload) return std::unexpected(payload.error());
            result.template_arguments.push_back(std::move(*payload));
            return {};
        };
        if (auto added = append(failure.at(1)); !added) return std::unexpected(added.error());
        auto tail = failure.at(2).id;
        while (!tree.children(tail).empty()) {
            auto parts = tree.children(tail);
            if (auto added = append(parts.at(1)); !added) return std::unexpected(added.error());
            tail = parts.at(2).id;
        }
        return result;
    }
    if (type.size() >= 3 && !type.at(0).is_token() &&
        type.at(1).is_token() && type.at(1).value.terminal == Token::Kind::punc_pipe) {
        planned_type result{};
        result.union_type = true;
        result.span = span_of(node_id);
        for (usize i = 0; i < type.size(); i += 2) {
            auto part = token_type(type.at(i).id);
            if (!part) return std::unexpected(part.error());
            result.template_arguments.push_back(std::move(*part));
        }
        return result;
    }
    if (type.front().is_token()) {
        const auto qualifier = tokens[tree.position(type.front().begin()).token_index].kind;
        if (qualifier == Token::Kind::kw_mut || qualifier == Token::Kind::kw_const || qualifier == Token::Kind::kw_auto) {
            auto inner = token_type(type.back().id);
            if (!inner) return inner;
            if (inner->qualifier != Token::Kind::none)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span_of(node_id), "duplicate type qualifier"});
            inner->qualifier = qualifier;
            if (type.size() == 5) {
                const auto& source = tokens[tree.position(type.at(2).begin()).token_index];
                if (!type.at(2).is_token()) {
                    auto designator = tree.children(type.at(2).id);
                    const auto name = tokens[tree.position(designator.at(1).begin()).token_index].text;
                    inner->qualifier_source = sources.identifier_table().intern("*" + std::string(sources.identifier_table().find(name)));
                } else inner->qualifier_source = source.kind == Token::Kind::kw_this
                    ? sources.identifier_table().intern("this") : source.text;
            }
            return inner;
        }
    }
    const auto parse_signature = [&](syntax_node::ID id) -> core::Result<planned_type> {
        auto signature = tree.children(id);
        planned_type result{};
        result.function_type = true;
        result.span = span_of(id);
        const bool foreign = signature.size() == 8;
        if (foreign) {
            result.function_abi = sources.identifier_table().find(tokens[tree.position(signature.at(1).begin()).token_index].text);
            if (result.function_abi != "\"C\"" && result.function_abi != "\"system\"")
                return unsupported(id, "unknown function ABI");
        }
        auto returned = token_type(signature.back().id);
        if (!returned) return std::unexpected(returned.error());

        result.template_arguments.push_back(*returned);
        auto params = tree.children(signature.at(foreign ? 4 : 2).id);
        if (!params.empty()) {
            for (auto argument : tree.children(params.front().id)) {
                if (argument.is_token()) return unsupported(id, "function signature requires types");
                auto type = token_type(argument.id);
                if (!type) return std::unexpected(type.error());
                result.template_arguments.push_back(std::move(*type));
            }
        }
        return result;
    };
    if (type.size() == 1 && type.front().is_token() == false &&
        tree.get(type.front().id).kind == syntax_kind::function_type) {
        return parse_signature(type.front().id);
    }
    if (type.size() != 2 || type.front().is_token()) {
        return unsupported(node_id, "type syntax is not supported yet");
    }
    auto atom = tree.children(type.front().id);
    const bool function_atom = atom.size() == 3 && atom.at(1).is_token() == false &&
        tree.get(atom.at(1).id).kind == syntax_kind::function_type;
    const bool inline_class = atom.size() == 2 &&
        atom.front().is_token() &&
        tokens[tree.position(atom.front().begin()).token_index].kind == Token::Kind::kw_class;
    const bool member_atom = atom.size() == 3 && !atom.front().is_token() &&
        tree.get(atom.front().id).kind == syntax_kind::template_type &&
        atom.at(1).value.terminal == Token::Kind::punc_coloncolon && atom.back().value.terminal == Token::Kind::identifier;
    if ((atom.size() != 1 && !inline_class && !function_atom && !member_atom)) {
        return unsupported(node_id, "type name is not supported yet");
    }
    planned_type result{};
    const syntax_child& atom_capture = atom.front();
    if (function_atom) {
        auto signature = parse_signature(atom.at(1).id);
        if (!signature) return std::unexpected(signature.error());
        result = std::move(*signature);
    } else if (inline_class) {
        result.kind = Token::Kind::identifier;
        result.inline_class = true;
        result.name = tokens[tree.position(atom.at(1).begin()).token_index].text;
        mark_child(atom.at(1), SK::class_name, true);
    } else if (atom_capture.is_token() == false) {
        result.kind = Token::Kind::identifier;
        if (tree.get(atom_capture.id).kind == syntax_kind::template_type) {
            auto template_type = tree.children(atom_capture.id);
            result.name = qualified_symbol(template_type.at(0).id);
            if (tokens[tree.position(template_type.at(0).begin()).token_index].kind == Token::Kind::kw_initializer_list)
                result.kind = Token::Kind::kw_initializer_list;
            mark_child(template_type.at(0), SK::type);
            if (template_type.size() != 3) {
                auto args = template_arguments(template_type.at(2).id);
                if (!args) return std::unexpected(args.error());
                result.template_arguments = std::move(*args);
            }
        } else {
            result.name = qualified_symbol(atom_capture.id);
            mark_child(atom_capture, SK::type);
        }
    } else {
        const usize index = tree.position(atom_capture.begin()).token_index;
        result.kind = tokens[index].kind;
        result.name = tokens[index].text;
    }
    if (member_atom) {
        result.member_type = tokens[tree.position(atom.back().begin()).token_index].text;
        mark_child(atom.back(), SK::type);
    }
    result.span = span_of(node_id);
    syntax_node::ID tail_id = type.at(1).id;
    for (;;) {
        auto tail = tree.children(tail_id);
        if (tail.empty()) {
            break;
        }
        auto suffix = tokens[tree.position(tail.at(0).begin()).token_index].kind;
        usize following = 1;
        if (suffix == Token::Kind::kw_mut || suffix == Token::Kind::kw_const) {
            if (result.pointer_depth >= 64)
                return unsupported(node_id, "qualified pointer depth exceeds representation");
            const auto bit = u64{1} << result.pointer_depth;
            if (suffix == Token::Kind::kw_mut) result.mutable_pointer_components |= bit;
            else result.const_pointer_components |= bit;
            suffix = tokens[tree.position(tail.at(1).begin()).token_index].kind;
            if (suffix != Token::Kind::punc_star) return unsupported(node_id, "pointer component qualifier must precede '*'");
            following = 2;
        }
        if (suffix == Token::Kind::punc_lbracket) {
            result.suffixes.emplace_back(suffix, tail.at(1).id);
            tail_id = tail.at(3).id;
            continue;
        }
        if (suffix == Token::Kind::punc_ellipsis) {
            result.pack_expansion = true;
            break;
        }
        if (result.reference_kind != Token::Kind::none)
            return unsupported(node_id, "reference must be the final type component");
        result.reference_kind = suffix == Token::Kind::punc_dollar || suffix == Token::Kind::punc_ampersand
            ? suffix : Token::Kind::none;
        result.suffixes.emplace_back(suffix, syntax_node::ID{});
        ++result.pointer_depth;
        tail_id = tail.at(following).id;
    }
    return result;
}

bool ast_builder::build_state::is_type_parameter(IdentifierTable::Symbol name, const std::vector<planned_template_parameter>& parameters) {
    return std::any_of(parameters.begin(), parameters.end(), [&](const planned_template_parameter& parameter) {
        return parameter.kind == TemplateParameterList::Parameter::Kind::Type && parameter.name == name;
    });
}

Type::ID ast_builder::build_state::materialize_type(const planned_type& type, const std::vector<planned_template_parameter>& parameters) {
    if (!type.union_type && type.kind != Token::Kind::number_literal && type.kind != Token::Kind::string_literal && type.kind != Token::Kind::kw_nullptr && type.kind != Token::Kind::kw_true && type.kind != Token::Kind::kw_false && type.kind != Token::Kind::identifier && type.kind != Token::Kind::kw_initializer_list && type.kind != Token::Kind::none && type.pointer_depth == 0 && type.suffixes.empty() && !type.pack_expansion && type.qualifier == Token::Kind::none) {
        return context.types.builtin_id(type.kind);
    }

    TypeSyntax syntax{};
    syntax.kind = is_type_parameter(type.name, parameters) ? TypeSyntax::Kind::TemplateParameter : TypeSyntax::Kind::Named;
    if (type.kind == Token::Kind::number_literal || type.kind == Token::Kind::string_literal || type.kind == Token::Kind::kw_nullptr || type.kind == Token::Kind::kw_true || type.kind == Token::Kind::kw_false) syntax.kind = TypeSyntax::Kind::ValueLiteral;
    else if (syntax.kind != TypeSyntax::Kind::TemplateParameter && type.kind == Token::Kind::identifier && std::any_of(parameters.begin(), parameters.end(), [&](const auto& parameter) {
        return parameter.kind == TemplateParameterList::Parameter::Kind::Value && parameter.name == type.name;
    })) syntax.kind = TypeSyntax::Kind::ValueParameter;
    if (type.kind == Token::Kind::kw_initializer_list) syntax.kind = TypeSyntax::Kind::InitializerList;
    if (type.function_type) syntax.kind = TypeSyntax::Kind::Function;
    if (type.union_type) syntax.kind = type.kind == Token::Kind::punc_exclamation
        ? TypeSyntax::Kind::Transport : TypeSyntax::Kind::Union;
    if (syntax.kind == TypeSyntax::Kind::TemplateParameter) sources.mark(type.span, type.name, SK::type_parameter);
    syntax.function_abi = type.function_abi;
    syntax.lookup_scope = type.lookup_scope;
    syntax.member_type = type.member_type;
    syntax.value_name = type.value_name;
    syntax.value_lookup_scope = type.value_lookup_scope;
    syntax.name = syntax.kind == TypeSyntax::Kind::TemplateParameter ? meta_type_name(type.name) : type.name;
    syntax.span = type.span;
    syntax.builtin = type.kind;
    syntax.pointer_depth = type.pointer_depth;
    syntax.mutable_pointer_components = type.mutable_pointer_components;
    syntax.const_pointer_components = type.const_pointer_components;
    syntax.pack_expansion = type.pack_expansion;
    if (type.value_pattern) {
        syntax.kind = TypeSyntax::Kind::ValuePattern;
        syntax.value_pattern = build_expression(type.value_pattern);
    }
    syntax.reference_kind = type.reference_kind;
    syntax.qualifier = type.qualifier;
    syntax.qualifier_source = type.qualifier_source;
    for (auto [kind, index] : type.suffixes) {
        syntax.suffixes.push_back({kind, index ? build_expression(index) : Expression::ID{}});
    }
    for (const planned_type& argument : type.template_arguments) {
        syntax.template_arguments.push_back(materialize_type(argument, parameters));
    }

    return context.types.add_dependent({context.type_syntax.add(syntax)});
}

planned_type ast_builder::build_state::qualify_type(planned_type type, const std::string& prefix, const std::vector<planned_template_parameter>& parameters) {
    if (type.union_type || type.value_pattern || std::any_of(type.suffixes.begin(), type.suffixes.end(),
        [](const auto& suffix) { return suffix.first == Token::Kind::punc_lbracket; })) type.value_lookup_scope = prefix;
    if (type.kind == Token::Kind::identifier && !type.member_type) {
        const std::string spelling(sources.identifier_table().find(type.name));
        const auto separator = spelling.find("::");
        if (separator != std::string::npos && spelling.find("::", separator + 2) == std::string::npos) {
            const auto owner = sources.identifier_table().intern(spelling.substr(0, separator));
            if (is_type_parameter(owner, parameters)) {
                type.name = owner;
                type.member_type = sources.identifier_table().intern(spelling.substr(separator + 2));
            }
        }
    }
    if (type.kind == Token::Kind::identifier && !type.value_name) {
        type.value_name = type.name;
        type.value_lookup_scope = prefix;
    }
    if (type.kind == Token::Kind::identifier && !is_type_parameter(type.name, parameters))
        type.name = local_type_name(type.name, type.span);
    if (type.kind == Token::Kind::identifier && !prefix.empty() &&
        !is_type_parameter(type.name, parameters)) {
        if (sources.identifier_table().find(type.name).find("::") != std::string_view::npos) {
            // Already qualified: do not prepend the enclosing class or namespace.
        } else if (!parameters.empty()) {
            type.lookup_scope = prefix;
        } else {
            const std::string spelling(sources.identifier_table().find(type.name));
            std::string scope = prefix;
            for (;;) {
                const auto candidate = scope + spelling;
                if (std::any_of(environment.begin(), environment.end(), [&](const auto& entry) {
                    if (entry.name != candidate || !entry.type_declaration) return false;
                    return frontend::declaration_visible_at(sources, entry.span, entry.exported, type.span, true);
                })) { type.name = sources.identifier_table().intern(candidate); break; }
                if (scope.empty()) {
                    if (spelling.find("::") == std::string::npos) type.name = sources.identifier_table().intern(prefix + spelling);
                    break;
                }
                scope.resize(scope.size() - 2);
                auto parent = scope.rfind("::");
                scope.resize(parent == std::string::npos ? 0 : parent + 2);
            }
        }
    }
    for (planned_type& argument : type.template_arguments) {
        argument = qualify_type(argument, prefix, parameters);
    }
    return type;
}

core::Result<std::vector<planned_template_parameter>> ast_builder::build_state::parse_template_parameters(syntax_node::ID head_id, const std::string& namespace_prefix) {
    auto head = tree.children(head_id);
    if (head.size() == 3) return std::vector<planned_template_parameter>{};
    if (head.size() < 4) {
        return unsupported(head_id, "invalid template head");
    }
    const syntax_node::ID list_id = head.at(2).id;
    std::vector<planned_template_parameter> parameters;
    std::function<core::Result<void>(syntax_node::ID)> append_list;
    append_list = [&](syntax_node::ID node_id) -> core::Result<void> {
        auto list = tree.children(node_id);
        const syntax_node::ID parameter_id = list.at(0).id;
        auto parameter = tree.children(parameter_id);
        planned_template_parameter result;
        result.span = span_of(parameter_id);
        if (parameter.at(0).is_token()) {
            result.kind = TemplateParameterList::Parameter::Kind::Type;
            if (parameter.front().value.terminal != Token::Kind::kw_typename)
                return std::unexpected(core::Error {core::ErrorCode::ExpectedToken, result.span, "type parameter requires typename"});
            result.pack = parameter.size() >= 3 && parameter.at(1).value.terminal == Token::Kind::punc_ellipsis;
            if (result.pack && parameter.size() > 3)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, result.span, "parameter packs cannot have defaults"});
            const usize name_index = tree.position(parameter.at(result.pack ? 2 : parameter.size() == 1 ? 0 : 1).begin()).token_index;
            result.name = tokens[name_index].text;
            mark_token(name_index, result.kind == TemplateParameterList::Parameter::Kind::Type ? SK::type_parameter : SK::parameter, true);
            if (parameter.size() == 4) {
                auto default_type = token_type(parameter.at(3).id);
                if (!default_type) {
                    return std::unexpected(default_type.error());
                }
                result.default_type = *default_type;
                result.has_default = true;
            }
        } else {
            result.kind = TemplateParameterList::Parameter::Kind::Value;
            auto type = token_type(parameter.at(0).id);
            if (!type) {
                return std::unexpected(type.error());
            }
            result.value_type = *type;
            result.pack = result.value_type.pack_expansion;
            result.value_type.pack_expansion = false;
            const usize name_index = tree.position(parameter.at(1).begin()).token_index;
            result.name = tokens[name_index].text;
            mark_token(name_index, result.kind == TemplateParameterList::Parameter::Kind::Type ? SK::type_parameter : SK::parameter, true);
            result.value_type = qualify_type(result.value_type, namespace_prefix, parameters);
            if (parameter.size() == 4) {
                if (result.pack)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, result.span, "parameter packs cannot have defaults"});
                result.default_type.value_pattern = parameter.at(3).id;
                result.default_type.span = span_of(parameter.at(3).id);
                result.default_type.value_lookup_scope = namespace_prefix;
                if (auto valid = validate_expression(result.default_type.value_pattern); !valid) return std::unexpected(valid.error());
                result.has_default = true;
            }
        }
        parameters.push_back(result);
        if (list.size() == 3) {
            return append_list(list.at(2).id);
        }
        return {};
    };
    if (auto result = append_list(list_id); !result) {
        return std::unexpected(result.error());
    }
    return parameters;
}

} // namespace frontend::ast
