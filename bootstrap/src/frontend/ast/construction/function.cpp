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
                    if (tree.get(node).kind == syntax_kind::template_type || tree.get(node).kind == syntax_kind::qualified_type_name) {
                        const bool templated_predicate = tree.get(node).kind == syntax_kind::template_type;
                        planned_type reference;
                        const auto written = qualified_symbol(templated_predicate ? predicate.at(0).id : node);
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
                        if (templated_predicate && predicate.size() != 3) {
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

core::Result<planned_function> ast_builder::build_state::parse_function(syntax_node::ID function_node, const std::string& enclosing_namespace, bool exported, bool external, decl::Class::ID owner_class, const std::vector<planned_template_parameter>& enclosing_parameters) {
    const auto declaration_span = span_of(function_node);
    Token::Kind execution_phase = Token::Kind::none;
    if (tree.get(function_node).kind == syntax_kind::phase_function) {
        execution_phase = tree.children(function_node).front().value.terminal;
        function_node = tree.children(function_node).back().id;
    }
    const bool meta_inline = tree.get(function_node).kind == syntax_kind::meta_inline_function;
    if (meta_inline) function_node = tree.children(function_node).back().id;
    const bool leading_delete = tree.get(function_node).kind == syntax_kind::deleted_function &&
        tree.children(function_node).front().value.terminal == Token::Kind::kw_delete;
    const bool defaulted = tree.get(function_node).kind == syntax_kind::defaulted_function;
    const bool defaulted_implicit = defaulted && tree.children(function_node).size() == 3;
    if (leading_delete || defaulted) function_node = tree.children(function_node).back().id;
    auto children = tree.child_ids(function_node);
    const bool standalone_constraint = !children.empty() && tree.get(children.front()).kind == syntax_kind::requires_clause;
    const auto constraint_node = standalone_constraint ? children.front() : syntax_node::ID{};
    syntax_children function{standalone_constraint ? children.subspan(1) : children, tree.nodes};

    std::string namespace_prefix = enclosing_namespace;
    planned_function plan;
    plan.span = declaration_span;
    plan.owner_class = owner_class;
    plan.exported = exported;
    plan.external = external;
    plan.meta_inline = meta_inline;
    plan.execution_phase = execution_phase;
    plan.namespace_prefix = namespace_prefix;
    plan.type_parameters = enclosing_parameters;

    const auto function_rule = tree.get(function_node).kind;
    const bool constructor = function_rule == syntax_kind::constructor_function;
    const bool destructor = function_rule == syntax_kind::destructor_function;
    const bool deleted = function_rule == syntax_kind::deleted_function;
    plan.deleted = leading_delete || deleted;
    plan.defaulted = defaulted;
    plan.implicit_constructor = defaulted_implicit;
    plan.forward_declaration = !leading_delete && !defaulted && (function_rule == syntax_kind::function || function_rule == syntax_kind::fallible_function ||
        function_rule == syntax_kind::operator_function) && function.back().is_token();
    if (plan.forward_declaration) plan.deleted = true;
    if (constructor) {
        plan.kind = decl::Function::Kind::Constructor;
    } else if (destructor) {
        plan.kind = decl::Function::Kind::Destructor;
    } else if (function_rule == syntax_kind::operator_function) {
        plan.kind = decl::Function::Kind::Operator;
    }

    const bool abstract_contract = external && function.size() == 10 &&
        function.at(2).value.terminal == Token::Kind::kw_abstract;
    plan.abstract_contract = abstract_contract;
    const bool native_extern = external && function.size() == 8;
    if (external && !native_extern) {
        const usize abi_index = tree.position(function.at(1).begin()).token_index;
        plan.function_abi = sources.identifier_table().find(tokens[abi_index].text);
        if (plan.function_abi != "\"C\"" && plan.function_abi != "\"system\"" && plan.function_abi != core::intrinsic_binding)
            return unsupported(function_node, "unknown foreign-function ABI");
        plan.external = abstract_contract || function.back().is_token();
    }

    if (abstract_contract && plan.function_abi != "\"C\"" && plan.function_abi != "\"system\"")
        return unsupported(function_node, "abstract contracts require native C or system linkage");
    plan.native_extern = native_extern;
    if (native_extern) plan.external = function.back().is_token();
    const usize abi_shift = native_extern ? 1 : 0;
    const bool templated = !external && !function.empty() && !function.front().is_token() &&
                           tree.get(function.front().id).kind == syntax_kind::template_head;
    const usize shift = templated ? 1 : 0;
    const bool operation = function_rule == syntax_kind::operator_function;
    const auto operator_token = operation ? function.at(2 + shift).value.terminal : Token::Kind::none;
    const bool subscript = operator_token == Token::Kind::punc_lbracket;
    const bool callable = operator_token == Token::Kind::punc_lparen;
    const bool dereference = operator_token == Token::Kind::punc_star;
    const bool arrow = operator_token == Token::Kind::punc_arrow;
    const bool conversion_operator = operation && !function.at(2 + shift).is_token();
    const bool qualified_conversion = conversion_operator &&
        function.at(1 + shift).value.kind == syntax_kind::qualified_conversion_operator;
    plan.qualified_conversion = qualified_conversion;
    if (qualified_conversion) {
        const auto qualifier = tree.children(function.at(1 + shift).id).front().id;
        const auto written = qualified_symbol(qualifier);
        const auto spelling = sources.identifier_table().find(written);
        const auto first = tree.children(qualifier).front();
        const bool primitive = first.value.terminal != Token::Kind::identifier;
        auto name = primitive ? written : qualify_symbol(written, enclosing_namespace);
        if (!primitive) {
            // The same declared owner identity is used for in-class and
            // qualified conversion functions. No synthetic class is formed.
            const auto select_owner = [&](IdentifierTable::Symbol candidate) -> decl::Class::ID {
                for (usize i = 0; i < classes.size(); ++i)
                    if (classes[i].name == candidate && !classes[i].incomplete && !classes[i].specialization)
                        return decl::Class::ID{static_cast<u32>(context.declarations.pool<decl::Class>().size() + i + 1)};
                for (const auto& cls : context.declarations.pool<decl::Class>())
                    if (cls.name == candidate && !cls.incomplete && !cls.specialization &&
                        frontend::declaration_visible_at(sources, cls.span, cls.exported, plan.span, true))
                        return cls.id;
                return {};
            };
            owner_class = select_owner(name);
            if (!owner_class && name != written) { name = written; owner_class = select_owner(name); }
            if (!owner_class)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span,
                    "qualified conversion requires a declared source type"});
            plan.owner_class = owner_class;
        } else if (spelling == "void") return unsupported(qualifier, "void cannot be a conversion receiver");
        namespace_prefix = std::string(sources.identifier_table().find(name)) + "::";
        plan.namespace_prefix = enclosing_namespace;
    }
    const bool pointer_operator = dereference || arrow;
    const bool increment_operator = operator_token == Token::Kind::punc_plusplus || operator_token == Token::Kind::punc_minusminus;


    const usize name_capture = external ? 3 - abi_shift + (abstract_contract ? 1 : 0) : (destructor ? 2 : 1) + shift;
    syntax_node::ID parameters_node, result_node, failure_node, initializer_node;
    for (auto child : function) {
        if (child.value.kind == syntax_kind::parameters) parameters_node = child.id;
        if (child.value.kind == syntax_kind::return_type || child.value.kind == syntax_kind::function_result_type ||
            child.value.kind == syntax_kind::foreign_return_type) result_node = child.id;
        if (child.value.kind == syntax_kind::function_failure) failure_node = child.id;
        if (child.value.kind == syntax_kind::constructor_initializers) initializer_node = child.id;
    }
    if (!parameters_node) return unsupported(function_node, "function requires a parameter list");
    if (!operation) mark_child(function.at(name_capture), constructor ? SK::class_name : owner_class ? SK::method : SK::function, true);
    if (operation) {
        std::string spelling;
        const auto token = function.at(2 + shift);
        if (conversion_operator) {
            const auto target = span_of(token.id);
            spelling = " " + source.contents.substr(target.offset, target.length);
        }
        else {
            const auto begin = tree.position(token.begin()).token_index;
            spelling = source.contents.substr(tokens[begin].offset, tokens[begin].length);
            if (callable) spelling = "()";
            if (subscript) spelling = "[]";
        }
        plan.name = qualify_symbol(sources.identifier_table().intern("operator" + spelling), namespace_prefix);
    } else if (external) {
        const usize name_index = tree.position(function.at(name_capture).begin()).token_index;
        plan.name = qualify_symbol(tokens[name_index].text, namespace_prefix);
    } else if (destructor) {
        const usize name_index = tree.position(function.at(name_capture).begin()).token_index;
        plan.name = qualify_symbol(sources.identifier_table().intern(
            "~" + std::string(sources.identifier_table().find(tokens[name_index].text))), namespace_prefix);
    } else {
        auto name_node = function.at(name_capture).id;
        if (tree.get(name_node).kind == syntax_kind::template_type) {
            auto specialized = tree.children(name_node);
            if (!templated || tree.children(function.at(0).id).size() != 3 || specialized.size() != 4 || owner_class)
                return unsupported(name_node, "explicit function specialization requires template<> and concrete arguments");
            auto arguments = template_arguments(specialized.at(2).id);
            if (!arguments) return std::unexpected(arguments.error());
            for (auto& argument : *arguments)
                plan.function_specialization_arguments.push_back(qualify_type(argument, namespace_prefix, {}));
            name_node = specialized.front().id;
        }
        plan.name = qualify_symbol(qualified_symbol(name_node), namespace_prefix);
        if (!owner_class && !established_scope(sources.identifier_table().find(plan.name)))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span, "qualified function scope is not declared"});
        if (!owner_class) {
            const auto full_name = sources.identifier_table().find(plan.name);
            const auto separator = full_name.rfind("::");
            if (separator != std::string_view::npos) {
                const auto qualifier = full_name.substr(0, separator);
                if (std::any_of(environment.begin(), environment.end(), [&](const auto& entry) {
                    return entry.namespace_declaration && entry.name == qualifier;
                })) {
                    namespace_prefix = std::string(qualifier) + "::";
                    plan.namespace_prefix = namespace_prefix;
                }
            }
        }
    }

    // Explicit object parameters on out-of-line ordinary functions use the
    // established class declaration, not a namespace inferred from spelling.
    if (!owner_class && !operation && !external && !destructor) {
        const auto qualified = sources.identifier_table().find(plan.name);
        const auto separator = qualified.rfind("::");
        const auto listed = tree.children(parameters_node);
        if (separator != std::string_view::npos && !listed.empty()) {
            const auto first = tree.children(listed.front().id);
            if (!first.empty() && first.front().is_token()) {
                const auto kind = tokens[tree.position(first.front().begin()).token_index].kind;
                const bool receiver = kind == Token::Kind::kw_this ||
                    ((kind == Token::Kind::kw_mut || kind == Token::Kind::kw_auto) && first.size() > 1 &&
                        tokens[tree.position(first.at(1).begin()).token_index].kind == Token::Kind::kw_this);
                if (receiver) {
                    const std::string owner(qualified.substr(0, separator));
                    const auto symbol = sources.identifier_table().intern(owner);
                    for (usize i = 0; i < classes.size(); ++i)
                        if (classes[i].name == symbol && !classes[i].incomplete && !classes[i].specialization)
                            owner_class = decl::Class::ID{static_cast<u32>(context.declarations.pool<decl::Class>().size() + i + 1)};
                    if (!owner_class)
                        for (const auto& cls : context.declarations.pool<decl::Class>())
                            if (cls.name == symbol && !cls.incomplete && !cls.specialization &&
                                frontend::declaration_visible_at(sources, cls.span, cls.exported, plan.span, true)) owner_class = cls.id;
                    if (owner_class) {
                        plan.owner_class = owner_class;
                        plan.qualified_member = true;
                        namespace_prefix = owner + "::";
                        plan.namespace_prefix = namespace_prefix;
                    }
                }
            }
        }
    }

    if (templated) {
        auto template_parameters = parse_template_parameters(function.at(0).id, namespace_prefix);
        if (!template_parameters) {
            return std::unexpected(template_parameters.error());
        }

        plan.template_parameters = std::move(*template_parameters);
        for (auto& parameter : plan.template_parameters)
            if (parameter.has_default) parameter.default_type = qualify_type(parameter.default_type, namespace_prefix, plan.template_parameters);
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
    const auto member_separator = full_name.rfind("::");
    const auto receiver_scope = member_separator == std::string_view::npos ? std::string_view{} : full_name.substr(0, member_separator);
    bool primitive_receiver = false;
    for (const auto name : {"i08", "i16", "i32", "i64", "i128", "u08", "u16", "u32", "u64", "u128", "usize", "ptrdiff", "char", "wchar", "dchar", "bool", "f32", "f64"})
        if (receiver_scope == name) primitive_receiver = true;
    const bool named_constructor = owner_class && full_name == std::string(scope) + std::string(simple_owner);
    const bool special_receiver = constructor || named_constructor || destructor;
    if (special_receiver) {
        plan.has_receiver = true;
        plan.receiver_mutable = true;
        if (!destructor) plan.kind = decl::Function::Kind::Constructor;
    }
    auto parameters = tree.children(parameters_node);

    if (!parameters.empty()) {
        const auto append_parameter = [&](syntax_node::ID item) -> core::Result<void> {
            auto parsed_item = tree.children(item);

            if ((owner_class || primitive_receiver) && parsed_item.front().is_token()) {
                const usize first_token = tree.position(parsed_item.front().begin()).token_index;
                if (tokens[first_token].kind == Token::Kind::kw_this) {
                    if (special_receiver) return unsupported(item, "constructors and destructors have an implicit receiver");
                    if (plan.has_receiver || !plan.parameters.empty()) return unsupported(item, "receiver must be the first parameter and occur once");
                    plan.has_receiver = true;
                    plan.receiver_span = span_of(item);
                    return {};
                }
                if ((tokens[first_token].kind == Token::Kind::kw_mut || tokens[first_token].kind == Token::Kind::kw_auto) && parsed_item.size() > 1 &&
                    tokens[tree.position(parsed_item.at(1).begin()).token_index].kind == Token::Kind::kw_this) {
                    if (special_receiver) return unsupported(item, "constructors and destructors have an implicit receiver");
                    if (plan.has_receiver || !plan.parameters.empty()) return unsupported(item, "receiver must be the first parameter and occur once");
                    plan.has_receiver = true;
                    plan.receiver_span = span_of(item);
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
            if (parameter_type->pack_expansion && std::any_of(plan.parameters.begin(), plan.parameters.end(),
                [](const auto& parameter) { return parameter.type.pack_expansion; }))
                return unsupported(item, "multiple function parameter expansions are not yet lowered");
            plan.parameters.push_back({tokens[name_token_index].text,
                                       qualify_type(*parameter_type, namespace_prefix, plan.type_parameters),
                                       parsed_item.size() == 4 ? parsed_item.at(3).id : syntax_node::ID{}, span_of(item)});
            return {};
        };

        for (auto parameter : parameters) {
            if (parameter.value.terminal == Token::Kind::punc_ellipsis) {
                if (owner_class || operation || special_receiver || templated || plan.parameters.empty() ||
                    std::any_of(plan.parameters.begin(), plan.parameters.end(), [](const auto& p) {
                        return p.default_expression || p.type.pack_expansion;
                    }))
                    return unsupported(parameter.id, "C variadic declaration requires ordinary fixed parameters without defaults");
                plan.c_variadic = true;
                continue;
            }
            if (auto result = append_parameter(parameter.id); !result) return std::unexpected(result.error());
        }

    }

    if (operation && !owner_class && !conversion_operator) {
        const usize arity = operator_token == Token::Kind::punc_tilde ? 1 : 2;
        if (plan.has_receiver || plan.parameters.size() != arity)
            return unsupported(function_node, "free bitwise operator has the wrong number of operands");
    }
    if (destructor && !plan.parameters.empty()) return unsupported(function_node, "destructor cannot declare parameters");
    if (conversion_operator && (!plan.has_receiver || !plan.parameters.empty()))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, plan.span, "conversion function requires only an explicit receiver"});
    if (pointer_operator && (!plan.has_receiver || plan.parameters.size() > (dereference ? 1 : 0)))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span,
            dereference ? "operator * requires a receiver and zero or one ordinary parameter" :
                          "operator -> requires a receiver and no ordinary parameters"});

    if (increment_operator && (!plan.has_receiver || !plan.parameters.empty()))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span,
            "operator ++ or -- requires only an explicit receiver; postfix is derived from prefix"});

    if (failure_node) {
        auto failures = tree.children(failure_node);
        auto append_failure = [&](syntax_child alternative) -> core::Result<void> {
            if (alternative.value.terminal == Token::Kind::kw_var) {
                if (plan.infer_failures) return unsupported(alternative.id, "duplicate var in failure declaration");
                plan.infer_failures = true;
                return {};
            }
            auto type = token_type(alternative.id);
            if (!type) return std::unexpected(type.error());
            plan.failure_types.push_back(qualify_type(*type, namespace_prefix, plan.type_parameters));
            return {};
        };
        if (auto added = append_failure(failures.at(1)); !added) return std::unexpected(added.error());
        auto tail_id = failures.at(2).id;
        while (!tree.children(tail_id).empty()) {
            auto tail = tree.children(tail_id);
            if (auto added = append_failure(tail.at(1)); !added) return std::unexpected(added.error());
            tail_id = tail.at(2).id;
        }
    }

    if (initializer_node) {
        auto initializers = tree.children(initializer_node);

        const auto append_initializer = [&](const syntax_children& entries, usize shift, SourceSpan span) -> core::Result<void> {
            if (entries.at(shift).value.kind == syntax_kind::class_base) {
                auto base = tree.children(entries.at(shift).id);
                auto type = token_type(base.front().id);
                if (!type) return std::unexpected(type.error());
                if (type->kind != Token::Kind::identifier || type->pointer_depth || !type->template_arguments.empty())
                    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "unsupported explicit base initializer"});
                auto name = std::string(base.size() == 4 ? "$basepack:" : "$baseinit:") + std::string(sources.identifier_table().find(type->name));
                plan.constructor_initializers.push_back({sources.identifier_table().intern(name), {}, span});
                return {};
            }
            const usize member_index = tree.position(entries.at(shift + 2).begin()).token_index;
            plan.constructor_initializers.push_back({tokens[member_index].text, entries.at(shift + 4).id, span});
            return {};
        };
        auto first = append_initializer(initializers, 0, span_of(initializer_node));
        if (!first) return std::unexpected(first.error());
        syntax_node::ID initializer_list = initializers.back().id;
        for (;;) {
            auto tail = tree.children(initializer_list);
            if (tail.empty()) {
                break;
            }

            auto entry = append_initializer(tail, 1, span_of(initializer_list));
            if (!entry) return std::unexpected(entry.error());
            initializer_list = tail.back().id;
        }
    }

    if (conversion_operator) {
        auto target = token_type(function.at(2 + shift).id);
        if (!target) return std::unexpected(target.error());
        plan.result_types.push_back(qualify_type(*target, namespace_prefix, plan.type_parameters));
    } else if (constructor || destructor || deleted || callable || !result_node) {
        plan.result_types.push_back(planned_type{.kind = Token::Kind::kw_void});
    } else {
        auto result = tree.children(result_node);
        if (!result.empty()) {
            usize type_capture = 1;
            if (result.size() > 2 &&
                result.at(1).is_token() &&
                tokens[tree.position(result.at(1).begin()).token_index].kind ==
                    Token::Kind::kw_discard) {
                type_capture = 2;
                plan.discardable = true;
            }

            auto append_result = [&](syntax_child item) -> core::Result<void> {
                if (item.value.terminal == Token::Kind::kw_var) {
                    if (plan.infer_results) return unsupported(item.id, "duplicate var in ordinary result");
                    plan.infer_results = true;
                    return {};
                }
                auto type = token_type(item.id);
                if (!type) return std::unexpected(type.error());
                plan.result_types.push_back(qualify_type(*type, namespace_prefix, plan.type_parameters));
                return {};
            };
            if (auto added = append_result(result.at(type_capture)); !added) return std::unexpected(added.error());

            usize tail_capture = type_capture + 1;
            if (tail_capture < result.size()) {
                syntax_node::ID tail_id = result.at(tail_capture).id;
                for (;;) {
                    auto tail = tree.children(tail_id);
                    if (tail.empty()) {
                        break;
                    }

                    if (auto added = append_result(tail.at(1)); !added) return std::unexpected(added.error());
                    tail_id = tail.at(2).id;
                }
            }
        }
    }

    if (defaulted) {
        if (!owner_class || plan.kind != decl::Function::Kind::Constructor || plan.parameters.size() > 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration_span,
                "only a special constructor may be explicitly defaulted"});
        if (failure_node || initializer_node || (result_node && !tree.children(result_node).empty()))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration_span,
                "defaulted constructor cannot declare a result, failure or member initializer"});
        if (!plan.parameters.empty() && (plan.parameters.front().default_expression ||
            (plan.parameters.front().type.reference_kind != Token::Kind::punc_dollar &&
             plan.parameters.front().type.reference_kind != Token::Kind::punc_ampersand)))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration_span,
                "defaulted copy or move constructor requires an exact reference source without a default argument"});
        if (plan.parameters.empty() || plan.parameters.front().type.reference_kind == Token::Kind::punc_dollar)
            plan.infer_failures = true;
        plan.body_span = plan.span;
    } else if ((!plan.external || plan.abstract_contract) && !plan.deleted) {
        const syntax_node::ID block_node = function.back().id;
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
    if (execution_phase == Token::Kind::kw_meta &&
        (owner_class || plan.has_receiver || plan.kind != decl::Function::Kind::Ordinary ||
         !plan.template_parameters.empty() || plan.external || plan.infer_failures || plan.infer_results ||
         !plan.failure_types.empty() || plan.result_types.size() > 1))
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, plan.span,
            "meta definitions currently require ordinary non-template free functions with one explicit result and no failures"});
    return plan;
}

} // namespace frontend::ast
