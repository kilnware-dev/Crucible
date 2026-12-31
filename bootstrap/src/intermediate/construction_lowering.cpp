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
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/nullptr.hpp"

#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace intermediate {

Value::ID ast_lowerer::allocate_construction_storage(FunctionBuild& build, Type type, SourceSpan span, bool failure_storage) {
    if (build.preferred_construction) {
        const auto preferred = *build.preferred_construction;
        if (preferred.type == type && preferred.span.file == span.file &&
            preferred.span.offset == span.offset && preferred.span.length == span.length) {
            build.preferred_construction.reset();
            return preferred.address;
        }
    }
    auto pointer = type;
    ++pointer.pointer_depth;
    const auto address = make_value(build, pointer, span);
    Function::Instruction allocation{};
    allocation.kind = Function::Instruction::Kind::Allocate;
    allocation.result = address; allocation.type = pointer;
    allocation.operand_type = type; allocation.span = span;
    if (failure_storage && span.file == build.raise_operand.file && span.offset == build.raise_operand.offset &&
        span.length == build.raise_operand.length) {
        allocation.boolean = true;
        build.failure_storage.insert(address);
    }
    append_instruction(build, std::move(allocation));
    return address;
}

// All construction entry points use the constructor's real ABI result.
// The destination is not read or registered as live until the success edge.
core::Result<Value::ID> ast_lowerer::emit_constructor_call(FunctionBuild& build,
    const frontend::ast::decl::Function& constructor, TypeSubstitution substitution,
    Function::ID callee, std::vector<Value::ID> arguments, Type result_type, bool placement, SourceSpan span,
    std::optional<SourceSpan> dependent_result_formation) {
    const auto address = arguments.front();
    // Direct construction already has its caller's lookup context. The member
    // path supplies that proof explicitly before entering signature lookup.
    const auto formation = dependent_result_formation ? *dependent_result_formation :
        (dependent_class_visible(build.value_types.at(address).class_type, span) ? instantiation_lookup : SourceSpan{});
    const auto ordinary = builtin_type(frontend::Token::Kind::kw_void);
    auto transport = resolve_transport(constructor, ordinary, substitution, span);
    if (!transport) return std::unexpected(transport.error());
    if (formation.file) {
        LookupGuard result_lookup(instantiation_lookup, formation);
        record_dependent_result(*transport, span);
    }
    Function::Instruction call{};
    call.kind = Function::Instruction::Kind::Call;
    call.type = *transport;
    call.span = span;
    call.callee = callee;
    call.arguments = std::move(arguments);
    if (!is_void_type(*transport)) call.result = make_value(build, *transport, span);
    const auto outcome = call.result;
    append_instruction(build, std::move(call));

    if (*transport != ordinary) {
        auto finished = finish_call(build, outcome, *transport, ordinary, span, build.failure_storage.contains(address) ? address : Value::ID{});
        if (!finished) return finished;
        if (build.raised_outcomes.contains(outcome)) {
            if (is_void_type(result_type))
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                    "compound dispatch requires an explicit construction expression"});
            build.constructor_outcomes.emplace(outcome, FunctionBuild::ConstructorOutcome {result_type, address, placement});
            return outcome;
        }
    }
    if (is_void_type(result_type)) return Value::ID{};
    if (placement) return address;
    const auto result = make_value(build, result_type, span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load;
    load.result = result;
    load.type = result_type;
    load.span = span;
    load.arguments = {address};
    append_instruction(build, std::move(load));
    build.construction_storage.emplace(result, address);
    return result;
}

