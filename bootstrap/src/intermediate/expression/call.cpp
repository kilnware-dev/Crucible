#include "frontend/ast/expr/numeric.hpp"
#include "core/intrinsic.hpp"
#include "intermediate/expression_lowering.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/initializer_list.hpp"

#include "frontend/ast/expr/call.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/string.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/result_dispatch.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

namespace intermediate {

core::Result<std::vector<frontend::ast::Expression::ID>> ast_lowerer::expand_arguments(
    FunctionBuild& build, const std::vector<frontend::ast::Expression::ID>& arguments) {
    const auto unary_kind = context.expressions.kind<frontend::ast::expr::Unary>();
    std::vector<frontend::ast::Expression::ID> expanded;
    for (auto argument : arguments) {
        if (argument.kind == unary_kind) {
            const auto unary = context.expressions.get<frontend::ast::expr::Unary>(argument);
            if (unary.operation == frontend::Token::Kind::punc_ellipsis) {
                using namespace frontend::ast;
                std::vector<IdentifierTable::Symbol> packs;
                const auto collect = [&](auto&& self, Expression::ID id) -> void {
                    if (id.kind == context.expressions.kind<expr::Reference>()) {
                        const auto name = context.expressions.get<expr::Reference>(id).name;
                        if (build.parameter_packs.contains(name) && std::find(packs.begin(), packs.end(), name) == packs.end())
                            packs.push_back(name);
                    } else if (id.kind == unary_kind) self(self, context.expressions.get<expr::Unary>(id).operand);
                    else if (id.kind == context.expressions.kind<expr::Binary>()) {
                        const auto b = context.expressions.get<expr::Binary>(id);
                        self(self, b.left); self(self, b.right);
                    } else if (id.kind == context.expressions.kind<expr::Call>()) {
                        const auto call = context.expressions.get<expr::Call>(id);
                        for (auto operand : call.arguments) self(self, operand);
                    }
                };
                collect(collect, unary.operand);
                if (packs.empty())
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, argument.span, "argument expansion requires a function parameter pack"});
                const auto count = build.parameter_packs.at(packs.front()).size();
                for (auto name : packs)
                    if (build.parameter_packs.at(name).size() != count)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, argument.span, "pack expansion lengths disagree"});
                const auto substitute = [&](auto&& self, Expression::ID id, usize index) -> Expression::ID {
                    if (id.kind == context.expressions.kind<expr::Reference>()) {
                        auto ref = context.expressions.get<expr::Reference>(id);
                        if (const auto pack = build.parameter_packs.find(ref.name); pack != build.parameter_packs.end()) {
                            ref.name = pack->second[index];
                            return context.expressions.emplace<expr::Reference>(id.span, ref);
                        }
                    } else if (id.kind == unary_kind) {
                        auto value = context.expressions.get<expr::Unary>(id);
                        value.operand = self(self, value.operand, index);
                        return context.expressions.emplace<expr::Unary>(id.span, value);
                    } else if (id.kind == context.expressions.kind<expr::Binary>()) {
                        auto value = context.expressions.get<expr::Binary>(id);
                        value.left = self(self, value.left, index);
                        value.right = self(self, value.right, index);
                        return context.expressions.emplace<expr::Binary>(id.span, value);
                    } else if (id.kind == context.expressions.kind<expr::Call>()) {
                        auto value = context.expressions.get<expr::Call>(id);
                        for (auto& operand : value.arguments) operand = self(self, operand, index);
                        return context.expressions.emplace<expr::Call>(id.span, value);
                    }
                    return id;
                };
                for (usize index = 0; index < count; ++index)
                    expanded.push_back(substitute(substitute, unary.operand, index));
                continue;
            }
        }
        expanded.push_back(argument);
    }
    return expanded;
}

