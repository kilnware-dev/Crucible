#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

core::Result<void> ast_builder::build_state::parse_class(syntax_node::ID declaration_node, std::string namespace_prefix, bool exported_declaration) {
        auto parsed_class = tree.children(declaration_node);
        const bool templated = !parsed_class.front().is_token();
        const usize name_capture = templated ? 2 : 1;
        const usize fields_capture = templated ? 4 : 3;
        planned_class plan;
        plan.span = span_of(declaration_node);
        plan.exported = exported_declaration;
        auto name_node = parsed_class.at(name_capture).id;
        plan.specialization = tree.get(name_node).kind == syntax_kind::template_type;
        if (plan.specialization) {
            auto pattern = tree.children(name_node);
            if (pattern.size() != 4) return unsupported(name_node, "specialization requires argument patterns");
            auto args = template_arguments(pattern.at(2).id);
            if (!args) return std::unexpected(args.error());
            plan.specialization_arguments = std::move(*args);
            mark_child(pattern.at(0), SK::class_name, true);
            name_node = pattern.at(0).id;
        } else mark_child(parsed_class.at(name_capture), SK::class_name, true);
        plan.name = sources.identifier_table().intern(namespace_prefix + std::string(sources.identifier_table().find(qualified_symbol(name_node))));
        if (!established_scope(sources.identifier_table().find(plan.name)))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, plan.span, "qualified class scope is not declared"});
        const decl::Class::ID owner_class{static_cast<u32>(context.declarations.pool<decl::Class>().size() + classes.size() + 1)};
        if (templated) {
            auto template_parameters = parse_template_parameters(parsed_class.at(0).id);
            if (!template_parameters) {
                return std::unexpected(template_parameters.error());
            }
            plan.template_parameters = std::move(*template_parameters);
            if (!plan.specialization && plan.template_parameters.empty()) return unsupported(declaration_node, "empty template head requires a specialization");
            for (auto& arg : plan.specialization_arguments) arg = qualify_type(arg, namespace_prefix, plan.template_parameters);
            plan.constraint.span = plan.span;
            plan.constraint.name = plan.name;
            plan.constraint.namespace_prefix = namespace_prefix;
            plan.constraint.type_parameters = plan.template_parameters;
            auto constraint = parse_class_constraint(parsed_class.at(0).id, plan.constraint);
            if (!constraint) return std::unexpected(constraint.error());
        }
        if (parsed_class.back().is_token() && parsed_class.back().value.terminal == Token::Kind::punc_semicolon) {
            plan.incomplete = true;
            classes.push_back(std::move(plan));
            return {};
        }
        const auto class_index = classes.size();
        classes.emplace_back();
        const std::string class_scope = std::string(sources.identifier_table().find(plan.name)) + "::";
        bool private_member = false;
        for (auto field_node : tree.children(parsed_class.at(fields_capture).id)) {
            auto field = tree.children(field_node.id);
            if (field.size() == 1 && field.front().is_token() == false &&
                tree.get(field.front().id).kind == syntax_kind::class_declaration) {
                auto result = parse_class(field.front().id, class_scope, exported_declaration);
                if (!result) return result;

                continue;
            }
            if (field.size() == 1 && !field.front().is_token() &&
                tree.get(field.front().id).kind == syntax_kind::type_alias) {
                auto result = parse_alias(field.front().id, class_scope, exported_declaration,
                    plan.template_parameters, private_member ? plan.span : SourceSpan{});
                if (!result) return result;
                continue;
            }
            const bool thread_local_member = field.size() == 3 && field.front().is_token() &&
                field.front().value.terminal == Token::Kind::kw_thread_local;
            if (thread_local_member || (field.size() == 2 && field.front().is_token() &&
                tokens[tree.position(field.front().begin()).token_index].kind == Token::Kind::kw_shared)) {
                if (!plan.template_parameters.empty())
                    return unsupported(field_node.id, "shared data members of class templates are not supported yet");
                auto variable = plan_variable(field.at(thread_local_member ? 2 : 1).id);
                if (!variable) return std::unexpected(variable.error());
                variable->thread_local_storage = thread_local_member;
                variable->declared_type = qualify_type(variable->declared_type, class_scope, {});
                globals.push_back({std::move(*variable), class_scope, exported_declaration, private_member, plan.name});

                continue;
            }
            if (field.size() == 2 && field.front().is_token()) {
                const auto access = tokens[tree.position(field.front().begin()).token_index].kind;
                if (access == Token::Kind::kw_private || access == Token::Kind::kw_public)
                    private_member = access == Token::Kind::kw_private;
            }
            const bool implicit_constructor = field.size() == 2 &&
                field.front().is_token() &&
                tokens[tree.position(field.front().begin()).token_index].kind == Token::Kind::kw_implicit;
            const auto& method_capture = field.at(implicit_constructor ? 1 : 0);
            if ((field.size() == 1 || implicit_constructor) && method_capture.is_token() == false &&
                (tree.get(method_capture.id).kind == syntax_kind::function ||
                 tree.get(method_capture.id).kind == syntax_kind::constructor_function ||
                 tree.get(method_capture.id).kind == syntax_kind::fallible_function ||
                 tree.get(method_capture.id).kind == syntax_kind::destructor_function ||
                 (tree.get(method_capture.id).kind == syntax_kind::operator_function &&
                  [&] {
                      const auto parts = tree.children(method_capture.id);
                      const usize offset = parts.front().is_token() ? 0 : 1;
                      const auto operation = parts.at(2 + offset).value.terminal;
                      return operation == Token::Kind::punc_lbracket ||
                          operation == Token::Kind::punc_star || operation == Token::Kind::punc_arrow;
                  }()) ||
                 (tree.get(method_capture.id).kind == syntax_kind::deleted_function &&
                  tree.children(method_capture.id).at(1).is_token() == false))) {
                auto method = parse_function(method_capture.id, class_scope, exported_declaration,
                                             false, owner_class, plan.template_parameters);
                if (!method) {
                    return std::unexpected(method.error());
                }

                const std::string class_name{sources.identifier_table().find(plan.name)};
                std::string method_name{sources.identifier_table().find(method->name)};
                if (method_name.starts_with(class_scope)) {
                    method_name.erase(0, class_scope.size());
                }
                method->name = sources.identifier_table().intern(class_name + "::" + method_name);

                if (method->kind == decl::Function::Kind::Ordinary) {
                    const usize class_separator = class_name.rfind("::");
                    const std::string_view simple_class_name = class_separator == std::string::npos
                        ? std::string_view{class_name}
                        : std::string_view{class_name}.substr(class_separator + 2);
                    const std::string method_name{sources.identifier_table().find(method->name)};
                    const std::string constructor_suffix = "::" + std::string{simple_class_name};
                    if (method_name.size() >= constructor_suffix.size() &&
                        std::string_view{method_name}.substr(method_name.size() - constructor_suffix.size()) ==
                            constructor_suffix) {
                        method->kind = decl::Function::Kind::Constructor;
                    }
                }

                if (method->defaulted && method->kind != decl::Function::Kind::Constructor)
                    return unsupported(method_capture.id, "only a special constructor may be explicitly defaulted");
                if (method->kind == decl::Function::Kind::Constructor) {
                    auto name = sources.declaration_name(method->span, method->name, SK::method);
                    if (name.file) sources.get(name.file).semantic.at(name.offset).kind = SK::class_name;
                }
                if (implicit_constructor && method->kind != decl::Function::Kind::Constructor)
                    return unsupported(method_capture.id, "implicit requires a constructor");
                method->implicit_constructor = implicit_constructor;
                method->namespace_prefix = namespace_prefix;
                method->private_member = private_member;
                plan.method_indices.push_back(functions.size());
                functions.push_back(std::move(*method));

                continue;
            }
            if ((field.size() != 3 && field.size() != 7) || field.at(0).is_token() ||
                tree.get(field.at(0).id).kind != syntax_kind::type) {

                continue;
            }
            auto type = token_type(field.at(0).id);
            if (!type) {
                return std::unexpected(type.error());
            }
            const auto name_index = tree.position(field.at(1).begin()).token_index;
            mark_token(name_index, SK::property, true);
            if (field.size() == 7) {
                type->suffixes.emplace_back(Token::Kind::punc_lbracket, field.at(3).id);
                auto tail_id = field.at(5).id;
                for (;;) {
                    auto tail = tree.children(tail_id);
                    if (tail.empty()) break;
                    if (tail.size() != 4) return unsupported(tail_id, "expected array dimension");
                    type->suffixes.emplace_back(Token::Kind::punc_lbracket, tail.at(1).id);
                    tail_id = tail.at(3).id;
                }
            }
            plan.fields.push_back({tokens[name_index].text, qualify_type(*type, class_scope, plan.template_parameters),
                                   span_of(field_node.id), private_member});

        }
        classes[class_index] = std::move(plan);
        return {};
}

} // namespace frontend::ast
