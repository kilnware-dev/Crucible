#include "intermediate/ast_lowerer.hpp"

namespace intermediate {

core::Result<frontend::ast::decl::Function::ID> ast_lowerer::select_conversion_function(
    Type source, Type target, SourceSpan span, bool implicit) {
    using ID = frontend::ast::decl::Function::ID;
    if (source.pointer_depth || builtin_kind(source) != frontend::Token::Kind::none) return ID {};
    auto completed = complete_class(source, span);
    if (!completed) return std::unexpected(completed.error());
    const auto* cls = program.find(source.class_type);
    if (!cls || !cls->declaration.index || !cls->declaration.kind) return ID {};
    const auto definition = *cls;
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(definition.declaration.index.index());
    const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    ID selected {};
    for (auto id : definition.methods) {
        const auto& method = function(id);
        if (method.kind != frontend::ast::decl::Function::Kind::Operator ||
            !method.has_receiver || (implicit && !method.implicit_constructor) ||
            sources.identifier_table().find(method.name).find("::operator ") == std::string_view::npos ||
            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
        auto result = resolve_function_result(method, {definition.template_arguments, parameters, owner.id}, span);
        if (!result) return std::unexpected(result.error());
        if (*result != target) continue;
        if (selected) return std::unexpected(core::Error {core::ErrorCode::AmbiguousSyntax, span, "ambiguous conversion function"});
        selected = id;
    }
    return selected;
}

core::Result<Value::ID> ast_lowerer::lower_class_conversion(FunctionBuild& build, Value::ID operand, Type target, SourceSpan span, bool implicit) {
    const auto source = build.value_types.at(operand);
    auto selected = select_conversion_function(source, target, span, implicit);
    if (!selected) return std::unexpected(selected.error());
    if (!*selected)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "no matching conversion function; constructors are not conversions"});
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
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
    const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    TypeSubstitution substitution {definition.template_arguments, parameters, owner.id};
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
