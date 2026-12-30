#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/numeric.hpp"

#include <algorithm>

namespace intermediate {

core::Result<frontend::ast::decl::Function::ID> ast_lowerer::select_conversion_function(
    Type source, Type target, SourceSpan span, bool implicit) {
    using ID = frontend::ast::decl::Function::ID;
    if (source.pointer_depth || source.reference_access) return ID {};
    auto completed = complete_class(source, span);
    if (!completed) return std::unexpected(completed.error());
    const auto* cls = program.find(source.class_type);
    if (!cls) return ID {};
    const auto definition = *cls;
    using Parameter = frontend::ast::TemplateParameterList::Parameter;
    std::vector<Parameter> parameters;
    frontend::ast::decl::Class::ID owner{};
    auto methods = definition.methods;
    if (definition.declaration.index && definition.declaration.kind) {
        const auto& declared = context.declarations.pool<frontend::ast::decl::Class>().at(definition.declaration.index.index());
        owner = declared.id;
        parameters = context.template_parameter_lists.at(declared.template_parameters.index()).parameters;
    } else if (definition.builtin_type != frontend::Token::Kind::none &&
               definition.builtin_type != frontend::Token::Kind::kw_void) {
        // Primitive-associated conversion functions are ordinary namespace
        // declarations, like other primitive-associated instance functions.
        const auto prefix = std::string(sources.identifier_table().find(definition.name)) + "::operator ";
        const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
        for (const auto& candidate : functions)
            if (candidate.qualified_conversion && !candidate.owner_class &&
                sources.identifier_table().find(candidate.name).starts_with(prefix))
                methods.push_back(candidate.id);
    } else return ID {};
    ID selected {};
    for (auto id : methods) {
        const auto& method = function(id);
        if (method.kind != frontend::ast::decl::Function::Kind::Operator ||
            !method.has_receiver || (implicit && !method.implicit_constructor) ||
            sources.identifier_table().find(method.name).find("::operator ") == std::string_view::npos ||
            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
        if (method.qualified_conversion && !declaration_is_visible({
                context.declarations.kind<frontend::ast::decl::Function>(),
                frontend::ast::Declaration::Index{static_cast<u32>(id.index() + 1)}, method.span}, span.file, span.offset))
            continue;
        auto result = resolve_function_result(method, {definition.template_arguments, parameters, owner}, span);
        if (!result) return std::unexpected(result.error());
        if (*result != target) continue;
        if (selected) return std::unexpected(core::Error {core::ErrorCode::AmbiguousSyntax, span, "ambiguous conversion function"});
        selected = id;
    }
    return selected;
}

core::Result<ast_lowerer::ConstructorConversion> ast_lowerer::select_implicit_constructor(
    Type source, Type target, SourceSpan span, const CallArgument* argument) {
    using F = frontend::ast::decl::Function;
    using P = frontend::ast::TemplateParameterList::Parameter;
    using K = frontend::Token::Kind;
    if (source == target || target.pointer_depth || target.reference_access || source.reference_access) return ConstructorConversion{};
    const auto* cls = program.find(target.class_type);
    if (!cls || !cls->declaration.index || cls->builtin_type != K::none || cls->result_type || cls->function_signature)
        return ConstructorConversion{};
    auto completed = complete_class(target, span);
    if (!completed) return std::unexpected(completed.error());
    const auto definition = *program.find(target.class_type);
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(definition.declaration.index.index());
    const auto& owner_parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    struct RankedConstructor {
        ConstructorConversion conversion;
        usize rank;
        bool generic;
    };
    std::vector<RankedConstructor> viable_constructors;
    for (auto id : definition.methods) {
        const auto& method = function(id);
        if (method.kind != F::Kind::Constructor || !method.implicit_constructor) continue;
        const auto& signature = context.parameter_lists.at(method.parameters.index());
        if (signature.types.empty()) continue;
        bool viable = true;
        for (usize n = 1; n < signature.types.size(); ++n)
            if (n >= signature.defaults.size() || !signature.defaults[n].kind) viable = false;
        if (!viable) continue;
        const auto& own = context.template_parameter_lists.at(method.template_parameters.index()).parameters;
        std::vector<TemplateArgument> bindings;
        const auto* syntax = type_syntax(signature.types.front());
        for (const auto& parameter : own) {
            // Same directly deducible type-parameter pattern as member calls.
            if (parameter.kind != P::Kind::Type || parameter.pack || source == Type{} || !syntax ||
                syntax->kind != frontend::ast::TypeSyntax::Kind::TemplateParameter || syntax->name != parameter.name) {
                viable = false; break;
            }
            const auto pointers = syntax->pointer_depth - (syntax->reference_kind != K::none && syntax->pointer_depth ? 1 : 0);
            if (source.pointer_depth < pointers) { viable = false; break; }
            auto deduced = source;
            deduced.remove_pointers(pointers);
            bindings.push_back(TemplateArgument{.type = canonical_type(deduced)});
        }
        if (!viable) continue;
        auto args = definition.template_arguments;
        args.insert(args.end(), bindings.begin(), bindings.end());
        auto params = owner_parameters;
        params.insert(params.end(), own.begin(), own.end());
        auto mutabilities = argument ? deduce_mutabilities(method, std::span<const CallArgument>(argument, 1), true)
                                     : signature_mutabilities(method, {});
        if (!mutabilities) continue;
        TypeSubstitution substitution{args, params, owner.id, *mutabilities};
        LookupGuard lookup(instantiation_lookup, params.empty() ? SourceSpan{} : usage_lookup(span));
        auto parameter = resolve_type(signature.types.front(), substitution, method.span);
        if (!parameter) continue;
        std::optional<usize> rank;
        if (parameter->reference_access) {
            auto designated = *parameter;
            designated.remove_pointers();
            designated.reference_access = 0;
            // An unmarked implicit conversion cannot request mutable or consuming access.
            if (parameter->reference_access == 1 && source == designated &&
                (!argument || (argument->location.address && !argument->marked && !argument->consuming))) rank = 0;
        } else if (argument) {
            rank = argument_conversion_rank(source, *parameter, *argument, false);
        } else if (source != Type{}) {
            rank = implicit_conversion_rank(source, *parameter, false);
        }
        if (!rank) continue;
        auto requirements = unsatisfied_requirements(method, substitution);
        if (!requirements) return std::unexpected(requirements.error());
        if (!requirements->empty()) continue;
        viable_constructors.push_back({{id, *parameter, std::move(bindings), std::move(*mutabilities)}, *rank, !own.empty()});
    }
    const auto better = [&](const RankedConstructor& left, const RankedConstructor& right) {
        if (left.rank != right.rank) return left.rank < right.rank;
        if (left.generic != right.generic) return !left.generic;
        const auto& lhs = function(left.conversion.declaration);
        const auto& rhs = function(right.conversion.declaration);
        return constraint_implies(lhs, rhs) && !constraint_implies(rhs, lhs);
    };
    ConstructorConversion selected{};
    for (const auto& candidate : viable_constructors) {
        if (std::any_of(viable_constructors.begin(), viable_constructors.end(),
            [&](const auto& other) { return better(other, candidate); })) continue;
        if (selected.declaration)
            return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "ambiguous implicit constructor"});
        selected = candidate.conversion;
    }
    return selected;
}

