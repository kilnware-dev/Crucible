#include "frontend/ast/construction/state.hpp"
#include "core/intrinsic.hpp"

namespace frontend::ast {

core::Result<void> ast_builder::build_state::parse_class_constraint(syntax_node::ID head_id, planned_function& plan) {
        auto head = tree.children(head_id);
        const bool standalone = tree.get(head_id).kind == syntax_kind::requires_clause;
        if (standalone || head.size() == 5) {
            auto clause = standalone ? head : tree.children(head.at(4).id);
            if (clause.size() == 2) {
                using Term = decl::Function::ConstraintTerm;
                std::function<core::Result<usize>(syntax_node::ID)> parse_constraint;
                parse_constraint = [&](syntax_node::ID node) -> core::Result<usize> {
                    auto predicate = tree.children(node);
                    if (tree.get(node).kind == syntax_kind::template_type) {
                        planned_type reference;
                        const auto written = qualified_symbol(predicate.at(0).id);
                        reference.name = qualify_symbol(written, plan.namespace_prefix);
                        reference.span = span_of(node);
                        // An unqualified predicate is resolved at its declaration
                        // site, searching enclosing namespaces just like a type.
                        const std::string spelling(sources.identifier_table().find(written));
                        if (spelling.find("::") == std::string::npos) {
                            std::string scope = plan.namespace_prefix;
                            for (;;) {
                                const auto candidate = scope + spelling;
                                if (std::any_of(environment.begin(), environment.end(), [&](const auto& entry) {
                                    if (!entry.concept_declaration || entry.name != candidate) return false;
                                    return frontend::declaration_visible_at(sources, entry.span, entry.exported, reference.span, true);
                                })) {
                                    reference.name = sources.identifier_table().intern(candidate);
                                    break;
                                }
                                if (scope.empty()) break;
                                scope.resize(scope.size() - 2);
                                const auto parent = scope.rfind("::");
                                scope.resize(parent == std::string::npos ? 0 : parent + 2);
                            }
                        }
                        if (predicate.size() != 3) {
                            auto args = template_arguments(predicate.at(2).id);
                            if (!args) return std::unexpected(args.error());
                            for (auto& arg : *args)
                                reference.template_arguments.push_back(qualify_type(arg, plan.namespace_prefix, plan.type_parameters));
                        }
                        const auto atom = plan.concept_references.size();
                        plan.concept_references.push_back(std::move(reference));
                        plan.constraint_terms.push_back({Term::Kind::Predicate, atom});
                    } else if (predicate.size() == 1) {
                        return parse_constraint(predicate.front().id);
                    } else if (predicate.front().is_token()) {
                        auto child = parse_constraint(predicate.at(1).id);
                        if (!child) return child;
                        if (predicate.size() == 3) return child;
                        plan.constraint_terms.push_back({Term::Kind::Not, *child});
                    } else {
                        auto left = parse_constraint(predicate.at(0).id);
                        if (!left) return left;
                        auto right = parse_constraint(predicate.at(2).id);
                        if (!right) return right;
                        const auto operation = tree.get(node).kind == syntax_kind::constraint_disjunction
                            ? Term::Kind::Or : Term::Kind::And;
                        plan.constraint_terms.push_back({operation, *left, *right});
                    }
                    return plan.constraint_terms.size() - 1;
                };
                auto constraint = parse_constraint(clause.at(1).id);
                if (!constraint) return std::unexpected(constraint.error());
            } else {
                auto result = parse_requirements(clause.at(3).id, plan.namespace_prefix, plan.type_parameters, plan.requirements);
                if (!result) return std::unexpected(result.error());
            }
        }
    return {};
}

core::Result<planned_function> ast_builder::build_state::parse_function(syntax_node::ID function_node, const std::string& namespace_prefix, bool exported, bool external, decl::Class::ID owner_class, const std::vector<planned_template_parameter>& enclosing_parameters) {
    auto children = tree.child_ids(function_node);
    const bool standalone_constraint = !children.empty() && tree.get(children.front()).kind == syntax_kind::requires_clause;
    const auto constraint_node = standalone_constraint ? children.front() : syntax_node::ID{};
    syntax_children function{standalone_constraint ? children.subspan(1) : children, tree.nodes};

    planned_function plan;
    plan.span = span_of(function_node);
    plan.owner_class = owner_class;
    plan.exported = exported;
    plan.external = external;
    plan.namespace_prefix = namespace_prefix;
    plan.type_parameters = enclosing_parameters;

    const auto function_rule = tree.get(function_node).kind;
    const bool constructor = function_rule == syntax_kind::constructor_function;
    const bool fallible = function_rule == syntax_kind::fallible_function;
    const bool destructor = function_rule == syntax_kind::destructor_function;
    const bool deleted = function_rule == syntax_kind::deleted_function;
    const bool defaulted = deleted && tokens[tree.position(function.at(function.size() - 2).begin()).token_index].kind == Token::Kind::kw_default;
    plan.deleted = deleted && !defaulted;
    plan.defaulted = defaulted;
    plan.forward_declaration = (function_rule == syntax_kind::function || function_rule == syntax_kind::fallible_function) &&
        function.back().is_token();
    if (plan.forward_declaration) plan.deleted = true;
    if (constructor) {
        plan.kind = decl::Function::Kind::Constructor;
    } else if (destructor) {
        plan.kind = decl::Function::Kind::Destructor;
    } else if (function_rule == syntax_kind::operator_function) {
        plan.kind = decl::Function::Kind::Operator;
    }

    const bool native_extern = external && function.size() == 8;
    if (external && !native_extern) {
        const usize abi_index = tree.position(function.at(1).begin()).token_index;
        plan.function_abi = sources.identifier_table().find(tokens[abi_index].text);
        if (plan.function_abi != "\"C\"" && plan.function_abi != "\"system\"" && plan.function_abi != core::intrinsic_binding)
            return unsupported(function_node, "unknown foreign-function ABI");
        plan.external = function.back().is_token();
    }

    plan.native_extern = native_extern;
    if (native_extern) plan.external = function.back().is_token();
    const usize abi_shift = native_extern ? 1 : 0;
    const bool templated = !external && !constructor && !fallible && !destructor &&
                           function_rule != syntax_kind::operator_function &&
                           !function.empty() &&
                           function.front().is_token() == false &&
                           tree.get(function.front().id).kind == syntax_kind::template_head;
    const bool subscript = function_rule == syntax_kind::operator_function &&
        tokens[tree.position(function.at(2).begin()).token_index].kind == Token::Kind::punc_lbracket;
    const bool callable = function_rule == syntax_kind::operator_function &&
        tokens[tree.position(function.at(2).begin()).token_index].kind == Token::Kind::punc_lparen;
    const bool dereference = function_rule == syntax_kind::operator_function &&
        function.at(2).value.terminal == Token::Kind::punc_star;
    const bool arrow = function_rule == syntax_kind::operator_function &&
        function.at(2).value.terminal == Token::Kind::punc_arrow;
    const bool pointer_operator = dereference || arrow;
    if (function_rule == syntax_kind::operator_function && !subscript && !callable && !pointer_operator)
        return unsupported(function_node, "unsupported operator definition");
    const bool declares_failures = (subscript && function.size() == 10) || (pointer_operator && function.size() == 9) || function_rule == syntax_kind::function && !external && !fallible &&
        ((!templated && function.size() == 8) || (templated && function.size() == 9));
    const usize name_capture = external ? 3 - abi_shift : (constructor ? 1 : (fallible ? 1 : (destructor ? 2 : (templated ? 2 : 1))));
    const usize parameters_capture = (subscript || callable) ? 5 : pointer_operator ? 4 : external ? 5 - abi_shift : (constructor ? 3 : (fallible ? 3 : (destructor ? 4 : (templated ? 4 : 3))));
    const usize result_capture = subscript ? 7 : pointer_operator ? 6 : external ? 7 - abi_shift : (fallible ? 5 : (templated ? 6 : 5));
    const usize body_capture = callable ? 7 : subscript ? (declares_failures ? 9 : 8) : pointer_operator ? (declares_failures ? 8 : 7) : constructor ? 7 : (fallible ? 6 : (destructor ? 6 :
        (templated ? (declares_failures ? 8 : 7) : (declares_failures ? 7 : 6))));
    if (!subscript && !callable && !pointer_operator) mark_child(function.at(name_capture), constructor ? SK::class_name : owner_class ? SK::method : SK::function, true);
    if (subscript || callable || pointer_operator) {
        plan.name = qualify_symbol(sources.identifier_table().intern(callable ? "operator()" :
            subscript ? "operator[]" : dereference ? "operator*" : "operator->"), namespace_prefix);
    } else if (external) {
        const usize name_index = tree.position(function.at(name_capture).begin()).token_index;
        plan.name = qualify_symbol(tokens[name_index].text, namespace_prefix);
    } else if (destructor) {
        const usize name_index = tree.position(function.at(name_capture).begin()).token_index;
        plan.name = qualify_symbol(sources.identifier_table().intern(
            "~" + std::string(sources.identifier_table().find(tokens[name_index].text))), namespace_prefix);
    } else {
        plan.name = qualify_symbol(qualified_symbol(function.at(name_capture).id), namespace_prefix);
        if (!owner_class && !established_scope(sources.identifier_table().find(plan.name)))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span, "qualified function scope is not declared"});
    }

    if (templated) {
        auto template_parameters = parse_template_parameters(function.at(0).id);
        if (!template_parameters) {
            return std::unexpected(template_parameters.error());
        }

        plan.template_parameters = std::move(*template_parameters);
        plan.type_parameters.insert(plan.type_parameters.end(), plan.template_parameters.begin(),
                                    plan.template_parameters.end());
    }

    if (templated || standalone_constraint) {
        auto constraint = parse_class_constraint(standalone_constraint ? constraint_node : function.front().id, plan);
        if (!constraint) return std::unexpected(constraint.error());
    }

    const auto full_name = sources.identifier_table().find(plan.name);
    const auto scope = std::string_view(namespace_prefix);
    const auto owner_name = scope.ends_with("::") ? scope.substr(0, scope.size() - 2) : scope;
    const auto separator = owner_name.rfind("::");
    const auto simple_owner = separator == std::string_view::npos ? owner_name : owner_name.substr(separator + 2);
    const bool named_constructor = owner_class && full_name == std::string(scope) + std::string(simple_owner);
    const bool special_receiver = constructor || named_constructor || destructor;
    if (special_receiver) {
        plan.has_receiver = true;
        plan.receiver_mutable = true;
        if (!destructor) plan.kind = decl::Function::Kind::Constructor;
    }
    auto parameters = tree.children(function.at(parameters_capture).id);

    if (!parameters.empty()) {
        const auto append_parameter = [&](syntax_node::ID item) -> core::Result<void> {
            auto parsed_item = tree.children(item);

            if (owner_class && parsed_item.front().is_token()) {
                const usize first_token = tree.position(parsed_item.front().begin()).token_index;
                if (tokens[first_token].kind == Token::Kind::kw_this) {
                    if (special_receiver) return unsupported(item, "constructors and destructors have an implicit receiver");
                    if (plan.has_receiver || !plan.parameters.empty()) return unsupported(item, "receiver must be the first parameter and occur once");
                    plan.has_receiver = true;
                    return {};
                }
                if ((tokens[first_token].kind == Token::Kind::kw_mut || tokens[first_token].kind == Token::Kind::kw_auto) && parsed_item.size() > 1 &&
                    tokens[tree.position(parsed_item.at(1).begin()).token_index].kind == Token::Kind::kw_this) {
                    if (special_receiver) return unsupported(item, "constructors and destructors have an implicit receiver");
                    if (plan.has_receiver || !plan.parameters.empty()) return unsupported(item, "receiver must be the first parameter and occur once");
                    plan.has_receiver = true;
                    plan.receiver_mutable = tokens[first_token].kind == Token::Kind::kw_mut;
                    plan.receiver_deduced = tokens[first_token].kind == Token::Kind::kw_auto;
                    return {};
                }
            }

            auto parameter_type = token_type(parsed_item.at(0).id);
            if (!parameter_type) {
                return std::unexpected(parameter_type.error());
            }

            if (parsed_item.size() != 2 && parsed_item.size() != 4) return unsupported(item, "function parameter requires a name");
            if (parsed_item.size() == 2 && !plan.parameters.empty() && plan.parameters.back().default_expression)
                return unsupported(item, "parameters following a default argument must have defaults");
            if (parsed_item.size() == 4 && parameter_type->pack_expansion)
                return unsupported(item, "a parameter pack cannot have a default argument");
            const usize name_token_index = tree.position(parsed_item.at(1).begin()).token_index;
            mark_token(name_token_index, SK::parameter, true);
            if (parameter_type->pack_expansion) {
                const auto found = std::find_if(plan.type_parameters.begin(), plan.type_parameters.end(),
                    [&](const auto& parameter) { return parameter.pack && parameter.name == parameter_type->name; });
                if (found == plan.type_parameters.end() || parameter_type->qualifier == Token::Kind::kw_auto)
                    return unsupported(item, "function parameter pack requires a type pack and explicit qualification");
            }
            if (!plan.parameters.empty() && plan.parameters.back().type.pack_expansion)
                return unsupported(item, "a function parameter pack must be trailing");
            plan.parameters.push_back({tokens[name_token_index].text,
                                       qualify_type(*parameter_type, namespace_prefix, plan.type_parameters),
                                       parsed_item.size() == 4 ? parsed_item.at(3).id : syntax_node::ID{}});
            return {};
        };

        for (auto parameter : parameters) {
            if (auto result = append_parameter(parameter.id); !result) return std::unexpected(result.error());
        }

    }

    if (destructor && !plan.parameters.empty()) return unsupported(function_node, "destructor cannot declare parameters");
    if (pointer_operator && (!plan.has_receiver || plan.parameters.size() > (dereference ? 1 : 0)))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span,
            dereference ? "operator * requires a receiver and zero or one ordinary parameter" :
                          "operator -> requires a receiver and no ordinary parameters"});

    if (declares_failures) {
        const usize failure_capture = result_capture + 1;
        auto failures = tree.children(function.at(failure_capture).id);
        auto first = token_type(failures.at(1).id);
        if (!first) {
            return std::unexpected(first.error());
        }
        plan.failure_types.push_back(qualify_type(*first, namespace_prefix, plan.type_parameters));
        syntax_node::ID tail_id = failures.at(2).id;
        for (;;) {
            auto tail = tree.children(tail_id);
            if (tail.empty()) {
                break;
            }
            auto alternative = token_type(tail.at(1).id);
            if (!alternative) {
                return std::unexpected(alternative.error());
            }
            plan.failure_types.push_back(qualify_type(*alternative, namespace_prefix, plan.type_parameters));
            tail_id = tail.at(2).id;
        }
    }

    if (constructor) {
        auto initializers = tree.children(function.at(6).id);

        const usize member_index = tree.position(initializers.at(2).begin()).token_index;
        const syntax_node::ID expression = initializers.at(4).id;
        plan.constructor_initializers.push_back({tokens[member_index].text, expression,
                                                  span_of(function.at(6).id)});

        syntax_node::ID initializer_list = initializers.at(5).id;
        for (;;) {
            auto tail = tree.children(initializer_list);
            if (tail.empty()) {
                break;
            }

            const usize tail_member_index = tree.position(tail.at(3).begin()).token_index;
            const syntax_node::ID tail_expression = tail.at(5).id;
            plan.constructor_initializers.push_back({tokens[tail_member_index].text, tail_expression,
                                                      span_of(initializer_list)});
            initializer_list = tail.at(6).id;
        }
    }

    if (constructor || destructor || deleted || callable) {
        plan.result_types.push_back(planned_type{.kind = Token::Kind::kw_void});
    } else if (fallible) {
        plan.result_types.push_back(planned_type{.kind = Token::Kind::kw_void});
        auto failures = tree.children(function.at(result_capture).id);
        auto first = token_type(failures.at(1).id);
        if (!first) {
            return std::unexpected(first.error());
        }
        plan.failure_types.push_back(qualify_type(*first, namespace_prefix, plan.type_parameters));

        syntax_node::ID tail_id = failures.at(2).id;
        for (;;) {
            auto tail = tree.children(tail_id);
            if (tail.empty()) {
                break;
            }
            auto alternative = token_type(tail.at(1).id);
            if (!alternative) {
                return std::unexpected(alternative.error());
            }
            plan.failure_types.push_back(qualify_type(*alternative, namespace_prefix, plan.type_parameters));
            tail_id = tail.at(2).id;
        }
    } else {
        auto result = tree.children(function.at(result_capture).id);
        if (!result.empty()) {
            usize type_capture = 1;
            if (result.size() > 2 &&
                result.at(1).is_token() &&
                tokens[tree.position(result.at(1).begin()).token_index].kind ==
                    Token::Kind::kw_discard) {
                type_capture = 2;
                plan.discardable = true;
            }

            auto type = token_type(result.at(type_capture).id);
            if (!type) {
                return std::unexpected(type.error());
            }
            plan.result_types.push_back(qualify_type(*type, namespace_prefix, plan.type_parameters));

            usize tail_capture = type_capture + 1;
            if (tail_capture < result.size()) {
                syntax_node::ID tail_id = result.at(tail_capture).id;
                for (;;) {
                    auto tail = tree.children(tail_id);
                    if (tail.empty()) {
                        break;
                    }

                    auto alternative = token_type(tail.at(1).id);
                    if (!alternative) {
                        return std::unexpected(alternative.error());
                    }
                    plan.result_types.push_back(qualify_type(*alternative, namespace_prefix, plan.type_parameters));
                    tail_id = tail.at(2).id;
                }
            }
        }
    }

    if (defaulted) {
        if (!owner_class || !plan.has_receiver || !plan.receiver_mutable || plan.parameters.size() > 1)
            return unsupported(function_node, "only a special constructor may be explicitly defaulted");
        if (!plan.parameters.empty() && plan.parameters.front().type.reference_kind != Token::Kind::punc_dollar &&
            plan.parameters.front().type.reference_kind != Token::Kind::punc_ampersand)
            return unsupported(function_node, "defaulted copy or move constructor requires a reference source");
        plan.body_span = plan.span;
    } else if (!plan.external && !plan.deleted) {
        const syntax_node::ID block_node = function.at(external ? 8 - abi_shift : body_capture).id;
        plan.body_span = span_of(block_node);
        auto block = plan_block(block_node);
        if (!block) {
            return std::unexpected(block.error());
        }
        plan.statements = std::move(*block);
    }

    for (const auto& r : plan.result_types)
        if (r.qualifier == Token::Kind::kw_auto && !r.qualifier_source)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span, "result auto qualifier requires a named mutability source"});
    for (auto& p : plan.parameters)
        if (p.type.qualifier == Token::Kind::kw_auto && !p.type.qualifier_source)
            p.type.qualifier_source = p.name;
    return plan;
}

} // namespace frontend::ast
