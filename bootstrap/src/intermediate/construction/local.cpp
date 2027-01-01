#include "frontend/ast/expr/numeric.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/initializer_list.hpp"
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
        if (type.pointer_depth || !definition || definition->builtin_type != frontend::Token::Kind::none || definition->array_element.class_type)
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
    if (definition->initializer_list_element.class_type) {
        if (!constructor_arguments.empty() &&
            constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::InitializerList>())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "direct initializer_list construction from braces has no defined backing-storage lifetime"});
        if (constructor_arguments.size() > 1 || variable.constructor_dispatch.kind)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "initializer_list construction is infallible and accepts zero arguments or an existing same-type view"});
        auto value = constructor_arguments.empty() ? lower_value_initialization(build, type, span)
            : lower_expression(build, constructor_arguments.front(), type);
        if (!value) return std::unexpected(value.error());
        if (!*value || build.value_types.at(*value) != type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "initializer_list copy requires the same element type"});
        // allocate_local applies the ordinary copy and lifetime rules to the
        // small view; it never duplicates or extends the backing array.
        auto local = allocate_local(build, variable.name, type, *value, span);
        if (!local) return std::unexpected(local.error());
        return {};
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

    if (definition->array_element.class_type) {
        const auto count = definition->array_count;
        const auto element_type = definition->array_element;
        if (constructor_arguments.size() > count)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "too many array initializers"});
        if (!constructor_arguments.empty() && (!variable.has_constructor_initializer ||
            (!element_type.pointer_depth && builtin_kind(element_type) == frontend::Token::Kind::none)))
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "explicit array initialization of non-scalar elements is not lowered"});
        auto initial = lower_value_initialization(build, type, span);
        if (!initial) return std::unexpected(initial.error());
        if (build.value_types.at(*initial) != type) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span, "fallible array construction requires result dispatch"});
        }
        auto local = allocate_local(build, variable.name, type, *initial, span);
        if (!local) return std::unexpected(local.error());
        for (usize index = 0; index < constructor_arguments.size(); ++index) {
            auto value = lower_expression(build, constructor_arguments[index], element_type);
            if (!value) return std::unexpected(value.error());
            if (!*value || build.value_types.at(*value) != element_type)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, constructor_arguments[index].span, "array initializer type mismatch"});
            const auto idx_type = builtin_type(frontend::Token::Kind::kw_usize);
            auto idx = make_value(build, idx_type, span);
            Function::Instruction constant{};
            constant.kind = Function::Instruction::Kind::Integer;
            constant.result = idx; constant.type = idx_type; constant.integer = std::to_string(index); constant.span = span;
            append_instruction(build, std::move(constant));
            Type pointer = element_type;
            ++pointer.pointer_depth;
            auto address = make_value(build, pointer, span);
            Function::Instruction offset{};
            offset.kind = Function::Instruction::Kind::PointerOffset;
            offset.type = pointer; offset.operand_type = element_type; offset.result = address; offset.span = span;
            offset.arguments = {*local, idx};
            append_instruction(build, std::move(offset));
            Function::Instruction store{};
            store.kind = Function::Instruction::Kind::Store;
            store.type = element_type; store.span = span; store.arguments = {address, *value};
            append_instruction(build, std::move(store));
        }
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
        constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::Unary>() &&
        context.expressions.get<frontend::ast::expr::Unary>(constructor_arguments.front()).operation == frontend::Token::Kind::punc_dollar) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(constructor_arguments.front());
        auto argument = inspect_argument(build, constructor_arguments.front());
        if (!argument) return std::unexpected(argument.error());
        bool same_source = argument->location.type == type;
        if (unary.operation == frontend::Token::Kind::punc_dollar && !same_source && !argument->location.address) {
            FunctionBuild probe = build;
            auto location = lower_lvalue(probe, unary.operand);
            same_source = location && location->type == type;
        }
        if (unary.operation == frontend::Token::Kind::punc_dollar && same_source) {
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
    const bool increment_result = constructor_arguments.size() == 1 &&
        constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::Unary>() &&
        [&] {
            const auto operation = context.expressions.get<frontend::ast::expr::Unary>(constructor_arguments.front()).operation;
            return operation == frontend::Token::Kind::punc_plusplus || operation == frontend::Token::Kind::punc_minusminus;
        }();
    if (!variable.constructor_dispatch.kind && constructor_arguments.size() == 1 && (increment_result || constructor_arguments.front().kind == call_kind ||
         constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::ResultDispatch>() ||
         constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::Conversion>() ||
         constructor_arguments.front().kind == context.expressions.kind<frontend::ast::expr::AssociatedBlock>())) {
        auto value = lower_expression(build, constructor_arguments.front());
        if (!value) {
            return std::unexpected(value.error());
        }
        if (!*value && build.function.blocks.at(build.current_block.index()).terminator.kind !=
            Function::BasicBlock::Terminator::Kind::None) return {};
        if (!*value) return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "initializer requires a value"});
        if (build.value_types.at(*value) == type) {
            auto local = allocate_local(build, variable.name, type, *value, span);
            if (!local) {
                return std::unexpected(local.error());
            }
            return {};
        }
        elided_value = *value;
    }

    if (!variable.has_constructor_initializer && constructor_arguments.size() == 1 &&
        !variable.constructor_dispatch.kind) {
        auto value = elided_value ? convert_implicit(build, elided_value, type, span)
                                  : lower_expression(build, constructor_arguments.front(), type);
        if (!value) return std::unexpected(value.error());
        if (!*value || build.value_types.at(*value) != type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "initializer requires an implicit conversion to the object type"});
        auto local = allocate_local(build, variable.name, type, *value, span);
        if (!local) return std::unexpected(local.error());
        return {};
    }
    std::vector<frontend::ast::decl::Function::ID> constructors;
    const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
    const bool has_initializer_list = std::any_of(constructor_arguments.begin(), constructor_arguments.end(), [&](auto argument) {
        return argument.kind == context.expressions.kind<frontend::ast::expr::InitializerList>();
    });
    for (auto method_id : definition->methods) {
        const auto& method = functions.at(method_id.index());
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor ||
            (!has_initializer_list && context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty())) continue;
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
            // Value initialization has completed the actual generated object.
            // Only reuse its existing construction storage, never manufacture
            // a debug-only allocation or treat a result dispatch as receipt.
            const auto storage = build.construction_storage.find(*initial_value);
            const auto completed_address = !variable.constructor_dispatch.kind && storage!=build.construction_storage.end()
                ? storage->second : Value::ID{};
            auto local = allocate_local(build, variable.name, type, *initial_value, span);
            if (!local) {
                return std::unexpected(local.error());
            }
            if (completed_address && *local==completed_address)
                debug_binding(build, build.scopes.back().back(), 0, {}, true);
            return {};
        }
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "no constructor of '" + std::string{sources.identifier_table().find(declaration.name)} +
            "' accepts " + std::to_string(constructor_arguments.size()) + " argument(s)"});
    }
    std::vector<Value::ID> evaluated(constructor_arguments.size());
    std::vector<CallArgument> inspected;
    if (constructors.size() > 1) {
        std::vector<Type> types;
        for (usize i = 0; i < constructor_arguments.size(); ++i) {
            auto info = inspect_argument(build, constructor_arguments[i]);
            if (!info) return std::unexpected(info.error());
            inspected.push_back(*info);
            if (i == 0 && elided_value) evaluated[i] = elided_value;
            else if (!info->location.address && !frontend::ast::is_meta_numeric(context, info->expression) &&
                    info->expression.kind != context.expressions.kind<frontend::ast::expr::Nullptr>()) {
                auto value = lower_expression(build, info->expression);
                if (!value) return std::unexpected(value.error());
                evaluated[i] = *value;
            }
            const auto actual = evaluated[i] ? build.value_types.at(evaluated[i]) : info->location.type;
            if (evaluated[i] && !info->consuming && !info->location.address) {
                if (const auto location = build.designated_values.find(evaluated[i]);
                    location != build.designated_values.end() && location->second) {
                    inspected.back().location = {location->second, actual, build.readonly_designations.contains(evaluated[i])};
                }
            }
            types.push_back(actual);
        }
        const auto& owner_parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
        std::vector<std::pair<frontend::ast::decl::Function::ID, std::vector<usize>>> viable;
        for (auto id : constructors) {
            const auto& candidate = functions.at(id.index());
            if (!context.template_parameter_lists.at(candidate.template_parameters.index()).parameters.empty()) continue;
            const auto& parameters = context.parameter_lists.at(candidate.parameters.index()).types;
            std::vector<usize> ranks;
            for (usize i = 0; i < parameters.size(); ++i) {
                auto parameter = resolve_type(parameters[i], {class_arguments, owner_parameters, declaration.id}, candidate.span);
                if (!parameter) break;
                auto rank = argument_conversion_rank(types[i], *parameter, inspected[i]);
                if (!rank) break;
                ranks.push_back(*rank);
            }
            if (ranks.size() == parameters.size()) viable.emplace_back(id, std::move(ranks));
        }
        constructors.clear();
        for (const auto& candidate : viable) {
            bool dominated = false;
            for (const auto& other : viable) {
                if (candidate.second == other.second) continue;
                bool no_worse = true;
                for (usize i = 0; i < candidate.second.size(); ++i)
                    if (other.second[i] > candidate.second[i]) { no_worse = false; break; }
                if (no_worse) { dominated = true; break; }
            }
            if (!dominated) constructors.push_back(candidate.first);
        }
        if (constructors.empty()) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "no constructor matches these arguments"});
        if (constructors.size() != 1)
            return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "constructor selection is ambiguous"});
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
        const bool marked = constructor_arguments[index].kind == context.expressions.kind<frontend::ast::expr::Unary>() &&
            context.expressions.get<frontend::ast::expr::Unary>(constructor_arguments[index]).operation == frontend::Token::Kind::punc_at;
        if (marked != (parameter_type->reference_access == 2))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, constructor_arguments[index].span, "constructor argument has the wrong mutable access marker"});
        if (marked || (parameter_type->reference_access == 1 && !inspected.empty() && inspected[index].location.address)) {
            auto info = inspected.empty() ? inspect_argument(build, constructor_arguments[index]) : core::Result<CallArgument>{inspected[index]};
            if (!info) return std::unexpected(info.error());
            auto bound = bind_call_reference(build, *info, *parameter_type, constructor_arguments[index].span);
            if (!bound) return std::unexpected(bound.error());
            argument = *bound;
        } else if (evaluated[index] || (index == 0 && elided_value)) {
            argument = evaluated[index] ? evaluated[index] : elided_value;
            if (build.value_types.at(argument) != *parameter_type) {
                auto converted = convert_implicit(build, argument, *parameter_type, constructor_arguments[index].span);
                if (!converted) return std::unexpected(converted.error());
                argument = *converted;
            }
        } else if (parameter_type->reference_access) {
            auto bound = bind_reference(build, constructor_arguments[index], *parameter_type);
            if (!bound) return std::unexpected(bound.error());
            argument = *bound;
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
    if (!variable.constructor_dispatch.kind && !constructor.external && !constructor.native_extern)
        debug_binding(build, build.scopes.back().back(), 0, callee);
    return {};
}

} // namespace intermediate