core::Result<Value::ID> ast_lowerer::lower_constructor_conversion(FunctionBuild& build, Value::ID operand,
    Type target, const ConstructorConversion& selected, SourceSpan span, LValue source_location, Value::ID temporary_flag) {
    const auto& constructor = function(selected.declaration);
    if (constructor.deleted || (!constructor.body.kind && !constructor.defaulted))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected implicit constructor is deleted or unavailable"});
    if (constructor.private_member && build.owner_class != constructor.owner_class)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected implicit constructor is private"});
    const auto definition = *program.find(target.class_type);
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(constructor.owner_class.index());
    auto parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    const auto& own = context.template_parameter_lists.at(constructor.template_parameters.index()).parameters;
    parameters.insert(parameters.end(), own.begin(), own.end());
    auto arguments = definition.template_arguments;
    arguments.insert(arguments.end(), selected.arguments.begin(), selected.arguments.end());
    TypeSubstitution substitution{arguments, parameters, owner.id, selected.mutabilities};
    const auto address = allocate_construction_storage(build, target, span);
    Value::ID argument{};
    if (selected.parameter.reference_access) {
        if (!source_location.address) {
            const auto designated = build.designated_values.find(operand);
            if (designated != build.designated_values.end()) source_location.address = designated->second;
        }
        if (!source_location.address)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "implicit constructor requires an existing object reference"});
        auto reference = qualify_reference(build, source_location.address, selected.parameter, span);
        if (!reference) return reference;
        argument = *reference;
    } else {
        if (!implicit_conversion_rank(build.value_types.at(operand), selected.parameter, false))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "implicit constructor argument requires another user-defined conversion"});
        auto converted = convert_implicit(build, operand, selected.parameter, span);
        if (!converted) return converted;
        if (temporary_flag) set_destruction_flag(build, temporary_flag, false, span);
        auto copied = copy_for_value(build, *converted, span);
        if (!copied) return copied;
        argument = *copied;
    }
    std::vector<Value::ID> call_arguments{address, argument};
    const auto& signature = context.parameter_lists.at(constructor.parameters.index());
    for (usize n = 1; n < signature.types.size(); ++n) {
        DefaultArgumentScope scope(build, span);
        auto parameter = resolve_parameter_at(signature, n, substitution, constructor.span);
        if (!parameter) return std::unexpected(parameter.error());
        auto value = parameter->reference_access ? bind_reference(build, signature.defaults[n], *parameter)
                                                  : lower_expression(build, signature.defaults[n], *parameter);
        if (!value) return value;
        if (!parameter->reference_access) {
            auto copied = copy_for_value(build, *value, span);
            if (!copied) return copied;
            value = copied;
        }
        call_arguments.push_back(*value);
    }
    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(selected.declaration.index() + 1)}};
    key.owner_arguments = definition.template_arguments;
    key.template_arguments = selected.arguments;
    key.mutabilities = selected.mutabilities;
    key.definition_lookup = {constructor.span.file, constructor.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    // The conversion itself is not a user-written dispatch operand when
    // nested in another call. Its failures propagate through the enclosing
    // function, rather than yielding a transport where a value is required.
    return emit_constructor_call(build, constructor, substitution, ensure_function_slot(request),
        std::move(call_arguments), target, false, span);
}