core::Result<Value::ID> ast_lowerer::lower_class_constructor_call(FunctionBuild& build,
    const frontend::ast::expr::Call& call_expression, SourceSpan span, std::optional<Type> resolved) {
    if (resolved && initializer_list_element(*resolved).class_type) {
        if (call_expression.arguments.empty()) return lower_value_initialization(build, *resolved, span);
        if (call_expression.arguments.size() == 1 &&
            call_expression.arguments.front().kind == context.expressions.kind<frontend::ast::expr::InitializerList>())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "direct initializer_list construction from braces has no defined backing-storage lifetime"});
        if (call_expression.arguments.size() != 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "initializer_list construction accepts zero arguments or an existing same-type view"});
        auto value = lower_expression(build, call_expression.arguments.front(), *resolved);
        if (!value) return value;
        if (!*value || build.value_types.at(*value) != *resolved)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "initializer_list copy requires the same element type"});
        return copy_for_value(build, *value, span);
    }
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Class>();
    const auto class_kind = context.declarations.kind<frontend::ast::decl::Class>();
    frontend::ast::decl::Class::ID selected_class{};
    if (resolved) {
        if (auto completed = complete_class(*resolved, span); !completed) return std::unexpected(completed.error());
        const auto* definition = program.find(resolved->class_type);
        if (resolved->pointer_depth || resolved->reference_access || !definition || !definition->declaration.index)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "constructor arguments require a class type"});
        selected_class = declarations.at(definition->declaration.index.index()).id;
    } else {
        auto selected = lookup_class(call_expression.source_name, span, true);
        if (!selected) return std::unexpected(selected.error());
        selected_class = *selected;
    }

    const auto& declaration = declarations.at(selected_class.index());
    const auto class_location = sources.declaration_name(declaration.span, declaration.name, core::SemanticKind::class_name);
    sources.mark(span, call_expression.source_name, core::SemanticKind::class_name, false, {}, class_location);
    const auto& class_parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    if (!class_parameters.empty()) {
        auto type = [&]() -> core::Result<Type> {
            if (resolved) return *resolved;
            if (!call_expression.explicit_template_list && build.owner_class != declaration.id)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                    "class template construction requires explicit type arguments"});
            frontend::ast::TypeSyntax syntax{};
            syntax.kind = frontend::ast::TypeSyntax::Kind::Named;
            syntax.name = declaration.name;
            syntax.span = span;
            syntax.template_arguments = call_expression.explicit_arguments;
            const auto syntax_id = context.type_syntax.add(std::move(syntax));
            const auto type_id = context.types.add_dependent({syntax_id});
            return resolve_body_type(build, type_id, span);
        }();
        if (!type) return std::unexpected(type.error());
        if (auto completed = complete_class(*type, span); !completed) return std::unexpected(completed.error());
        if (call_expression.arguments.empty()) return lower_value_initialization(build, *type, span);
        const auto address = allocate_construction_storage(build, *type, span);
        auto call = call_expression;
        auto name = sources.identifier_table().find(declaration.name);
        const auto separator = name.rfind("::");
        if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
        call.source_name = sources.identifier_table().intern(name);
        call.mutable_receiver = true;
        return lower_member_call(build, call, span, *type, address, *type, false);
    }

    InstanceKey class_key{};
    class_key.declaration = {class_kind,
        frontend::ast::Declaration::Index{static_cast<u32>(selected_class.index() + 1)}};
    class_key.definition_lookup = {declaration.span.file, declaration.span.offset};
    const auto [class_request, class_inserted] = request_instance(std::move(class_key), span);
    static_cast<void>(class_inserted);
    const Class::ID class_id = ensure_class_slot(class_request);
    const Type object_type{class_id, 0};
    if (call_expression.arguments.size() == 1 &&
        !(call_expression.arguments.front().kind == context.expressions.kind<frontend::ast::expr::Unary>() &&
          context.expressions.get<frontend::ast::expr::Unary>(call_expression.arguments.front()).operation == frontend::Token::Kind::punc_at)) {
        auto argument = inspect_argument(build, call_expression.arguments.front());
        if (!argument) return std::unexpected(argument.error());
        if (argument->consuming && argument->location.type == object_type) {
            for (auto id : declaration.methods) {
                const auto& method = function(id);
                const auto& types = context.parameter_lists.at(method.parameters.index()).types;
                if (method.kind != frontend::ast::decl::Function::Kind::Constructor || types.size() != 1 ||
                    reference_kind(types.front()) != frontend::Token::Kind::punc_dollar) continue;
                auto source = resolve_type(types.front(), {{}, {}, declaration.id}, span);
                if (!source || source->class_type != object_type.class_type || source->pointer_depth != 1) continue;
                const auto address = allocate_construction_storage(build, object_type, span);
                auto call = call_expression;
                auto name = sources.identifier_table().find(declaration.name);
                const auto separator = name.rfind("::");
                if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
                call.source_name = sources.identifier_table().intern(name);
                call.mutable_receiver = true;
                return lower_member_call(build, call, span, object_type, address, object_type, false);
            }
            auto source = relocate_location(build, argument->expression, false, true);
            if (!source) return std::unexpected(source.error());
            const auto address = allocate_construction_storage(build, object_type, span, true);
            return finish_move(build, object_type, address, source->address, span);
        }
        auto source = copy_source(build, call_expression.arguments.front(), object_type);
        if (!source) return std::unexpected(source.error());
        if (*source) return copy_value(build, object_type, (**source).address, span);
    }

    const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
    const bool has_initializer_list = std::any_of(call_expression.arguments.begin(), call_expression.arguments.end(), [&](auto argument) {
        return argument.kind == context.expressions.kind<frontend::ast::expr::InitializerList>();
    });
    for (auto method_id : declaration.methods) {
        const auto& method = functions.at(method_id.index());
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor ||
            (!has_initializer_list && context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty())) continue;
        const auto address = allocate_construction_storage(build, object_type, span);
        auto call = call_expression;
        auto name = sources.identifier_table().find(declaration.name);
        const auto separator = name.rfind("::");
        if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
        call.source_name = sources.identifier_table().intern(name);
        call.mutable_receiver = true;
        return lower_member_call(build, call, span, object_type, address, object_type, false);
    }
    std::vector<frontend::ast::decl::Function::ID> constructors;
    for (frontend::ast::decl::Function::ID method_id : declaration.methods) {
        const auto& method = functions.at(method_id.index());
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor || !method.parameters) {
            continue;
        }
        if (context.parameter_lists.at(method.parameters.index()).types.size() == call_expression.arguments.size()) {
            constructors.push_back(method_id);
        }
    }

    if (constructors.empty()) {
        if (call_expression.arguments.empty()) {
            return lower_value_initialization(build, object_type, span);
        }
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "no constructor of '" + std::string{sources.identifier_table().find(declaration.name)} +
            "' accepts " + std::to_string(call_expression.arguments.size()) + " argument(s)"});
    }
    std::vector<Value::ID> evaluated(call_expression.arguments.size());
    std::vector<CallArgument> inspected;
    if (constructors.size() > 1) {
        std::vector<Type> types;
        for (usize i = 0; i < call_expression.arguments.size(); ++i) {
            auto argument = inspect_argument(build, call_expression.arguments[i]);
            if (!argument) return std::unexpected(argument.error());
            inspected.push_back(*argument);
            const auto expr = argument->expression;
            if (frontend::ast::is_meta_numeric(context, expr) ||
                expr.kind == context.expressions.kind<frontend::ast::expr::Nullptr>()) {
                types.push_back({});
            } else if (argument->location.address && (argument->consuming || argument->marked)) {
                types.push_back(argument->location.type);
            } else {
                auto value = lower_expression(build, expr);
                if (!value) return value;
                evaluated[i] = *value;
                const auto actual = build.value_types.at(*value);
                if (!argument->consuming && !argument->location.address) {
                    if (const auto location = build.designated_values.find(*value);
                        location != build.designated_values.end() && location->second) {
                        inspected.back().location = {location->second, actual, build.readonly_designations.contains(*value)};
                    }
                }
                types.push_back(actual);
            }
        }
        struct RankedConstructor {
            frontend::ast::decl::Function::ID id;
            std::vector<usize> ranks;
        };
        std::vector<RankedConstructor> viable;
        for (auto id : constructors) {
            const auto& candidate = functions.at(id.index());
            if (!context.template_parameter_lists.at(candidate.template_parameters.index()).parameters.empty()) continue;
            auto mutabilities = deduce_mutabilities(candidate, inspected, true);
            if (!mutabilities) continue;
            RankedConstructor match{id, {}};
            const auto& parameters = context.parameter_lists.at(candidate.parameters.index()).types;
            for (usize i = 0; i < parameters.size(); ++i) {
                auto type = resolve_type(parameters[i], {{}, {}, candidate.owner_class, *mutabilities}, candidate.span);
                if (!type) break;
                if (type->reference_access) {
                    auto designated = *type;
                    designated.remove_pointers();
                    designated.reference_access = 0;
                    if (!inspected[i].location.address || inspected[i].location.type != designated ||
                        ((type->reference_access == 3) != inspected[i].consuming)) break;
                    match.ranks.push_back(0);
                } else if (auto rank = argument_conversion_rank(types[i], *type, inspected[i])) {
                    match.ranks.push_back(*rank);
                } else break;
            }
            if (match.ranks.size() == parameters.size()) viable.push_back(std::move(match));
        }
        constructors.clear();
        for (const auto& candidate : viable) {
            bool dominated = false;
            for (const auto& other : viable) {
                if (candidate.ranks == other.ranks) continue;
                bool no_worse = true;
                for (usize i = 0; i < candidate.ranks.size(); ++i)
                    if (other.ranks[i] > candidate.ranks[i]) { no_worse = false; break; }
                if (no_worse) { dominated = true; break; }
            }
            if (!dominated) constructors.push_back(candidate.id);
        }
        if (constructors.empty())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "no constructor matches these arguments"});
        if (constructors.size() != 1)
            return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "constructor selection is ambiguous"});
    }

    const auto& constructor = functions.at(constructors.front().index());
    sources.mark(span, call_expression.source_name, core::SemanticKind::class_name, false,
        sources.declaration_name(constructor.span, constructor.name, core::SemanticKind::class_name),
        sources.declaration_name(declaration.span, declaration.name, core::SemanticKind::class_name));
    if (constructor.private_member && build.owner_class != constructor.owner_class)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is private"});
    if (!constructor.body.kind)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is deleted"});
    const auto& constructor_parameters = context.template_parameter_lists.at(constructor.template_parameters.index()).parameters;
    if (!constructor_parameters.empty()) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "constructor template deduction is not implemented yet"});
    }

    const auto address = allocate_construction_storage(build, object_type, span, true);

    std::vector<Value::ID> arguments;
    arguments.reserve(call_expression.arguments.size() + 1);
    arguments.push_back(address);
    const auto& parameter_list = context.parameter_lists.at(constructor.parameters.index());
    for (usize index = 0; index < call_expression.arguments.size(); ++index) {
        auto parameter_type = resolve_type(parameter_list.types[index],
            TypeSubstitution{{}, {}, constructor.owner_class}, constructor.span);
        if (!parameter_type) {
            return std::unexpected(parameter_type.error());
        }

        auto info = inspected.empty() ? inspect_argument(build, call_expression.arguments[index]) :
            core::Result<CallArgument>{inspected[index]};
        if (!info) return std::unexpected(info.error());
        if (info->marked != (parameter_type->reference_access == 2))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, call_expression.arguments[index].span, "constructor argument has the wrong mutable access marker"});
        if (requires_explicit_argument_transfer(*parameter_type, *info))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, call_expression.arguments[index].span,
                "passing an existing object by value requires explicit ownership transfer"});
        auto argument = info->marked || (parameter_type->reference_access == 1 && !inspected.empty() && info->location.address)
            ? bind_call_reference(build, *info, *parameter_type, call_expression.arguments[index].span)
            : evaluated[index] && !parameter_type->reference_access
            ? convert_implicit(build, evaluated[index], *parameter_type, call_expression.arguments[index].span)
            : lower_expression(build, call_expression.arguments[index], *parameter_type);
        if (!argument) return argument;
        if (build.value_types.at(*argument) != *parameter_type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, call_expression.arguments[index].span,
                "constructor argument has the wrong type"});
        auto copied = copy_for_value(build, *argument, call_expression.arguments[index].span);
        if (!copied) return std::unexpected(copied.error());
        arguments.push_back(*copied);
    }

    InstanceKey function_key{};
    function_key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(constructors.front().index() + 1)}};
    function_key.owner_arguments = {};
    function_key.definition_lookup = {constructor.span.file, constructor.span.offset};
    const auto [function_request, function_inserted] = request_instance(std::move(function_key), span);
    static_cast<void>(function_inserted);

    return emit_constructor_call(build, constructor, TypeSubstitution{{}, {}, constructor.owner_class},
        ensure_function_slot(function_request), std::move(arguments), object_type, false, span);
}

