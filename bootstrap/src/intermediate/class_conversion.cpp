#include "intermediate/ast_lowerer.hpp"

namespace intermediate {

core::Result<Value::ID> ast_lowerer::lower_class_conversion(FunctionBuild& build, Value::ID operand, Type target, SourceSpan span) {
    auto completed = complete_class(target, span);
    if (!completed) {
        return std::unexpected(completed.error());
    }
    // Resolving constructor parameter types may append to the class table.
    // Keep an independent snapshot rather than a pointer into that vector.
    const auto definition = *program.find(target.class_type);
    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(definition.declaration.index.index());
    const auto& parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    const TypeSubstitution substitution{definition.template_arguments, parameters, owner.id};
    const auto source = build.value_types.at(operand);
    if (!source.pointer_depth && builtin_kind(source) == frontend::Token::Kind::none) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "class-valued conversion arguments require ownership-aware parameter construction"});
    }
    frontend::ast::decl::Function::ID selected{};
    for (auto id : definition.methods) {
        const auto& method = function(id);
        const auto& args = context.parameter_lists.at(method.parameters.index()).types;
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor || args.size() != 1 ||
            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) {
            continue;
        }
        auto parameter = resolve_type(args.front(), substitution, method.span);
        if (!parameter) {
            return std::unexpected(parameter.error());
        }
        if (parameter->reference_access || *parameter != source) {
            continue;
        }
        if (selected) {
            return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "ambiguous conversion constructor"});
        }
        selected = id;
    }
    if (!selected) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "no matching conversion constructor"});
    }
    const auto& constructor = function(selected);
    if (constructor.private_member && build.owner_class != constructor.owner_class)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected conversion constructor is private"});
    if (!constructor.body.kind) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "conversion constructor is unavailable"});
    }

    Type pointer = target;
    ++pointer.pointer_depth;
    const auto address = make_value(build, pointer, span);
    Function::Instruction allocation{};
    allocation.kind = Function::Instruction::Kind::Allocate;
    allocation.result = address;
    allocation.type = pointer;
    allocation.operand_type = target;
    allocation.span = span;
    append_instruction(build, std::move(allocation));

    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(selected.index() + 1)}};
    key.owner_arguments = definition.template_arguments;
    key.definition_lookup = {constructor.span.file, constructor.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    return emit_constructor_call(build, constructor, substitution, ensure_function_slot(request), {address, operand}, target, false, span);
}

} // namespace intermediate
