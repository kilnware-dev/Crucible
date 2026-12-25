#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/unary.hpp"

#include "frontend/ast/decl/class.hpp"
#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/reference.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace intermediate {

core::Result<void> ast_lowerer::lower_object_construction(FunctionBuild& build,
    const frontend::ast::decl::Variable& variable, Type type, SourceSpan span) {
    std::vector<frontend::ast::Expression::ID> constructor_arguments = variable.constructor_arguments;
    if (variable.initializer.kind && variable.initializer.index) {
        constructor_arguments.push_back(variable.initializer);
    }
    auto expanded = expand_arguments(build, constructor_arguments);
    if (!expanded) return std::unexpected(expanded.error());
    constructor_arguments = std::move(*expanded);

    if (variable.constructor_dispatch.kind) {
        const auto* definition = program.find(type.class_type);
        if (type.pointer_depth || !definition || definition->builtin_type != frontend::Token::Kind::none || definition->array_count)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "constructor dispatch requires class construction"});
    }

    if (type.pointer_depth > 0) {
        Type address_type = type;
        if (address_type.pointer_depth == std::numeric_limits<u32>::max()) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                               "local pointer depth exceeds the representable range"});
        }
        ++address_type.pointer_depth;
        const Value::ID address = make_value(build, address_type, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = address;
        allocation.type = address_type;
        allocation.operand_type = type;
        allocation.span = span;
        append_instruction(build, std::move(allocation));
        if (constructor_arguments.size() > 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "pointer initialization accepts at most one argument"});
        auto initial = constructor_arguments.empty()
            ? lower_value_initialization(build, type, span)
            : lower_expression(build, constructor_arguments.front(), type);
        if (!initial) return std::unexpected(initial.error());
        if (!*initial || build.value_types.at(*initial) != type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "pointer initializer has the wrong type"});
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type; store.span = span; store.arguments = {address, *initial};
        append_instruction(build, std::move(store));
        build.scopes.back().push_back(LocalBinding{variable.name, {}, address, type});
        describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
        return {};
    }

    const ClassDefinition* definition = program.find(type.class_type);
    if (definition == nullptr) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "class type has no registered intermediate definition"});
    }
    const std::vector<TemplateArgument> class_arguments = definition->template_arguments;
    if (definition->builtin_type == frontend::Token::Kind::none && constructor_arguments.size() == 1 &&
        !variable.constructor_dispatch.kind) {
        auto source = copy_source(build, constructor_arguments.front(), type);
        if (!source) return std::unexpected(source.error());
        if (*source) {
            if (!variable.has_constructor_initializer) {
                auto allowed = implicit_copyable(type, span);
                if (!allowed) return std::unexpected(allowed.error());
                if (!*allowed) return std::unexpected(core::Error {core::ErrorCode::SemanticError, span,
                    "implicit copy is unavailable; use explicit construction or relocation"});
            }
            auto copied = copy_value(build, type, (**source).address, span);
            if (!copied) return std::unexpected(copied.error());
            auto local = allocate_local(build, variable.name, type, *copied, span);
            if (!local) return std::unexpected(local.error());
            return {};
        }
        definition = program.find(type.class_type);
    }
    if (definition->builtin_type != frontend::Token::Kind::none) {
        if (!variable.constructor_arguments.empty()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                               "built-in scalar types do not have class constructors"});
        }
        Type address_type = type;
        ++address_type.pointer_depth;
        const Value::ID address = make_value(build, address_type, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = address;
        allocation.type = address_type;
        allocation.operand_type = type;
        allocation.span = span;
        append_instruction(build, std::move(allocation));
        auto initial = lower_value_initialization(build, type, span);
        if (!initial) return std::unexpected(initial.error());
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = type; store.span = span; store.arguments = {address, *initial};
        append_instruction(build, std::move(store));
        build.scopes.back().push_back(LocalBinding{variable.name, {}, address, type});
        describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
        return {};
    }

    if (definition->array_count) {
        if (!constructor_arguments.empty()) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "explicit array initialization is not lowered"});
        }
        auto initial = lower_value_initialization(build, type, span);
        if (!initial) return std::unexpected(initial.error());
        if (build.value_types.at(*initial) != type) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "fallible array construction requires result dispatch"});
        }
        auto local = allocate_local(build, variable.name, type, *initial, span);
        if (!local) return std::unexpected(local.error());
        return {};
    }
    if (find_lambda(type)) {
        if (constructor_arguments.size() > 1 || variable.constructor_dispatch.kind)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "invalid closure initialization"});
        auto value = constructor_arguments.empty() ? lower_value_initialization(build, type, span)
            : lower_expression(build, constructor_arguments.front(), type);
        if (!value) return std::unexpected(value.error());
        if (!*value || build.value_types.at(*value) != type)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "closure initializer has the wrong type"});
        auto local = allocate_local(build, variable.name, type, *value, span);
        if (!local) return std::unexpected(local.error());
        return {};
    }
    if (definition->result_type && !definition->failure_transport) {
        // Tagged unions are semantic types, not classes with source-level
        // constructor declarations. An initializer selects an exact alternative,
        // or provides an already constructed union of the same type.
        if (constructor_arguments.size() != 1 || variable.constructor_dispatch.kind)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "tagged-union construction needs an initializer"});
        const auto alternatives = definition->result_alternatives;
        auto initial = lower_expression(build, constructor_arguments.front());
        if (!initial) return std::unexpected(initial.error());
        const auto initial_type = *initial ? build.value_types.at(*initial) : builtin_type(frontend::Token::Kind::kw_void);
        Value::ID value = *initial;
        if (initial_type != type) {
            const auto alternative = std::find(alternatives.begin(), alternatives.end(), initial_type);
            if (alternative == alternatives.end())
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                    "tagged-union initializer does not match an alternative"});
            auto payload = copy_for_value(build, value, span);
            if (!payload) return std::unexpected(payload.error());
            value = make_value(build, type, span);
            Function::Instruction construct{};
            construct.kind = Function::Instruction::Kind::MakeResult;
            construct.result = value;
            construct.type = type;
            construct.result_alternative_index = static_cast<usize>(alternative - alternatives.begin());
            construct.span = span;
            if (*payload) construct.arguments.push_back(*payload);
            append_instruction(build, std::move(construct));
        }
        auto local = allocate_local(build, variable.name, type, value, span);
        if (!local) return std::unexpected(local.error());
        return {};
    }
    if (!definition->declaration.index) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "class type is missing its source declaration"});
    }
    const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
    const usize class_index = definition->declaration.index.index();
    if (class_index >= class_declarations.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "class type refers to an invalid source declaration"});
    }
    const auto& declaration = class_declarations[class_index];

    if (constructor_arguments.size() == 1 &&
        constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(constructor_arguments.front());
        auto argument = inspect_argument(build, constructor_arguments.front());
        if (!argument) return std::unexpected(argument.error());
        if (unary.operation == frontend::Token::Kind::punc_dollar && argument->location.type == type) {
            auto value = lower_expression(build, constructor_arguments.front(), type);
            if (!value) return std::unexpected(value.error());
            if (build.value_types.at(*value) != type)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "moved initializer has wrong type"});
            auto local = allocate_local(build, variable.name, type, *value, span);
            if (!local) return std::unexpected(local.error());
            return {};
        }
    }
    Value::ID elided_value{};
    const auto call_kind = context.expressions.kind<frontend::ast::expr::Call>();
    if (!variable.constructor_dispatch.kind && constructor_arguments.size() == 1 && (constructor_arguments.front().kind == call_kind ||
         constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::ResultDispatch>() ||
         constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::Conversion>() ||
         constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::AssociatedBlock>())) {
        auto value = lower_expression(build, constructor_arguments.front());
        if (!value) {
            return std::unexpected(value.error());
        }
        if (build.value_types.at(*value) == type) {
            auto local = allocate_local(build, variable.name, type, *value, span);
            if (!local) {
                return std::unexpected(local.error());
            }
            return {};
        }
        elided_value = *value;
    }

    std::vector<frontend::ast::decl::Function::ID> constructors;
    const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
    for (auto method_id : definition->methods) {
        const auto& method = functions.at(method_id.index());
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor ||
            context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
        if (elided_value) return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span,
            "call-result argument in templated constructor requires a named intermediate"});
        Type pointer = type;
        ++pointer.pointer_depth;
        const auto address = make_value(build, pointer, span);
        Function::Instruction allocation{};
        allocation.kind = Function::Instruction::Kind::Allocate;
        allocation.result = address;
        allocation.type = pointer;
        allocation.operand_type = type;
        allocation.span = span;
        append_instruction(build, std::move(allocation));
        auto name = sources.identifier_table().find(definition->name);
        const auto separator = name.rfind("::");
        if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
        frontend::ast::expr::Call call{};
        call.source_name = sources.identifier_table().intern(name);
        call.arguments = constructor_arguments;
        call.mutable_receiver = true;
        const auto saved_capture = build.failure_capture;
        if (variable.constructor_dispatch.kind) build.failure_capture = span;
        auto constructed = lower_member_call(build, call, span, type, address,
            variable.constructor_dispatch.kind ? type : builtin_type(frontend::Token::Kind::kw_void),
            bool(variable.constructor_dispatch.kind));
        build.failure_capture = saved_capture;
        if (!constructed) return std::unexpected(constructed.error());
        if (variable.constructor_dispatch.kind) {
            const auto& dispatch = context.expressions.get<frontend::ast::expr::ResultDispatch>(variable.constructor_dispatch);
            auto handled = dispatch_result(build, dispatch, *constructed, span);
            if (!handled) return std::unexpected(handled.error());
        }
        build.scopes.back().push_back(LocalBinding{variable.name, {}, address, type});
        describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
        initialize_destruction_flag(build, build.scopes.back().back(), span);
        return {};
    }
    for (frontend::ast::decl::Function::ID method_id : definition->methods) {
        const auto& method = functions.at(method_id.index());
        if (method.kind == frontend::ast::decl::Function::Kind::Constructor &&
            method.parameters && context.parameter_lists.at(method.parameters.index()).types.size() ==
                constructor_arguments.size()) {
            constructors.push_back(method_id);
        }
    }

    if (constructors.empty()) {
        if (constructor_arguments.empty()) {
            const auto saved_capture = build.failure_capture;
            if (variable.constructor_dispatch.kind) build.failure_capture = span;
            auto initial_value = lower_value_initialization(build, type, span);
            build.failure_capture = saved_capture;
            if (!initial_value) {
                return std::unexpected(initial_value.error());
            }
            if (variable.constructor_dispatch.kind) {
                const auto& dispatch = context.expressions.get<frontend::ast::expr::ResultDispatch>(variable.constructor_dispatch);
                initial_value = dispatch_result(build, dispatch, *initial_value, span);
                if (!initial_value) return std::unexpected(initial_value.error());
            }
            auto local = allocate_local(build, variable.name, type, *initial_value, span);
            if (!local) {
                return std::unexpected(local.error());
            }
            return {};
        }
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "no constructor of '" + std::string{sources.identifier_table().find(declaration.name)} +
            "' accepts " + std::to_string(constructor_arguments.size()) + " argument(s)"});
    }
    if (constructors.size() != 1) {
        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                           "constructor selection is ambiguous"});
    }

    const auto& constructor = functions.at(constructors.front().index());
    if (constructor.private_member && build.owner_class != constructor.owner_class)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is private"});
    if (!constructor.body.kind)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is deleted"});
    const auto& constructor_parameters = context.template_parameter_lists.at(constructor.template_parameters.index()).parameters;
    if (!constructor_parameters.empty()) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "method template deduction during construction is not implemented yet"});
    }
    const auto& owner_template_parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    std::vector<TemplateArgument> constructor_arguments_for_substitution = class_arguments;
    std::vector<frontend::ast::TemplateParameterList::Parameter> constructor_parameters_for_substitution = owner_template_parameters;
    constructor_parameters_for_substitution.insert(constructor_parameters_for_substitution.end(),
        constructor_parameters.begin(), constructor_parameters.end());
    const auto& parameter_list = context.parameter_lists.at(constructor.parameters.index());

    Type address_type = type;
    if (address_type.pointer_depth == std::numeric_limits<u32>::max()) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "local pointer depth exceeds the representable range"});
    }
    ++address_type.pointer_depth;
    const Value::ID address = make_value(build, address_type, span);
    Function::Instruction allocation{};
    allocation.kind = Function::Instruction::Kind::Allocate;
    allocation.result = address;
    allocation.type = address_type;
    allocation.operand_type = type;
    allocation.span = span;
    append_instruction(build, std::move(allocation));

    std::vector<Value::ID> arguments;
    arguments.reserve(constructor_arguments.size() + 1);
    arguments.push_back(address);
    for (usize index = 0; index < constructor_arguments.size(); ++index) {
        auto parameter_type = [&] {
            LookupGuard guard(instantiation_lookup, constructor_parameters_for_substitution.empty() ? SourceSpan{} : usage_lookup(span));
            return resolve_type(parameter_list.types[index],
                TypeSubstitution{constructor_arguments_for_substitution, constructor_parameters_for_substitution, declaration.id}, constructor.span);
        }();
        if (!parameter_type) {
            return std::unexpected(parameter_type.error());
        }
        Value::ID argument{};
        if (index == 0 && elided_value) {
            argument = elided_value;
        } else {
            auto lowered_argument = lower_expression(build, constructor_arguments[index], *parameter_type);
            if (!lowered_argument) {
                return std::unexpected(lowered_argument.error());
            }
            argument = *lowered_argument;
        }
        if (build.value_types.at(argument) != *parameter_type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError,
                constructor_arguments[index].span, "constructor argument has the wrong type"});
        }
        auto copied = copy_for_value(build, argument, constructor_arguments[index].span);
        if (!copied) return std::unexpected(copied.error());
        arguments.push_back(*copied);
    }

    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(constructors.front().index() + 1)}};
    key.owner_arguments = class_arguments;
    key.definition_lookup = {constructor.span.file, constructor.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    static_cast<void>(inserted);
    const Function::ID callee = ensure_function_slot(request);
    const auto saved_capture = build.failure_capture;
    if (variable.constructor_dispatch.kind) build.failure_capture = span;
    auto constructed = emit_constructor_call(build, constructor,
        TypeSubstitution{constructor_arguments_for_substitution, constructor_parameters_for_substitution, declaration.id},
        callee, std::move(arguments), variable.constructor_dispatch.kind ? type :
            builtin_type(frontend::Token::Kind::kw_void), bool(variable.constructor_dispatch.kind), span);
    build.failure_capture = saved_capture;
    if (!constructed) return std::unexpected(constructed.error());
    if (variable.constructor_dispatch.kind) {
        const auto& dispatch = context.expressions.get<frontend::ast::expr::ResultDispatch>(variable.constructor_dispatch);
        auto handled = dispatch_result(build, dispatch, *constructed, span);
        if (!handled) return std::unexpected(handled.error());
    }

    build.scopes.back().push_back(LocalBinding{variable.name, {}, address, type});
    describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
    initialize_destruction_flag(build, build.scopes.back().back(), span);
    return {};
}

} // namespace intermediate
