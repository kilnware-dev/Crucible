#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

// A dynamic declaration is precisely a default-initialized variable of pointer
// to function type. It deliberately adds no foreign function or native symbol.
core::Result<planned_statement> ast_builder::build_state::plan_dynamic(syntax_node::ID item, std::string abi) {
    auto parsed = tree.children(item);
    const bool foreign = parsed.size() == 10;
    const usize shift = foreign ? 2 : 0;
    if (foreign) {
        auto explicit_abi = std::string(sources.identifier_table().find(tokens[tree.position(parsed.at(1).begin()).token_index].text));
        abi = std::move(explicit_abi);
    }
    if (!abi.empty() && abi != "\"C\"" && abi != "\"system\"") return unsupported(item, "unknown function ABI");
    planned_statement result{};
    result.kind = planned_statement::Kind::Variable;
    result.type = Token::Kind::identifier;
    result.span = span_of(item);
    result.syntax = item;
    result.name = tokens[tree.position(parsed.at(2 + shift).begin()).token_index].text;
    mark_child(parsed.at(2 + shift), SK::variable, true);
    auto& type = result.declared_type;
    type.function_type = true;
    type.function_abi = std::move(abi);
    type.pointer_depth = 1;
    type.span = result.span;
    auto returned = tree.children(parsed.at(6 + shift).id);
    if (returned.empty()) {
        planned_type nothing{};
        nothing.kind = Token::Kind::kw_void; nothing.span = result.span;
        type.template_arguments.push_back(nothing);
    } else {
        auto return_type = token_type(returned.at(1).id);
        if (!return_type) return std::unexpected(return_type.error());
        type.template_arguments.push_back(std::move(*return_type));
    }
    for (auto child : tree.children(parsed.at(4 + shift).id)) {
        auto parameter = tree.children(child.id);
        if (parameter.front().is_token())
            return unsupported(child.id, "dynamic function cannot declare a receiver");
        auto param_type = token_type(parameter.front().id);
        if (!param_type) return std::unexpected(param_type.error());
        type.template_arguments.push_back(std::move(*param_type));
        if (parameter.size() == 2) mark_child(parameter.at(1), SK::parameter, true);
    }
    return result;
}

core::Result<planned_statement> ast_builder::build_state::plan_variable(syntax_node::ID item) {
    planned_statement planned{};
    planned.span = span_of(item);
    planned.syntax = item;
    auto variable = tree.children(item);
    planned.kind = planned_statement::Kind::Variable;
    const auto count = variable.size() - (variable.back().value.terminal == Token::Kind::punc_semicolon ? 1 : 0);
    if (variable.at(0).is_token()) {
        planned.readonly_inferred = variable.front().value.terminal == Token::Kind::kw_const;
        const usize shift = planned.readonly_inferred ? 1 : 0;
        planned.name = tokens[tree.position(variable.at(1 + shift).begin()).token_index].text;
        mark_child(variable.at(1 + shift), SK::variable, true);
        if (auto valid = validate_expression(variable.at(3 + shift).id); !valid) {
            return std::unexpected(valid.error());
        }
        planned.expression = variable.at(3 + shift).id;
    } else {
        auto parsed_type = token_type(variable.at(0).id);
        if (!parsed_type) {
            return std::unexpected(parsed_type.error());
        }
        planned.type = Token::Kind::identifier;
        planned.declared_type = *parsed_type;
        planned.name = tokens[tree.position(variable.at(1).begin()).token_index].text;
        mark_child(variable.at(1), SK::variable, true);
        if (count == 6 && variable.at(3).value.terminal == Token::Kind::punc_lbrace) {
            if (std::none_of(planned.declared_type.suffixes.begin(), planned.declared_type.suffixes.end(),
                    [](const auto& suffix) { return suffix.first == Token::Kind::punc_lbracket; }))
                return unsupported(item, "braced initialization is currently supported for arrays");
            planned.has_constructor_initializer = true;
            for (auto child : tree.children(variable.at(4).id)) {
                if (auto valid = validate_expression(child.id); !valid) return std::unexpected(valid.error());
                planned.arguments.push_back(child.id);
            }
        } else if (count == 5 || count == 9) {
            planned.has_constructor_initializer = true;
            if (count == 9) {
                planned.constructor_dispatch = variable.at(7).id;
                if (auto valid = validate_dispatch_branches(planned.constructor_dispatch); !valid)
                    return std::unexpected(valid.error());
            }
            for (auto child : tree.children(variable.at(3).id)) {
                if (auto valid = validate_expression(child.id); !valid) return std::unexpected(valid.error());
                planned.arguments.push_back(child.id);
            }
        } else if (count >= 4) {
            if (auto valid = validate_expression(variable.at(3).id); !valid) {
                return std::unexpected(valid.error());
            }
            planned.expression = variable.at(3).id;
        }
    }
    return planned;
}

