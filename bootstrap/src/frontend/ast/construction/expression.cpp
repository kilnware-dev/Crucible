#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

std::vector<Expression::ID> ast_builder::build_state::build_arguments(syntax_node::ID list_id) {
    std::vector<Expression::ID> arguments;
    for (auto child : tree.children(list_id))
        arguments.push_back(build_expression(child.id));
    return arguments;
}

Expression::ID ast_builder::build_state::build_expression(syntax_node::ID node_id) {
    auto match = tree.children(node_id);
    const auto expression_rule = tree.get(node_id).kind;
    const auto materialize_call_arguments = [&](expr::Call& call, syntax_node::ID name) {
        if (tree.get(name).kind != syntax_kind::template_type) return;
        auto specialization = tree.children(name);
        call.explicit_template_list = true;
        if (specialization.size() == 3) return;
        auto args = template_arguments(specialization.at(2).id);
        if (!args) throw std::logic_error("validated explicit template arguments became invalid");
        for (auto& argument : *args)
            call.explicit_arguments.push_back(materialize_type(
                qualify_type(argument, active_type_scope, active_type_parameters), active_type_parameters));
    };
    const auto materialize_dependent_owner = [&](expr::Call& call, IdentifierTable::Symbol name, syntax_node::ID name_node) {
        const std::string spelling(sources.identifier_table().find(name));
        const auto qualifier_end = spelling.find("::");
        if (qualifier_end == std::string::npos) return;
        const auto member_end = spelling.find("::", qualifier_end + 2);
        if (member_end != std::string::npos && spelling.find("::", member_end + 2) != std::string::npos) return;
        const auto qualifier = sources.identifier_table().intern(spelling.substr(0, qualifier_end));
        if (!is_type_parameter(qualifier, active_type_parameters)) return;
        planned_type owner{};
        owner.kind = Token::Kind::identifier;
        owner.name = qualifier;
        if (member_end != std::string::npos)
            owner.member_type = sources.identifier_table().intern(spelling.substr(qualifier_end + 2, member_end - qualifier_end - 2));
        const auto& qualifier_token = tokens[tree.position(tree.get(name_node).begin).token_index];
        owner.span = SourceSpan{qualifier_token.offset, qualifier_token.length, source_id};
        call.type_owner = materialize_type(owner, active_type_parameters);
        call.source_name = sources.identifier_table().intern(spelling.substr(
            (member_end == std::string::npos ? qualifier_end : member_end) + 2));
        call.unqualified_name = {};
        call.lookup_scope.clear();
    };
    if (expression_rule == syntax_kind::literal_invocation) {
        const auto token = [&](usize i) { return tokens[tree.position(match.at(i).begin()).token_index].text; };
        return context.expressions.emplace<expr::LiteralInvocation>(span_of(node_id), expr::LiteralInvocation{token(0), token(1)});
    }
    if (expression_rule == syntax_kind::meta_intrinsic) {
        return context.expressions.emplace<expr::MetaIntrinsic>(span_of(node_id),
            expr::MetaIntrinsic{match.front().value.terminal, build_arguments(match.at(2).id)});
    }
    if (expression_rule == syntax_kind::associated_block) {
        auto operand = build_expression(match.at(0).id);
        auto body = plan_block(match.at(1).id);
        if (!body) throw std::logic_error("validated associated block became invalid");
        auto statement = build_block(span_of(match.at(1).id), *body);
        return context.expressions.emplace<expr::AssociatedBlock>(span_of(node_id),
            expr::AssociatedBlock{operand, statement});
    }
    if (expression_rule == syntax_kind::lambda_expression) {
        expr::Lambda lambda {};
        for (auto item : tree.children(match.at(1).id)) {
            const auto children = tree.children(item.id);
            expr::Lambda::Capture capture {};
            capture.span = span_of(item.id);
            usize n = 0;
            if (n < children.size()) {
                const auto marker = children.at(n).value.terminal;
                if (marker == Token::Kind::punc_ampersand) {
                    capture.kind = expr::Lambda::CaptureKind::Reference;
                    ++n;
                } else if (marker == Token::Kind::punc_dollar) {
                    capture.kind = expr::Lambda::CaptureKind::Relocate;
                    ++n;
                } else if (marker == Token::Kind::punc_equal) ++n;
            }
            if (n < children.size()) {
                capture.name = tokens[tree.position(children.at(n++).begin()).token_index].text;
                if (n < children.size()) {
                    capture.kind = expr::Lambda::CaptureKind::Initialize;
                    capture.initializer = build_expression(children.at(n + 1).id);
                }
            }
            lambda.captures.push_back(capture);
        }
        const auto saved_parameters = active_type_parameters;
        std::vector<planned_template_parameter> lambda_template_parameters;
        const auto templ = tree.children(match.at(3).id);
        if (!templ.empty()) {
            auto parsed = parse_template_parameters(templ.front().id);
            if (!parsed) throw std::logic_error("validated lambda template became invalid");
            lambda_template_parameters = *parsed;
            active_type_parameters.insert(active_type_parameters.end(), parsed->begin(), parsed->end());
            lambda.template_parameters = materialize_template_parameters(*parsed, active_type_parameters);
        }
        for (auto item : tree.children(match.at(5).id)) {
            auto parameter = tree.children(item.id);
            expr::Lambda::Parameter param {};
            param.span = span_of(item.id);
            param.name = tokens[tree.position(parameter.at(1).begin()).token_index].text;
            auto type = token_type(parameter.front().id);
            if (!type) throw std::logic_error("validated lambda parameter has an invalid type");
            param.type = materialize_type(qualify_type(*type, active_type_scope, active_type_parameters), active_type_parameters);
            lambda.parameters.push_back(param);
        }
        const auto returned = tree.children(match.at(7).id);
        if (!returned.empty()) {
            lambda.deduce_result = returned.at(1).value.terminal == Token::Kind::kw_var;
            if (!lambda.deduce_result) {
                auto type = token_type(returned.at(1).id);
                if (!type) throw std::logic_error("validated lambda result has an invalid type");
                lambda.result = materialize_type(qualify_type(*type, active_type_scope, active_type_parameters), active_type_parameters);
            }
        }
        auto body = plan_block(match.back().id);
        if (!body) throw std::logic_error("validated lambda body became invalid");
        const auto prior_names = attribute_runtime_names.size();
        if (!tree.attributes.empty()) {
            for (const auto& capture : lambda.captures)
                if (capture.name) attribute_runtime_names.push_back(capture.name);
            for (const auto& parameter : lambda.parameters)
                attribute_runtime_names.push_back(parameter.name);
        }
        lambda.body = build_block(span_of(match.back().id), *body);
        attribute_runtime_names.resize(prior_names);
        const auto expression = context.expressions.emplace<expr::Lambda>(span_of(node_id), std::move(lambda));
        const auto entity = EntitySite{.kind = EntitySite::Kind::Lambda, .span = span_of(node_id), .expression = expression};
        const auto& stored = context.expressions.get<expr::Lambda>(expression);
        const auto parameters = stored.template_parameters;
        attach_attributes(entity, attribute_scope(), parameters);
        attach_template_attributes(entity, lambda_template_parameters, 0, attribute_scope(), parameters);
        // Reacquire the stored AST value after every attachment: expressions
        // may allocate more lambda AST nodes during materialization.
        const auto capture_count = context.expressions.get<expr::Lambda>(expression).captures.size();
        for (usize i = 0; i < capture_count; ++i) {
            const auto capture = context.expressions.get<expr::Lambda>(expression).captures[i];
            attach_attributes(EntitySite{.kind = EntitySite::Kind::LambdaCapture, .index = i,
                .name = capture.name, .span = capture.span, .expression = expression}, attribute_scope(), parameters);
        }
        const auto parameter_count = context.expressions.get<expr::Lambda>(expression).parameters.size();
        for (usize i = 0; i < parameter_count; ++i) {
            const auto parameter = context.expressions.get<expr::Lambda>(expression).parameters[i];
            attach_attributes(EntitySite{.kind = EntitySite::Kind::Parameter, .index = i,
                .name = parameter.name, .span = parameter.span, .expression = expression}, attribute_scope(), parameters);
        }
        active_type_parameters = saved_parameters;
        return expression;
    }
    if (expression_rule == syntax_kind::mutable_call) {
        auto call = context.expressions.get<expr::Call>(build_expression(match.at(1).id));
        call.mutable_receiver = true;
        return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
    }
    if (expression_rule == syntax_kind::binary_expression) {
        const Expression::ID left = build_expression(match.at(0).id);
        const Expression::ID right = build_expression(match.at(2).id);
        const auto operation = tree.get(match.at(1).id).terminal;
        return context.expressions.emplace<expr::Binary>(span_of(node_id), expr::Binary{left, right, operation});
    }
    if (expression_rule == syntax_kind::this_expression) {
        return context.expressions.emplace<expr::Reference>(span_of(node_id),
            expr::Reference{sources.identifier_table().intern("this")});
    }
    if (expression_rule == syntax_kind::new_expression) {
        auto constructed_type = token_type(match.at(1).id);
        if (!constructed_type) {
            throw std::logic_error("validated construction has invalid type syntax");
        }

        auto arguments = build_arguments(match.at(3).id);
        const Type::ID type = materialize_type(qualify_type(*constructed_type, active_type_scope, active_type_parameters), active_type_parameters);
        const Expression::ID storage = build_expression(match.at(7).id);
        return context.expressions.emplace<expr::New>(span_of(node_id),
            expr::New{type, std::move(arguments), storage});
    }
    if (expression_rule == syntax_kind::countof_expression) {
        const auto name = tokens[tree.position(match.at(2).begin()).token_index].text;
        return context.expressions.emplace<expr::CountOf>(span_of(node_id), expr::CountOf{meta_type_name(name)});
    }
    if (expression_rule == syntax_kind::type_query_expression) {
        const auto head = match.front().value.terminal;
        auto operand = token_type(match.at(2).id);
        if (!operand) {
            throw std::logic_error("validated type query has invalid type syntax");
        }

        const Type::ID operand_type = materialize_type(qualify_type(*operand, active_type_scope, active_type_parameters), active_type_parameters);
        if (head == Token::Kind::kw_sizeof) {
            return context.expressions.emplace<expr::SizeOf>(span_of(node_id), expr::SizeOf{operand_type});
        }
        return context.expressions.emplace<expr::AlignOf>(span_of(node_id), expr::AlignOf{operand_type});
    }

    if (expression_rule == syntax_kind::phase_call) {
        const auto operand = build_expression(match.at(1).id);
        auto call = context.expressions.get<expr::Call>(operand);
        call.execution_phase = match.front().value.terminal;
        return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
    }
    if (expression_rule == syntax_kind::parenthesized_expression) {
        return build_expression(match.at(1).id);
    }

    if (expression_rule == syntax_kind::cast_expression) {
        auto target = token_type(match.at(1).id);
        if (!target) {
            throw std::logic_error("validated cast has invalid target type syntax");
        }

        const Type::ID target_type = materialize_type(qualify_type(*target, active_type_scope, active_type_parameters), active_type_parameters);
        const Expression::ID operand = build_expression(match.at(3).id);
        return context.expressions.emplace<expr::Conversion>(span_of(node_id),
            expr::Conversion{target_type, operand, expr::ConversionKind::Explicit});
    }

    if (expression_rule == syntax_kind::argument_pack_expansion) {
        const auto operand = build_expression(match.at(0).id);
        return context.expressions.emplace<expr::Unary>(span_of(node_id), expr::Unary{Token::Kind::punc_ellipsis, operand});
    }
    if (expression_rule == syntax_kind::postfix_expression) {
        auto operand = build_expression(match.at(0).id);
        return context.expressions.emplace<expr::Unary>(span_of(node_id),
            expr::Unary {match.at(1).value.terminal, operand, true});
    }
    if (expression_rule == syntax_kind::prefix_expression || expression_rule == syntax_kind::marked_argument) {
        const usize operation_index = tree.position(match.at(0).begin()).token_index;
        const Expression::ID operand = build_expression(match.at(1).id);
        return context.expressions.emplace<expr::Unary>(span_of(node_id),
            expr::Unary{tokens[operation_index].kind, operand});
    }
    if (expression_rule == syntax_kind::result_dispatch) {
        const Expression::ID operand = build_expression(match.at(0).id);
        if (match.size() == 3 || (match.size() == 5 &&
            tokens[tree.position(match.at(2).begin()).token_index].kind == Token::Kind::punc_lparen)) {
            auto target = token_type(match.at(match.size() == 3 ? 2 : 3).id);
            if (!target) {
                throw std::logic_error("validated result dispatch has an invalid target type");
            }
            target = qualify_type(*target, active_type_scope, active_type_parameters);
            return context.expressions.emplace<expr::ResultDispatch>(span_of(node_id),
                expr::ResultDispatch{expr::ResultDispatch::Alternative, operand,
                    materialize_type(*target, active_type_parameters), {}});
        }

        auto dispatch = build_dispatch_branches(match.at(match.size() == 8 ? 6 : 3).id, operand);
        if (match.size() == 8) {
            auto target = token_type(match.at(3).id);
            if (!target) throw std::logic_error("validated dispatch has an invalid result type");
            dispatch.target = materialize_type(qualify_type(*target, active_type_scope, active_type_parameters), active_type_parameters);
        }
        return context.expressions.emplace<expr::ResultDispatch>(span_of(node_id), std::move(dispatch));
    }
    if (expression_rule == syntax_kind::integer) {
        const auto token = tokens[tree.position(match.at(0).begin()).token_index];
        if (token.kind == Token::Kind::character_literal) {
            auto spelling = sources.identifier_table().find(token.text);
            const auto delimiter = spelling.find('\'');
            auto digits = spelling.substr(delimiter + 1, spelling.size() - delimiter - 2);
            u64 value {};
            if (digits.front() != '\\') value = static_cast<unsigned char>(digits.front());
            else {
                digits.remove_prefix(1);
                switch (digits.front()) {
                case 'a': value = 7; break;
                case 'b': value = 8; break;
                case 'f': value = 12; break;
                case 'n': value = 10; break;
                case 'r': value = 13; break;
                case 't': value = 9; break;
                case 'v': value = 11; break;
                case '\'': case '"': case '\\': case '?': value = digits.front(); break;
                default:
                    const bool hex = digits.front() == 'x' || digits.front() == 'u' || digits.front() == 'U';
                    if (hex) digits.remove_prefix(1);
                    value = std::stoull(std::string(digits), nullptr, hex ? 16 : 8);
                }
            }
            const auto integer = context.expressions.emplace<expr::Integer>(span_of(node_id),
                expr::Integer {sources.identifier_table().intern(std::to_string(value))});
            return context.expressions.emplace<expr::Conversion>(span_of(node_id),
                expr::Conversion {context.types.builtin_id(Token::Kind::kw_char), integer, expr::ConversionKind::Explicit});
        }
        return context.expressions.emplace<expr::Integer>(span_of(node_id), expr::Integer {token.text});
    }
    if (expression_rule == syntax_kind::boolean_literal) {
        const usize token_index = tree.position(match.at(0).begin()).token_index;
        return context.expressions.emplace<expr::Boolean>(span_of(node_id),
            expr::Boolean{tokens[token_index].kind == Token::Kind::kw_true});
    }
    if (expression_rule == syntax_kind::null_literal) {
        return context.expressions.emplace<expr::Nullptr>(span_of(node_id), expr::Nullptr{});
    }
    if (expression_rule == syntax_kind::string_literal) {
        const usize token_index = tree.position(match.at(0).begin()).token_index;
        return context.expressions.emplace<expr::String>(span_of(node_id), expr::String{tokens[token_index].text});
    }
    if (expression_rule == syntax_kind::reference) {
        const auto name = local_type_name(qualified_symbol(node_id), span_of(node_id));
        mark_child(match.at(0), SK::variable);
        return context.expressions.emplace<expr::Reference>(span_of(node_id), expr::Reference{name});
    }
    if (expression_rule == syntax_kind::member_access) {
        Expression::ID object{};
        if (match.front().is_token() == false) {
            object = build_expression(match.front().id);
        } else {
            object = context.expressions.emplace<expr::Reference>(
                span_of(node_id), expr::Reference{sources.identifier_table().intern("this")});
        }
        const usize member_index = tree.position(match.back().begin()).token_index;
        Expression::ID name_expression{};
        IdentifierTable::Symbol name{};
        if (tree.get(match.back().id).kind == syntax_kind::identifier_splice) {
            name_expression = build_expression(tree.children(match.back().id).at(2).id);
        } else {
            mark_token(member_index, SK::property);
            name = tokens[member_index].text;
        }
        const Expression::ID member = context.expressions.emplace<expr::MemberAccess>(span_of(node_id),
            expr::MemberAccess{object, name, match.at(1).value.terminal == Token::Kind::punc_arrow, name_expression});
        return member;
    }
    if (expression_rule == syntax_kind::subscript_expression) {
        const Expression::ID object = build_expression(match.front().id);
        const Expression::ID index = build_expression(match.at(2).id);
        return context.expressions.emplace<expr::Subscript>(span_of(node_id), expr::Subscript{object, index});
    }
    if (expression_rule == syntax_kind::initializer_list) {
        return context.expressions.emplace<expr::InitializerList>(span_of(node_id),
            expr::InitializerList{build_arguments(match.at(1).id)});
    }
    if (expression_rule == syntax_kind::arguments) {
        return {};
    }
    if (expression_rule == syntax_kind::type_associated_call) {
        auto owner = token_type(match.front().id);
        if (!owner) throw std::logic_error("invalid type-associated function owner");
        expr::Call call{};
        call.type_owner = materialize_type(qualify_type(*owner, active_type_scope, active_type_parameters), active_type_parameters);
        call.source_name = tokens[tree.position(match.at(2).begin()).token_index].text;
        materialize_call_arguments(call, match.at(2).id);
        call.arguments = build_arguments(match.at(4).id);
        return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
    }
    if (expression_rule == syntax_kind::call) {
        if (match.size() == 6 || (tree.get(match.front().id).kind != syntax_kind::qualified_name &&
            tree.get(match.front().id).kind != syntax_kind::template_type)) {
            expr::Call call{};
            const bool parenthesized = match.size() == 6;
            call.callee_expression = build_expression(match.at(parenthesized ? 1 : 0).id);
            call.arguments = build_arguments(match.at(parenthesized ? 4 : 2).id);
            return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
        }
        auto arguments = build_arguments(match.at(2).id);
        if (tree.get(match.front().id).kind == syntax_kind::template_type) {
            auto specialization = tree.children(match.front().id);
            auto name = qualified_symbol(specialization.at(0).id);
            mark_child(specialization.at(0), SK::function);
            expr::Call call{qualify_symbol(name, active_namespace_prefix), {}, std::move(arguments), {}, false, {}, name};
            call.lookup_scope = active_namespace_prefix;
            materialize_call_arguments(call, match.front().id);
            materialize_dependent_owner(call, name, specialization.at(0).id);
            return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
        }
        IdentifierTable::Symbol call_name = local_type_name(qualified_symbol(match.at(0).id), span_of(node_id));
        mark_child(match.at(0), SK::function);
        for (const planned_template_parameter& parameter : active_type_parameters) {
            if (parameter.kind == TemplateParameterList::Parameter::Kind::Type && parameter.name == call_name) {
                return context.expressions.emplace<expr::Call>(span_of(node_id),
                    expr::Call{meta_type_name(call_name), {}, std::move(arguments)});
            }
        }
        expr::Call call{qualify_symbol(call_name, active_namespace_prefix), {},
                       std::move(arguments), {}, false, {}, call_name};
        call.lookup_scope = active_namespace_prefix;
        materialize_dependent_owner(call, call_name, match.at(0).id);
        return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
    }
    if (expression_rule == syntax_kind::member_call) {
        const auto& third = match.at(2);
        if (third.is_token() &&
            tokens[tree.position(third.begin()).token_index].kind == Token::Kind::punc_tilde) {
            const auto receiver = build_expression(match.front().id);
            const auto name_index = tree.position(match.at(3).begin()).token_index;
            mark_token(name_index, SK::class_name);
            const auto name = sources.identifier_table().intern("~" + std::string(sources.identifier_table().find(tokens[name_index].text)));
            return context.expressions.emplace<expr::Call>(span_of(node_id), expr::Call{name, {}, {}, receiver});
        }
        const bool mutable_call = match.size() == 7;
        const usize receiver_capture = mutable_call ? 1 : 0;
        const usize name_capture = mutable_call ? 3 : 2;
        const usize arguments_capture = mutable_call ? 5 : 4;
        const syntax_child& receiver_capture_value = match.at(receiver_capture);
        Expression::ID receiver{};
        if (receiver_capture_value.is_token() == false) {
            receiver = build_expression(receiver_capture_value.id);
        } else {
            receiver = context.expressions.emplace<expr::Reference>(span_of(node_id),
                expr::Reference{sources.identifier_table().intern("this")});
        }
        auto arguments = build_arguments(match.at(arguments_capture).id);
        const auto name_node = match.at(name_capture).id;
        const usize name_index = tree.position(match.at(name_capture).begin()).token_index;
        mark_token(name_index, SK::method);
        auto name = tokens[name_index].text;
        if (tree.get(name_node).kind == syntax_kind::operator_name) {
            const auto operation = tree.children(name_node).at(1).value.terminal;
            name = sources.identifier_table().intern(operation == Token::Kind::punc_plusplus ? "operator++" : "operator--");
        }
        expr::Call call{name, {}, std::move(arguments), receiver, mutable_call};
        materialize_call_arguments(call, match.at(name_capture).id);
        call.indirect_receiver = match.at(receiver_capture + 1).value.terminal == Token::Kind::punc_arrow;
        return context.expressions.emplace<expr::Call>(span_of(node_id), std::move(call));
    }
    throw std::logic_error("unsupported expression passed AST validation");
}