core::Result<Value::ID> ast_lowerer::lower_value_initialization(FunctionBuild& build, Type type, SourceSpan span) {
    if (type.pointer_depth > 0) {
        const Value::ID result = make_value(build, type, span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::NullPointer;
        instruction.result = result;
        instruction.type = type;
        instruction.span = span;
        append_instruction(build, std::move(instruction));
        return result;
    }

    const ClassDefinition* definition = program.find(type.class_type);
    if (definition == nullptr || definition->incomplete || definition->result_type || is_void_type(type)) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "type cannot be value-initialized"});
    }

    if (const auto* closure = find_lambda(type)) {
        if (!closure->captures.empty())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "capturing closure has no default constructor"});
        const auto result = make_value(build, type, span);
        Function::Instruction zero {};
        zero.kind = Function::Instruction::Kind::ZeroInitialize; zero.type = type; zero.result = result; zero.span = span;
        append_instruction(build, std::move(zero));
        return result;
    }
    if (definition->builtin_type != frontend::Token::Kind::none || definition->initializer_list_element.class_type) {
        // A default list view is empty: null data and zero element count.
        // Zero initialization creates no backing elements or storage ownership.
        const Value::ID result = make_value(build, type, span);
        Function::Instruction instruction{};
        instruction.kind = Function::Instruction::Kind::ZeroInitialize;
        instruction.result = result;
        instruction.type = type;
        instruction.span = span;
        append_instruction(build, std::move(instruction));
        return result;
    }

    if (!definition->layout_complete) {
        auto completed = complete_class(type, span);
        if (!completed) {
            return std::unexpected(completed.error());
        }
        definition = program.find(type.class_type);
    }
    if (definition->array_element.class_type) {
        const auto element=definition->array_element;
        // The primitive integral default constructor is exactly zero and
        // has no per-element lifetime side effects. One native aggregate
        // zero is equivalent to all generated scalar default stores.
        // Leave every record/pointer/user constructor on its prior route.
        if (!element.pointer_depth && !element.reference_access &&
            frontend::numeric_integer_kind(builtin_kind(element)).first) {
            const auto result=make_value(build,type,span);
            Function::Instruction zero{};
            zero.kind=Function::Instruction::Kind::ZeroInitialize;
            zero.type=type;zero.result=result;zero.span=span;
            append_instruction(build,std::move(zero));return result;
        }
        return lower_generated_default(build, type, span);
    }
    const usize class_index = definition->declaration.index.index();
    const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
    if (class_index >= class_declarations.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "value-initialized class has an invalid source declaration"});
    }
    const frontend::ast::decl::Class& class_declaration = class_declarations[class_index];
    const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
    std::vector<frontend::ast::decl::Function::ID> constructors;
    for (frontend::ast::decl::Function::ID method_id : definition->methods) {
        const frontend::ast::decl::Function& method = functions.at(method_id.index());
        const auto& parameters = context.parameter_lists.at(method.parameters.index());
        const auto& template_parameters = context.template_parameter_lists.at(method.template_parameters.index()).parameters;
        if (method.kind == frontend::ast::decl::Function::Kind::Constructor &&
            (parameters.types.empty() || (parameters.defaults.size() == parameters.types.size() && parameters.defaults.front().kind)) &&
            template_parameters.empty()) {
            constructors.push_back(method_id);
        }
    }
    if (constructors.empty()) {
        return lower_generated_default(build, type, span);
    }
    if (constructors.size() != 1) {
        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                           "default constructor selection is ambiguous"});
    }

    const frontend::ast::decl::Function::ID constructor_id = constructors.front();
    const frontend::ast::decl::Function& constructor = functions.at(constructor_id.index());
    if (constructor.private_member && build.owner_class != constructor.owner_class)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is private"});
    if (!constructor.body.kind)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is deleted"});
    const auto address = allocate_construction_storage(build, type, span, true);

    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(constructor_id.index() + 1)}};
    key.owner_arguments = definition->template_arguments;
    key.definition_lookup = {constructor.span.file, constructor.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    static_cast<void>(inserted);

    const auto& owner_parameters = context.template_parameter_lists.at(class_declaration.template_parameters.index()).parameters;
    const TypeSubstitution substitution{definition->template_arguments, owner_parameters, constructor.owner_class};
    std::vector<Value::ID> arguments{address};
    const auto& parameters = context.parameter_lists.at(constructor.parameters.index());
    for (usize index = 0; index < parameters.types.size(); ++index) {
        const auto argument = parameters.defaults[index];
        DefaultArgumentScope default_scope(build, span);
        auto parameter_type = resolve_parameter_at(parameters, index, substitution, constructor.span);
        if (!parameter_type) return std::unexpected(parameter_type.error());
        auto info = inspect_argument(build, argument);
        if (!info) return std::unexpected(info.error());
        if (parameter_type->reference_access) {
            auto value = bind_call_reference(build, *info, *parameter_type, argument.span);
            if (!value) return std::unexpected(value.error());
            arguments.push_back(*value);
        } else {
            if (info->marked)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, argument.span, "unexpected mutable marker on default value argument"});
            auto value = lower_expression(build, argument, *parameter_type);
            if (!value) return std::unexpected(value.error());
            auto copied = copy_for_value(build, *value, argument.span);
            if (!copied) return std::unexpected(copied.error());
            arguments.push_back(*copied);
        }
    }
    return emit_constructor_call(build, constructor, substitution,
        ensure_function_slot(request), std::move(arguments), type, false, span);
}