core::Result<std::vector<planned_statement>> ast_builder::build_state::plan_block(syntax_node::ID block_id) {
    if (tree.get(block_id).kind != syntax_kind::block)
        return unsupported(block_id, "expected a compound statement");
    auto block = tree.children(block_id);
    return plan_sequence(block.at(1).id);
}

core::Result<std::vector<planned_statement>> ast_builder::build_state::plan_sequence(syntax_node::ID sequence_id, bool single_statement) {
    std::vector<planned_statement> result;
    const auto scope = span_of(sequence_id);
    const auto plan_controlled_statement = [&](syntax_node::ID body_node)
        -> core::Result<std::vector<planned_statement>> {
        const auto body = tree.children(body_node);
        if (tree.get(body.front().id).kind == syntax_kind::block)
            return plan_block(body.front().id);
        // Both a compound body and one controlled statement are materialized
        // as a block, giving body-local declarations their own lifetime scope.
        return plan_sequence(body_node, true);
    };
    while (sequence_id) {
        auto sequence = tree.children(sequence_id);
        if (sequence.empty()) {
            break;
        }
        const auto element = single_statement ? sequence_id : sequence.at(0).id;
        const auto next = single_statement ? syntax_node::ID{} : sequence.at(1).id;
        if (tree.get(element).kind == syntax_kind::switch_label) {
            auto label = tree.children(element);
            planned_statement planned{};
            planned.kind = planned_statement::Kind::SwitchLabel;
            planned.span = span_of(element);
            if (label.size() == 3) {
                const auto& operand = label.at(1);
                if (operand.is_token()) {
                    const auto spelling = sources.identifier_table().find(tokens[tree.position(operand.begin()).token_index].text);
                    auto digits = spelling.substr(spelling.find('\'') + 1);
                    digits.remove_suffix(1);
                    u64 value{};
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
                            try {
                                const bool hex = digits.front() == 'x' || digits.front() == 'u' || digits.front() == 'U';
                                if (hex) digits.remove_prefix(1);
                                value = std::stoull(std::string(digits), nullptr, hex ? 16 : 8);
                            } catch (const std::exception&) { return unsupported(element, "character case constant out of range"); }
                        }
                    }
                    planned.name = sources.identifier_table().intern(std::to_string(value));
                } else {
                    planned.expression = operand.id;
                    if (auto valid = validate_expression(planned.expression); !valid) return std::unexpected(valid.error());
                }
            }
            result.push_back(std::move(planned));
            sequence_id = next;
            continue;
        }
        auto statement = tree.children(element);
        const bool storage_modifier = statement.front().is_token();
        const bool thread_local_storage = storage_modifier &&
            statement.front().value.terminal == Token::Kind::kw_thread_local;
        const bool shared = storage_modifier && (!thread_local_storage ||
            (statement.size() > 2 && statement.at(1).is_token() &&
             statement.at(1).value.terminal == Token::Kind::kw_shared));
        if (thread_local_storage && !shared)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(element), "block thread_local requires shared"});
        const syntax_node::ID item = statement.at(thread_local_storage && shared ? 2 : storage_modifier ? 1 : 0).id;
        const auto item_rule = tree.get(item).kind;
        planned_statement planned{};
        std::optional<planned_statement> condition_variable;
        const auto plan_condition = [&](syntax_node::ID condition) -> core::Result<void> {
            if (tree.get(condition).kind == syntax_kind::condition_declaration) {
                auto declaration = tree.children(condition);
                auto variable = plan_variable(declaration.front().id);
                if (!variable) return std::unexpected(variable.error());
                condition_variable = std::move(*variable);
                if (declaration.size() == 1) {
                    planned.name = condition_variable->name;
                    planned.syntax = tree.children(condition_variable->syntax).at(condition_variable->readonly_inferred ? 2 : 1).id;
                } else planned.condition = declaration.at(2).id;
            } else planned.condition = condition;
            if (planned.condition) return validate_expression(planned.condition);
            return {};
        };
        planned.span = span_of(item);
        planned.syntax = item;
        if (item_rule == syntax_kind::class_declaration || item_rule == syntax_kind::scoped_enum ||
            item_rule == syntax_kind::type_alias) {
            // Local nominal declarations currently have a single hoisted AST
            // identity. They cannot be reused across multiple expansions.
            if (planning_meta_iterations) {
                planned.kind = planned_statement::Kind::MetaLocalType;
                result.push_back(std::move(planned));
                sequence_id = next;
                continue;
            }
            const auto parts = tree.children(item);
            const auto site = span_of(item);
            const auto name_index = item_rule == syntax_kind::scoped_enum && parts.at(1).value.terminal == Token::Kind::kw_class ? 2 : 1;
            const auto name = parts.at(name_index).is_token() ?
                tokens[tree.position(parts.at(name_index).begin()).token_index].text : qualified_symbol(parts.at(name_index).id);
            if (std::none_of(local_types.begin(), local_types.end(), [&](const auto& local) {
                return local.declaration.file == site.file && local.declaration.offset == site.offset;
            })) {
                const auto prefix = "$local." + std::to_string(scope.file.index()) + "." + std::to_string(scope.offset) + "::";
                const auto qualified = qualify_symbol(name, prefix);
                if (std::any_of(local_types.begin(), local_types.end(), [&](const auto& local) {
                    return local.qualified == qualified && local.scope.file == scope.file;
                })) return std::unexpected(core::Error {core::ErrorCode::SemanticError, site, "duplicate local type declaration"});
                local_types.push_back({name, qualified, site, scope});
                core::Result<void> parsed;
                if (item_rule == syntax_kind::class_declaration) parsed = parse_class(item, prefix, false, scope);
                else if (item_rule == syntax_kind::scoped_enum) parsed = parse_enum(item, prefix, false, scope);
                else parsed = parse_alias(item, prefix, false, {}, scope);
                if (!parsed) return std::unexpected(parsed.error());
            }
            sequence_id = next;
            continue;
        } else if (item_rule == syntax_kind::return_statement || item_rule == syntax_kind::raise_statement ||
            item_rule == syntax_kind::yield_statement) {
            auto returned = tree.children(item);
            planned.kind = item_rule == syntax_kind::yield_statement ? planned_statement::Kind::Yield :
                item_rule == syntax_kind::raise_statement ? planned_statement::Kind::Raise : planned_statement::Kind::Return;
            if (returned.size() == 3) {
                if (auto valid = validate_expression(returned.at(1).id); !valid) {
                    return std::unexpected(valid.error());
                }
                planned.expression = returned.at(1).id;
            }
        } else if (item_rule == syntax_kind::discard_statement) {
            auto discarded = tree.children(item);
            planned.kind = planned_statement::Kind::Discard;
            planned.abandon = tokens[tree.position(discarded.front().begin()).token_index].kind == Token::Kind::kw_abandon;
            planned.expression = discarded.at(1).id;
            if (planned.expression) if (auto valid = validate_expression(planned.expression); !valid) {
                return std::unexpected(valid.error());
            }
        } else if (item_rule == syntax_kind::break_statement) {
            planned.kind = planned_statement::Kind::Break;
            planned.abandon = tree.children(item).front().value.terminal == Token::Kind::kw_fallthrough;
        } else if (item_rule == syntax_kind::continue_statement) {
            planned.kind = planned_statement::Kind::Continue;
        } else if (item_rule == syntax_kind::switch_statement) {
            auto selection = tree.children(item);
            planned.kind = planned_statement::Kind::Switch;
            planned.condition = selection.at(2).id;
            if (auto valid = validate_expression(planned.condition); !valid) return std::unexpected(valid.error());
            auto body = plan_sequence(selection.at(5).id);
            if (!body) return std::unexpected(body.error());
            planned.children = std::move(*body);
        } else if (item_rule == syntax_kind::meta_iteration) {
            const auto loop = tree.children(item);
            planned.kind = planned_statement::Kind::MetaIteration;
            planned.name = tokens[tree.position(loop.at(4).begin()).token_index].text;
            planned.iteration_pack = tokens[tree.position(loop.at(6).begin()).token_index].text;
            mark_child(loop.at(4), SK::type_parameter, true);
            mark_child(loop.at(6), SK::type_parameter);
            planned_template_parameter parameter{};
            parameter.name = planned.name;
            parameter.span = planned.span;
            active_type_parameters.push_back(parameter);
            ++planning_meta_iterations;
            auto body = plan_block(loop.at(8).id);
            --planning_meta_iterations;
            active_type_parameters.pop_back();
            if (!body) return std::unexpected(body.error());
            planned.children = std::move(*body);
        } else if (item_rule == syntax_kind::while_statement) {
            auto loop = tree.children(item);
            planned.kind = planned_statement::Kind::While;
            planned.abandon = loop.front().value.terminal == Token::Kind::kw_do;
            if (auto valid = plan_condition(loop.at(planned.abandon ? 4 : 2).id); !valid)
                return std::unexpected(valid.error());
            auto body = plan_controlled_statement(loop.at(planned.abandon ? 1 : 4).id);
            if (!body) {
                return std::unexpected(body.error());
            }
            planned.children = std::move(*body);
        } else if (item_rule == syntax_kind::block) {
            planned.kind = planned_statement::Kind::Block;
            auto nested = plan_block(item);
            if (!nested) {
                return std::unexpected(nested.error());
            }
            planned.children = std::move(*nested);
        } else if (item_rule == syntax_kind::conditional_statement) {
            auto conditional = tree.children(item);
            planned.kind = planned_statement::Kind::Conditional;
            if (auto valid = plan_condition(conditional.at(2).id); !valid)
                return std::unexpected(valid.error());

            auto then_branch = plan_controlled_statement(conditional.at(4).id);
            if (!then_branch) {
                return std::unexpected(then_branch.error());
            }
            planned.children = std::move(*then_branch);

            auto else_clause = tree.children(conditional.at(5).id);
            if (!else_clause.empty()) {
                auto else_branch = plan_controlled_statement(else_clause.at(1).id);
                if (!else_branch) {
                    return std::unexpected(else_branch.error());
                }
                planned.alternate_children = std::move(*else_branch);
            }
        } else if (item_rule == syntax_kind::for_statement) {
            auto loop = tree.children(item);
            auto initializer = tree.children(loop.at(2).id);
            planned.kind = planned_statement::Kind::For;
            planned.for_initializer_span = span_of(loop.at(2).id);
            if (initializer.size() == 1) {
                planned.expression = initializer.at(0).id;
            } else if (!initializer.empty()) {
                auto loop_type = token_type(initializer.at(0).id);
                if (!loop_type) return std::unexpected(loop_type.error());
                planned.declared_type = *loop_type;
                planned.name = tokens[tree.position(initializer.at(1).begin()).token_index].text;
                mark_child(initializer.at(1), SK::variable, true);
                planned.expression = initializer.at(3).id;
            }
            planned.condition = tree.get(loop.at(4).id).kind == syntax_kind::for_initializer ? syntax_node::ID{} : loop.at(4).id;
            planned.increment = tree.get(loop.at(6).id).kind == syntax_kind::for_initializer ? syntax_node::ID{} : loop.at(6).id;
            if (planned.expression) if (auto valid = validate_expression(planned.expression); !valid) {
                return std::unexpected(valid.error());
            }
            if (planned.condition) if (auto valid = validate_expression(planned.condition); !valid) {
                return std::unexpected(valid.error());
            }
            if (planned.increment) if (auto valid = validate_expression(planned.increment); !valid) {
                return std::unexpected(valid.error());
            }
            auto body = plan_controlled_statement(loop.at(8).id);
            if (!body) {
                return std::unexpected(body.error());
            }
            planned.children = std::move(*body);
        } else if (item_rule == syntax_kind::expression_statement) {
            auto expression_statement = tree.children(item);
            if (expression_statement.size() == 1 && expression_statement.at(0).is_token()) {
                planned.kind = planned_statement::Kind::Block;
            } else {
                planned.kind = planned_statement::Kind::Expression;
                planned.expression = expression_statement.at(0).id;
                if (auto valid = validate_expression(planned.expression); !valid) {
                    return std::unexpected(valid.error());
                }
            }
        } else if (item_rule == syntax_kind::variable) {
            auto variable = plan_variable(item);
            if (!variable) return std::unexpected(variable.error());
            planned = std::move(*variable);
            planned.shared = shared;
            planned.thread_local_storage = thread_local_storage;
        } else {
            return unsupported(item, "statement is not supported yet");
        }
        if (condition_variable) {
            // A declaration condition is one ordinary enclosing block.
            // Lifetime lowering naturally handles scope exit, break,
            // continue, return and failure without recreating the variable.
            planned_statement scope{};
            scope.kind = planned_statement::Kind::Block;
            scope.span = planned.span;
            scope.children.push_back(std::move(*condition_variable));
            scope.children.push_back(std::move(planned));
            result.push_back(std::move(scope));
        } else result.push_back(std::move(planned));
        sequence_id = next;
    }
    return result;
}

