#include "intermediate/function_instance.hpp"
#include "core/intrinsic.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/member_access.hpp"

#include <utility>

namespace intermediate {

core::Result<void> ast_lowerer::lower_instance(InstanceRequest::ID request) {
    const InstanceRequest queued = instantiator.get(request);
    const auto expected_kind = context.declarations.kind<frontend::ast::decl::Function>();
    const auto class_kind = context.declarations.kind<frontend::ast::decl::Class>();
    if (queued.key.declaration.kind == class_kind) {
        return ClassInstance::lower(*this, request);
    }

    if (queued.key.declaration.kind != expected_kind) {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "this declaration kind cannot be instantiated by the IR"});
    }

    const frontend::ast::decl::Function::ID declaration_id{static_cast<u32>(queued.key.declaration.index.index() + 1)};
    const frontend::ast::decl::Function& declaration = function(declaration_id);
    const auto& template_parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    const auto& parameter_list = context.parameter_lists.at(declaration.parameters.index());
    LookupGuard lookup_guard(instantiation_lookup, SourceSpan{queued.key.usage_lookup.offset, 0, queued.key.usage_lookup.file});
    std::vector<frontend::ast::TemplateParameterList::Parameter> substitution_parameters;
    std::vector<TemplateArgument> substitution_arguments;
    std::vector<TemplateArgument> owner_arguments = queued.key.owner_arguments;
    if (declaration.owner_class) {
        const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
        const frontend::ast::decl::Class& owner = class_declarations.at(declaration.owner_class.index());
        const auto& owner_parameters = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
        if (owner_arguments.size() != owner_parameters.size()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                "member function instance has an incorrect number of class template arguments"});
        }
        substitution_parameters.insert(substitution_parameters.end(), owner_parameters.begin(), owner_parameters.end());
        substitution_arguments.insert(substitution_arguments.end(), owner_arguments.begin(), owner_arguments.end());
    }
    substitution_parameters.insert(substitution_parameters.end(), template_parameters.begin(), template_parameters.end());
    substitution_arguments.insert(substitution_arguments.end(), queued.key.template_arguments.begin(),
                                  queued.key.template_arguments.end());
    DependentArgumentsGuard dependent_guard(active_dependent_arguments, substitution_arguments);
    const Function::ID function_id = ensure_function_slot(request);

    FunctionBuild build{};
    build.function.id = function_id;
    build.function.declaration = {expected_kind, queued.key.declaration.index, declaration.span};
    build.function.name = declaration.name;
    build.function.span = declaration.span;
    build.function.exported = declaration.exported;
    build.function.external = declaration.external;
    build.function.function_abi = declaration.function_abi;
    build.function.native_symbol = declaration.native_symbol;
    build.function.native_extern = declaration.native_extern;
    build.function.template_arguments = queued.key.template_arguments;
    build.function.owner_arguments = owner_arguments;
    if (declaration.owner_class) {
        if (const auto* selection = selected_class(declaration.owner_class, owner_arguments))
            build.function.owner_arguments = selection->arguments;
    }
    build.function.readonly_receiver = declaration.has_receiver && !declaration.receiver_mutable;
    build.readonly_receiver = build.function.readonly_receiver;
    build.function.dynamic_import = declaration.dynamic_import;
    build.template_arguments = substitution_arguments;
    build.template_parameters = substitution_parameters;
    build.owner_class = declaration.owner_class;
    auto mutabilities = signature_mutabilities(declaration, queued.key.mutabilities);
    if (!mutabilities) return std::unexpected(mutabilities.error());
    build.mutabilities = std::move(*mutabilities);
    if (declaration.receiver_deduced) {
        auto it = std::find_if(build.mutabilities.begin(), build.mutabilities.end(), [&](const auto& entry) {
            return entry.first == sources.identifier_table().intern("this");
        });
        if (it == build.mutabilities.end()) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "missing receiver mutability"});
        build.readonly_receiver = !it->second;
        build.function.readonly_receiver = build.readonly_receiver;
    }
    if (!declaration.external) {
        build.function.blocks.push_back(Function::BasicBlock{.id = Function::BasicBlock::ID{1}});
        build.current_block = Function::BasicBlock::ID{1};
        build.scopes.emplace_back();
    }
    if (queued.key.template_arguments.size() != template_parameters.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "incorrect template argument count for function instance"});
    }

    auto result_type = resolve_function_result(declaration,
        TypeSubstitution{build.template_arguments, build.template_parameters, declaration.owner_class, build.mutabilities}, declaration.span);
    if (!result_type) {
        return std::unexpected(result_type.error());
    }

    if (const auto* def = program.find(result_type->class_type); def && def->incomplete && !result_type->pointer_depth)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "function result requires an object type"});
    build.ordinary_return_type = *result_type;
    auto transport = resolve_transport(declaration, *result_type,
        TypeSubstitution{build.template_arguments, build.template_parameters, declaration.owner_class, build.mutabilities}, declaration.span);
    if (!transport) return std::unexpected(transport.error());
    build.function.return_type = *transport;
    if (!declaration.failure_types.empty()) {
        const auto& alternatives = program.find(transport->class_type)->result_alternatives;
        build.failure_types.assign(alternatives.begin() + 1, alternatives.end());
    }
    build.function.parameters.reserve(parameter_list.types.size());

    usize parameter_offset = 0;
    if (declaration.has_receiver) {
        if (!declaration.owner_class) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                                               "an explicit object parameter requires a member function"});
        }

        const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
        const frontend::ast::decl::Class& owner = class_declarations.at(declaration.owner_class.index());
        InstanceKey owner_key{};
        owner_key.declaration = {context.declarations.kind<frontend::ast::decl::Class>(),
            frontend::ast::Declaration::Index{static_cast<u32>(declaration.owner_class.index() + 1)}};
        owner_key.template_arguments = owner_arguments;
        owner_key.definition_lookup = {owner.span.file, owner.span.offset};
        const auto [owner_request, inserted] = request_instance(std::move(owner_key));
        static_cast<void>(inserted);
        const Class::ID owner_type = ensure_class_slot(owner_request);
        const Type receiver_type{owner_type, 1};
        const IdentifierTable::Symbol receiver_name = sources.identifier_table().intern("this");
        build.function.parameters.push_back({receiver_type, receiver_name, declaration.span});

        if (!declaration.external) {
            const Value::ID receiver = make_value(build, receiver_type, declaration.span);
            Function::Instruction parameter{};
            parameter.kind = Function::Instruction::Kind::Parameter;
            parameter.result = receiver;
            parameter.type = receiver_type;
            parameter.span = declaration.span;
            parameter.parameter_index = 0;
            append_instruction(build, std::move(parameter));
            // The ABI passes an address; the source receiver designates the object.
            build.scopes.back().push_back(LocalBinding{receiver_name, {}, receiver,
                Type{owner_type}, false, true, build.readonly_receiver});
            build.scopes.back().back().parameter = true;
            describe_local(build.scopes.back().back(), declaration.span, core::SemanticKind::parameter);
        }

        parameter_offset = 1;
    }

    const TypeSubstitution parameter_substitution{build.template_arguments, build.template_parameters, declaration.owner_class, build.mutabilities};
    const auto parameter_count = expanded_parameter_count(parameter_list, parameter_substitution);
    const auto* trailing = parameter_list.types.empty() ? nullptr : type_syntax(parameter_list.types.back());
    const bool pack = trailing && trailing->pack_expansion;
    const usize fixed_count = parameter_list.types.size() - (pack ? 1 : 0);
    if (pack) build.parameter_packs.try_emplace(parameter_list.names.back());
    for (usize index = 0; index < parameter_count; ++index) {
        auto parameter_type = resolve_parameter_at(parameter_list, index, parameter_substitution, declaration.span);
        if (!parameter_type) {
            return std::unexpected(parameter_type.error());
        }

        if (const auto* def = program.find(parameter_type->class_type); def && def->incomplete && !parameter_type->pointer_depth)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "parameter requires an object type"});
        if (const auto* def = program.find(parameter_type->class_type); def && def->array_count && !parameter_type->pointer_depth) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,
                "array parameter adjustment is not yet lowered"});
        }
        if (is_void_type(*parameter_type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "parameter cannot have void type"});
        auto parameter_name = parameter_list.names[std::min(index, parameter_list.names.size() - 1)];
        if (pack && index >= fixed_count) {
            const auto source_name = parameter_name;
            parameter_name = sources.identifier_table().intern("$pack." + std::to_string(index));
            build.parameter_packs.at(source_name).push_back(parameter_name);
        }
        build.function.parameters.push_back({*parameter_type, parameter_name, declaration.span});
        if (!declaration.external) {
            const Value::ID value = make_value(build, *parameter_type, declaration.span);
            Function::Instruction instruction{};
            instruction.kind = Function::Instruction::Kind::Parameter;
            instruction.result = value;
            instruction.type = *parameter_type;
            instruction.span = declaration.span;
            instruction.parameter_index = index + parameter_offset;
            append_instruction(build, std::move(instruction));
            if (parameter_type->reference_access) {
                Type designated = *parameter_type;
                --designated.pointer_depth;
                designated.reference_access = 0;
                build.scopes.back().push_back(LocalBinding{parameter_name, {}, value, designated, false, parameter_type->reference_access != 3, parameter_type->reference_access == 1});
                initialize_destruction_flag(build, build.scopes.back().back(), declaration.span);
            } else {
                auto local = allocate_local(build, parameter_name, *parameter_type, value, declaration.span);
                if (!local) return std::unexpected(local.error());
            }
            if (!parameter_type->reference_access) {
                if (const auto* syntax = type_syntax(parameter_list.types[std::min(index, parameter_list.types.size() - 1)]);
                    syntax && (syntax->qualifier == frontend::Token::Kind::kw_const || syntax->qualifier == frontend::Token::Kind::kw_auto)) {
                    auto mut = qualifier_is_mutable(*syntax, parameter_substitution, declaration.span);
                    if (!mut) return std::unexpected(mut.error());
                    build.scopes.back().back().readonly = !*mut;
                }
            }
            build.scopes.back().back().parameter = true;
            describe_local(build.scopes.back().back(), declaration.span, core::SemanticKind::parameter);
        }
    }

    if (declaration.external) {
        if (declaration.function_abi == core::intrinsic_binding) {
            const auto operation = core::find_intrinsic(sources.identifier_table().find(declaration.name));
            const auto result = build.function.return_type;
            const auto kind = builtin_kind(result);
            using K = frontend::Token::Kind;
            const bool unsigned_integer = kind == K::kw_u08 || kind == K::kw_u16 ||
                kind == K::kw_u32 || kind == K::kw_u64 || kind == K::kw_u128 || kind == K::kw_usize;
            using I = core::Intrinsic;
            const auto& parameters = build.function.parameters;
            bool valid = false;
            if (operation == I::PopulationCount) {
                valid = parameters.size() == 1 && !result.pointer_depth && !result.reference_access &&
                    unsigned_integer && result == builtin_type(kind) && parameters.front().type == result;
            } else if (operation == I::AtomicFence) {
                valid = result == builtin_type(K::kw_void) && parameters.size() == 1 &&
                    parameters[0].type == builtin_type(K::kw_u08);
            } else if (!parameters.empty()) {
                auto element = parameters[0].type;
                const bool load = operation == I::AtomicLoad;
                const bool store = operation == I::AtomicStore;
                const bool cas = operation == I::AtomicCompareExchange;
                const bool reference = element.pointer_depth == 1 && element.reference_access == (load ? 1 : 2);
                element.pointer_depth = 0;
                element.reference_access = 0;
                const auto k = builtin_kind(element);
                const bool integer = k == K::kw_i08 || k == K::kw_u08 || k == K::kw_i16 || k == K::kw_u16 ||
                    k == K::kw_i32 || k == K::kw_u32 || k == K::kw_i64 || k == K::kw_u64;
                const usize count = load ? 2 : cas ? 5 : 3;
                valid = operation != I::None && reference && integer && element == builtin_type(k) &&
                    parameters.size() == count && result == (store ? builtin_type(K::kw_void) : element);
                if (valid) {
                    const auto order = builtin_type(K::kw_u08);
                    valid = parameters.back().type == order;
                    if (!load) valid = valid && parameters[1].type == element;
                    if (cas) valid = valid && parameters[2].type == element && parameters[3].type == order;
                }
            }
            if (!valid)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, declaration.span,
                    "invalid compiler intrinsic signature: " + std::string(sources.identifier_table().find(declaration.name))});
        }
        program.functions.at(function_id.index()) = std::move(build.function);
        return {};
    }

    if (declaration.kind == frontend::ast::decl::Function::Kind::Constructor && declaration.has_receiver) {
        auto receiver = build.function.parameters.front().type;
        --receiver.pointer_depth;
        auto completed = complete_class(receiver, declaration.span);
        if (!completed) return completed;
        const auto fields = program.find(receiver.class_type)->fields;
        auto self = context.expressions.emplace<frontend::ast::expr::Reference>(declaration.span,
            frontend::ast::expr::Reference{sources.identifier_table().intern("this")});
        for (const auto& field : fields) {
            auto member = context.expressions.emplace<frontend::ast::expr::MemberAccess>(field.span,
                frontend::ast::expr::MemberAccess{self, field.name});
            auto location = lower_lvalue(build, member);
            if (!location) return std::unexpected(location.error());
            auto initializer = std::find_if(declaration.constructor_initializers.begin(), declaration.constructor_initializers.end(),
                [&](const auto& entry) { return entry.member == field.name; });
            auto value = initializer == declaration.constructor_initializers.end()
                ? lower_value_initialization(build, field.type, field.span)
                : lower_expression(build, initializer->expression, field.type);
            if (!value) return std::unexpected(value.error());
            if (!*value || build.value_types.at(*value) != field.type)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, field.span, "invalid field initializer"});
            auto copied = copy_for_value(build, *value, field.span);
            if (!copied) return std::unexpected(copied.error());
            value = *copied;
            Function::Instruction store{};
            store.kind = Function::Instruction::Kind::Store;
            store.type = field.type;
            store.span = field.span;
            store.arguments = {location->address, *value};
            append_instruction(build, std::move(store));
            build.constructed_members.push_back({field.type, location->address});
        }
    }

    auto body = lower_statement(build, declaration.body);
    if (!body) {
        return body;
    }

    auto& exit_block = build.function.blocks.at(build.current_block.index());
    if (exit_block.terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
        // A fall-through is an ordinary void return, including void union alternatives.
        build.scopes.clear();
        auto returned = lower_return(build, {}, declaration.span);
        if (!returned) return returned;

    }


    program.functions.at(function_id.index()) = std::move(build.function);
    return {};
}


} // namespace intermediate

