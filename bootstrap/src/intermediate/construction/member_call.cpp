#include "frontend/ast/expr/numeric.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/unary.hpp"

#include "frontend/ast/decl/class.hpp"
#include "frontend/ast/decl/function.hpp"
#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/reference.hpp"

#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace intermediate {

core::Result<Value::ID> ast_lowerer::lower_member_call(FunctionBuild& build,
    const frontend::ast::expr::Call& call_expression, SourceSpan span, Type constructed, Value::ID destination,
    Type construction_result, bool placement, std::optional<LValue> resolved_receiver, bool operator_notation) {
    Type receiver_type{};
    Type receiver_object{};
    Value::ID receiver_argument{};
    if (destination) {
        receiver_type = constructed;
        receiver_object = constructed;
        receiver_argument = destination;
    } else if (resolved_receiver) {
        receiver_type = receiver_object = resolved_receiver->type;
        receiver_argument = resolved_receiver->address;
        if (!operator_notation && call_expression.mutable_receiver && resolved_receiver->readonly)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "mutable call on immutable receiver"});
    } else if (call_expression.type_owner) {
        auto owner = resolve_body_type(build, call_expression.type_owner, span);
        if (!owner) return std::unexpected(owner.error());
        receiver_type = *owner;
        receiver_object = *owner;
    } else {
        auto receiver_info = inspect_argument(build, call_expression.receiver);
        if (!receiver_info) return std::unexpected(receiver_info.error());
        if (call_expression.mutable_receiver && (receiver_info->location.readonly ||
            (build.readonly_receiver && call_expression.receiver.kind == context.expressions.kind<frontend::ast::expr::Reference>() &&
             sources.identifier_table().find(context.expressions.get<frontend::ast::expr::Reference>(call_expression.receiver).name) == "this")))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "mutable call on immutable receiver"});
        auto receiver_value = lower_expression(build, call_expression.receiver);
        if (!receiver_value) {
            return std::unexpected(receiver_value.error());
        }

        receiver_type = build.value_types.at(*receiver_value);
        if (!call_expression.indirect_receiver && receiver_type.pointer_depth && !receiver_type.reference_access)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "pointer member access requires -> or explicit indirection"});
        if (call_expression.indirect_receiver && receiver_type.pointer_depth != 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "operator -> requires a single-level object pointer"});
        if (receiver_type.pointer_depth > 1) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                               "member calls require an object or a single-level object pointer"});
        }

        receiver_argument = *receiver_value;
        if (receiver_type.pointer_depth == 0) {
            const auto designated = build.designated_values.find(*receiver_value);
            const auto constructed = build.construction_storage.find(*receiver_value);
            if (designated != build.designated_values.end()) {
                if (call_expression.mutable_receiver && build.readonly_designations.contains(*receiver_value))
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "mutable call on immutable receiver"});
                receiver_argument = designated->second;
            } else if (constructed != build.construction_storage.end()) {
                receiver_argument = constructed->second;
            } else {
                auto location = lower_lvalue(build, call_expression.receiver);
                if (!location) return std::unexpected(location.error());
                if (call_expression.mutable_receiver && location->readonly)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "mutable call on immutable receiver"});
                receiver_argument = location->address;
            }
        }

        receiver_object = receiver_type;
        receiver_object.remove_pointers(receiver_object.pointer_depth);
    }
    if (auto completed = complete_class(receiver_object, span); !completed)
        return std::unexpected(completed.error());
    const ClassDefinition* receiver_class = program.find(receiver_type.class_type);
    if (receiver_class == nullptr || receiver_class->result_type || receiver_class->function_signature ||
        receiver_class->array_element.class_type || receiver_class->builtin_type == frontend::Token::Kind::kw_void)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "member call requires an object"});

    const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
    const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
    frontend::ast::decl::Class primitive_owner{};
    primitive_owner.name = receiver_class->name;
    const auto& owner = receiver_class->declaration.index
        ? class_declarations.at(receiver_class->declaration.index.index()) : primitive_owner;
    const auto owner_parameters = owner.id
        ? context.template_parameter_lists.at(owner.template_parameters.index()).parameters
        : std::vector<frontend::ast::TemplateParameterList::Parameter>{};
    const auto owner_arguments = receiver_class->template_arguments;
    auto methods = receiver_class->methods;
    if (!receiver_class->declaration.index && receiver_class->builtin_type != frontend::Token::Kind::none) {
        const auto prefix = std::string(sources.identifier_table().find(receiver_class->name)) + "::";
        const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
        for (usize i = 0; i < functions.size(); ++i) {
            const auto& fn = functions[i];
            if (!fn.owner_class && sources.identifier_table().find(fn.name).starts_with(prefix) &&
                declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(i + 1)}, fn.span}, span.file, span.offset))
                methods.push_back(frontend::ast::decl::Function::ID{static_cast<u32>(i + 1)});
        }
    }
    const auto& call_arguments = call_expression.arguments;
    const auto integer_kind = context.expressions.kind<frontend::ast::expr::Integer>();
    const auto nullptr_kind = context.expressions.kind<frontend::ast::expr::Nullptr>();

    struct MethodCandidate {
        frontend::ast::decl::Function::ID declaration;
        std::vector<Type> parameter_types;
        std::vector<TemplateArgument> template_arguments;
        std::vector<usize> ranks;
        std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
        bool mutable_receiver{};
    };

    std::vector<Value::ID> argument_values(call_arguments.size());
    std::vector<Type> argument_types(call_arguments.size());
    std::vector<Value::ID> argument_addresses(call_arguments.size());
    std::vector<CallArgument> designations;
    std::vector<bool> deferred_arguments(call_arguments.size());
    for (usize index = 0; index < call_arguments.size(); ++index) {
        auto info = inspect_argument(build, call_arguments[index]);
        if (!info) return std::unexpected(info.error());
        designations.push_back(*info);
        const auto argument = info->expression;
        if (frontend::ast::is_meta_numeric(context, argument) || argument.kind == nullptr_kind) {
            deferred_arguments[index] = true;
            continue;
        }

        argument_addresses[index] = info->location.address;
        if (argument.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
            const auto& ref = context.expressions.get<frontend::ast::expr::Reference>(argument);
            for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend() && !argument_addresses[index]; ++scope)
                for (auto& binding : *scope)
                    if (binding.name == ref.name) { argument_addresses[index] = binding.address; break; }
        }
        if ((info->consuming || info->marked) && info->location.address) {
            argument_types[index] = info->location.type;
            continue;
        }
        if (info->consuming) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, argument.span,
                                               "member-call relocation requires an addressable local"});
        }
        auto value = lower_expression(build, argument);
        if (!value) {
            return std::unexpected(value.error());
        }
        argument_values[index] = *value;
        argument_types[index] = build.value_types.at(*value);
        if (!argument_addresses[index]) {
            if (const auto location = build.designated_values.find(*value);
                location != build.designated_values.end() && location->second) {
                argument_addresses[index] = location->second;
                designations.back().location = {location->second, argument_types[index], build.readonly_designations.contains(*value)};
            }
        }
    }

    std::vector<MethodCandidate> candidates;
    const std::string_view requested_name{sources.identifier_table().find(call_expression.source_name)};
    usize same_name_count = 0;
    usize receiver_method_count = 0;
    usize matching_arity_count = 0;
    usize rejected_type_count = 0;
    std::vector<core::SourceLabel> constraint_rejections;
    for (frontend::ast::decl::Function::ID method_id : methods) {
        const frontend::ast::decl::Function& method = functions.at(method_id.index());
        const std::string_view declared_name{sources.identifier_table().find(method.name)};
        const std::string qualified_suffix = "::" + std::string{requested_name};
        const bool same_name = declared_name == requested_name || declared_name.ends_with(qualified_suffix);
        if (!same_name) {
            continue;
        }
        ++same_name_count;
        if (!build.associated_scopes.empty() && method.private_member && build.owner_class != method.owner_class)
            continue;
        if (method.has_receiver == static_cast<bool>(call_expression.type_owner) ||
            (method.kind == frontend::ast::decl::Function::Kind::Constructor) != static_cast<bool>(destination) ||
            method.kind == frontend::ast::decl::Function::Kind::Destructor ||
            (!operator_notation && !method.receiver_deduced && method.receiver_mutable != call_expression.mutable_receiver) ||
            (operator_notation && resolved_receiver->readonly && method.receiver_mutable)) {
            continue;
        }
        ++receiver_method_count;

        const auto& method_template_parameters = context.template_parameter_lists.at(method.template_parameters.index()).parameters;


        const auto& parameters = context.parameter_lists.at(method.parameters.index());
        const auto* pack_syntax = parameters.types.empty() ? nullptr : type_syntax(parameters.types.back());
        const bool pack = pack_syntax && pack_syntax->pack_expansion;
        const usize fixed = parameters.types.size() - (pack ? 1 : 0);
        if ((!pack && call_arguments.size() > fixed) ||
            (call_arguments.size() < fixed && (parameters.defaults.size() < fixed || !parameters.defaults[call_arguments.size()].kind))) continue;
        ++matching_arity_count;

        MethodCandidate candidate{};
        candidate.declaration = method_id;
        candidate.mutable_receiver = operator_notation
            ? !resolved_receiver->readonly && (method.receiver_deduced || method.receiver_mutable)
            : call_expression.mutable_receiver;
        auto mutabilities = deduce_mutabilities(method, designations, candidate.mutable_receiver);
        if (!mutabilities) continue;
        candidate.mutabilities = std::move(*mutabilities);
        // Deduce method-local type parameters independently of the owner's
        // template parameters. References deduce from the designated object.
        candidate.template_arguments.resize(method_template_parameters.size());
        bool deduced = true;
        for (usize t = 0; t < method_template_parameters.size(); ++t) {
            const auto& parameter = method_template_parameters[t];
            if (parameter.kind != frontend::ast::TemplateParameterList::Parameter::Kind::Type) {
                deduced = false; break;
            }
            if (parameter.pack) {
                if (!pack || pack_syntax->name != parameter.name) { deduced = false; break; }
                auto& slot = candidate.template_arguments[t];
                slot.kind = TemplateArgument::Kind::Pack;
                for (usize i = fixed; i < call_arguments.size(); ++i) {
                    const bool ref = pack_syntax->reference_kind != frontend::Token::Kind::none;
                    auto actual = ref ? designations[i].location.type : argument_types[i];
                    if (actual == Type{} && !ref && designations[i].expression.kind == integer_kind &&
                        !is_floating_literal(designations[i].expression))
                        actual = builtin_type(frontend::Token::Kind::kw_i32);
                    const auto pointers = pack_syntax->pointer_depth - (ref ? 1 : 0);
                    if (actual == Type{} || actual.pointer_depth < pointers) { deduced = false; break; }
                    actual.remove_pointers(pointers);
                    slot.elements.push_back(TemplateArgument{.type = canonical_type(actual)});
                }
                continue;
            }
            for (usize i = 0; i < std::min(fixed, call_arguments.size()); ++i) {
                const auto* syntax = type_syntax(parameters.types[i]);
                if (!syntax || syntax->kind != frontend::ast::TypeSyntax::Kind::TemplateParameter ||
                    syntax->name != parameter.name) continue;
                const bool ref = syntax->reference_kind != frontend::Token::Kind::none;
                auto actual = ref ? designations[i].location.type : argument_types[i];
                if (actual == Type{} && !ref && designations[i].expression.kind == integer_kind &&
                    !is_floating_literal(designations[i].expression))
                    actual = builtin_type(frontend::Token::Kind::kw_i32);
                const auto pointers = syntax->pointer_depth - (ref && syntax->pointer_depth ? 1 : 0);
                if (actual == Type{} || actual.pointer_depth < pointers) { deduced = false; break; }
                actual.remove_pointers(pointers);
                auto canonical = canonical_type(actual);
                auto& slot = candidate.template_arguments[t];
                if (slot.type.class_type && slot.type != canonical) { deduced = false; break; }
                slot.type = canonical;
            }
            if (!candidate.template_arguments[t].type.class_type) deduced = false;
        }
        if (!deduced) continue;
        auto arguments = owner_arguments;
        arguments.insert(arguments.end(), candidate.template_arguments.begin(), candidate.template_arguments.end());
        auto all_parameters = owner_parameters;
        all_parameters.insert(all_parameters.end(), method_template_parameters.begin(), method_template_parameters.end());
        TypeSubstitution substitution{arguments, all_parameters, owner.id, candidate.mutabilities};
        if (!method.requirements.empty() || !method.concept_references.empty()) {
            LookupGuard lookup_guard(instantiation_lookup, all_parameters.empty() ? SourceSpan{} : usage_lookup(span));
            DependentArgumentsGuard dependent_guard(active_dependent_arguments, arguments);
            auto failures = unsatisfied_requirements(method, substitution);
            if (!failures) return std::unexpected(failures.error());
            if (!failures->empty()) {
                constraint_rejections.insert(constraint_rejections.end(), failures->begin(), failures->end());
                continue;
            }
        }
        bool matches = true;
        candidate.ranks.resize(call_arguments.size());
        for (usize index = 0; index < call_arguments.size(); ++index) {
            LookupGuard guard(instantiation_lookup, all_parameters.empty() ? SourceSpan{} : usage_lookup(span));
            auto parameter_type = resolve_parameter_at(parameters, index, substitution, method.span);
            if (!parameter_type) {
                return std::unexpected(parameter_type.error());
            }
            if (deferred_arguments[index]) {
                if (auto rank = argument_conversion_rank({}, *parameter_type, designations[index]))
                    candidate.ranks[index] = *rank;
                else matches = false;
            } else if (parameter_type->reference_access == 1 || parameter_type->reference_access == 2) {
                Type address_type = argument_types[index];
                ++address_type.pointer_depth;
                address_type.reference_access = parameter_type->reference_access;
                if (!argument_addresses[index] || address_type != *parameter_type) matches = false;
            } else if (parameter_type->reference_access == 3) {
                Type designated = *parameter_type;
                designated.reference_access = 0;
                designated.remove_pointers();
                if (!designations[index].consuming || !designations[index].location.address ||
                    designated != argument_types[index]) {
                    matches = false;
                }
            } else if (auto rank = argument_conversion_rank(argument_types[index], *parameter_type, designations[index])) {
                candidate.ranks[index] = *rank;
            } else {
                matches = false;
            }
            candidate.parameter_types.push_back(*parameter_type);
        }
        if (matches) {
            candidates.push_back(std::move(candidate));
        } else {
            ++rejected_type_count;
        }
    }

    if (candidates.empty()) {
        const std::string class_name{sources.identifier_table().find(owner.name)};
        const std::string method_name{sources.identifier_table().find(call_expression.source_name)};
        std::string message = "no visible member function '" + class_name + "::" + method_name +
                              "' accepts " + std::to_string(call_arguments.size()) + " argument(s)";
        core::Error error{core::ErrorCode::SemanticError, span, std::move(message)};
        if (!same_name_count) {
            error.add_help("Declare an accessible member with this name, or check the receiver type and spelling.");
        } else {
            for (auto id : methods) {
                const auto& method = functions.at(id.index());
                if (sources.identifier_table().find(method.name) != class_name + "::" + method_name || method.private_member) continue;
                error.add_label(method.span, "candidate takes " + std::to_string(context.parameter_lists.at(method.parameters.index()).types.size()) +
                    " argument(s)" + (method.receiver_mutable ? " and requires a mutable receiver" : ""));
            }
            error.add_help("Check the argument types, argument count and receiver mutability.");
        }
        for (const auto& rejection : constraint_rejections) error.add_label(rejection.span, rejection.message);
        return std::unexpected(std::move(error));
    }
    std::vector<usize> best;
    for (usize i = 0; i < candidates.size(); ++i) {
        bool dominated = false;
        for (usize j = 0; j < candidates.size() && !dominated; ++j) {
            if (i == j) continue;
            if (candidates[i].ranks == candidates[j].ranks) {
                if (operator_notation && candidates[i].mutable_receiver != candidates[j].mutable_receiver) {
                    dominated = candidates[j].mutable_receiver;
                    continue;
                }
                if (!candidates[i].template_arguments.empty() && candidates[j].template_arguments.empty())
                    dominated = true;
                continue;
            }
            bool no_worse = true;
            for (usize k = 0; k < call_arguments.size(); ++k)
                if (candidates[j].ranks[k] > candidates[i].ranks[k]) { no_worse = false; break; }
            dominated = no_worse;
        }
        if (!dominated) best.push_back(i);
    }
    if (best.size() != 1) {
        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span,
                                           "member function selection is ambiguous"});
    }

    MethodCandidate selected = std::move(candidates[best.front()]);
    if (function(selected.declaration).deleted)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected member function is deleted"});
    if (function(selected.declaration).private_member && build.owner_class != function(selected.declaration).owner_class)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected member function is private"});
    for (usize index = 0; index < call_arguments.size(); ++index) {
        if (designations[index].consuming) {
            const auto parameter = selected.parameter_types[index];
            if (parameter.reference_access == 3) {
                auto source = relocate_location(build, designations[index].expression);
                if (!source) {
                    return std::unexpected(source.error());
                }
                auto reference = qualify_reference(build, source->address, parameter, call_arguments[index].span);
                if (!reference) {
                    return reference;
                }
                argument_values[index] = *reference;
            } else {
                auto value = lower_expression(build, call_arguments[index], parameter);
                if (!value) {
                    return value;
                }
                argument_values[index] = *value;
            }
        } else if (deferred_arguments[index]) {
            auto value = lower_expression(build, call_arguments[index], selected.parameter_types[index]);
            if (!value) {
                return std::unexpected(value.error());
            }
            argument_values[index] = *value;
        } else if (selected.parameter_types[index].reference_access == 1 || selected.parameter_types[index].reference_access == 2) {
            auto reference = qualify_reference(build, argument_addresses[index], selected.parameter_types[index], call_arguments[index].span);
            if (!reference) return reference;
            argument_values[index] = *reference;
        } else {
            auto converted = convert_implicit(build, argument_values[index], selected.parameter_types[index], call_arguments[index].span);
            if (!converted) return converted;
            argument_values[index] = *converted;
        }
        if (!selected.parameter_types[index].reference_access) {
            auto copied = copy_for_value(build, argument_values[index], call_arguments[index].span);
            if (!copied) return std::unexpected(copied.error());
            argument_values[index] = *copied;
        }
    }

    std::vector<TemplateArgument> result_arguments = owner_arguments;
    result_arguments.insert(result_arguments.end(), selected.template_arguments.begin(), selected.template_arguments.end());
    std::vector<frontend::ast::TemplateParameterList::Parameter> result_parameters = owner_parameters;
    const frontend::ast::decl::Function& selected_method = functions.at(selected.declaration.index());
    sources.mark(span, call_expression.source_name, core::SemanticKind::method, false,
        sources.declaration_name(selected_method.span, selected_method.name, core::SemanticKind::method));
    const auto& method_template_parameters = context.template_parameter_lists.at(selected_method.template_parameters.index()).parameters;
    result_parameters.insert(result_parameters.end(), method_template_parameters.begin(), method_template_parameters.end());
    const auto& selected_parameters = context.parameter_lists.at(selected_method.parameters.index());
    const TypeSubstitution default_substitution{result_arguments, result_parameters, owner.id, selected.mutabilities};
    for (usize index = call_arguments.size(); index < selected_parameters.types.size(); ++index) {
        if (index >= selected_parameters.defaults.size() || !selected_parameters.defaults[index].kind) break;
        const auto argument = selected_parameters.defaults[index];
        DefaultArgumentScope default_scope(build);
        auto parameter_type = resolve_parameter_at(selected_parameters, index, default_substitution, selected_method.span);
        if (!parameter_type) return std::unexpected(parameter_type.error());
        auto info = inspect_argument(build, argument);
        if (!info) return std::unexpected(info.error());
        if (parameter_type->reference_access) {
            if ((parameter_type->reference_access == 2) != info->marked || !info->location.address)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, argument.span, "default argument cannot bind to reference parameter"});
            auto value = qualify_reference(build, info->location.address, *parameter_type, argument.span);
            if (!value) return std::unexpected(value.error());
            argument_values.push_back(*value);
        } else {
            auto value = lower_expression(build, argument, *parameter_type);
            if (!value) return std::unexpected(value.error());
            auto copied = copy_for_value(build, *value, argument.span);
            if (!copied) return std::unexpected(copied.error());
            argument_values.push_back(*copied);
        }
    }
    InstanceKey function_key{};
    function_key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index{static_cast<u32>(selected.declaration.index() + 1)}};
    function_key.owner_arguments = owner_arguments;
    function_key.template_arguments = selected.template_arguments;
    function_key.mutabilities = selected.mutabilities;
    function_key.definition_lookup = {selected_method.span.file, selected_method.span.offset};
    const auto [function_request, inserted] = request_instance(std::move(function_key), span);
    static_cast<void>(inserted);

    LookupGuard signature_lookup(instantiation_lookup, result_parameters.empty() ? SourceSpan{} : usage_lookup(span));
    if (destination) {
        if (!selected_method.body.kind)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected constructor is deleted"});
        argument_values.insert(argument_values.begin(), destination);
        return emit_constructor_call(build, selected_method,
            TypeSubstitution{result_arguments, result_parameters, owner.id, selected.mutabilities},
            ensure_function_slot(function_request), std::move(argument_values), construction_result, placement, span);
    }
    auto result_type = resolve_function_result(selected_method,
        TypeSubstitution{result_arguments, result_parameters, owner.id, selected.mutabilities}, selected_method.span);
    if (!result_type) {
        return std::unexpected(result_type.error());
    }

    auto transport = resolve_transport(selected_method, *result_type,
        TypeSubstitution{result_arguments, result_parameters, owner.id, selected.mutabilities}, selected_method.span);
    if (!transport) return std::unexpected(transport.error());
    const Value::ID result = is_void_type(*transport)
        ? Value::ID{} : make_value(build, *transport, span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::Call;
    instruction.result = result;
    instruction.type = *transport;
    instruction.span = span;
    instruction.callee = ensure_function_slot(function_request);
    if (result && selected_method.discardable) build.discardable_calls.insert(result);
    instruction.arguments.reserve(argument_values.size() + 1);
    if (!call_expression.type_owner) {
        if (selected_method.virtual_member) {
            const auto* cls = program.find(receiver_object.class_type);
            const auto slot = std::find_if(cls->virtual_slots.begin(), cls->virtual_slots.end(),
                [&](const auto& entry) { return entry.origin == selected.declaration; });
            if (slot == cls->virtual_slots.end())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "virtual member has no dispatch slot"});
            const auto stable = *slot;
            auto address = virtual_slot_address(build, receiver_object, receiver_argument, stable.path, span);
            if (!address) return std::unexpected(address.error());
            const auto target = make_value(build, stable.signature, span);
            Function::Instruction load{};
            load.kind = Function::Instruction::Kind::Load; load.result = target;
            load.type = stable.signature; load.arguments = {*address}; load.span = span;
            append_instruction(build, std::move(load));
            instruction.kind = Function::Instruction::Kind::IndirectCall;
            instruction.operand_type = stable.signature;
            instruction.arguments.push_back(target);
        }
        instruction.arguments.push_back(receiver_argument);
    }
    instruction.arguments.insert(instruction.arguments.end(), argument_values.begin(), argument_values.end());
    append_instruction(build, std::move(instruction));
    return finish_call(build, result, *transport, *result_type, span);
}

} // namespace intermediate