expr::ResultDispatch ast_builder::build_state::build_dispatch_branches(syntax_node::ID list_id, Expression::ID operand) {
    expr::ResultDispatch dispatch{};
    dispatch.kind = expr::ResultDispatch::Branches;
    dispatch.operand = operand;
    for (;;) {
        auto list = tree.children(list_id);

        syntax_node::ID branch_node = list.at(0).id;
        auto branch = tree.children(branch_node);
        const auto first = branch.front().value.terminal;
        const bool is_default = first != Token::Kind::kw_case;
        const bool channel_default = first == Token::Kind::kw_return || first == Token::Kind::kw_raise;
        const bool binds_name = branch.size() == (is_default && !channel_default ? 4 : 5);
        const auto sequence_id = branch.back().id;
        auto sequence = tree.children(sequence_id);
        auto tail = tree.children(sequence.at(1).id);
        auto statement = tree.children(sequence.front().id);
        expr::ResultDispatch::Branch result_branch{};
        if (channel_default)
            result_branch.channel = first == Token::Kind::kw_return ? expr::ResultDispatch::Branch::Channel::Ordinary :
                expr::ResultDispatch::Branch::Channel::Raised;
        if (!is_default) {
            auto branch_type = token_type(branch.at(1).id);
            if (!branch_type) throw std::logic_error("validated result dispatch branch has an invalid type");
            result_branch.type = materialize_type(qualify_type(*branch_type, active_type_scope, active_type_parameters), active_type_parameters);
        }
        result_branch.span = span_of(branch_node);
        if (binds_name) {
            const usize name_index = tree.position(branch.at(is_default && !channel_default ? 1 : 2).begin()).token_index;
            mark_token(name_index, SK::variable, true);
            result_branch.name = tokens[name_index].text;
        }
        const auto previous_names = attribute_runtime_names.size();
        if (result_branch.name && !tree.attributes.empty())
            attribute_runtime_names.push_back(result_branch.name);
        const syntax_node::ID statement_node = statement.front().id;
        const auto statement_rule = tree.get(statement_node).kind;
        auto action = tree.children(statement_node);
        if (!tail.empty() || (statement_rule != syntax_kind::raise_statement &&
            statement_rule != syntax_kind::yield_statement && statement_rule != syntax_kind::return_statement)) {
            auto block = plan_sequence(sequence_id);
            if (!block) throw std::logic_error("validated dispatch statements became invalid");
            result_branch.action = expr::ResultDispatch::Compound;
            result_branch.statement = build_block(span_of(sequence_id), *block);
        } else if (statement_rule == syntax_kind::yield_statement) {
            result_branch.action = expr::ResultDispatch::Yield;
            if (action.size() == 3) {
                result_branch.expression = build_expression(action.at(1).id);
            }
        } else if (statement_rule == syntax_kind::raise_statement) {
            result_branch.action = expr::ResultDispatch::Raise;
            result_branch.expression = build_expression(action.at(1).id);
        } else if (statement_rule == syntax_kind::return_statement) {
            result_branch.action = expr::ResultDispatch::Return;
            if (action.size() == 3) result_branch.expression = build_expression(action.at(1).id);
        } else {
            throw std::logic_error("result dispatch branch must yield, raise or return");
        }
        attribute_runtime_names.resize(previous_names);
        dispatch.branches.push_back(std::move(result_branch));

        if (list.size() != 2) {
            break;
        }
        list_id = list.at(1).id;
    }
    return dispatch;
}

} // namespace frontend::ast
