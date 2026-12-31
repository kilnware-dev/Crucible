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
    // A receiver is evaluated before arguments. Capture its current lexical
    // generation even when resolved directly or via an operator fallback.
    // Construction destinations intentionally retain their owner identity.
    if (!destination && receiver_argument)
        receiver_argument = snapshot_owned_local_address(build, receiver_argument, span);
    if (auto completed = complete_class(receiver_object, span); !completed)
        return std::unexpected(completed.error());
    const ClassDefinition* receiver_class = program.find(receiver_type.class_type);
    if (receiver_class == nullptr || receiver_class->result_type || receiver_class->function_signature ||
        receiver_class->array_element.class_type || receiver_class->builtin_type == frontend::Token::Kind::kw_void)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "member call requires an object"});

    if (receiver_class->initializer_list_element.class_type) {
        const auto name = sources.identifier_table().find(call_expression.source_name);
        if (!receiver_argument || destination || call_expression.type_owner || call_expression.mutable_receiver ||
            !call_expression.arguments.empty() || call_expression.explicit_template_list ||
            (name != "data" && name != "size"))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                "initializer_list exposes only read-only data() and size()"});
        const usize index = name == "data" ? 0 : 1;
        const auto field = receiver_class->fields[index].type;
        auto address_type = field;
        ++address_type.pointer_depth;
        const auto address = make_value(build, address_type, span);
        Function::Instruction access{};
        access.kind = Function::Instruction::Kind::FieldAddress;
        access.result = address;
        access.type = address_type;
        access.operand_type = receiver_object;
        access.field_index = index;
        access.span = span;
        access.arguments = {receiver_argument};
        append_instruction(build, std::move(access));
        const auto result = make_value(build, field, span);
        Function::Instruction load{};
        load.kind = Function::Instruction::Kind::Load;
        load.result = result;
        load.type = field;
        load.span = span;
        load.arguments = {address};
        append_instruction(build, std::move(load));
        return result;
    }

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
    // In a construction expression the explicit list has already selected
    // the class specialization (or alias target), not a constructor template.
    const bool explicit_method_list = !destination && call_expression.explicit_template_list;
    const std::span<const frontend::ast::Type::ID> explicit_arguments = destination
        ? std::span<const frontend::ast::Type::ID>{}
        : std::span<const frontend::ast::Type::ID>{call_expression.explicit_arguments};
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
    std::vector<CallArgument> designations(call_arguments.size());
    std::vector<bool> deferred_arguments(call_arguments.size());
    const auto initializer_list_kind = context.expressions.kind<frontend::ast::expr::InitializerList>();
    const bool replay_arguments = std::any_of(call_arguments.begin(), call_arguments.end(), [&](auto argument) {
        return argument.kind == initializer_list_kind;
    });
    std::optional<FunctionBuild> selection_probe;
    std::vector<Type> probe_failures, probe_results;
    if (replay_arguments) {
        selection_probe.emplace(build);
        if (build.failure_probe) {
            probe_failures = *build.failure_probe;
            selection_probe->failure_probe = &probe_failures;
        }
        if (build.result_probe) {
            probe_results = *build.result_probe;
            selection_probe->result_probe = &probe_results;
        }
    }
    auto& selection_build = selection_probe ? *selection_probe : build;
    const auto gather_argument = [&](FunctionBuild& build, usize index) -> core::Result<void> {
        argument_values[index] = {};
        argument_types[index] = {};
        argument_addresses[index] = {};
        deferred_arguments[index] = false;
        auto info = inspect_argument(build, call_arguments[index]);
        if (!info) return std::unexpected(info.error());
        designations[index] = *info;
        const auto argument = info->expression;
        if (frontend::ast::is_meta_numeric(context, argument) || argument.kind == nullptr_kind || argument.kind == initializer_list_kind) {
            deferred_arguments[index] = true;
            return {};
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
            return {};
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
                designations[index].location = {location->second, argument_types[index], build.readonly_designations.contains(*value)};
            }
        }
        return {};
    };
    for (usize index = 0; index < call_arguments.size(); ++index) {
        auto gathered = gather_argument(selection_build, index);
        if (!gathered) return std::unexpected(gathered.error());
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
        if (explicit_method_list && method_template_parameters.empty()) continue;

        const auto& parameters = context.parameter_lists.at(method.parameters.index());
        usize pack_position = 0;
        std::optional<frontend::ast::TypeSyntax> pack_syntax;
        for (; pack_position < parameters.types.size(); ++pack_position)
            if (const auto* syntax = type_syntax(parameters.types[pack_position]); syntax && syntax->pack_expansion) {
                pack_syntax = *syntax;
                break;
            }
        const bool pack = pack_syntax.has_value();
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
        // Bind explicit arguments in the caller's context before performing
        // deduction. The owner arguments remain a separate prefix, so that a
        // dependent value-parameter type can refer to an owner parameter or to
        // an earlier method parameter.
        using TemplateParameter = frontend::ast::TemplateParameterList::Parameter;
        using Syntax = frontend::ast::TypeSyntax;
        auto all_parameters = owner_parameters;
        all_parameters.insert(all_parameters.end(), method_template_parameters.begin(), method_template_parameters.end());
        auto arguments = owner_arguments;
        const auto owner_count = arguments.size();
        arguments.resize(owner_count + method_template_parameters.size());
        const TypeSubstitution substitution_types{arguments, all_parameters, owner.id, candidate.mutabilities};
        auto caller_mutabilities = lexical_mutabilities(build);
        const TypeSubstitution caller_substitution{build.template_arguments, build.template_parameters,
            build.owner_class, caller_mutabilities};
        usize explicit_index = 0;
        bool deduced = true;
        std::vector<bool> explicitly_bound(method_template_parameters.size());
        for (usize t = 0; t < method_template_parameters.size(); ++t) {
            const auto& parameter = method_template_parameters[t];
            auto& slot = arguments[owner_count + t];
            const auto bind = [&](frontend::ast::Type::ID syntax) -> core::Result<TemplateArgument> {
                if (parameter.kind == TemplateParameter::Kind::Value) {
                    auto expected = resolve_type(parameter.value_type, substitution_types, method.span);
                    if (!expected) return std::unexpected(expected.error());
                    return resolve_value_argument(syntax, *expected, caller_substitution, span);
                }
                auto type = resolve_body_type(build, syntax, span);
                if (!type) return std::unexpected(type.error());
                return TemplateArgument{.type = canonical_type(*type)};
            };
            if (parameter.pack) {
                slot.kind = TemplateArgument::Kind::Pack;
                while (explicit_index < explicit_arguments.size()) {
                    auto element = bind(explicit_arguments[explicit_index++]);
                    if (!element) { deduced = false; break; }
                    slot.elements.push_back(std::move(*element));
                }
            } else if (explicit_index < explicit_arguments.size()) {
                auto argument = bind(explicit_arguments[explicit_index++]);
                if (!argument) { deduced = false; break; }
                slot = std::move(*argument);
                explicitly_bound[t] = true;
            }
        }
        if (!deduced || explicit_index != explicit_arguments.size()) continue;

        const usize pack_count = pack && call_arguments.size() >= fixed ? call_arguments.size() - fixed : 0;
        // Deduce method-local type parameters independently of the owner's
        // parameters. Explicitly supplied types are matched by ordinary
        // argument conversion after substitution, not re-deduced.
        const auto deduced_type = [&](const Syntax& syntax, usize i) -> std::optional<CanonicalType> {
            const bool ref = syntax.reference_kind != frontend::Token::Kind::none;
            auto actual = ref ? designations[i].location.type : argument_types[i];
            const auto pointers = syntax.pointer_depth - (ref && syntax.pointer_depth ? 1 : 0);
            if (actual == Type{} || actual.pointer_depth < pointers) return std::nullopt;
            actual.remove_pointers(pointers);
            return canonical_type(actual);
        };
        for (usize t = 0; deduced && t < method_template_parameters.size(); ++t) {
            const auto& parameter = method_template_parameters[t];
            auto& slot = arguments[owner_count + t];
            if (parameter.pack) {
                if (!pack || pack_syntax->name != parameter.name) continue;
                if (parameter.kind != TemplateParameter::Kind::Type || slot.elements.size() > pack_count ||
                    (pack_position != fixed && slot.elements.size() != pack_count)) {
                    deduced = false;
                    break;
                }
                for (usize i = slot.elements.size(); i < pack_count; ++i) {
                    auto actual = deduced_type(*pack_syntax, pack_position + i);
                    if (!actual) { deduced = false; break; }
                    slot.elements.push_back(TemplateArgument{.type = *actual});
                }
                continue;
            }
            if (explicitly_bound[t]) continue;
            if (parameter.kind == TemplateParameter::Kind::Value) { if (!parameter.default_type) deduced = false; continue; }
            for (usize ordinary = 0; ordinary < std::min(fixed, call_arguments.size()); ++ordinary) {
                const usize declared = pack && ordinary >= pack_position ? ordinary + 1 : ordinary;
                const usize actual_index = pack && ordinary >= pack_position ? ordinary + pack_count : ordinary;
                const auto* syntax = type_syntax(parameters.types[declared]);
                if (syntax && syntax->kind == Syntax::Kind::InitializerList && syntax->template_arguments.size() == 1) {
                    const auto* pattern = type_syntax(syntax->template_arguments.front());
                    if (pattern && pattern->kind == Syntax::Kind::TemplateParameter && pattern->name == parameter.name &&
                        !pattern->pointer_depth && pattern->reference_kind == frontend::Token::Kind::none && pattern->suffixes.empty()) {
                        const auto element = initializer_list_element(argument_types[actual_index]);
                        if (element != Type{}) {
                            const auto concrete = canonical_type(element);
                            if (slot.type.class_type && slot.type != concrete) { deduced = false; break; }
                            slot.type = concrete;
                        }
                    }
                    continue;
                }
                if (!syntax || syntax->kind != Syntax::Kind::TemplateParameter || syntax->name != parameter.name) continue;
                // Literals without independently determined types contribute
                // no deduction. They are checked against the substituted
                // parameter type after another argument or a default binds it.
                if (syntax->reference_kind == frontend::Token::Kind::none && argument_types[actual_index] == Type{}) continue;
                auto actual = deduced_type(*syntax, actual_index);
                if (!actual || (slot.type.class_type && slot.type != *actual)) { deduced = false; break; }
                slot.type = *actual;
            }
        }
        if (!deduced) continue;
        // Defaults have declaration context and may depend on already bound
        // method or owner arguments. Unbound required parameters do not form
        // a viable candidate.
        for (usize t = 0; t < method_template_parameters.size(); ++t) {
            auto& slot = arguments[owner_count + t];
            const auto& parameter = method_template_parameters[t];
            if (slot.kind == TemplateArgument::Kind::Pack || slot.type.class_type) continue;
            if (!parameter.default_type) { deduced = false; break; }
            LookupGuard guard(instantiation_lookup, usage_lookup(span));
            auto argument = resolve_template_default(parameter, substitution_types);
            if (!argument) { deduced = false; break; }
            slot = std::move(*argument);
        }
        if (!deduced) continue;
        if (pack && expanded_parameter_count(parameters, substitution_types) != call_arguments.size()) continue;
        candidate.template_arguments.assign(arguments.begin() + owner_count, arguments.end());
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
                matches = false;
                break;
            }
            if (deferred_arguments[index]) {
                if (auto rank = argument_conversion_rank({}, *parameter_type, designations[index], true, &build))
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
            } else if (auto rank = argument_conversion_rank(argument_types[index], *parameter_type, designations[index], true, &build)) {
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
        if (replay_arguments) {
            auto gathered = gather_argument(build, index);
            if (!gathered) return std::unexpected(gathered.error());
        }
        if (designations[index].consuming) {
            const auto parameter = selected.parameter_types[index];
            if (parameter.reference_access == 3) {
                auto source = relocate_location(build, designations[index].expression, false, true);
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
            auto converted = convert_implicit(build, argument_values[index], selected.parameter_types[index], call_arguments[index].span, designations[index].location);
            if (!converted) return converted;
            argument_values[index] = *converted;
        }
        if (!argument_values[index] || build.value_types.at(argument_values[index]) != selected.parameter_types[index])
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, call_arguments[index].span, "converted argument has the wrong type"});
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
        DefaultArgumentScope default_scope(build, span);
        auto parameter_type = resolve_parameter_at(selected_parameters, index, default_substitution, selected_method.span);
        if (!parameter_type) return std::unexpected(parameter_type.error());
        auto info = inspect_argument(build, argument);
        if (!info) return std::unexpected(info.error());
        if (parameter_type->reference_access) {
            auto value = bind_call_reference(build, *info, *parameter_type, argument.span);
            if (!value) return std::unexpected(value.error());
            argument_values.push_back(*value);
        } else {
            if (info->marked)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, argument.span, "unexpected mutable marker on default value argument"});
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

    // A selected operation on a resolved dependent receiver can expose exact
    // ordinary and raised payload identities from its declared result. Keep
    // that proof in the caller's lexical/formation context, not the callee's.
    const auto caller_formation = instantiation_lookup;
    const bool dependent_receiver = dependent_class_visible(receiver_object.class_type, span);
    LookupGuard signature_lookup(instantiation_lookup, result_parameters.empty() ? SourceSpan{} : usage_lookup(span));
    if (destination) {
        if (!selected_method.body.kind)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "selected constructor is deleted"});
        argument_values.insert(argument_values.begin(), destination);
        return emit_constructor_call(build, selected_method,
            TypeSubstitution{result_arguments, result_parameters, owner.id, selected.mutabilities},
            ensure_function_slot(function_request), std::move(argument_values), construction_result, placement, span,
            dependent_receiver ? caller_formation : SourceSpan{});
    }
    auto result_type = resolve_function_result(selected_method,
        TypeSubstitution{result_arguments, result_parameters, owner.id, selected.mutabilities}, selected_method.span);
    if (!result_type) {
        return std::unexpected(result_type.error());
    }

    auto transport = resolve_transport(selected_method, *result_type,
        TypeSubstitution{result_arguments, result_parameters, owner.id, selected.mutabilities}, selected_method.span);
    if (!transport) return std::unexpected(transport.error());
    if (dependent_receiver) {
        LookupGuard result_lookup(instantiation_lookup, caller_formation);
        record_dependent_result(*transport, span);
    }
    const Value::ID result = is_void_type(*transport)
        ? Value::ID{} : make_value(build, *transport, span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::Call;
    instruction.result = result;
    instruction.type = *transport;
    instruction.span = span;
    instruction.callee = ensure_function_slot(function_request);
    record_discardable_operation(build, span, selected_method.discardable);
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
