#include "intermediate/program.hpp"
#include "intermediate/ast_lowerer.hpp"

#include <string>
#include <utility>

namespace intermediate {

core::Result<void> ClassInstance::lower(ast_lowerer& lowerer, InstanceRequest::ID request) {
    const InstanceRequest queued = lowerer.instantiator.get(request);
    const auto& declarations = lowerer.context.declarations.pool<frontend::ast::decl::Class>();
    if (!queued.key.declaration.index) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, {},
                                           "class instance has no declaration identity"});
    }

    const usize declaration_index = queued.key.declaration.index.index();
    if (declaration_index >= declarations.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, {},
            "class instance declaration index " + std::to_string(declaration_index) +
            " is outside the AST class table of size " + std::to_string(declarations.size())});
    }

    const frontend::ast::decl::Class& declaration = declarations[declaration_index];
    const auto& template_parameters = lowerer.context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    ast_lowerer::LookupGuard lookup_guard(lowerer.instantiation_lookup,
        template_parameters.empty() ? SourceSpan{} : queued.use_span);
    ast_lowerer::DependentArgumentsGuard dependent_guard(lowerer.active_dependent_arguments, queued.key.template_arguments);
    if (queued.key.template_arguments.size() != template_parameters.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                                           "incorrect template argument count for class instance"});
    }

    const Class::ID class_id = lowerer.ensure_class_slot(request);
    auto& slot = lowerer.program.classes.at(class_id.index());
    if (slot.layout_complete) return {};
    if (slot.layout_resolving)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
            "circular class layout dependency"});
    slot.layout_resolving = true;
    // Layout completion can change the set of available semantic members.
    // Do not reuse concepts observed while the layout is only partly formed.
    lowerer.invalidate_concepts();
    ++lowerer.concept_layout_depth;
    struct ConceptLayoutGuard {
        usize& depth;
        ~ConceptLayoutGuard() { --depth; }
    } concept_guard {lowerer.concept_layout_depth};
    // Resolving a field may grow the class vector; retain the ID, not a reference.
    struct LayoutGuard {
        Program& program;
        Class::ID id;
        ~LayoutGuard() { program.classes.at(id.index()).layout_resolving = false; }
    } guard{lowerer.program, class_id};
    ClassDefinition definition{};
    definition.id = class_id;
    definition.declaration = {lowerer.context.declarations.kind<frontend::ast::decl::Class>(),
                              queued.key.declaration.index, declaration.span};
    definition.name = declaration.name;
    definition.template_arguments = queued.key.template_arguments;
    if (const auto* selection = lowerer.selected_class(declaration.id, queued.key.template_arguments))
        definition.primary_arguments = selection->arguments;
    definition.span = declaration.span;
    definition.exported = declaration.exported;
    definition.incomplete = declaration.incomplete && declaration.enum_base == frontend::Token::Kind::none;
    if (declaration.enum_base != frontend::Token::Kind::none) {
        definition.scoped_enum = true;
        definition.unscoped_enum = declaration.unscoped_enum;
        definition.builtin_type = declaration.enum_base;
        for (const auto& [name, value] : declaration.enumerators)
            definition.constants.push_back({name, Type{definition.id, 0}, value});
        definition.layout_complete = true;
    }
    definition.fields.reserve(declaration.fields.size());
    definition.methods = declaration.methods;
    for (auto method_id : declaration.methods) {
        const auto& method = lowerer.function(method_id);
        if (method.kind == frontend::ast::decl::Function::Kind::Constructor)
            lowerer.sources.mark_declared_type(
                lowerer.sources.declaration_name(method.span, method.name, core::SemanticKind::class_name),
                lowerer.sources.declaration_name(declaration.span, declaration.name, core::SemanticKind::class_name));
    }

    for (auto id : declaration.methods) {
        const auto& method = lowerer.function(id);
        if (!method.defaulted || method.kind != frontend::ast::decl::Function::Kind::Constructor) continue;
        const auto& args = lowerer.context.parameter_lists.at(method.parameters.index()).types;
        if (args.empty()) continue;
        auto source = lowerer.resolve_type(args.front(),
            TypeSubstitution{queued.key.template_arguments, template_parameters, declaration.id}, method.span);
        if (!source) return std::unexpected(source.error());
        if (source->class_type != class_id || source->pointer_depth != 1 ||
            (source->reference_access != 1 && source->reference_access != 3))
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, method.span,
                "defaulted special constructor requires an exact-type const or temporary reference"});
    }

    // Validate direct failure declarations even when the constructor is never called.
    for (auto id : declaration.methods) {
        const auto& method = lowerer.function(id);
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor ||
            !method.has_receiver || !method.receiver_mutable || method.failure_types.empty()) continue;
        if (!lowerer.context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
        const auto& args = lowerer.context.parameter_lists.at(method.parameters.index()).types;
        if (args.size() != 1 || lowerer.reference_kind(args.front()) != frontend::Token::Kind::punc_dollar) continue;
        auto source = lowerer.resolve_type(args.front(),
            TypeSubstitution{queued.key.template_arguments, template_parameters, declaration.id}, method.span);
        if (!source) return std::unexpected(source.error());
        if (source->class_type == class_id && source->pointer_depth == 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, method.span,
                "move constructor shall not declare failure types"});
    }

    for (const frontend::ast::decl::Class::Field& field : declaration.fields) {
        auto type = lowerer.resolve_type(field.type, TypeSubstitution{queued.key.template_arguments, template_parameters, declaration.id}, field.span);
        if (!type) {
            return std::unexpected(type.error());
        }

        if (const auto* field_type = lowerer.program.find(type->class_type); field_type && field_type->incomplete && !type->pointer_depth)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "field requires an object type"});
        if (!type->pointer_depth && !type->reference_access) {
            auto completed = lowerer.complete_class(*type, field.span);
            if (!completed) return std::unexpected(completed.error());
        }
        lowerer.sources.mark_declared_type(lowerer.sources.declaration_name(field.span, field.name, core::SemanticKind::property),
            lowerer.type_definition(*type));
        definition.fields.push_back({field.name, *type, field.span});
    }

    definition.layout_complete = !definition.incomplete;
    lowerer.program.classes.at(class_id.index()) = std::move(definition);
    return {};
}

} // namespace intermediate

