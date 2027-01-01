#include "intermediate/function_instance.hpp"
#include "core/intrinsic.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/numeric_literal.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/expr/member_access.hpp"

#include <utility>
#include <set>

namespace intermediate {

core::Result<void> ast_lowerer::lower_instance(InstanceRequest::ID request, std::vector<Type>* failure_probe, std::vector<Type>* result_probe) {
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
    const bool proof_helper=declaration.abstract_contract && !declaration.external;
    const bool analyze_contract = declaration.abstract_contract && (program.state_proofs || proof_helper);
    const bool analysis_body = !declaration.external || analyze_contract;
    if (declaration.abstract_contract && !proof_helper && (!declaration.external ||
        declaration.has_receiver || declaration.infer_results || declaration.infer_failures || !declaration.failure_types.empty()))
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,
            "abstract foreign contract requires a fixed native signature"});
    if (declaration.execution_phase == frontend::Token::Kind::kw_meta)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "meta function has no runtime callable instance"});
    if (declaration.deleted) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "selected function is deleted"});
    const auto& template_parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
    const auto& parameter_list = context.parameter_lists.at(declaration.parameters.index());
    LookupGuard lookup_guard(instantiation_lookup, SourceSpan{queued.key.usage_lookup.offset, 0, queued.key.usage_lookup.file});
    FormationContextGuard formation_guard(dependent_formation_context, queued.formation_context);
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
    build.failure_probe = failure_probe;
    build.result_probe = result_probe;
    build.infer_results = declaration.infer_results;
    build.infer_failures = declaration.infer_failures;
    build.function.id = function_id;
    build.function.declaration = {expected_kind, queued.key.declaration.index, declaration.span};
    build.function.name = declaration.name;
    build.function.span = declaration.span;
    build.function.exported = declaration.exported;
    build.function.external = declaration.external;
    build.function.abstract_contract = analyze_contract;
    build.function.meta_inline = declaration.meta_inline;
    build.function.inline_imported = declaration.inline_imported;
    build.function.source_replayed_template = !substitution_parameters.empty();
    build.function.function_abi = declaration.function_abi;
    build.function.native_symbol = declaration.native_symbol;
    build.function.native_extern = declaration.native_extern;
    build.function.c_variadic = declaration.c_variadic;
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
    if (analysis_body) {
        build.function.blocks.push_back(Function::BasicBlock{.id = Function::BasicBlock::ID{1}});
        build.current_block = Function::BasicBlock::ID{1};
        build.scopes.emplace_back();
        if (program.debug && program.optimization == "O0" && !declaration.has_receiver &&
            template_parameters.empty() && owner_arguments.empty() && !failure_probe && !result_probe &&
            declaration.body.kind == context.statements.kind<frontend::ast::stmt::Block>()) {
            build.function.debug_scopes.push_back({declaration.body.span, 0, 0, 0});
            build.debug_scope_stack.emplace_back(0, 1);
        }
    }
    if (queued.key.template_arguments.size() != template_parameters.size()) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "incorrect template argument count for function instance"});
    }

    auto result_type = resolve_function_result(declaration,
        TypeSubstitution{build.template_arguments, build.template_parameters, declaration.owner_class, build.mutabilities}, declaration.span, result_probe);
    if (!result_type) {
        return std::unexpected(result_type.error());
    }

    if (const auto* def = program.find(result_type->class_type); def && def->incomplete && !result_type->pointer_depth)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "function result requires an object type"});
    build.ordinary_return_type = *result_type;
    auto transport = resolve_transport(declaration, *result_type,
        TypeSubstitution{build.template_arguments, build.template_parameters, declaration.owner_class, build.mutabilities}, declaration.span, failure_probe);
    if (!transport) return std::unexpected(transport.error());
    build.function.return_type = *transport;
    const auto abstract_value = [&](Type type) {
        const auto* cls=program.find(type.class_type);
        const bool scalar_enum=cls && cls->scoped_enum && frontend::numeric_integer_kind(builtin_kind(type)).first!=0;
        return !type.reference_access && (type.pointer_depth != 0 ||
            (!type.pointer_depth && (is_integer_type(type) || scalar_enum || builtin_kind(type) == frontend::Token::Kind::kw_bool)));
    };
    if (proof_helper && !is_void_type(*transport))
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,"abstract proof helper must return void"});
    if (declaration.abstract_contract && !is_void_type(*transport) && !abstract_value(*transport))
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,
            "abstract foreign contract currently supports scalar values and opaque pointer designations only"});
    if (declaration.c_variadic && !is_void_type(*result_type) && !c_variadic_argument_type(*result_type, false))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
            "unsupported fixed C variadic result type"});
    if (*transport != *result_type) {
        const auto& alternatives = program.find(transport->class_type)->result_alternatives;
        build.failure_types.assign(alternatives.begin() + 1, alternatives.end());
    }
    build.function.parameters.reserve(parameter_list.types.size());

    usize parameter_offset = 0;
    if (declaration.has_receiver) {
        Class::ID owner_type{};
        if (!declaration.owner_class) {
            const auto full_name = sources.identifier_table().find(declaration.name);
            const auto separator = full_name.rfind("::");
            if (separator != std::string_view::npos) {
                const auto scope = full_name.substr(0, separator);
                for (const auto& cls : program.classes)
                    if (!cls.declaration.index && cls.builtin_type != frontend::Token::Kind::none &&
                        cls.builtin_type != frontend::Token::Kind::kw_void && sources.identifier_table().find(cls.name) == scope)
                        owner_type = cls.id;
            }
            if (!owner_type) return std::unexpected(core::Error {core::ErrorCode::SemanticError, declaration.span,
                "an explicit object parameter requires a member or primitive-associated function"});
        } else {
            const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
            const frontend::ast::decl::Class& owner = class_declarations.at(declaration.owner_class.index());
            InstanceKey owner_key{};
            owner_key.declaration = {context.declarations.kind<frontend::ast::decl::Class>(),
                frontend::ast::Declaration::Index{static_cast<u32>(declaration.owner_class.index() + 1)}};
            owner_key.template_arguments = owner_arguments;
            owner_key.definition_lookup = {owner.span.file, owner.span.offset};
            const auto [owner_request, inserted] = request_instance(std::move(owner_key));
            static_cast<void>(inserted);
            owner_type = ensure_class_slot(owner_request);
        }
        const Type receiver_type{owner_type, 1};
        const IdentifierTable::Symbol receiver_name = sources.identifier_table().intern("this");
        build.function.parameters.push_back({receiver_type, receiver_name, declaration.span});

        if (analysis_body) {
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
    usize pack_position = 0;
    for (; pack_position < parameter_list.types.size(); ++pack_position)
        if (const auto* syntax = type_syntax(parameter_list.types[pack_position]); syntax && syntax->pack_expansion) break;
    const bool pack = pack_position < parameter_list.types.size();
    const usize fixed_count = parameter_list.types.size() - (pack ? 1 : 0);
    const usize pack_count = pack ? parameter_count - fixed_count : 0;
    if (pack) build.parameter_packs.try_emplace(parameter_list.names[pack_position]);
    for (usize index = 0; index < parameter_count; ++index) {
        auto parameter_type = resolve_parameter_at(parameter_list, index, parameter_substitution, declaration.span);
        if (!parameter_type) {
            return std::unexpected(parameter_type.error());
        }

        if (const auto* def = program.find(parameter_type->class_type); def && def->incomplete && !parameter_type->pointer_depth)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "parameter requires an object type"});
        if (const auto* def = program.find(parameter_type->class_type); def && def->array_element.class_type && !parameter_type->pointer_depth) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,
                "array parameter adjustment is not yet lowered"});
        }
        if (declaration.abstract_contract && !abstract_value(*parameter_type))
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,
                "abstract foreign contract currently supports scalar values and opaque pointer designations only"});
        if (is_void_type(*parameter_type))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "parameter cannot have void type"});
        if (declaration.c_variadic && !c_variadic_argument_type(*parameter_type, false))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                "unsupported fixed C variadic parameter type"});
        const bool pack_element = pack && index >= pack_position && index < pack_position + pack_count;
        const auto source_index = pack_element ? pack_position :
            pack && index >= pack_position + pack_count ? index - pack_count + 1 : index;
        auto parameter_name = parameter_list.names[source_index];
        if (pack_element) {
            const auto source_name = parameter_name;
            parameter_name = sources.identifier_table().intern("$pack." + std::to_string(index));
            build.parameter_packs.at(source_name).push_back(parameter_name);
        }
        build.function.parameters.push_back({*parameter_type, parameter_name, declaration.span});
        if (analysis_body) {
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
                designated.remove_pointers();
                designated.reference_access = 0;
                build.scopes.back().push_back(LocalBinding{parameter_name, {}, value, designated, false, parameter_type->reference_access != 3, parameter_type->reference_access == 1});
                initialize_destruction_flag(build, build.scopes.back().back(), declaration.span);
            } else {
                auto local = allocate_local(build, parameter_name, *parameter_type, value, declaration.span);
                if (!local) return std::unexpected(local.error());
            }
            if (!parameter_type->reference_access) {
                if (const auto* syntax = type_syntax(parameter_list.types[source_index]);
                    syntax && !syntax->pointer_depth && (syntax->qualifier == frontend::Token::Kind::kw_const || syntax->qualifier == frontend::Token::Kind::kw_auto)) {
                    auto mut = qualifier_is_mutable(*syntax, parameter_substitution, declaration.span);
                    if (!mut) return std::unexpected(mut.error());
                    build.scopes.back().back().readonly = !*mut;
                }
            }
            build.scopes.back().back().parameter = true;
            describe_local(build.scopes.back().back(), declaration.span, core::SemanticKind::parameter);
            if (!pack && !parameter_type->reference_access)
                debug_binding(build, build.scopes.back().back(), index + 1);
        }
    }

    if (declaration.external && !analyze_contract) {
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
            if (core::source_location_intrinsic(operation)) {
                valid = parameters.empty() && !declaration.c_variadic &&
                    result == (core::source_location_text(operation) ? builtin_type(K::kw_char,1) : builtin_type(K::kw_usize));
            } else if (operation==I::AbstractObserveNonalertableSleep) {
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty() &&
                    parameters.empty();
            } else if (operation==I::AbstractCurrentThreadId) {
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty() &&
                    parameters.size()==1 && parameters[0].type==builtin_type(K::kw_u32);
            } else if (core::checked_proof_intrinsic(operation)) {
                const bool associate=operation==I::AssociateMutex;
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty() &&
                    parameters.size()==(associate?3:2) && parameters[0].type.pointer_depth==1 &&
                    !parameters[0].type.reference_access && parameters[0].type.mutable_pointee() &&
                    builtin_kind(parameters[0].type)==K::kw_u32;
                if (valid && associate) valid = parameters[1].type.pointer_depth==1 && !parameters[1].type.reference_access &&
                    parameters[1].type.mutable_pointee() && builtin_kind(parameters[1].type)==K::kw_void &&
                    parameters[2].type==builtin_type(K::kw_usize);
                if (valid && !associate) valid=parameters[1].type==builtin_type(K::kw_u32);
            } else if (core::abstract_address_intrinsic(operation)) {
                const bool wait=operation==I::AbstractWaitAddress;
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty() &&
                    parameters.size()==(wait?3:1) && parameters[0].type==builtin_type(K::kw_void,1);
                if (valid && wait) valid = parameters[1].type==builtin_type(K::kw_void,1) && parameters[2].type==builtin_type(K::kw_usize);
            } else if (core::abstract_thread_intrinsic(operation)) {
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty() &&
                    !parameters.empty() && !parameters[0].type.reference_access;
                if (operation==I::AbstractThreadSpawn) {
                    valid &= (parameters.size()==3 || parameters.size()==4) && parameters[0].type.pointer_depth==1;
                    if (valid) {
                        const auto entry_type=parameters[1].type;
                        const auto context_type=parameters[2].type;
                        const auto* signature=program.find(entry_type.class_type);
                        valid = !entry_type.reference_access && entry_type.pointer_depth==1 && signature &&
                            signature->function_signature && signature->signature_types.size()==2 &&
                            signature->signature_types[1]==context_type && context_type.pointer_depth==1 &&
                            !context_type.reference_access;
                        if (parameters.size()==4) {
                            auto output=parameters[3].type;
                            valid &= output.pointer_depth==1 && !output.reference_access && output.mutable_pointee();
                            if (output.pointer_depth) output.remove_pointers();
                            valid &= is_integer_type(output) && !output.pointer_depth && !output.reference_access;
                        }
                    }
                } else {
                    valid &= parameters.size()==1 && (parameters[0].type.pointer_depth==1 ||
                        (!parameters[0].type.pointer_depth && is_integer_type(parameters[0].type)));
                    if (operation==I::AbstractAcquireHandle || operation==I::AbstractReleaseHandle || operation==I::AbstractWaitHandle)
                        valid &= parameters[0].type.pointer_depth==1;
                }
            } else if (core::abstract_module_intrinsic(operation)) {
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty();
                if (operation==I::AbstractRequireModuleIsolation) valid &= parameters.empty();
                else {
                    const bool release=operation==I::AbstractObserveModuleRelease;
                    valid &= parameters.size()==(release?2:1);
                    if (valid) valid=parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                        (!release || (!parameters[1].type.pointer_depth && !parameters[1].type.reference_access &&
                         (builtin_kind(parameters[1].type)==K::kw_i32 || builtin_kind(parameters[1].type)==K::kw_u32)));
                }
            } else if (core::abstract_window_class_intrinsic(operation)) {
                valid = result==builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty();
                if (operation==I::AbstractRequireIsolatedWindowQueueSeed || operation==I::AbstractObserveIsolatedWindowQueueSeed) {
                    const bool observe=operation==I::AbstractObserveIsolatedWindowQueueSeed;
                    valid &= parameters.size()==(observe?2:1) && parameters[0].type.pointer_depth==1 &&
                        !parameters[0].type.reference_access && parameters[0].type.mutable_pointee() &&
                        (!observe || (!parameters[1].type.pointer_depth && !parameters[1].type.reference_access && builtin_kind(parameters[1].type)==K::kw_i32));
                } else if (operation==I::AbstractRequireWindowClassRegistration) {
                    valid &= parameters.size()==1 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                        !parameters[0].type.mutable_pointee();
                } else if (operation==I::AbstractRequireWindowCreation) {
                    valid &= parameters.size()==4 && parameters[0].type==builtin_type(K::kw_wchar,1) &&
                        parameters[1].type==builtin_type(K::kw_wchar,1) && parameters[2].type.pointer_depth==1 &&
                        !parameters[2].type.reference_access && parameters[3].type.pointer_depth==1 &&
                        !parameters[3].type.reference_access && parameters[3].type.mutable_pointee() &&
                        builtin_kind(parameters[3].type)==K::kw_void;
                } else if (operation==I::AbstractObserveWindowCreation) {
                    valid &= parameters.size()==1 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access;
                } else if (operation==I::AbstractRequireWindowClassUse) {
                    valid &= parameters.size()==2 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                        builtin_kind(parameters[0].type)==K::kw_wchar && !parameters[0].type.mutable_pointee() &&
                        parameters[1].type.pointer_depth==1 && !parameters[1].type.reference_access;
                } else {
                    valid &= parameters.size()==1 && !parameters[0].type.pointer_depth && !parameters[0].type.reference_access &&
                        builtin_kind(parameters[0].type)==(operation==I::AbstractObserveWindowClassRegistration?K::kw_u16:K::kw_i32);
                }
            } else if (core::abstract_proof_intrinsic(operation)) {
                valid = result == builtin_type(K::kw_void) && !declaration.c_variadic && declaration.failure_types.empty();
                if (operation==I::AbstractRequireNonretainingFill) {
                    valid &= parameters.size()==3;
                    if (valid) {
                        const auto destination=parameters[0].type;
                        valid = destination.pointer_depth==1 && !destination.reference_access && destination.mutable_pointee() &&
                            builtin_kind(destination)==K::kw_void && parameters[1].type==builtin_type(K::kw_i32) && parameters[2].type==builtin_type(K::kw_usize);
                    }
                } else if (operation==I::AbstractObserveCopy || operation==I::AbstractObserveFill || operation==I::AbstractObserveCompare) {
                    const bool copy=operation==I::AbstractObserveCopy,fill=operation==I::AbstractObserveFill;
                    const auto writable_void=[&](Type type) {return type.pointer_depth==1 && !type.reference_access && type.mutable_pointee() && builtin_kind(type)==K::kw_void;};
                    valid &= parameters.size()==(copy?5:4);
                    if (valid) valid=(copy || fill?writable_void(parameters[0].type):parameters[0].type==builtin_type(K::kw_void,1)) &&
                        parameters[1].type==builtin_type(fill?K::kw_i32:K::kw_void,fill?0:1) &&
                        parameters[2].type==builtin_type(K::kw_usize) &&
                        (!copy || parameters[3].type==builtin_type(K::kw_bool)) &&
                        (copy || fill?writable_void(parameters.back().type):parameters.back().type==builtin_type(K::kw_i32));
                } else if (operation==I::AbstractObserveTermination) {
                    valid &= parameters.size()==1 && parameters[0].type==builtin_type(K::kw_bool);
                } else if (operation==I::AbstractObserveScalarRange) {
                    valid &= parameters.size()==3 && !parameters[0].type.pointer_depth && !parameters[0].type.reference_access &&
                        is_integer_type(parameters[0].type) && parameters[1].type==parameters[0].type && parameters[2].type==parameters[0].type;
                } else if (operation==I::AbstractObserveBorrowedHandle || operation==I::AbstractObservePointerRepresentation ||
                    operation==I::AbstractRequireHandleUse) {
                    const bool borrowed=operation==I::AbstractObserveBorrowedHandle;
                    valid &= parameters.size()==(borrowed?1:2) && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access;
                    if (!borrowed && valid) valid=parameters[1].type==builtin_type(operation==I::AbstractObservePointerRepresentation?K::kw_usize:K::kw_bool);
                } else if (operation==I::AbstractRequireNativeRecord) {
                    valid &= parameters.size()==1 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                        build.function.template_arguments.size()==1 &&
                        build.function.template_arguments[0].kind==instantiation::TemplateArgument::Kind::Type &&
                        build.function.template_arguments[0].type.class_type==parameters[0].type.class_type &&
                        !build.function.template_arguments[0].type.pointer_depth && !build.function.template_arguments[0].type.reference_access;
                } else if (operation==I::AbstractRequireOpaqueStorage || operation==I::AbstractObserveOpaqueStorage ||
                    operation==I::AbstractRequireOpaqueLifetime || operation==I::AbstractRequireOpaqueRetainedHandle || operation==I::AbstractObserveOpaqueEnd || operation==I::AbstractObserveOpaqueHandleArray) {
                    const bool require_storage=operation==I::AbstractRequireOpaqueStorage;
                    const bool require_lifetime=operation==I::AbstractRequireOpaqueLifetime;
                    const bool retained=operation==I::AbstractRequireOpaqueRetainedHandle;
                    const bool attach=operation==I::AbstractObserveOpaqueHandleArray;
                    valid &= parameters.size()==(require_storage?3:attach?4:(require_lifetime || retained)?2:1) &&
                        parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access && parameters[0].type.mutable_pointee() &&
                        builtin_kind(parameters[0].type)==K::kw_void && build.function.template_arguments.size()==1 &&
                        build.function.template_arguments[0].kind==instantiation::TemplateArgument::Kind::Type &&
                        build.function.template_arguments[0].type.class_type && !build.function.template_arguments[0].type.pointer_depth &&
                        !build.function.template_arguments[0].type.reference_access;
                    if (valid && require_storage) valid=parameters[1].type.pointer_depth==1 && !parameters[1].type.reference_access &&
                        parameters[1].type.mutable_pointee() && builtin_kind(parameters[1].type)==K::kw_usize && parameters[2].type==builtin_type(K::kw_usize);
                    if (valid && require_lifetime) valid=parameters[1].type==builtin_type(K::kw_bool);
                    if (valid && retained) valid=parameters[1].type.pointer_depth==1 && !parameters[1].type.reference_access;
                    if (valid && attach) valid=parameters[1].type==builtin_type(K::kw_void,1) && parameters[2].type==builtin_type(K::kw_usize) &&
                        parameters[3].type==builtin_type(K::kw_bool);
                } else if (operation==I::AbstractRequireHandleArray) {
                    valid &= parameters.size()==2 && parameters[0].type==builtin_type(K::kw_void,1) && parameters[1].type==builtin_type(K::kw_usize);
                } else if (operation==I::AbstractRequireOwnedHandleOutput || operation==I::AbstractObserveOwnedHandleOutput) {
                    const bool observe=operation==I::AbstractObserveOwnedHandleOutput;
                    valid &= (parameters.size()==(observe?2:1) || (observe && parameters.size()==3)) &&
                        (parameters[0].type.pointer_depth==1 || parameters[0].type.pointer_depth==2) &&
                        !parameters[0].type.reference_access && parameters[0].type.mutable_pointee();
                    if (observe && valid) valid=parameters[1].type==builtin_type(K::kw_bool) &&
                        (parameters.size()==2 || parameters[2].type==builtin_type(K::kw_bool));
                } else if (operation==I::AbstractObserveSynchronousHandle || operation==I::AbstractObserveSynchronousInputHandle || operation==I::AbstractRequireSynchronousHandle) {
                    valid &= parameters.size()==1 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                        builtin_kind(parameters[0].type)==K::kw_void;
                } else if (operation==I::AbstractRequireScopedSynchronousIo) {
                    valid &= parameters.empty();
                } else if (operation==I::AbstractRequireOutputCount || operation==I::AbstractObserveTransferCount) {
                    const bool observe=operation==I::AbstractObserveTransferCount;
                    valid &= parameters.size()==(observe?4:1);
                    if (valid) {
                        const auto result=parameters[observe?2:0].type;
                        valid = result.pointer_depth==1 && !result.reference_access && result.mutable_pointee() &&
                            builtin_kind(result)==K::kw_u32;
                        if (observe) valid &= parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                            builtin_kind(parameters[0].type)==K::kw_void && parameters[1].type==builtin_type(K::kw_u32) &&
                            parameters[3].type==builtin_type(K::kw_bool);
                    }
                } else if (operation==I::AbstractRequireWritableBytes || operation==I::AbstractObserveByteOutput) {
                    const bool output=operation==I::AbstractObserveByteOutput;
                    valid &= parameters.size()==(output?3:2) && parameters[0].type.pointer_depth==1 &&
                        !parameters[0].type.reference_access && parameters[0].type.mutable_pointee() &&
                        builtin_kind(parameters[0].type)==K::kw_void && (parameters[1].type==builtin_type(K::kw_usize) ||
                            (!output && parameters[1].type==builtin_type(K::kw_u32)));
                    if (valid && output) valid=parameters[2].type==builtin_type(K::kw_i64);
                } else if (operation==I::AbstractAcquireScalarResource || operation==I::AbstractAccessScalarResource ||
                    operation==I::AbstractRequireScalarResource || operation==I::AbstractReleaseScalarResource) {
                    const bool rights=operation==I::AbstractAcquireScalarResource || operation==I::AbstractAccessScalarResource;
                    valid &= parameters.size()==(rights?3:1) && parameters[0].type==builtin_type(K::kw_i32) &&
                        build.function.template_arguments.size()==1 && build.function.template_arguments[0].kind==instantiation::TemplateArgument::Kind::Type &&
                        build.function.template_arguments[0].type.class_type && !build.function.template_arguments[0].type.pointer_depth &&
                        !build.function.template_arguments[0].type.reference_access;
                    if (valid && rights) valid = parameters[1].type==builtin_type(K::kw_bool) && parameters[2].type==builtin_type(K::kw_bool);
                } else if (operation==I::AbstractObserveBorrowedValue) {
                    valid &= parameters.size()==1 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access && is_integer_type(Type{parameters[0].type.class_type});
                } else if (operation==I::AbstractObserveCStringLength) {
                    valid &= parameters.size()==2 && parameters[0].type==builtin_type(K::kw_char,1) && parameters[1].type==builtin_type(K::kw_usize);
                } else if (operation==I::AbstractReadTerminatedElements || operation==I::AbstractRequireWritableTerminatedElements ||
                    operation==I::AbstractObserveTerminatedMutation) {
                    valid &= parameters.size()==1;
                    if (valid) {
                        const auto pointer=parameters[0].type;const auto element=Type{pointer.class_type};
                        valid = pointer.pointer_depth==1 && !pointer.reference_access && is_integer_type(element) &&
                            builtin_kind(element)!=K::kw_bool &&
                            (operation==I::AbstractReadTerminatedElements?!pointer.mutable_pointee():pointer.mutable_pointee());
                    }
                } else if (operation==I::AbstractReadElements || operation==I::AbstractRequireWritableElements ||
                    operation==I::AbstractObserveElementOutput) {
                    const bool observe=operation==I::AbstractObserveElementOutput;
                    valid &= parameters.size()==(observe?4:2);
                    if (valid) {
                        const auto pointer=parameters[0].type;
                        const auto element=Type{pointer.class_type};
                        const auto count=parameters[1].type;
                        valid = pointer.pointer_depth==1 && !pointer.reference_access && is_integer_type(element) &&
                            builtin_kind(element)!=K::kw_bool && !count.pointer_depth && !count.reference_access &&
                            (count==builtin_type(K::kw_i32) || count==builtin_type(K::kw_u32)) &&
                            (operation==I::AbstractReadElements?!pointer.mutable_pointee():pointer.mutable_pointee());
                        if (observe) valid &= parameters[2].type==count && parameters[3].type==builtin_type(K::kw_bool);
                    }
                } else if (operation==I::AbstractRequireDefaultAlignedCrtAllocation || operation==I::AbstractRequireDefaultAlignedCrtRelease) {
                    const bool allocation=operation==I::AbstractRequireDefaultAlignedCrtAllocation;
                    valid &= parameters.size()==(allocation?2:1);
                    if (valid && allocation) valid=parameters[0].type==builtin_type(K::kw_usize) && parameters[1].type==builtin_type(K::kw_usize);
                    else if (valid) {
                        const auto pointer=parameters[0].type;
                        valid = pointer.pointer_depth==1 && !pointer.reference_access && pointer.mutable_pointee() && builtin_kind(pointer)==K::kw_void;
                    }
                } else if (operation==I::AbstractRequireThreadDpiContext) {
                    valid &= parameters.size()==1;
                    if (valid) {
                        const auto context=parameters[0].type;
                        valid=context.pointer_depth==1 && !context.reference_access && !context.mutable_pointee();
                    }
                } else if (operation==I::AbstractRequireSystemArrowQuery) {
                    valid &= parameters.size()==2;
                    if (valid) {
                        const auto instance=parameters[0].type,name=parameters[1].type;
                        valid=instance.pointer_depth==1 && !instance.reference_access && !instance.mutable_pointee() &&
                            name.pointer_depth==1 && !name.reference_access && !name.mutable_pointee() &&
                            builtin_kind(Type{name.class_type})==K::kw_wchar;
                    }
                } else if (operation==I::AbstractRequireNonretainingUtf8Conversion) {
                    valid &= parameters.size()==6;
                    if (valid) {
                        const auto source=parameters[2].type,destination=parameters[4].type;
                        valid=parameters[0].type==builtin_type(K::kw_u32) && parameters[1].type==builtin_type(K::kw_u32) &&
                            source==builtin_type(K::kw_char,1) && parameters[3].type==builtin_type(K::kw_i32) &&
                            destination.pointer_depth==1 && !destination.reference_access && destination.mutable_pointee() &&
                            builtin_kind(destination)==K::kw_wchar && parameters[5].type==builtin_type(K::kw_i32);
                    }
                } else if (operation==I::AbstractReadCString || operation==I::AbstractRequireNonretainingCStringRead || operation==I::AbstractObserveCString) {
                    valid &= parameters.size()==1 || (operation==I::AbstractObserveCString && parameters.size()==3);
                    if (valid) {
                        const auto pointer=parameters[0].type;
                        valid = pointer.pointer_depth==1 && !pointer.reference_access && builtin_kind(pointer)==K::kw_char &&
                            (operation!=I::AbstractRequireNonretainingCStringRead || !pointer.mutable_pointee());
                        if (parameters.size()==3) valid &= parameters[1].type==builtin_type(K::kw_usize) && parameters[2].type==builtin_type(K::kw_bool);
                    }
                } else if (operation==I::AbstractRequireOutput) {
                    valid &= parameters.size()==1 && parameters[0].type.pointer_depth==1 && !parameters[0].type.reference_access &&
                        parameters[0].type.mutable_pointee() && builtin_kind(parameters[0].type)!=K::kw_void;
                } else if (valid && parameters.size()==2) {
                    const auto pointer=parameters[0].type;
                    if (operation==I::AbstractReadBytes)
                        valid = pointer==builtin_type(K::kw_void,1) && (parameters[1].type==builtin_type(K::kw_usize) ||
                            parameters[1].type==builtin_type(K::kw_u32));
                    else valid = pointer.pointer_depth==1 && !pointer.reference_access && pointer.mutable_pointee() &&
                        builtin_kind(pointer)!=K::kw_void && parameters[1].type==builtin_type(K::kw_bool);
                } else valid=false;
            } else if (operation == I::PopulationCount) {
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
                element.remove_pointers(element.pointer_depth);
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
        receiver.remove_pointers();
        auto completed = complete_class(receiver, declaration.span);
        if (!completed) return completed;
        if (declaration.defaulted && build.function.parameters.size() == 2) {
            const auto destination = build.scopes.front().front().address;
            auto& source = build.scopes.front().back();
            const auto access = build.function.parameters[1].type.reference_access;
            if (access == 3) {
                // Generated move itself discharges source responsibility on
                // both success and failure; never destroy the root again.
                source.relocated = true;
                auto moved = move_object(build, receiver, destination, source.address, declaration.span);
                if (!moved) return moved;
            } else {
                auto copied = copy_object(build, receiver, destination, source.address, declaration.span, false, true);
                if (!copied) return std::unexpected(copied.error());
            }
            auto returned = emit_return(build, {}, declaration.span);
            if (!returned) return returned;
            if (!failure_probe && !result_probe) program.functions.at(function_id.index()) = std::move(build.function);
            return {};
        }
        const auto fields = program.find(receiver.class_type)->fields;
        auto self = context.expressions.emplace<frontend::ast::expr::Reference>(declaration.span,
            frontend::ast::expr::Reference{sources.identifier_table().intern("this")});
        for (const auto& field : fields) {
            if (sources.identifier_table().find(field.name).starts_with("$virtual.")) continue;
            auto member = context.expressions.emplace<frontend::ast::expr::MemberAccess>(field.span,
                frontend::ast::expr::MemberAccess{self, field.name});
            auto location = lower_lvalue(build, member);
            if (!location) return std::unexpected(location.error());
            auto initializer = std::find_if(declaration.constructor_initializers.begin(), declaration.constructor_initializers.end(),
                [&](const auto& entry) { return entry.member == field.name; });
            // The member's initialization is a full receiving expression.
            // Its temporaries survive conversion, copying and the final store.
            struct MemberExpression {
                FunctionBuild& build;
                bool full;
                explicit MemberExpression(FunctionBuild& state) : build(state), full(state.expression_depth++ == 0) {}
                ~MemberExpression() { --build.expression_depth; }
            } receiving_expression(build);
            auto value = initializer == declaration.constructor_initializers.end()
                ? lower_value_initialization(build, field.type, field.span)
                : lower_union_initializer(build, initializer->expression, field.type);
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
            if (receiving_expression.full && !build.expression_temporaries.empty() &&
                build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
                auto cleanup = cleanup_expression_temporaries(build, field.span, true);
                if (!cleanup) return cleanup;
            }
        }
        auto slots = initialize_virtual_slots(build, receiver, build.scopes.front().front().address, declaration.span);
        if (!slots) return slots;
    }

    if (diagnostic_replay && queued.key == diagnostic_replay->root && !queued.parent &&
        !failure_probe && !result_probe) {
        return lower_recovery_body(build, declaration, *diagnostic_replay);
    }

    auto body = lower_statement(build, declaration.body);
    if (!body) {
        return body;
    }

    auto& exit_block = build.function.blocks.at(build.current_block.index());
    if (exit_block.terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
        std::vector<Function::BasicBlock::ID> pending {Function::BasicBlock::ID {1}};
        std::unordered_set<u32> reached;
        while (!pending.empty()) {
            auto id = pending.back(); pending.pop_back();
            if (!id || !reached.insert(id.index()).second) continue;
            const auto& term = build.function.blocks.at(id.index()).terminator;
            if (term.kind == Function::BasicBlock::Terminator::Kind::Branch ||
                term.kind == Function::BasicBlock::Terminator::Kind::ConditionalBranch) {
                pending.push_back(term.target);
                if (term.kind == Function::BasicBlock::Terminator::Kind::ConditionalBranch) pending.push_back(term.alternate_target);
            }
        }
        if (reached.contains(build.current_block.index())) {
            // Only reachable normal completion contributes void.
            build.scopes.clear();
            auto returned = lower_return(build, {}, declaration.span);
            if (!returned) return returned;
        } else exit_block.terminator.kind = Function::BasicBlock::Terminator::Kind::Unreachable;
    }


    if (declaration.abstract_contract) {
        using I = Function::Instruction;
        using Term = Function::BasicBlock::Terminator;
        const auto unsupported_model = [&](SourceSpan span) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
                "abstract foreign contract operation is outside the initial proof model"});
        };
        // A nonterminating model must never erase the actual native return
        // path. Until abstract loop summaries exist, require a finite CFG.
        std::vector<usize> incoming(build.function.blocks.size());
        for (const auto& block : build.function.blocks) {
            const auto& term = block.terminator;
            const auto count_edge = [&](Function::BasicBlock::ID target) -> bool {
                if (!target || target.index() >= incoming.size()) return false;
                ++incoming[target.index()];
                return true;
            };
            if ((term.kind == Term::Kind::Branch || term.kind == Term::Kind::ConditionalBranch) && !count_edge(term.target))
                return unsupported_model(term.span);
            if (term.kind == Term::Kind::ConditionalBranch && !count_edge(term.alternate_target))
                return unsupported_model(term.span);
        }
        std::vector<usize> ready;
        for (usize index = 0; index < incoming.size(); ++index) if (!incoming[index]) ready.push_back(index);
        for (usize index = 0; index < ready.size(); ++index) {
            const auto& term = build.function.blocks.at(ready[index]).terminator;
            const auto remove_edge = [&](Function::BasicBlock::ID target) {
                if (!--incoming[target.index()]) ready.push_back(target.index());
            };
            if (term.kind == Term::Kind::Branch || term.kind == Term::Kind::ConditionalBranch) remove_edge(term.target);
            if (term.kind == Term::Kind::ConditionalBranch) remove_edge(term.alternate_target);
        }
        if (ready.size() != incoming.size())
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, declaration.span,
                "abstract contract currently requires finite acyclic control flow"});
        std::set<usize> locals, native_fields;
        for (const auto& block : build.function.blocks) for (const auto& ins : block.instructions)
            if (ins.kind == I::Kind::Allocate) {
                if (ins.boolean || !ins.result || !abstract_value(ins.operand_type) || ins.type.pointer_depth != ins.operand_type.pointer_depth + 1)
                    return unsupported_model(ins.span);
                locals.insert(ins.result.index());
            }
        for (const auto& block : build.function.blocks) for (const auto& ins : block.instructions)
            if (ins.kind==I::Kind::FieldAddress && ins.result) native_fields.insert(ins.result.index());
        if (!build.function.lifetime_transitions.empty()) return unsupported_model(declaration.span);
        for (const auto& event : build.function.lifetime_ends)
            if (event.relocation_destination || !event.address || !locals.contains(event.address.index()) ||
                (event.kind != Function::LifetimeEnd::Kind::Scope && event.kind != Function::LifetimeEnd::Kind::ConditionalScope))
                return unsupported_model(event.span);
        for (const auto& block : build.function.blocks) {
            if (block.terminator.kind == Term::Kind::Terminate) return unsupported_model(block.terminator.span);
            for (const auto& ins : block.instructions) switch (ins.kind) {
            case I::Kind::Integer: case I::Kind::Boolean: case I::Kind::NullPointer: case I::Kind::Parameter: case I::Kind::ZeroInitialize:
            case I::Kind::SizeOf: case I::Kind::AlignOf:
                if (!abstract_value(ins.type)) return unsupported_model(ins.span);
                break;
            case I::Kind::FieldAddress:
                if (!ins.result || ins.arguments.size()!=1) return unsupported_model(ins.span);
                break;
            case I::Kind::Load:
                // A scalar read of an actual native output may be checked
                // after observation. All nonlocal stores remain forbidden.
                if (!abstract_value(ins.type) || ins.arguments.empty() ||
                    (!locals.contains(ins.arguments.front().index()) && !native_fields.contains(ins.arguments.front().index()) && ins.type.pointer_depth))
                    return unsupported_model(ins.span);
                break;
            case I::Kind::Store:
                if (!abstract_value(ins.type) || ins.arguments.empty() || !locals.contains(ins.arguments.front().index()))
                    return unsupported_model(ins.span);
                break;
            case I::Kind::Binary:
                if (!abstract_value(ins.type) || !abstract_value(ins.operand_type) ||
                    (ins.operand_type.pointer_depth && ins.operation != frontend::Token::Kind::punc_equalequal &&
                        ins.operation != frontend::Token::Kind::punc_exclamationequal))
                    return unsupported_model(ins.span);
                break;
            case I::Kind::Conversion: {
                // A direct scalar pointer dereference lowers through a
                // reference designation before its separately checked Load.
                // No other reference conversion is enabled in abstract bodies.
                const bool scalar_designation=ins.type.pointer_depth==1 && ins.type.reference_access &&
                    ins.operand_type.pointer_depth==1 && !ins.operand_type.reference_access &&
                    ins.type.class_type==ins.operand_type.class_type && is_integer_type(Type{ins.type.class_type});
                if (!scalar_designation && (!abstract_value(ins.type) || !abstract_value(ins.operand_type) ||
                    (bool(ins.type.pointer_depth) != bool(ins.operand_type.pointer_depth) &&
                        !(ins.type.pointer_depth==1 && !ins.type.reference_access && !ins.operand_type.pointer_depth &&
                            is_integer_type(ins.operand_type))))) return unsupported_model(ins.span);
                break;
            }
            case I::Kind::AbstractMemoryAdd: case I::Kind::AbstractMemoryRemove:
                if (ins.field_index >= program.abstract_spaces.size() ||
                    (ins.kind == I::Kind::AbstractMemoryAdd ? (ins.arguments.size() != 2 && ins.arguments.size() != 3) : ins.arguments.size() != 1))
                    return unsupported_model(ins.span);
                break;
            case I::Kind::AbstractFieldRead: case I::Kind::AbstractFieldWrite:
                if (ins.field_index >= program.abstract_fields.size() ||
                    ins.arguments.size() != (ins.kind == I::Kind::AbstractFieldWrite ? 2 : 1))
                    return unsupported_model(ins.span);
                break;
            case I::Kind::Allocate: break;
            case I::Kind::Call:
                // The observation is special; other calls may only compute
                // scalar facts. Their closed call graph is verified after
                // all requested instances have been lowered.
                if (ins.callee != function_id && !(ins.boolean && is_void_type(ins.type)) &&
                    (!abstract_value(ins.type) || ins.type.pointer_depth))
                    return unsupported_model(ins.span);
                break;
            default: return unsupported_model(ins.span);
            }
        }
    }

    if (!failure_probe && !result_probe) program.functions.at(function_id.index()) = std::move(build.function);
    return {};
}


} // namespace intermediate

