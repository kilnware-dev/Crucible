#include "intermediate/program.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/lexer/lexer.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace intermediate {

core::Result<IdentifierTable::Symbol> ast_lowerer::evaluate_identifier(frontend::ast::Expression::ID expression,
    IdentifierTable::Symbol enclosing, TypeSubstitution substitution, SourceSpan span) {
    auto evaluated = evaluate_constant_expression(expression, builtin_type(frontend::Token::Kind::kw_char, 1),
        enclosing, substitution, span);
    if (!evaluated) return std::unexpected(evaluated.error());
    if (!evaluated->pointer || evaluated->pointer->null)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "identifier splice requires a non-null compile-time string"});
    const auto& text = evaluated->pointer->code_units;
    auto name = frontend::identifier_token(text, sources.identifier_table());
    if (!name)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "identifier splice must form exactly one non-keyword identifier"});
    return *name;
}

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
    ast_lowerer::FormationContextGuard formation_guard(lowerer.dependent_formation_context, queued.formation_context);
    ast_lowerer::DependentArgumentsGuard dependent_guard(lowerer.active_dependent_arguments, queued.key.template_arguments);
    if (queued.key.template_arguments.size() != template_parameters.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                                           "incorrect template argument count for class instance"});
    }

    const Class::ID class_id = lowerer.ensure_class_slot(request);
    auto& slot = lowerer.program.classes.at(class_id.index());
    auto& layouts = lowerer.instance_to_class.layout_dependencies;
    if (layouts.size() <= request.index()) layouts.resize(request.index() + 1);
    auto& dependencies = layouts[request.index()];
    if (slot.layout_complete) {
        lowerer.instantiator.observe_dependencies(dependencies);
        return {};
    }
    if (slot.layout_resolving)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
            "circular class layout dependency"});
    auto capture = lowerer.instantiator.capture_dependencies(dependencies);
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
    definition.untagged_union = declaration.untagged_union;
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
        const TypeSubstitution substitution{queued.key.template_arguments, template_parameters, declaration.id};
        std::optional<Type> source;
        if (!args.empty()) {
            auto resolved = lowerer.resolve_type(args.front(), substitution, method.span);
            if (!resolved) return std::unexpected(resolved.error());
            source = *resolved;
            if (source->class_type != class_id || source->pointer_depth != 1 ||
                (source->reference_access != 1 && source->reference_access != 3))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, method.span,
                    "defaulted special constructor requires an exact-type const or temporary reference"});
        }
        for (auto other_id : declaration.methods) {
            if (other_id == id) continue;
            const auto& other = lowerer.function(other_id);
            if (other.kind != frontend::ast::decl::Function::Kind::Constructor ||
                !lowerer.context.template_parameter_lists.at(other.template_parameters.index()).parameters.empty()) continue;
            const auto& other_args = lowerer.context.parameter_lists.at(other.parameters.index()).types;
            if (other_args.size() != args.size()) continue;
            if (source) {
                auto other_type = lowerer.resolve_type(other_args.front(), substitution, other.span);
                if (!other_type) return std::unexpected(other_type.error());
                if (*other_type != *source) continue;
            }
            core::Error error{core::ErrorCode::SemanticError, method.span,
                "defaulted constructor shall not be redeclared"};
            error.add_label(other.span, "matching constructor declaration");
            return std::unexpected(std::move(error));
        }
    }

    for (const frontend::ast::decl::Class::Field& field : declaration.fields) {
        auto field_name = field.name;
        if (field.name_expression.kind) {
            const auto scope = lowerer.sources.identifier_table().intern(
                std::string(lowerer.sources.identifier_table().find(declaration.name)) + "::$identifier");
            auto name = lowerer.evaluate_identifier(field.name_expression, scope,
                TypeSubstitution{queued.key.template_arguments, template_parameters, declaration.id}, field.span);
            if (!name) return std::unexpected(name.error());
            field_name = *name;
        }
        if (!field.base) {
            for (const auto& prior : definition.fields) {
                if (!prior.base && prior.name == field_name)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "duplicate data member name"});
            }
        }
        std::vector<Type> field_types;
        const auto* syntax = lowerer.type_syntax(field.type);
        if (field.base && syntax && syntax->pack_expansion) {
            usize index = 0;
            while (index < template_parameters.size() && template_parameters[index].name != syntax->name) ++index;
            if (index >= queued.key.template_arguments.size() || queued.key.template_arguments[index].kind != TemplateArgument::Kind::Pack)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "base expansion requires a type pack"});
            for (const auto& element : queued.key.template_arguments[index].elements) {
                if (element.kind != TemplateArgument::Kind::Type)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "base expansion requires class types"});
                auto type = lowerer.materialize_type(element.type, field.span);
                if (!type) return std::unexpected(type.error());
                field_types.push_back(*type);
            }
        } else {
            auto type = lowerer.resolve_type(field.type, TypeSubstitution{queued.key.template_arguments, template_parameters, declaration.id}, field.span);
            if (!type) return std::unexpected(type.error());
            field_types.push_back(*type);
        }
        for (auto& item : field_types) {
        const auto* type = &item;
        if (field.base) {
            const auto* cls = lowerer.program.find(type->class_type);
            if (type->pointer_depth || type->reference_access || !cls || cls->builtin_type != frontend::Token::Kind::none ||
                cls->result_type || cls->function_signature || cls->array_element.class_type || cls->incomplete)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "base must be a complete class type"});
            for (const auto& prior : definition.fields)
                if (prior.base && prior.type == *type)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "duplicate direct base class"});
        }
        if (const auto* field_type = lowerer.program.find(type->class_type); field_type && field_type->incomplete && !type->pointer_depth)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "field requires an object type"});
        if (!type->pointer_depth && !type->reference_access) {
            auto completed = lowerer.complete_class(*type, field.span);
            if (!completed) return std::unexpected(completed.error());
        }
        lowerer.sources.mark_declared_type(lowerer.sources.declaration_name(field.span, field.name, core::SemanticKind::property),
            lowerer.type_definition(*type));
        auto name = field.base ? lowerer.sources.identifier_table().intern("$base." + std::to_string(definition.fields.size())) : field_name;
        definition.fields.push_back({name, *type, field.span, field.base, field.private_member});
        }
    }

    // Inherit one slot per virtual member of each base subobject.
    for (usize index = 0; index < definition.fields.size(); ++index) {
        const auto& field = definition.fields[index];
        if (!field.base) continue;
        for (auto inherited : lowerer.program.find(field.type.class_type)->virtual_slots) {
            inherited.path.insert(inherited.path.begin(), index);
            inherited.implementation_path.insert(inherited.implementation_path.begin(), index);
            definition.virtual_slots.push_back(std::move(inherited));
        }
    }
    const auto leaf = [&](const frontend::ast::decl::Function& method) {
        const auto name = lowerer.sources.identifier_table().find(method.name);
        return std::string(name.substr(name.rfind("::") + 2));
    };
    const auto substitution_for = [&](const frontend::ast::decl::Function& method, Class::ID cls) {
        const auto& owner = declarations.at(method.owner_class.index());
        const auto& args = cls == class_id ? definition.template_arguments : lowerer.program.find(cls)->template_arguments;
        return TypeSubstitution {args, lowerer.context.template_parameter_lists.at(owner.template_parameters.index()).parameters, owner.id};
    };
    const auto signature = [&](const frontend::ast::decl::Function& method, Class::ID cls) -> core::Result<std::vector<Type>> {
        auto subst = substitution_for(method, cls);
        auto result = lowerer.resolve_function_result(method, subst, method.span);
        if (!result) return std::unexpected(result.error());
        auto transport = lowerer.resolve_transport(method, *result, subst, method.span);
        if (!transport) return std::unexpected(transport.error());
        std::vector<Type> types {*transport, Type{cls, 1}};
        const auto& params = lowerer.context.parameter_lists.at(method.parameters.index());
        for (auto param : params.types) {
            auto type = lowerer.resolve_type(param, subst, method.span);
            if (!type) return std::unexpected(type.error());
            types.push_back(*type);
        }
        return types;
    };
    const auto covariance_path = [&](Type derived_result, Type base_result) -> std::optional<std::vector<usize>> {
        if (derived_result == base_result) return std::vector<usize> {};
        const bool covariance = derived_result.pointer_depth == 1 && base_result.pointer_depth == 1 &&
            derived_result.reference_access != 3 && base_result.reference_access != 3 &&
            ((derived_result.reference_access == 0) == (base_result.reference_access == 0)) &&
            (base_result.reference_access != 2 || derived_result.reference_access == 2) &&
            (!base_result.mutable_pointers || derived_result.mutable_pointers);
        if (!covariance) return std::nullopt;
        return lowerer.public_base_path(derived_result.class_type, base_result.class_type);
    };
    // Publish the field layout before resolving signatures which refer to this
    // class through a pointer/reference, without publishing an incomplete slot table.
    lowerer.program.classes.at(class_id.index()).fields = definition.fields;
    const auto inherited_count = definition.virtual_slots.size();
    for (auto id : declaration.methods) {
        const auto& method = lowerer.function(id);
        if (!method.has_receiver || method.kind != frontend::ast::decl::Function::Kind::Ordinary) continue;
        std::vector<std::pair<usize, std::vector<usize>>> matches;
        std::optional<std::vector<Type>> current;
        for (usize i = 0; i < inherited_count; ++i) {
            const auto& slot = definition.virtual_slots[i];
            const auto& inherited = lowerer.function(slot.implementation);
            if (leaf(method) != leaf(inherited) || method.receiver_mutable != inherited.receiver_mutable ||
                method.receiver_deduced != inherited.receiver_deduced) continue;
            if (lowerer.context.parameter_lists.at(method.parameters.index()).types.size() !=
                lowerer.context.parameter_lists.at(inherited.parameters.index()).types.size()) continue;
            if (!current) {
                auto resolved = signature(method, class_id);
                if (!resolved) return std::unexpected(resolved.error());
                current = std::move(*resolved);
            }
            auto prior = signature(inherited, slot.implementation_owner);
            if (!prior) return std::unexpected(prior.error());
            if (!std::equal(current->begin() + 2, current->end(), prior->begin() + 2, prior->end())) continue;
            if (!method.override_member)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, method.span, "matching virtual member requires override"});
            // The final overrider must satisfy the immediately inherited interface
            // as well as the original statically selected interface of this slot.
            if (!covariance_path(current->front(), prior->front()))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, method.span, "incompatible virtual result type"});
            const auto origin_result = lowerer.program.find(slot.signature.class_type)->signature_types.front();
            auto path = covariance_path(current->front(), origin_result);
            if (!path)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, method.span, "incompatible virtual result type"});
            matches.emplace_back(i, std::move(*path));
        }
        if (method.override_member && matches.empty())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, method.span, "override has no matching inherited virtual member"});
        for (auto& [i, result_path] : matches) {
            auto& slot = definition.virtual_slots[i];
            slot.implementation = id;
            slot.implementation_owner = class_id;
            slot.implementation_path.clear();
            slot.result_path = std::move(result_path);
        }
        // Every declaration has a slot with its own static receiver/result
        // interface. In particular, a call through an overriding declaration
        // may observe a different covariant result from a call through its base.
        if (method.virtual_member) {
            if (!current) {
                auto resolved = signature(method, class_id);
                if (!resolved) return std::unexpected(resolved.error());
                current = std::move(*resolved);
            }
            auto pointer = lowerer.intern_function_signature(method.function_abi, std::move(*current), 1);
            const auto field = definition.fields.size();
            definition.fields.push_back({lowerer.sources.identifier_table().intern("$virtual." + std::to_string(field)), pointer, method.span, false, true});
            definition.virtual_slots.push_back({id, id, class_id, {field}, pointer, {}, {}});
        }
    }
    definition.layout_complete = !definition.incomplete;
    lowerer.program.classes.at(class_id.index()) = std::move(definition);
    return {};
}

