#include "frontend/ast/construction/state.hpp"

namespace frontend::ast {

TemplateParameterList::ID ast_builder::build_state::materialize_template_parameters(const std::vector<planned_template_parameter>& parameters, const std::vector<planned_template_parameter>& type_parameters) {
    TemplateParameterList list;
    list.parameters.reserve(parameters.size());
    for (const planned_template_parameter& parameter : parameters) {
        const Type::ID value_type = parameter.kind == TemplateParameterList::Parameter::Kind::Value
            ? materialize_type(parameter.value_type, type_parameters) : Type::ID{};
        const Type::ID default_type = parameter.has_default
            ? materialize_type(parameter.default_type, type_parameters) : Type::ID{};
        list.parameters.push_back({parameter.kind, parameter.name, value_type, default_type, parameter.span, parameter.pack});
    }
    context.template_parameter_lists.push_back(std::move(list));
    return TemplateParameterList::ID{static_cast<u32>(context.template_parameter_lists.size())};
}

void ast_builder::build_state::materialize_requirements(const std::vector<planned_requirement>& requirements, const std::vector<planned_template_parameter>& parameters, std::vector<decl::Function::OperationRequirement>& out) {
    for (const auto& requirement : requirements) {
        decl::Function::OperationRequirement req;
        if (requirement.expression) {
            auto saved_namespace = active_namespace_prefix;
            auto saved_scope = active_type_scope;
            auto saved_parameters = active_type_parameters;
            active_namespace_prefix = requirement.scope;
            active_type_scope = requirement.scope;
            active_type_parameters = parameters;
            req.expression = build_expression(requirement.expression);
            req.expression_scope = sources.identifier_table().intern(requirement.scope + "$requirement");
            active_namespace_prefix = std::move(saved_namespace);
            active_type_scope = std::move(saved_scope);
            active_type_parameters = std::move(saved_parameters);
        }
        if (requirement.owner_type.name || requirement.type_requirement)
            req.owner_type = materialize_type(requirement.owner_type, parameters);
        req.name = requirement.name;
        req.required_member_type = requirement.required_member_type;
        req.has_receiver = requirement.has_receiver;
        req.receiver_mutable = requirement.receiver_mutable;
        req.any_additional_failures = requirement.any_additional_failures;
        req.span = requirement.span;
        for (const auto& type : requirement.parameters)
            req.parameters.push_back(materialize_type(type, parameters));
        for (const auto& type : requirement.results)
            req.results.push_back(materialize_type(type, parameters));
        for (const auto& type : requirement.failures)
            req.failures.push_back(materialize_type(type, parameters));
        out.push_back(std::move(req));
    }
}

std::vector<Declaration::ID> ast_builder::build_state::materialize() {
for (const auto& plan : literal_functions) {
    active_namespace_prefix = active_type_scope = plan.scope;
    active_type_parameters.clear();
    const auto body = build_block(plan.body_span, plan.statements);
    context.literal_functions.push_back({plan.prefix, plan.parameter, plan.scope, plan.span, body, plan.exported});
}
for (const auto& plan : concepts) {
    if (!tree.attributes.empty()) {
        const auto name = std::string(sources.identifier_table().find(plan.name));
        const auto separator = name.rfind("::");
        active_namespace_prefix = active_type_scope =
            separator == std::string::npos ? std::string{} : name.substr(0, separator + 2);
    }
    NamedConcept entry{plan.name, plan.span, plan.exported, materialize_template_parameters(plan.type_parameters, plan.type_parameters), {}};
    materialize_requirements(plan.requirements, plan.type_parameters, entry.requirements);
    context.concepts.push_back(std::move(entry));
    active_type_parameters = plan.type_parameters;
    const auto enclosing = sources.identifier_table().intern(
        std::string(sources.identifier_table().find(plan.name)));
    const auto site = EntitySite{.kind = EntitySite::Kind::Concept, .index = context.concepts.size() - 1,
        .name = plan.name, .span = plan.span};
    attach_attributes(site, enclosing, context.concepts.back().parameters);
    attach_template_attributes(site, plan.type_parameters, 0, enclosing, context.concepts.back().parameters);
}
for (const planned_alias& alias : aliases) {
    if (!tree.attributes.empty()) {
        const auto name = std::string(sources.identifier_table().find(alias.name));
        const auto separator = name.rfind("::");
        active_namespace_prefix = active_type_scope =
            separator == std::string::npos ? std::string{} : name.substr(0, separator + 2);
    }
    context.type_aliases.push_back({alias.name, materialize_type(alias.target, alias.template_parameters), alias.span, alias.exported});
    context.type_aliases.back().template_parameters = materialize_template_parameters(alias.template_parameters, alias.template_parameters);
    context.type_aliases.back().enclosing_parameter_count = alias.enclosing_parameter_count;
    context.type_aliases.back().private_owner = alias.private_owner;
    context.type_aliases.back().enclosing_class = alias.enclosing_class;
    for (const auto& part : alias.alternatives)
        context.type_aliases.back().alternatives.push_back(materialize_type(part, alias.template_parameters));
    active_type_parameters = alias.template_parameters;
    const auto site = EntitySite{.kind = EntitySite::Kind::TypeAlias, .index = context.type_aliases.size() - 1,
        .name = alias.name, .span = alias.span};
    attach_attributes(site, alias.name, context.type_aliases.back().template_parameters);
    attach_template_attributes(site, alias.template_parameters, alias.enclosing_parameter_count,
        alias.name, context.type_aliases.back().template_parameters);
}

std::vector<Declaration::ID> declarations_out;
for (const auto& constant : constants) {
    active_namespace_prefix = constant.scope;
    active_type_scope = constant.scope;
    active_type_parameters.clear();
    context.qualified_constants.push_back({constant.name, materialize_type(constant.type, {}),
        build_expression(constant.initializer), constant.span, constant.exported});
    attach_attributes(EntitySite{.kind = EntitySite::Kind::Constant, .index = context.qualified_constants.size() - 1,
        .name = constant.name, .span = constant.span}, constant.name);
}
for (auto& global : globals) {
    active_namespace_prefix = global.scope;
    active_type_scope = global.scope;
    active_type_parameters.clear();
    auto& variable = global.variable;
    if (variable.type != Token::Kind::none)
        variable.declared_type = qualify_type(variable.declared_type, global.scope, {});
    const auto block = build_block(variable.span, {variable});
    const auto statement = context.statements.get<stmt::Block>(block).statements.front();
    const auto declaration = context.statements.get<stmt::Declaration>(statement).declaration;
    declarations_out.push_back(declaration);
    context.globals.push_back({declaration, statement, qualify_symbol(variable.name, global.scope),
                               global.owner, global.exported, global.private_member, global.foreign_abi, global.external});
}
std::vector<decl::Function::ID> function_ids;
function_ids.reserve(functions.size());
for (const planned_function& function : functions) {
    active_namespace_prefix = function.namespace_prefix;
    active_type_scope = active_namespace_prefix;
    if (function.owner_class) {
        const std::string name(sources.identifier_table().find(function.name));
        active_type_scope = name.substr(0, name.rfind("::") + 2);
    }
    active_type_parameters = function.type_parameters;
    if (context.parameter_lists.size() >= std::numeric_limits<u32>::max() ||
        context.template_parameter_lists.size() >= std::numeric_limits<u32>::max() ||
        context.declarations.pool<decl::Function>().size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("AST function storage exhausted");
    }

    ParameterList parsed_parameters;
    for (const planned_parameter& parameter : function.parameters) {
        parsed_parameters.names.push_back(parameter.name);
        parsed_parameters.types.push_back(materialize_type(parameter.type, function.type_parameters));
        parsed_parameters.defaults.push_back(parameter.default_expression ? build_expression(parameter.default_expression) : Expression::ID{});
    }
    context.parameter_lists.push_back(std::move(parsed_parameters));
    const ParameterList::ID parameter_id{static_cast<u32>(context.parameter_lists.size())};
    const TemplateParameterList::ID template_id = materialize_template_parameters(
        function.template_parameters, function.type_parameters);

    if (!tree.attributes.empty()) {
        attribute_runtime_names.clear();
        for (const auto& parameter : function.parameters)
            attribute_runtime_names.push_back(parameter.name);
        if (function.has_receiver)
            attribute_runtime_names.push_back(sources.identifier_table().intern("this"));
    }
    const auto body = function.deleted ? Statement::ID{} : build_block(function.body_span, function.statements);
    attribute_runtime_names.clear();
    std::vector<Type::ID> result_types;
    result_types.reserve(function.result_types.size());
    for (const planned_type& result_type : function.result_types) {
        result_types.push_back(materialize_type(result_type, function.type_parameters));
    }
    const decl::Function::ID function_id{static_cast<u32>(context.declarations.pool<decl::Function>().size() + 1)};
    context.function_body_scopes.resize(function_id.index()+1);
    context.function_body_scopes[function_id.index()]=function.namespace_prefix;
    decl::Function payload{};
    payload.id = function_id;
    payload.owner_class = function.owner_class;
    payload.kind = function.kind;
    payload.name = function.name;
    payload.template_parameters = template_id;
    payload.parameters = parameter_id;
    for (const auto& argument : function.function_specialization_arguments)
        payload.specialization_arguments.push_back(materialize_type(argument, function.type_parameters));
    payload.return_type = result_types.empty() ? Type::ID{} : result_types.front();
    payload.return_alternatives = std::move(result_types);
    payload.failure_types.reserve(function.failure_types.size());
    for (const planned_type& failure_type : function.failure_types) {
        payload.failure_types.push_back(materialize_type(failure_type, function.type_parameters));
    }
    payload.private_member = function.private_member;
    payload.implicit_constructor = function.implicit_constructor;
    payload.qualified_conversion = function.qualified_conversion;
    payload.virtual_member = function.virtual_member;
    payload.meta_inline = function.meta_inline;
    payload.execution_phase = function.execution_phase;
    payload.override_member = function.override_member;
    payload.defaulted = function.defaulted;
    materialize_requirements(function.requirements, function.type_parameters, payload.requirements);
    for (const auto& reference : function.concept_references) {
        decl::Function::ConceptReference ref{reference.name, {}, reference.span};
        for (const auto& arg : reference.template_arguments) ref.arguments.push_back(materialize_type(arg, function.type_parameters));
        payload.concept_references.push_back(std::move(ref));
    }
    payload.constraint_terms = function.constraint_terms;
    payload.forward_declaration = function.forward_declaration;
    payload.deleted = function.deleted && !function.forward_declaration;
    payload.infer_failures = function.infer_failures;
    payload.infer_results = function.infer_results;
    payload.body = body;
    payload.constructor_initializers.reserve(function.constructor_initializers.size());
    for (const planned_constructor_initializer& initializer : function.constructor_initializers) {
        payload.constructor_initializers.push_back({initializer.member, build_expression(initializer.expression),
                                                     initializer.span});
    }
    payload.has_receiver = function.has_receiver;
    payload.receiver_mutable = function.receiver_mutable;
    payload.receiver_deduced = function.receiver_deduced;
    payload.exported = function.exported;
    payload.external = function.external;
    payload.abstract_contract = function.abstract_contract;
    payload.function_abi = function.function_abi;
    payload.native_extern = function.native_extern;
    payload.c_variadic = function.c_variadic;
    payload.discardable = function.discardable;
    payload.span = function.span;
    auto declaration = context.declarations.emplace<decl::Function>(function.span, std::move(payload));
    declarations_out.push_back(declaration);
    const auto site = EntitySite{.kind = EntitySite::Kind::Function, .declaration = declaration,
        .name = function.name, .span = function.span};
    attach_attributes(site, function.name, template_id);
    attach_template_attributes(site, function.template_parameters, 0, function.name, template_id);
    for (usize i = 0; i < function.parameters.size(); ++i) {
        attach_attributes(EntitySite{.kind = EntitySite::Kind::Parameter, .declaration = declaration,
            .index = i, .name = function.parameters[i].name, .span = function.parameters[i].span},
            function.name, template_id);
        if (!tree.attributes.empty()) attribute_runtime_names.push_back(function.parameters[i].name);
    }
    attribute_runtime_names.clear();
    if (function.receiver_span.file)
        attach_attributes(EntitySite{.kind = EntitySite::Kind::Receiver, .declaration = declaration,
            .span = function.receiver_span}, function.name, template_id);
    function_ids.push_back(function_id);
}
for (const planned_class& parsed_class : classes) {
    if (context.template_parameter_lists.size() >= std::numeric_limits<u32>::max() ||
        context.declarations.pool<decl::Class>().size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("AST class storage exhausted");
    }
    const TemplateParameterList::ID template_id = materialize_template_parameters(
        parsed_class.template_parameters, parsed_class.template_parameters);
    std::vector<decl::Class::Field> fields;
    fields.reserve(parsed_class.fields.size());
    active_namespace_prefix = std::string(sources.identifier_table().find(parsed_class.name)) + "::";
    active_type_scope = active_namespace_prefix;
    active_type_parameters = parsed_class.template_parameters;
    for (const planned_field& field : parsed_class.fields) {
        auto name_expression = field.name_expression ? build_expression(field.name_expression) : Expression::ID{};
        fields.push_back({field.name, materialize_type(field.type, parsed_class.template_parameters), field.span, field.private_member, field.base, name_expression});
    }
    const decl::Class::ID class_id{static_cast<u32>(context.declarations.pool<decl::Class>().size() + 1)};
    std::vector<decl::Function::ID> methods;
    methods.reserve(parsed_class.method_indices.size());
    for (usize method_index : parsed_class.method_indices) {
        methods.push_back(function_ids.at(method_index));
    }
    decl::Class payload{};
    payload.id = class_id;
    payload.name = parsed_class.name;
    payload.template_parameters = template_id;
    payload.specialization = parsed_class.specialization;
    for (const auto& arg : parsed_class.specialization_arguments)
        payload.specialization_arguments.push_back(materialize_type(arg, parsed_class.template_parameters));
    payload.constraint.id = decl::Function::ID{static_cast<u32>(class_id.index() + 1)};
    payload.constraint.name = parsed_class.name;
    payload.constraint.span = parsed_class.span;
    payload.constraint.template_parameters = template_id;
    materialize_requirements(parsed_class.constraint.requirements, parsed_class.template_parameters, payload.constraint.requirements);
    for (const auto& reference : parsed_class.constraint.concept_references) {
        decl::Function::ConceptReference ref{reference.name, {}, reference.span};
        for (const auto& arg : reference.template_arguments)
            ref.arguments.push_back(materialize_type(arg, parsed_class.template_parameters));
        payload.constraint.concept_references.push_back(std::move(ref));
    }
    payload.constraint.constraint_terms = parsed_class.constraint.constraint_terms;
    payload.fields = std::move(fields);
    payload.methods = std::move(methods);
    payload.exported = parsed_class.exported;
    payload.incomplete = parsed_class.incomplete;
    payload.enum_base = parsed_class.enum_base;
    payload.private_owner = parsed_class.private_owner;
    payload.unscoped_enum = parsed_class.unscoped_enum;
    payload.untagged_union = parsed_class.untagged_union;
    payload.enumerators = parsed_class.enumerators;
    payload.span = parsed_class.span;
    auto declaration = context.declarations.emplace<decl::Class>(parsed_class.span, std::move(payload));
    declarations_out.push_back(declaration);
    const auto site = EntitySite{.kind = EntitySite::Kind::Class, .declaration = declaration,
        .name = parsed_class.name, .span = parsed_class.span};
    attach_attributes(site, parsed_class.name, template_id);
    attach_template_attributes(site, parsed_class.template_parameters, 0, parsed_class.name, template_id);
    for (usize i = 0; i < parsed_class.fields.size(); ++i) {
        const auto& field = parsed_class.fields[i];
        attach_attributes(EntitySite{.kind = field.base ? EntitySite::Kind::Base : EntitySite::Kind::Field,
            .declaration = declaration, .index = i, .name = field.name, .span = field.span},
            attribute_scope(), template_id);
    }
    for (usize i = 0; i < parsed_class.enumerator_spans.size(); ++i)
        attach_attributes(EntitySite{.kind = EntitySite::Kind::Enumerator, .declaration = declaration,
            .index = i, .name = parsed_class.enumerators[i].first, .span = parsed_class.enumerator_spans[i]},
            attribute_scope(), template_id);
}
// Qualified member declarations enter the established source type
// just as an in-class declaration does. Selection separately checks their
// declaration visibility.
for (usize i = 0; i < functions.size(); ++i) {
    const auto& function = functions[i];
    if ((function.qualified_conversion || function.qualified_member) && function.owner_class)
        context.declarations.pool<decl::Class>().at(function.owner_class.index()).methods.push_back(function_ids[i]);
}
return declarations_out;
}

} // namespace frontend::ast