bool ast_lowerer::is_void_initializer(frontend::ast::Expression::ID expression) const {
    return expression.kind == context.expressions.kind<frontend::ast::expr::Reference>() &&
        sources.identifier_table().find(context.expressions.get<frontend::ast::expr::Reference>(expression).name) == "void";
}

core::Result<Value::ID> ast_lowerer::lower_placement_construction(FunctionBuild& build,
    const frontend::ast::expr::New& original, SourceSpan span) {
    auto construction = original;
    auto expanded = expand_arguments(build, construction.arguments);
    if (!expanded) return std::unexpected(expanded.error());
    construction.arguments = std::move(*expanded);
    auto type = resolve_body_type(build, construction.type, span);
    if (!type) {
        return std::unexpected(type.error());
    }
    if (type->pointer_depth == std::numeric_limits<u32>::max()) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "constructed type pointer depth exceeds the representable range"});
    }

    Type storage_type = *type;
    ++storage_type.pointer_depth;
    // Keep the existing construction ABI's readonly pointer representation,
    // but do not let contextual qualification hide a user's readonly
    // storage designation. Only conversions/offsets emitted while lowering
    // this actual storage expression can recover an original mutable view.
    const auto first_storage_value=build.next_value-1;
    auto storage = lower_expression(build, construction.storage, storage_type);
    if (!storage) {
        return std::unexpected(storage.error());
    }
    if (build.value_types.at(*storage) != storage_type) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, construction.storage.span,
                                           "placement storage has the wrong pointer type"});
    }

    // Placement writes a new object (possibly itself immutable) into
    // mutable storage. A readonly pointer value is not a storage write
    // capability merely because a different alias owns mutable raw bytes.
    // Follow exact compiler-generated non-widening pointer qualification
    // and pointer arithmetic, never an explicit cast or an earlier value
    // defined as readonly outside this storage expression.
    auto authority=*storage;
    bool writable=false;
    while (authority) {
        const auto actual=build.value_types.at(authority);
        auto readonly=actual;readonly.set_mutable_pointee(false);
        if (readonly!=storage_type) break;
        if (actual.mutable_pointee()) {writable=true;break;}
        if (authority.index()<first_storage_value) break;
        const Function::Instruction* definition=nullptr;
        for (usize index=build.function.blocks.size();index>0 && !definition;--index) {
            const auto& block=build.function.blocks.at(index-1);
            for (auto ins=block.instructions.rbegin();ins!=block.instructions.rend();++ins)
                if (ins->result==authority) {definition=&*ins;break;}
        }
        if (!definition || definition->arguments.empty()) break;
        using Kind=Function::Instruction::Kind;
        const auto previous=definition->arguments.front();
        if (!previous || previous.index()>=authority.index()) break; // actual acyclic SSA origin
        const auto source=build.value_types.at(previous);
        if (definition->kind==Kind::Conversion) {
            if (definition->conversion==Function::Instruction::ConversionKind::Explicit ||
                definition->arguments.size()!=1 || source!=definition->operand_type ||
                !source.permits_pointer_qualification(actual)) break;
        } else if (definition->kind==Kind::PointerOffset) {
            if (definition->arguments.size()!=2 || source!=actual) break;
        } else break;
        authority=previous;
    }
    if (!writable)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, construction.storage.span,
            "placement construction requires a mutable storage designation"});

    if (auto completed = complete_class(*type, span); !completed) return std::unexpected(completed.error());
    const ClassDefinition* definition = program.find(type->class_type);
    if (definition == nullptr || is_void_type(*type)) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                           "placement construction requires an object type"});
    }
    const bool scalar_placement = type->pointer_depth || definition->builtin_type != frontend::Token::Kind::none;
    const bool no_initialization = construction.arguments.size() == 1 &&
        is_void_initializer(construction.arguments.front());
    if (no_initialization && !scalar_placement)
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
            "void placement construction currently requires a scalar object type"});
    const auto begin_lifetime = [&] {
        if (program.state_proofs)
            build.function.lifetime_transitions.push_back({build.current_block,
                build.function.blocks.at(build.current_block.index()).instructions.size(), *storage, {}, *type, span, true});
    };
    if (program.state_proofs && (!scalar_placement || storage->index()<first_storage_value)) {
        // A fresh SSA designation lets the verifier bind the new lifetime
        // without changing any existing alias to the old object. Native
        // conversion of the same pointer type is an identity operation.
        const auto fresh=make_value(build,storage_type,span);
        Function::Instruction identity{};
        identity.kind=Function::Instruction::Kind::Conversion;
        identity.result=fresh;identity.type=storage_type;identity.operand_type=storage_type;
        identity.arguments={*storage};identity.span=span;
        append_instruction(build,std::move(identity));
        storage=fresh;
        if (!scalar_placement) begin_lifetime();
    }
    // Explicit no-initialization begins the lifetime without evaluating a
    // void value, performing a store, or materializing a default value.
    if (no_initialization) { begin_lifetime(); return *storage; }
    if (definition->result_type) {
        if (construction.arguments.size() != 1)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "tagged-union construction needs an initializer"});
        auto initial = lower_union_initializer(build, construction.arguments.front(), *type);
        if (!initial) return initial;
        if (!*initial || build.value_types.at(*initial) != *type)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "tagged-union initializer has the wrong type"});
        auto copied = copy_for_value(build, *initial, span);
        if (!copied) return copied;
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = *type;
        store.arguments = {*storage, *copied};
        store.span = span;
        append_instruction(build, std::move(store));
        return *storage;
    }

    if (construction.arguments.size() == 1 &&
        construction.arguments.front().kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(construction.arguments.front());
        if (unary.operation == frontend::Token::Kind::punc_dollar) {
            auto source = relocate_location(build, unary.operand, false, true);
            if (!source) return std::unexpected(source.error());
            if (scalar_placement) begin_lifetime();
            if (source->type != *type)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "relocation requires matching object types"});
            return finish_move(build, *type, *storage, source->address, span, true);
        }
    }
    if (!type->pointer_depth && definition->builtin_type == frontend::Token::Kind::none && construction.arguments.size() == 1) {
        auto source = copy_source(build, construction.arguments.front(), *type);
        if (!source) return std::unexpected(source.error());
        if (*source) return copy_object(build, *type, *storage, (**source).address, span, true);
        definition = program.find(type->class_type);
    }
    if (type->pointer_depth || definition->builtin_type != frontend::Token::Kind::none) {
        if (construction.arguments.size() > 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                               "built-in value construction accepts at most one argument"});
        }
        core::Result<Value::ID> value = construction.arguments.empty()
            ? lower_value_initialization(build, *type, span)
            : lower_expression(build, construction.arguments.front(), *type);
        if (!value) {
            return std::unexpected(value.error());
        }

        begin_lifetime();
        Function::Instruction store{};
        store.kind = Function::Instruction::Kind::Store;
        store.type = *type;
        store.span = span;
        store.arguments = {*storage, *value};
        append_instruction(build, std::move(store));
        return *storage;
    }

    const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
    if (!construction.arguments.empty()) {
        auto name = sources.identifier_table().find(definition->name);
        const auto separator = name.rfind("::");
        if (separator != std::string_view::npos) name.remove_prefix(separator + 2);
        frontend::ast::expr::Call call{};
        call.source_name = sources.identifier_table().intern(name);
        call.arguments = construction.arguments;
        call.mutable_receiver = true;
        return lower_member_call(build, call, span, *type, *storage, storage_type, true);
    }
    std::vector<frontend::ast::decl::Function::ID> constructors;
    for (frontend::ast::decl::Function::ID method_id : definition->methods) {
        const frontend::ast::decl::Function& method = functions.at(method_id.index());
        if (method.kind != frontend::ast::decl::Function::Kind::Constructor ||
            context.parameter_lists.at(method.parameters.index()).types.size() != construction.arguments.size() ||
            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) {
            continue;
        }
        constructors.push_back(method_id);
    }
    if (constructors.empty()) {
        if (construction.arguments.empty()) {
            auto value = lower_value_initialization(build, *type, span);
            if (!value) {
                return std::unexpected(value.error());
            }
            Function::Instruction store{};
            store.kind = Function::Instruction::Kind::Store;
            store.type = *type;
            store.span = span;
            store.arguments = {*storage, *value};
            append_instruction(build, std::move(store));
            return *storage;
        }
        const usize class_index = definition->declaration.index.index();
        const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
        const std::string class_name = class_index < classes.size()
            ? std::string{sources.identifier_table().find(classes[class_index].name)}
            : std::string{"<unknown>"};
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "no constructor of '" + class_name + "' accepts " +
            std::to_string(construction.arguments.size()) + " argument(s)"});
    }
    if (constructors.size() != 1) {
        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                           "placement constructor selection is ambiguous"});
    }

    const frontend::ast::decl::Function::ID constructor_id = constructors.front();
    const frontend::ast::decl::Function& constructor = functions.at(constructor_id.index());
    if (constructor.private_member && build.owner_class != constructor.owner_class)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is private"});
    if (!constructor.body.kind)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected constructor is deleted"});
    if (constructor.return_alternatives.size() > 1)
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                                           "constructor ordinary result alternatives are not implemented"});
    const usize class_index = definition->declaration.index.index();
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    const frontend::ast::decl::Class& owner = classes.at(class_index);
    const auto& owner_parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
    std::vector<TemplateArgument> arguments_for_substitution = definition->template_arguments;
    std::vector<frontend::ast::TemplateParameterList::Parameter> parameters_for_substitution = owner_parameters;
    const auto& constructor_parameters = context.template_parameter_lists.at(constructor.template_parameters.index()).parameters;
    parameters_for_substitution.insert(parameters_for_substitution.end(),
        constructor_parameters.begin(), constructor_parameters.end());
    const auto& parameter_list = context.parameter_lists.at(constructor.parameters.index());
    std::vector<Value::ID> arguments;
    arguments.reserve(construction.arguments.size() + 1);
    arguments.push_back(*storage);
    for (usize index = 0; index < construction.arguments.size(); ++index) {
        auto parameter_type = [&] {
            LookupGuard guard(instantiation_lookup, parameters_for_substitution.empty() ? SourceSpan{} : usage_lookup(span));
            return resolve_type(parameter_list.types[index],
                TypeSubstitution{arguments_for_substitution, parameters_for_substitution, owner.id}, constructor.span);
        }();
        if (!parameter_type) {
            return std::unexpected(parameter_type.error());
        }
        auto argument = lower_expression(build, construction.arguments[index], *parameter_type);
        if (!argument) {
            return std::unexpected(argument.error());
        }
        if (build.value_types.at(*argument) != *parameter_type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, construction.arguments[index].span,
                                               "constructor argument has the wrong type"});
        }
        auto copied = copy_for_value(build, *argument, construction.arguments[index].span);
        if (!copied) return std::unexpected(copied.error());
        arguments.push_back(*copied);
    }

    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(constructor_id.index() + 1)}};
    key.owner_arguments = definition->template_arguments;
    key.definition_lookup = {constructor.span.file, constructor.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    static_cast<void>(inserted);

    return emit_constructor_call(build, constructor,
        TypeSubstitution{arguments_for_substitution, parameters_for_substitution, owner.id},
        ensure_function_slot(request), std::move(arguments), storage_type, true, span);
}

} // namespace intermediate