Statement::ID ast_builder::build_state::build_block(SourceSpan block_span, const std::vector<planned_statement>& children) {
    std::vector<Statement::ID> statements;
    const auto initial_runtime_count = attribute_runtime_names.size();
    for (const planned_statement& statement : children) {
        if (statement.kind == planned_statement::Kind::Return || statement.kind == planned_statement::Kind::Raise ||
            statement.kind == planned_statement::Kind::Yield) {
            const Expression::ID expression = statement.expression ? build_expression(statement.expression) : Expression::ID{};
            statements.push_back(context.statements.emplace<stmt::Return>(statement.span, stmt::Return {expression, statement.kind == planned_statement::Kind::Raise, statement.kind == planned_statement::Kind::Yield}));
        } else if (statement.kind == planned_statement::Kind::Block) {
            statements.push_back(build_block(statement.span, statement.children));
        } else if (statement.kind == planned_statement::Kind::Expression) {
            const Expression::ID expression = build_expression(statement.expression);
            statements.push_back(context.statements.emplace<stmt::Expression>(statement.span, stmt::Expression{expression}));
        } else if (statement.kind == planned_statement::Kind::Conditional) {
            const Expression::ID condition = statement.condition ? build_expression(statement.condition) :
                context.expressions.emplace<expr::Reference>(span_of(statement.syntax), expr::Reference{statement.name});
            const Statement::ID then_branch = build_block(statement.span, statement.children);
            const Statement::ID else_branch = statement.alternate_children.empty()
                ? Statement::ID{}
                : build_block(statement.span, statement.alternate_children);
            statements.push_back(context.statements.emplace<stmt::Conditional>(statement.span,
                stmt::Conditional{condition, then_branch, else_branch}));
        } else if (statement.kind == planned_statement::Kind::MetaLocalType) {
            statements.push_back(context.statements.emplace<stmt::MetaLocalType>(statement.span, stmt::MetaLocalType{}));
        } else if (statement.kind == planned_statement::Kind::MetaIteration) {
            const auto pack = meta_type_name(statement.iteration_pack);
            const auto binding = sources.identifier_table().intern("$meta." +
                std::to_string(statement.span.file.index()) + "." + std::to_string(statement.span.offset));
            planned_template_parameter parameter{};
            parameter.name = statement.name;
            parameter.span = statement.span;
            active_type_parameters.push_back(parameter);
            meta_type_bindings.emplace_back(statement.name, binding);
            const auto body = build_block(statement.span, statement.children);
            meta_type_bindings.pop_back();
            active_type_parameters.pop_back();
            statements.push_back(context.statements.emplace<stmt::MetaIteration>(statement.span,
                stmt::MetaIteration{binding, pack, body}));
        } else if (statement.kind == planned_statement::Kind::For) {
            const Type::ID variable_type = statement.name
                ? materialize_type(qualify_type(statement.declared_type, active_type_scope, active_type_parameters), active_type_parameters) : Type::ID{};
            const Expression::ID initializer = statement.expression ? build_expression(statement.expression) : Expression::ID{};
            // The initializer's declared name is visible throughout the
            // condition, increment and body, but not its own initializer or
            // leading attribute, and it does not outlive the for statement.
            const auto loop_runtime_count = attribute_runtime_names.size();
            if (statement.name && !tree.attributes.empty()) attribute_runtime_names.push_back(statement.name);
            const Expression::ID condition = statement.condition ? build_expression(statement.condition) : Expression::ID{};
            const Expression::ID increment = statement.increment ? build_expression(statement.increment) : Expression::ID{};
            const Statement::ID body = build_block(statement.span, statement.children);
            auto loop = context.statements.emplace<stmt::For>(statement.span,
                stmt::For{variable_type, statement.name, initializer, condition, increment, body});
            attribute_runtime_names.resize(loop_runtime_count);
            if (statement.name) attach_attributes(EntitySite{.kind = EntitySite::Kind::ForVariable,
                .name = statement.name, .span = statement.for_initializer_span, .statement = loop}, attribute_scope());
            statements.push_back(loop);
        } else if (statement.kind == planned_statement::Kind::Discard) {
            const Expression::ID expression = build_expression(statement.expression);
            statements.push_back(context.statements.emplace<stmt::Discard>(statement.span,
                stmt::Discard{expression, statement.abandon}));
        } else if (statement.kind == planned_statement::Kind::Break) {
            statements.push_back(context.statements.emplace<stmt::Break>(statement.span, stmt::Break {statement.abandon}));
        } else if (statement.kind == planned_statement::Kind::Continue) {
            statements.push_back(context.statements.emplace<stmt::Continue>(statement.span, stmt::Continue{}));
        } else if (statement.kind == planned_statement::Kind::Switch) {
            const auto selector = build_expression(statement.condition);
            const auto body = build_block(statement.span, statement.children);
            statements.push_back(context.statements.emplace<stmt::Switch>(statement.span, stmt::Switch{selector, body}));
        } else if (statement.kind == planned_statement::Kind::SwitchLabel) {
            const auto value = statement.expression ? build_expression(statement.expression) : statement.name ?
                context.expressions.emplace<expr::Integer>(statement.span, expr::Integer{statement.name}) : Expression::ID{};
            statements.push_back(context.statements.emplace<stmt::SwitchLabel>(statement.span, stmt::SwitchLabel{value}));
        } else if (statement.kind == planned_statement::Kind::While) {
            const Expression::ID condition = statement.condition ? build_expression(statement.condition) :
                context.expressions.emplace<expr::Reference>(span_of(statement.syntax), expr::Reference{statement.name});
            const Statement::ID body = build_block(statement.span, statement.children);
            statements.push_back(context.statements.emplace<stmt::While>(statement.span,
                stmt::While{condition, body, statement.abandon}));
        } else {
            const Expression::ID initializer = statement.expression ? build_expression(statement.expression) : Expression::ID{};
            std::vector<Expression::ID> constructor_arguments;
            constructor_arguments.reserve(statement.arguments.size());
            for (syntax_node::ID argument : statement.arguments) {
                constructor_arguments.push_back(build_expression(argument));
            }
            Type::ID type{};
            if (statement.type != Token::Kind::none) {
                type = statement.type == Token::Kind::identifier
                    ? materialize_type(qualify_type(statement.declared_type, active_type_scope, active_type_parameters), active_type_parameters)
                    : context.types.builtin_id(statement.type);
            }
            Expression::ID dispatch{};
            if (statement.constructor_dispatch)
                dispatch = context.expressions.emplace<expr::ResultDispatch>(statement.span,
                    build_dispatch_branches(statement.constructor_dispatch, {}));
            const auto variable = context.declarations.emplace<decl::Variable>(statement.span,
                decl::Variable{statement.name, type, initializer, std::move(constructor_arguments),
                               statement.has_constructor_initializer, statement.shared, dispatch, statement.thread_local_storage, statement.readonly_inferred});
            attach_attributes(EntitySite{.kind = EntitySite::Kind::Variable, .declaration = variable,
                .name = statement.name, .span = statement.span}, attribute_scope());
            if (!tree.attributes.empty()) attribute_runtime_names.push_back(statement.name);
            statements.push_back(context.statements.emplace<stmt::Declaration>(statement.span, stmt::Declaration{variable}));
        }
    }
    attribute_runtime_names.resize(initial_runtime_count);
    return context.statements.emplace<stmt::Block>(block_span, stmt::Block{std::move(statements)});
}

} // namespace frontend::ast