core::Result<Value::ID> ast_lowerer::virtual_slot_address(FunctionBuild& build, Type type, Value::ID object,
    const std::vector<usize>& path, SourceSpan span) {
    for (auto index : path) {
        const auto* cls = program.find(type.class_type);
        if (!cls || index >= cls->fields.size())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "invalid virtual slot path"});
        auto field = cls->fields[index].type;
        auto pointer = field;
        ++pointer.pointer_depth;
        const auto address = make_value(build, pointer, span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::FieldAddress;
        instruction.result = address; instruction.type = pointer; instruction.operand_type = type;
        instruction.arguments = {object}; instruction.field_index = index; instruction.span = span;
        append_instruction(build, std::move(instruction));
        type = field; object = address;
    }
    return object;
}

core::Result<void> ast_lowerer::initialize_virtual_slots(FunctionBuild& build, Type type, Value::ID object, SourceSpan span) {
    if (type.pointer_depth) return {};
    const auto* cls = program.find(type.class_type);
    if (!cls) return {};
    const auto slots = cls->virtual_slots;
    for (usize index = 0; index < slots.size(); ++index) {
        const auto& slot = slots[index];
        const auto& method = function(slot.implementation);
        const auto* owner = program.find(slot.implementation_owner);
        InstanceKey key{};
        key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
            frontend::ast::Declaration::Index{static_cast<u32>(slot.implementation.index() + 1)}};
        key.owner_arguments = owner->template_arguments;
        key.definition_lookup = {method.span.file, method.span.offset};
        const auto [request, inserted] = request_instance(std::move(key), span);
        const auto target = make_value(build, slot.signature, span);
        Function::Instruction address{};
        address.kind = Function::Instruction::Kind::VirtualFunctionAddress;
        address.result = target; address.type = slot.signature; address.span = span;
        address.operand_type = type; address.field_index = index;
        address.callee = ensure_function_slot(request);
        append_instruction(build, std::move(address));
        auto location = virtual_slot_address(build, type, object, slot.path, span);
        if (!location) return std::unexpected(location.error());
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = slot.signature; store.span = span; store.arguments = {*location, target};
        append_instruction(build, std::move(store));
    }
    return {};
}

} // namespace intermediate