core::Result<Value::ID> ast_lowerer::lower_call_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    const auto integer_kind = context.expressions.kind<frontend::ast::expr::Integer>();
    const auto nullptr_kind = context.expressions.kind<frontend::ast::expr::Nullptr>();
    const auto reference_kind = context.expressions.kind<frontend::ast::expr::Reference>();
    const auto unary_kind = context.expressions.kind<frontend::ast::expr::Unary>();
    auto call = context.expressions.get<frontend::ast::expr::Call>(expression);
    using K = frontend::Token::Kind;
    if (call.execution_phase == K::kw_meta) {
        const auto mutabilities = lexical_mutabilities(build);
        auto evaluated = evaluate_constant_expression(expression, expected, build.function.name,
            {build.template_arguments, build.template_parameters, build.owner_class, mutabilities}, expression.span,
            {}, {}, nullptr, &build);
        if (!evaluated) return std::unexpected(evaluated.error());
        if (is_void_type(evaluated->type)) return Value::ID{};
        Function::Instruction constant{};
        constant.kind = evaluated->pointer ? (evaluated->pointer->null ? Function::Instruction::Kind::NullPointer : Function::Instruction::Kind::String)
            : evaluated->type == builtin_type(K::kw_bool) ? Function::Instruction::Kind::Boolean : Function::Instruction::Kind::Integer;
        constant.type = evaluated->type;
        constant.span = expression.span;
        constant.result = make_value(build, evaluated->type, expression.span);
        constant.pointer_constant = evaluated->pointer;
        constant.boolean = evaluated->integer != "0";
        constant.integer = evaluated->integer;
        const auto value = constant.result;
        append_instruction(build, std::move(constant));
        return value;
    }
    auto expanded = expand_arguments(build, call.arguments);
    if (!expanded) return std::unexpected(expanded.error());
    call.arguments = std::move(*expanded);
    if (call.type_owner) return lower_member_call(build, call, expression.span);
    if (call.callee_expression.index) {
        auto designator = call.callee_expression;
        if (designator.kind == unary_kind) {
            const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(designator);
            if (unary.operation == frontend::Token::Kind::punc_star) {
                auto operand = lower_expression(build, unary.operand);
                if (!operand) return operand;
                const auto type = build.value_types.at(*operand);
                if (const auto* def = program.find(type.class_type); def && def->function_signature) {
                    if (type.pointer_depth == 1)
                        return lower_indirect_call(build, *operand, call.arguments, expression.span);
                    if (type.pointer_depth == 2) {
                        Type loaded_type{type.class_type, 1};
                        const auto loaded = make_value(build, loaded_type, expression.span);
                        Function::Instruction load{};
                        load.kind = Function::Instruction::Kind::Load;
                        load.type = loaded_type;
                        load.result = loaded;
                        load.span = expression.span;
                        load.arguments = {*operand};
                        append_instruction(build, std::move(load));
                        return lower_indirect_call(build, loaded, call.arguments, expression.span);
                    }
                }
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "indirect callee must designate a function pointer"});
            }
        }
        auto callee = lower_expression(build, designator);
        if (!callee) return callee;
        if (find_lambda(build.value_types.at(*callee)))
            return lower_lambda_call(build, *callee, call.arguments, expression.span, call.mutable_receiver, call.explicit_arguments);
        return lower_indirect_call(build, *callee, call.arguments, expression.span);
    }
    // Primitive type names are reserved tokens, not function designators.
    // The AST also retains the spelling before lexical namespace qualification.
    if (!call.lookup_span.file && !call.receiver.index && !call.explicit_template_list && call.arguments.empty()) {
        const auto name = call.unqualified_name ? call.unqualified_name : call.source_name;
        for (const auto& definition : program.classes) {
            if (!definition.scoped_enum && definition.builtin_type != frontend::Token::Kind::none &&
                definition.name == name) {
                return lower_value_initialization(build, Type{definition.id, 0}, expression.span);
            }
        }
    }
    if (!call.lookup_span.file && !call.receiver.index) {
        const auto local_name = call.unqualified_name ? call.unqualified_name : call.source_name;
        const bool local = lookup_local(build.scopes, build.lookup_scope_floor, local_name, LocalLookupMode::all) != nullptr;
        if (!local) {
            auto global = lookup_global(build, local_name, expression.span);
            if (!global) return std::unexpected(global.error());
            if (*global && (!call.explicit_template_list || find_lambda((**global).type))) {
                const auto location = **global;
                const auto callee = make_value(build, location.type, expression.span);
                Function::Instruction load{};
                load.kind = Function::Instruction::Kind::Load;
                load.type = location.type;
                load.result = callee;
                load.span = expression.span;
                load.arguments = {location.address};
                append_instruction(build, std::move(load));
                if (find_lambda(location.type)) {
                    build.designated_values.emplace(callee, location.address);
                    if (call.mutable_receiver && location.readonly)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "mutable lambda call requires a mutable receiver"});
                    return lower_lambda_call(build, callee, call.arguments, expression.span, call.mutable_receiver, call.explicit_arguments);
                }
                if (call.mutable_receiver)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "mutable call requires a closure receiver"});
                return lower_indirect_call(build, callee, call.arguments, expression.span);
            }
        }
        if (local) {
            sources.mark(expression.span, local_name, core::SemanticKind::variable);
            auto reference = context.expressions.emplace<frontend::ast::expr::Reference>(
                expression.span, frontend::ast::expr::Reference{local_name});
            auto callee = lower_expression(build, reference);
            if (!callee) return callee;
            if (find_lambda(build.value_types.at(*callee)))
                return lower_lambda_call(build, *callee, call.arguments, expression.span, call.mutable_receiver, call.explicit_arguments);
            const auto type = build.value_types.at(*callee);
            if (!type.pointer_depth && builtin_kind(type) == frontend::Token::Kind::none) {
                auto invocation = call;
                invocation.receiver = reference;
                invocation.source_name = sources.identifier_table().intern("operator()");
                return lower_member_call(build, invocation, expression.span);
            }
            if (call.mutable_receiver || call.explicit_template_list)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "marked or templated call requires a closure receiver"});
            return lower_indirect_call(build, *callee, call.arguments, expression.span);
        }
        if (call.mutable_receiver)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "mutable call requires a named closure"});
    }
    if (call.receiver.kind && call.receiver.index) {
        if (sources.identifier_table().find(call.source_name).starts_with("~")) {
            return lower_explicit_destruction(build, call, expression.span);
        }
        std::optional<LValue> resolved_receiver;
        bool owned_receiver = false;
        if (call.indirect_receiver) {
            auto receiver = lower_arrow_receiver(build, call.receiver, expression.span);
            if (!receiver) return std::unexpected(receiver.error());
            resolved_receiver = *receiver;
        } else if (call.receiver.kind == unary_kind &&
            context.expressions.get<frontend::ast::expr::Unary>(call.receiver).operation == frontend::Token::Kind::punc_star) {
            // A member call through unary indirection must likewise evaluate the
            // operator only once, even if the member is a method rather than a field.
            auto value = lower_expression(build, call.receiver);
            if (!value) return value;
            if (!*value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "indirection has no member receiver"});
            auto type = build.value_types.at(*value);
            if (!type.pointer_depth) {
                auto receiver = operator_receiver(build, *value, expression.span);
                if (!receiver) return std::unexpected(receiver.error());
                resolved_receiver = *receiver;
            } else if (type.pointer_depth == 1) {
                const bool readonly = type.reference_access == 1;
                type.remove_pointers();
                type.reference_access = 0;
                resolved_receiver = LValue{*value, type, readonly};
            } else {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "member call requires an object receiver"});
            }
        }
        if (!resolved_receiver && call.receiver.kind==context.expressions.kind<frontend::ast::expr::Reference>()) {
            const auto name=context.expressions.get<frontend::ast::expr::Reference>(call.receiver).name;
            if (const auto* local=lookup_local(build.scopes,build.lookup_scope_floor,name,LocalLookupMode::addressable);
                local && local->address && !local->type.pointer_depth) {
                auto receiver=lower_lvalue(build,call.receiver);
                if (!receiver) return std::unexpected(receiver.error());
                resolved_receiver=*receiver;
            }
        }
        if (!resolved_receiver) {
            auto value = lower_expression(build, call.receiver);
            if (!value) return value;
            if (!*value) return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "receiver requires an object"});
            const auto type = build.value_types.at(*value);
            owned_receiver = !type.reference_access && !type.pointer_depth && !build.designated_values.contains(*value);
            auto receiver = operator_receiver(build, *value, expression.span);
            if (!receiver) return std::unexpected(receiver.error());
            resolved_receiver = *receiver;
        }
        // A field holding a callable pointer uses the same indirect-call
        // operation as a local pointer, rather than member overload lookup.
        auto member = context.expressions.emplace<frontend::ast::expr::MemberAccess>(expression.span,
            frontend::ast::expr::MemberAccess{call.receiver, call.source_name, call.indirect_receiver});
        auto field = lower_lvalue(build, member, resolved_receiver);
        if (field) {
            if (const auto* def = program.find(field->type.class_type);
                def && ((def->function_signature && field->type.pointer_depth == 1) || find_lambda(field->type))) {
                auto callee = make_value(build, field->type, expression.span);
                Function::Instruction load{};
                load.kind = Function::Instruction::Kind::Load;
                load.type = field->type;
                load.result = callee;
                load.span = expression.span;
                load.arguments = {field->address};
                append_instruction(build, std::move(load));
                if (find_lambda(field->type)) {
                    build.designated_values.emplace(callee, field->address);
                    if (call.mutable_receiver && field->readonly)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "mutable lambda call requires a mutable receiver"});
                    return lower_lambda_call(build, callee, call.arguments, expression.span, call.mutable_receiver, call.explicit_arguments);
                }
                if (call.explicit_template_list)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span,
                        "explicit template arguments require a callable template"});
                return lower_indirect_call(build, callee, call.arguments, expression.span);
            }
            if (!field->type.pointer_depth && builtin_kind(field->type) == frontend::Token::Kind::none) {
                auto invocation = call;
                invocation.receiver = member;
                invocation.indirect_receiver = false;
                invocation.source_name = sources.identifier_table().intern("operator()");
                return lower_member_call(build, invocation, expression.span, {}, {}, {}, false, *field);
            }
        }
        return lower_member_call(build, call, expression.span, {}, {}, {}, false, resolved_receiver, owned_receiver);
    }

    if (!call.lookup_span.file && !call.explicit_template_list) {
        for (usize index = 0; index < build.template_parameters.size(); ++index) {
            const auto& parameter = build.template_parameters[index];
            if (parameter.kind != frontend::ast::TemplateParameterList::Parameter::Kind::Type ||
                parameter.name != call.source_name) {
                continue;
            }
            if (index >= build.template_arguments.size() ||
                build.template_arguments[index].kind != TemplateArgument::Kind::Type) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                                   "type parameter has no concrete type argument"});
            }
            auto type = materialize_type(build.template_arguments[index].type, expression.span);
            if (!type) {
                return std::unexpected(type.error());
            }
            if (call.arguments.empty()) return lower_value_initialization(build, *type, expression.span);
            if (find_lambda(*type) && call.arguments.size() == 1) {
                auto source = copy_source(build, call.arguments.front(), *type);
                if (!source) return std::unexpected(source.error());
                if (*source) return copy_value(build, *type, (**source).address, expression.span);
                auto value = lower_expression(build, call.arguments.front(), *type);
                if (!value) return value;
                if (!*value || build.value_types.at(*value) != *type)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, expression.span, "closure constructor argument has the wrong type"});
                return copy_for_value(build, *value, expression.span);
            }
            break;
        }
    }

    const auto& class_declarations = context.declarations.pool<frontend::ast::decl::Class>();
    const auto class_kind = context.declarations.kind<frontend::ast::decl::Class>();
    const auto visible_class = [&](IdentifierTable::Symbol name) {
        for (usize index = 0; index < class_declarations.size(); ++index) {
            const auto& declaration = class_declarations[index];
            if (declaration.name != name) continue;
            const frontend::ast::Declaration::ID declaration_id{
                class_kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, declaration.span};
            if (declaration_is_visible(declaration_id, expression.span.file, expression.span.offset)) return true;
        }
        return false;
    };
    const auto visible_alias = [&](IdentifierTable::Symbol name) {
        return std::any_of(context.type_aliases.begin(), context.type_aliases.end(), [&](const auto& alias) {
            return alias.name == name && alias_is_visible(alias, expression.span);
        });
    };
    const auto visible_function = [&](IdentifierTable::Symbol name) {
        const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
        const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
        for (usize index = 0; index < declarations.size(); ++index) {
            const auto& declaration = declarations[index];
            if (declaration.name != name || declaration.has_receiver || !declaration.specialization_arguments.empty())
                continue;
            if (declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, declaration.span},
                expression.span.file, expression.span.offset)) return true;
        }
        return false;
    };
    // Constructor syntax shares the ordinary lexical name space with calls.
    // Search enclosing scopes before deciding whether the nearest name is a
    // function, a nominal class, or a transparent alias.
    bool names_visible_class = false;
    bool names_visible_alias = false;
    if (call.lookup_span.file) {
        // Meta emission names a definition-site free function, never a caller local, class or alias.
    } else if (call.unqualified_name && !call.lookup_scope.empty()) {
        const std::string spelling(sources.identifier_table().find(call.unqualified_name));
        auto scope = call.lookup_scope;
        for (;;) {
            const auto name = sources.identifier_table().intern(scope + spelling);
            names_visible_class = visible_class(name);
            names_visible_alias = visible_alias(name);
            if (names_visible_class || names_visible_alias) {
                call.source_name = name;
                break;
            }
            if (visible_function(name) || scope.empty()) break;
            scope.resize(scope.size() - 2);
            const auto parent = scope.rfind("::");
            scope.resize(parent == std::string::npos ? 0 : parent + 2);
        }
    } else {
        names_visible_class = visible_class(call.source_name);
        names_visible_alias = visible_alias(call.source_name);
    }
    if (names_visible_class) {
        sources.mark(expression.span, call.source_name, core::SemanticKind::class_name);
        return lower_class_constructor_call(build, call, expression.span);
    }

    // A transparent type alias denotes its target in construction expressions,
    // not merely in type declarations. Resolve with the ordinary alias lookup
    // (including template arguments and definition-site lookup).
    if (names_visible_alias) {
        frontend::ast::TypeSyntax syntax{};
        syntax.kind = frontend::ast::TypeSyntax::Kind::Named;
        syntax.name = call.source_name;
        syntax.span = expression.span;
        syntax.template_arguments = call.explicit_arguments;
        const auto syntax_id = context.type_syntax.add(std::move(syntax));
        const auto type_id = context.types.add_dependent({syntax_id});
        auto type = resolve_body_type(build, type_id, expression.span);
        if (!type) return std::unexpected(type.error());
        sources.mark(expression.span, call.source_name, core::SemanticKind::class_name);
        if (call.arguments.empty()) return lower_value_initialization(build, *type, expression.span);
        return lower_class_constructor_call(build, call, expression.span, *type);
    }

    const bool full_expression = build.temporary_scope_root.kind == expression.kind &&
        build.temporary_scope_root.index == expression.index;
    std::vector<CallArgument> designations(call.arguments.size());
    std::vector<Value::ID> temporary_flags(call.arguments.size());
    std::vector<Value::ID> arguments(call.arguments.size());
    std::vector<Type> argument_types(call.arguments.size());
    const auto initializer_list_kind = context.expressions.kind<frontend::ast::expr::InitializerList>();
    // Selection may inspect a value, but binding a selected reference
    // must not emit a speculative ordinary read of its storage. In
    // particular an atomic load on a shared scalar cannot be preceded by
    // a non-atomic load just because overload resolution needed its type.
    const bool replay_arguments = std::any_of(call.arguments.begin(), call.arguments.end(), [&](auto argument) {
        if (argument.kind == reference_kind || argument.kind == initializer_list_kind) return true;
        if (argument.kind == unary_kind)
            return context.expressions.get<frontend::ast::expr::Unary>(argument).operation == frontend::Token::Kind::punc_star;
        return false;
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
    const auto gather_argument = [&](FunctionBuild& build, usize index,bool bind_designation=false) -> core::Result<void> {
        arguments[index] = {};
        temporary_flags[index] = {};
        argument_types[index] = {};
        auto info = inspect_argument(build, call.arguments[index]);
        if (!info) return std::unexpected(info.error());
        const auto argument = info->expression;
        auto designator = argument;
        if (argument.kind == unary_kind) {
            const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(argument);
            if (unary.operation == frontend::Token::Kind::punc_ampersand) designator = unary.operand;
        }
        if (designator.kind == reference_kind && !info->location.address) {
            const auto name = context.expressions.get<frontend::ast::expr::Reference>(designator).name;
            const bool local = lookup_local(build.scopes, build.lookup_scope_floor, name, LocalLookupMode::all) != nullptr;
            if (!local) {
                const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
                for (usize i = 0; i < functions.size(); ++i) {
                    const auto& fn = functions[i];
                    frontend::ast::Declaration::ID id{context.declarations.kind<frontend::ast::decl::Function>(),
                        frontend::ast::Declaration::Index{static_cast<u32>(i + 1)}, fn.span};
                    if (fn.name == name && declaration_is_visible(id, expression.span.file, expression.span.offset)) {
                        info->function_name = name;
                        break;
                    }
                }
            }
        }
        designations[index] = *info;
        if ((info->consuming || info->marked) && info->location.address) {
            argument_types[index] = info->location.type;
            return {};
        }
        if (bind_designation && !info->consuming && !info->marked) {
            if (!info->location.address) {
                auto location=lower_lvalue(build,argument);
                if (!location) return std::unexpected(location.error());
                info->location=*location;
            }
            designations[index]=*info;
            argument_types[index]=info->location.type;
            return {};
        }
        if (frontend::ast::is_meta_numeric(context, argument)) {
            // A literal-only comparison already has Boolean type. Numerical
            // meta expressions still require independently established context.
            try {
                const auto meta = frontend::ast::evaluate_meta_numeric(context, sources.identifier_table(), argument);
                argument_types[index] = meta.boolean ? builtin_type(frontend::Token::Kind::kw_bool) : Type{};
            } catch (const std::exception& e) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, argument.span, e.what()});
            }
            return {};
        }
        if (argument.kind == nullptr_kind || argument.kind == initializer_list_kind || info->function_name) {
            argument_types[index] = Type{};
            return {};
        }

        auto value = lower_expression(build, argument);
        if (!value) {
            return std::unexpected(value.error());
        }

        if (!build.value_types.contains(*value)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, argument.span, "cannot determine argument type"});
        }

        arguments[index] = *value;
        const auto actual = build.value_types.at(*value);
        argument_types[index] = actual;
        if (!info->location.address) {
            if (const auto location = build.designated_values.find(*value);
                location != build.designated_values.end() && location->second) {
                info->location = {location->second, actual, build.readonly_designations.contains(*value)};
                designations[index].location = info->location;
            }
        }
        if (full_expression && !info->location.address && !actual.reference_access &&
            !info->marked && !info->consuming && !build.raised_outcomes.contains(*value)) {
            const auto* definition = program.find(actual.class_type);
            if (definition && !definition->result_type && !is_void_type(actual)) {
                Value::ID address{};
                // Adopt materialized construction storage, especially the
                // receiver of an associated block, rather than make a second
                // physical object for a borrowed argument.
                consume_associated_value(build, *value, argument.span);
                if (auto storage = build.construction_storage.find(*value); storage != build.construction_storage.end()) {
                    address = storage->second;
                    build.construction_storage.erase(storage);
                } else {
                    Type pointer = actual;
                    ++pointer.pointer_depth;
                    address = make_value(build, pointer, argument.span);
                    Function::Instruction allocation{};
                    allocation.kind = Function::Instruction::Kind::Allocate;
                    allocation.result = address;
                    allocation.type = pointer;
                    allocation.operand_type = actual;
                    allocation.span = argument.span;
                    append_instruction(build, std::move(allocation));
                    Function::Instruction store{};
                    store.kind = Function::Instruction::Kind::Store;
                    store.type = actual;
                    store.span = argument.span;
                    store.arguments = {address, *value};
                    append_instruction(build, std::move(store));
                }
                // Materialized borrowed arguments and list elements share the
                // full-expression cleanup order, rather than a lexical scope.
                if (!actual.pointer_depth && builtin_kind(actual) == frontend::Token::Kind::none)
                    temporary_flags[index] = register_expression_temporary(build, actual, address, argument.span);
                else if (program.state_proofs) {
                    // A scalar/pointer rvalue still has a temporary object
                    // identity when materialized for reference binding. It
                    // needs no runtime destructor or activity flag, but its
                    // full-expression endpoint must invalidate every alias.
                    build.expression_temporaries.push_back({actual, address, {}, build.scopes.size(),
                        build.scopes.empty()?usize{0}:build.scopes.back().size()});
                }
                designations[index].location = {address, actual, true};
            }
        }
        return {};
    };
    for (usize index = 0; index < call.arguments.size(); ++index) {
        auto gathered = gather_argument(selection_build, index);
        if (!gathered) return std::unexpected(gathered.error());
    }
    // A named or union-shaped template argument is not necessarily a type:
    // bind it against each candidate's declared type/value parameter kind.
    auto candidates = visible_candidates(expression, call, argument_types, designations, &build);
    if (!candidates) {
        return std::unexpected(candidates.error());
    }

    const CandidateMatch& selected = candidates->front();
    const auto& selected_function = function(selected.declaration);
    if (selected_function.deleted) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "selected function is deleted"});
    const bool proof_helper=selected_function.abstract_contract && !selected_function.external;
    if (proof_helper && !build.function.abstract_contract)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,"abstract proof helper is only callable inside an abstract body"});
    if (!call.lookup_span.file) sources.mark(expression.span, call.source_name, core::SemanticKind::function, false,
        sources.declaration_name(selected_function.span, selected_function.name, core::SemanticKind::function));
    const auto& selected_parameters = context.parameter_lists.at(selected_function.parameters.index());
    const auto& selected_template_parameters = context.template_parameter_lists.at(selected_function.template_parameters.index()).parameters;
    if (selected_function.abstract_contract && selected_function.c_variadic && call.arguments.size()!=selected_parameters.types.size())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "abstract variadic binding requires exactly its explicitly modeled arguments"});
    const TypeSubstitution substitution{selected.arguments, selected_template_parameters, {}, selected.mutabilities};
    for (usize index = 0; index < call.arguments.size(); ++index) {
        if (selected_function.c_variadic && index >= selected_parameters.types.size()) {
            if (replay_arguments) {
                auto gathered = gather_argument(build, index);
                if (!gathered) return std::unexpected(gathered.error());
            }
            const auto target = c_variadic_argument_type(argument_types[index], true);
            if (!target || designations[index].marked || designations[index].consuming)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, call.arguments[index].span,
                    "C variadic argument requires a typed supported scalar or object pointer value"});
            if (!arguments[index]) {
                // A contextless Boolean meta expression already has Boolean
                // type. Untyped numeric and nullptr arguments are rejected.
                auto value = lower_expression(build, call.arguments[index], argument_types[index]);
                if (!value) return std::unexpected(value.error());
                arguments[index] = *value;
            }
            const auto source = build.value_types.at(arguments[index]);
            if (source != *target) {
                Function::Instruction promotion{};
                promotion.kind = Function::Instruction::Kind::Conversion;
                promotion.conversion = Function::Instruction::ConversionKind::NumericPromotion;
                promotion.result = make_value(build, *target, call.arguments[index].span);
                promotion.type = *target;
                promotion.operand_type = source;
                promotion.span = call.arguments[index].span;
                promotion.arguments = {arguments[index]};
                arguments[index] = promotion.result;
                append_instruction(build, std::move(promotion));
            }
            continue;
        }
        auto parameter_type = [&] {
            LookupGuard guard(instantiation_lookup, selected_template_parameters.empty() ? SourceSpan{} : usage_lookup(expression.span));
            return resolve_parameter_at(selected_parameters, index, substitution, selected_function.span);
        }();
        if (!parameter_type) {
            return std::unexpected(parameter_type.error());
        }
        if (replay_arguments) {
            const auto arg=call.arguments[index];
            const bool simple_designation=arg.kind==reference_kind || (arg.kind==unary_kind &&
                context.expressions.get<frontend::ast::expr::Unary>(arg).operation==frontend::Token::Kind::punc_star);
            auto gathered=gather_argument(build,index,parameter_type->reference_access==1 &&
                simple_designation && static_cast<bool>(designations[index].location.address));
            if (!gathered) return std::unexpected(gathered.error());
        }

        if (!parameter_type->reference_access && temporary_flags[index] && arguments[index] &&
            build.value_types.at(arguments[index]) == *parameter_type) {
            // A by-value parameter acquires the value; the source temporary
            // must not run a second destructor.
            set_destruction_flag(build, temporary_flags[index], false, call.arguments[index].span);
        }
        if (parameter_type->reference_access) {
            if (parameter_type->reference_access == 3) {
                auto source = relocate_location(build, designations[index].expression, false, true);
                if (!source) return std::unexpected(source.error());
                designations[index].location = *source;
            }
            auto value = qualify_reference(build, designations[index].location.address, *parameter_type, call.arguments[index].span);
            if (!value) return value;
            arguments[index] = *value;
        } else if (!arguments[index]) {
            auto value = lower_expression(build, call.arguments[index], *parameter_type);
            if (!value) {
                return std::unexpected(value.error());
            }
            arguments[index] = *value;
        } else if (build.value_types.at(arguments[index]) != *parameter_type) {
            auto converted = convert_implicit(build, arguments[index], *parameter_type, call.arguments[index].span,
                designations[index].location, temporary_flags[index]);
            if (!converted) return converted;
            arguments[index] = *converted;
        }
        if (!arguments[index] || build.value_types.at(arguments[index]) != *parameter_type)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, call.arguments[index].span, "converted argument has the wrong type"});
        if (!parameter_type->reference_access) {
            auto copied = copy_for_value(build, arguments[index], call.arguments[index].span);
            if (!copied) return std::unexpected(copied.error());
            arguments[index] = *copied;
        }
    }

    const auto& default_parameters = selected.default_declaration
        ? context.parameter_lists.at(function(selected.default_declaration).parameters.index()) : selected_parameters;
    for (usize index = call.arguments.size(); index < selected_parameters.types.size(); ++index) {
        if (index >= default_parameters.defaults.size() || !default_parameters.defaults[index].kind) break;
        const auto argument = default_parameters.defaults[index];
        DefaultArgumentScope default_scope(build, expression.span);
        auto parameter_type = resolve_parameter_at(selected_parameters, index, substitution, selected_function.span);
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

    // Source-location intrinsics have no run-time callable body. Emit
    // constants in the actual caller, including the outer call site when
    // this expression is evaluated as a default argument.
    const auto intrinsic = selected_function.function_abi == core::intrinsic_binding
        ? core::find_intrinsic(sources.identifier_table().find(selected_function.name))
        : core::Intrinsic::None;
    if (core::abstract_proof_intrinsic(intrinsic) && !build.function.abstract_contract)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
            "abstract proof intrinsic is only valid in an abstract contract"});
    if (core::source_location_intrinsic(intrinsic)) {
        auto returned = resolve_function_result(selected_function, substitution, selected_function.span);
        if (!returned) return std::unexpected(returned.error());
        using K = frontend::Token::Kind;
        const auto type = core::source_location_text(intrinsic)
            ? builtin_type(K::kw_char, 1) : builtin_type(K::kw_usize);
        if (!arguments.empty() || !selected_parameters.types.empty() || selected_function.c_variadic ||
            *returned != type || !selected_function.failure_types.empty())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "invalid source-location intrinsic signature"});
        const auto site = DefaultArgumentScope::caller(build, expression.span);
        if (!site.file)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                "source-location intrinsic requires a concrete source call site"});
        const auto& file = sources.get(site.file);
        Function::Instruction constant{};
        constant.type = type;
        constant.span = site;
        constant.result = make_value(build,type,site);
        constant.boolean = true; // source-coordinate-sensitive literal
        if (core::source_location_text(intrinsic)) {
            constant.kind = Function::Instruction::Kind::String;
            const auto text = intrinsic == core::Intrinsic::SourceLocationFile
                ? frontend::source_path_to_utf8(file.diagnostic_path())
                : build.function.program_lifetime_helper ? std::string{} :
                    std::string(sources.identifier_table().find(build.function.name));
            constant.pointer_constant = PointerConstant{.code_units=text,
                .source_file=site.file,.source_offset=site.offset};
        } else {
            constant.kind = Function::Instruction::Kind::Integer;
            usize line=1,column=1;
            const auto end=std::min(site.offset,file.contents.size());
            for (usize index=0;index<end;++index) {
                const auto ch=static_cast<unsigned char>(file.contents[index]);
                if (ch=='\n') { ++line; column=1; }
                else if ((ch&0xC0)!=0x80) ++column;
            }
            constant.integer=std::to_string(intrinsic==core::Intrinsic::SourceLocationLine?line:column);
        }
        const auto value=constant.result;
        append_instruction(build,std::move(constant));
        return value;
    }

    InstanceKey key{};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
                       frontend::ast::Declaration::Index{static_cast<u32>(selected.declaration.index() + 1)}};
    key.template_arguments = selected.arguments;
    key.mutabilities = selected.mutabilities;
    key.definition_lookup = {selected_function.span.file, selected_function.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), expression.span);
    static_cast<void>(inserted);
    const Function::ID callee = ensure_function_slot(request);
    LookupGuard signature_lookup(instantiation_lookup, selected_template_parameters.empty() ? SourceSpan{} : usage_lookup(expression.span));
    auto return_type = resolve_function_result(selected_function, substitution, selected_function.span);
    if (!return_type) {
        return std::unexpected(return_type.error());
    }

    auto transport = resolve_transport(selected_function, *return_type, substitution, selected_function.span);
    if (!transport) return std::unexpected(transport.error());
    const Value::ID result = is_void_type(*transport)
        ? Value::ID{} : make_value(build, *transport, expression.span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::Call;
    instruction.result = result;
    instruction.type = *transport;
    instruction.span = expression.span;
    instruction.callee = callee;
    instruction.boolean = core::abstract_proof_intrinsic(intrinsic) || proof_helper;
    record_discardable_operation(build, expression.span, selected_function.discardable);
    instruction.arguments = std::move(arguments);
    append_instruction(build, std::move(instruction));

    if (!result && expected != Type{}) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "void function call cannot be used as a value"});
    }

    return finish_call(build, result, *transport, *return_type, expression.span);
}

} // namespace intermediate