core::Result<Value::ID> ast_lowerer::lower_class_conversion(FunctionBuild& build, Value::ID operand, Type target, SourceSpan span, bool implicit) {
    const auto source = build.value_types.at(operand);
    auto selected = select_conversion_function(source, target, span, implicit);
    if (!selected) return std::unexpected(selected.error());
    if (!*selected)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "no matching conversion function"});
    const auto& method = function(*selected);
    if (method.deleted || !method.body.kind)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected conversion function is deleted or unavailable"});
    if (method.private_member && build.owner_class != method.owner_class)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected conversion function is private"});
    auto receiver = operator_receiver(build, operand, span);
    if (!receiver) return std::unexpected(receiver.error());
    if (receiver->readonly && method.receiver_mutable)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "conversion requires mutable receiver"});
    const auto definition = *program.find(source.class_type);
    std::vector<frontend::ast::TemplateParameterList::Parameter> parameters;
    if (method.owner_class) {
        const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
        parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    }
    TypeSubstitution substitution {definition.template_arguments, parameters, method.owner_class};
    auto transport = resolve_transport(method, target, substitution, span);
    if (!transport) return std::unexpected(transport.error());
    InstanceKey key {};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index {static_cast<u32>(selected->index() + 1)}};
    key.owner_arguments = definition.template_arguments;
    key.definition_lookup = {method.span.file, method.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    const auto result = make_value(build, *transport, span);
    Function::Instruction call {};
    call.kind = Function::Instruction::Kind::Call;
    call.result = result;
    call.type = *transport;
    call.callee = ensure_function_slot(request);
    call.span = span;
    call.arguments = {receiver->address};
    append_instruction(build, std::move(call));
    return finish_call(build, result, *transport, target, span);
}

} // namespace intermediate
