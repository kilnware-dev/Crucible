#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

core::Result<void> ast_builder::build_state::validate_expression(syntax_node::ID node_id) {
    auto match = tree.children(node_id);

    const auto expression_rule = tree.get(node_id).kind;
    if (expression_rule == syntax_kind::literal_invocation) return {};
    if (expression_rule == syntax_kind::meta_intrinsic) return validate_expression(match.at(2).id);
    if (expression_rule == syntax_kind::associated_block) {
        if (auto operand = validate_expression(match.at(0).id); !operand) return operand;
        auto body = plan_block(match.at(1).id);
        if (!body) return std::unexpected(body.error());
        return {};
    }
    if (expression_rule == syntax_kind::lambda_expression) {
        const auto templ = tree.children(match.at(3).id);
        if (!templ.empty()) {
            auto head = tree.children(templ.front().id);
            if (head.size() != 4) return unsupported(templ.front().id, "lambda requires a nonempty unconstrained template parameter list");
            auto parameters = parse_template_parameters(templ.front().id);
            if (!parameters) return std::unexpected(parameters.error());
            std::vector<IdentifierTable::Symbol> template_names;
            for (const auto& parameter : *parameters) {
                if (parameter.kind != TemplateParameterList::Parameter::Kind::Type || parameter.pack)
                    return unsupported(templ.front().id, "lambda templates currently require individual type parameters");
                if (is_type_parameter(parameter.name, active_type_parameters) ||
                    std::find(template_names.begin(), template_names.end(), parameter.name) != template_names.end())
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, parameter.span, "duplicate or shadowed lambda template parameter"});
                template_names.push_back(parameter.name);
            }
        }
        bool default_seen = false;
        std::vector<IdentifierTable::Symbol> names;
        for (auto item : tree.children(match.at(1).id)) {
            const auto children = tree.children(item.id);
            usize n = 0;
            auto marker = Token::Kind::none;
            if (n < children.size() && (children.at(n).value.terminal == Token::Kind::punc_ampersand ||
                children.at(n).value.terminal == Token::Kind::punc_dollar ||
                children.at(n).value.terminal == Token::Kind::punc_equal))
                marker = children.at(n++).value.terminal;
            if (n == children.size()) {
                if (default_seen || !names.empty() ||
                    (marker != Token::Kind::punc_ampersand && marker != Token::Kind::punc_equal))
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(item.id), "invalid default lambda capture"});
                default_seen = true;
                continue;
            }
            if (marker == Token::Kind::punc_equal || children.at(n).value.terminal != Token::Kind::identifier)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(item.id), "invalid lambda capture"});
            const auto name = tokens[tree.position(children.at(n++).begin()).token_index].text;
            if (std::find(names.begin(), names.end(), name) != names.end())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(item.id), "duplicate lambda capture"});
            names.push_back(name);
            if (n < children.size()) {
                if (marker != Token::Kind::none)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(item.id), "initializing capture cannot have a reference or relocation marker"});
                auto init = validate_expression(children.at(n + 1).id);
                if (!init) return init;
            }
        }
        for (auto item : tree.children(match.at(5).id)) {
            auto parameter = tree.children(item.id);
            if (parameter.size() != 2 || parameter.at(1).value.terminal != Token::Kind::identifier)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(item.id), "lambda parameter requires a name and a type"});
            const auto name = tokens[tree.position(parameter.at(1).begin()).token_index].text;
            if (std::find(names.begin(), names.end(), name) != names.end())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(item.id), "duplicate lambda parameter or capture name"});
            names.push_back(name);
            auto type = token_type(parameter.front().id);
            if (!type) return std::unexpected(type.error());
        }
        const auto returned = tree.children(match.at(7).id);
        if (!returned.empty() && returned.at(1).value.terminal != Token::Kind::kw_var) {
            auto type = token_type(returned.at(1).id);
            if (!type) return std::unexpected(type.error());
        }
        auto body = plan_block(match.back().id);
        if (!body) return std::unexpected(body.error());
        return {};
    }
    if (expression_rule == syntax_kind::mutable_call) return validate_expression(match.at(1).id);
    if (expression_rule == syntax_kind::binary_expression) {
        if (auto result = validate_expression(match.at(0).id); !result) return result;
        return validate_expression(match.at(2).id);
    }
    if (expression_rule == syntax_kind::this_expression || expression_rule == syntax_kind::countof_expression)
        return {};
    if (expression_rule == syntax_kind::new_expression) {
        auto constructed_type = token_type(match.at(1).id);
        if (!constructed_type) return std::unexpected(constructed_type.error());
        if (auto result = validate_expression(match.at(3).id); !result) return result;
        return validate_expression(match.at(7).id);
    }
    if (expression_rule == syntax_kind::type_query_expression || expression_rule == syntax_kind::cast_expression) {
        auto operand = token_type(match.at(expression_rule == syntax_kind::cast_expression ? 1 : 2).id);
        if (!operand) return std::unexpected(operand.error());
        if (expression_rule == syntax_kind::cast_expression) return validate_expression(match.at(3).id);
        return {};
    }
    if (expression_rule == syntax_kind::parenthesized_expression)
        return validate_expression(match.at(1).id);
    if (expression_rule == syntax_kind::argument_pack_expansion) return validate_expression(match.at(0).id);
    if (expression_rule == syntax_kind::postfix_expression) return validate_expression(match.at(0).id);
    if (expression_rule == syntax_kind::prefix_expression || expression_rule == syntax_kind::marked_argument || expression_rule == syntax_kind::phase_call) {
        return validate_expression(match.at(1).id);
    }
    if (expression_rule == syntax_kind::result_dispatch) {
        if (auto operand = validate_expression(match.at(0).id); !operand) {
            return operand;
        }
        if (match.size() == 3 || (match.size() == 5 &&
            tokens[tree.position(match.at(2).begin()).token_index].kind == Token::Kind::punc_lparen)) {
            auto target = token_type(match.at(match.size() == 3 ? 2 : 3).id);
            if (!target) {
                return std::unexpected(target.error());
            }
            return {};
        }

        if (match.size() == 8) {
            auto result = token_type(match.at(3).id);
            if (!result) return std::unexpected(result.error());
        }
        return validate_dispatch_branches(match.at(match.size() == 8 ? 6 : 3).id);
    }
    if (expression_rule == syntax_kind::integer && match.front().value.terminal == Token::Kind::character_literal) {
        const auto spelling = sources.identifier_table().find(tokens[tree.position(match.front().begin()).token_index].text);
        if (!spelling.starts_with("'"))
            return unsupported(node_id, "prefixed character literal encoding is not yet supported");
        auto digits = spelling.substr(1, spelling.size() - 2);
        if (digits.starts_with("\\") && digits.size() > 1) {
            digits.remove_prefix(1);
            if (digits.front() == 'x' || digits.front() == 'u' || digits.front() == 'U' ||
                (digits.front() >= '0' && digits.front() <= '7')) {
                const bool hex = digits.front() == 'x' || digits.front() == 'u' || digits.front() == 'U';
                if (hex) digits.remove_prefix(1);
                try {
                    if (std::stoull(std::string(digits), nullptr, hex ? 16 : 8) > 127)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(node_id), "character escape requires more than one UTF-8 code unit"});
                } catch (const std::exception&) {
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(node_id), "invalid character escape"});
                }
            }
        }
        return {};
    }
    if (expression_rule == syntax_kind::integer || expression_rule == syntax_kind::reference ||
        expression_rule == syntax_kind::boolean_literal ||
        expression_rule == syntax_kind::null_literal) {
        return {};
    }
    if (expression_rule == syntax_kind::string_literal) {
        return {};
    }
    if (expression_rule == syntax_kind::member_access) {
        if (match.front().is_token() == false) {
            if (auto valid = validate_expression(match.front().id); !valid) return valid;
        }
        if (tree.get(match.back().id).kind == syntax_kind::identifier_splice)
            return validate_expression(tree.children(match.back().id).at(2).id);
        return {};
    }
    if (expression_rule == syntax_kind::subscript_expression) {
        if (auto result = validate_expression(match.front().id); !result) {
            return result;
        }
        return validate_expression(match.at(2).id);
    }
    if (expression_rule == syntax_kind::type_associated_call) {
        auto owner = token_type(match.front().id);
        if (!owner) return std::unexpected(owner.error());
        if (tree.get(match.at(2).id).kind == syntax_kind::template_type) {
            auto specialization = tree.children(match.at(2).id);
            if (specialization.size() != 3) {
                auto args = template_arguments(specialization.at(2).id);
                if (!args) return std::unexpected(args.error());
            }
        }
        return validate_expression(match.at(4).id);
    }
    if (expression_rule == syntax_kind::call) {
        if (match.size() == 6) {
            if (auto result = validate_expression(match.at(1).id); !result) return result;
            return validate_expression(match.at(4).id);
        }
        if (tree.get(match.front().id).kind == syntax_kind::template_type) {
            auto specialization = tree.children(match.front().id);
            if (specialization.size() != 3) {
                auto args = template_arguments(specialization.at(2).id);
                if (!args) return std::unexpected(args.error());
            }
        } else if (tree.get(match.front().id).kind != syntax_kind::qualified_name) {
            if (auto result = validate_expression(match.front().id); !result) return result;
        }
        return validate_expression(match.at(2).id);
    }
    if (expression_rule == syntax_kind::member_call) {
        const auto& third = match.at(2);
        if (third.is_token() &&
            tokens[tree.position(third.begin()).token_index].kind == Token::Kind::punc_tilde) {
            return validate_expression(match.front().id);
        }
        const bool mutable_call = match.size() == 7;
        const usize receiver_capture = mutable_call ? 1 : 0;
        const usize name_capture = mutable_call ? 3 : 2;
        const usize arguments_capture = mutable_call ? 5 : 4;
        if (tree.get(match.at(name_capture).id).kind == syntax_kind::template_type) {
            auto specialization = tree.children(match.at(name_capture).id);
            if (specialization.size() != 3) {
                auto args = template_arguments(specialization.at(2).id);
                if (!args) return std::unexpected(args.error());
            }
        }
        const syntax_child& receiver = match.at(receiver_capture);
        if (receiver.is_token() == false) {
            if (auto result = validate_expression(receiver.id); !result) {
                return result;
            }
        }
        return validate_expression(match.at(arguments_capture).id);
    }
    if (expression_rule == syntax_kind::initializer_list) {
        return validate_expression(match.at(1).id);
    }
    if (expression_rule == syntax_kind::arguments) {
        for (auto child : match) {
            if (auto result = validate_expression(child.id); !result) return result;
        }
        return {};
    }
    return unsupported(node_id, "expression is not supported yet");
}

core::Result<void> ast_builder::build_state::validate_dispatch_branches(syntax_node::ID list_id) {
    for (;;) {
        auto list = tree.children(list_id);
        auto branch = tree.children(list.at(0).id);
        const bool is_default = branch.front().value.terminal != Token::Kind::kw_case;
        if (!is_default) {
            auto type = token_type(branch.at(1).id);
            if (!type) return std::unexpected(type.error());
        }
        const auto sequence_id = branch.back().id;
        auto sequence = tree.children(sequence_id);
        auto tail = tree.children(sequence.at(1).id);
        auto statement = tree.children(sequence.front().id);
        const syntax_node::ID item = statement.at(0).id;
        const auto rule = tree.get(item).kind;
        if (!tail.empty() || (rule != syntax_kind::raise_statement &&
            rule != syntax_kind::yield_statement && rule != syntax_kind::return_statement)) {
            auto block = plan_sequence(sequence_id);
            if (!block) return std::unexpected(block.error());
            if (list.size() != 2) break;
            list_id = list.at(1).id;
            continue;
        }
        auto action = tree.children(item);
        if (action.size() == 3) {
            if (auto expression = validate_expression(action.at(1).id); !expression) {
                return expression;
            }
        }
        if (list.size() != 2) {
            break;
        }
        list_id = list.at(1).id;
    }
    return {};
}

} // namespace frontend::ast
