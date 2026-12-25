#include "intermediate/expression_lowering.hpp"
#include "core/intrinsic.hpp"
#include "intermediate/ast_lowerer.hpp"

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

#include <string>
#include <string_view>
#include <utility>

namespace intermediate {

core::Result<Value::ID> ast_lowerer::qualify_reference(FunctionBuild& build, Value::ID value, Type target, SourceSpan span) {
    if (!value) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference requires a designation"});
    const Type source = build.value_types.at(value);
    if (source.class_type != target.class_type || source.pointer_depth != target.pointer_depth ||
        (target.reference_access == 2 && source.reference_access == 1))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference qualification would grant mutable access or change its type"});
    if (source == target) return value;
    const auto result = make_value(build, target, span);
    Function::Instruction conversion{};
    conversion.kind = Function::Instruction::Kind::Conversion;
    conversion.conversion = Function::Instruction::ConversionKind::Identity;
    conversion.type = target;
    conversion.operand_type = source;
    conversion.result = result;
    conversion.span = span;
    conversion.arguments = {value};
    append_instruction(build, std::move(conversion));
    return result;
}

core::Result<Value::ID> ast_lowerer::bind_reference(FunctionBuild& build, frontend::ast::Expression::ID expression, Type target) {
    bool marked = false;
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
        if (unary.operation == frontend::Token::Kind::punc_at) {
            marked = true;
            expression = unary.operand;
        }
    }
    if (expression.kind == context.expressions.kind<frontend::ast::expr::New>()) {
        auto value = lower_expression(build, expression);
        if (!value) return value;
        return qualify_reference(build, *value, target, expression.span);
    }
    auto location = lower_lvalue(build, expression);
    if (!location) return std::unexpected(location.error());
    if ((target.reference_access == 2 || marked) && location->readonly)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "cannot bind mutable reference to immutable designation"});
    Type wanted = target;
    wanted.reference_access = 0;
    --wanted.pointer_depth;
    if (location->type != wanted)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "reference initializer has the wrong designated type"});
    return qualify_reference(build, location->address, target, expression.span);
}

core::Result<ast_lowerer::CallArgument> ast_lowerer::inspect_argument(FunctionBuild& build, frontend::ast::Expression::ID expression) {
    CallArgument info{expression};
    if (expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
        const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(expression);
        if (unary.operation == frontend::Token::Kind::punc_dollar) {
            info.consuming = true;
            info.expression = unary.operand;
        } else if (unary.operation == frontend::Token::Kind::punc_at) {
            info.marked = true;
            info.expression = unary.operand;
        }
    }
    if (info.expression.kind == context.expressions.kind<frontend::ast::expr::Reference>()) {
        const auto name = context.expressions.get<frontend::ast::expr::Reference>(info.expression).name;
        for (auto scope = build.scopes.rbegin(); scope != build.scopes.rend() - build.lookup_scope_floor; ++scope)
            for (auto binding = scope->rbegin(); binding != scope->rend(); ++binding)
                if (binding->name == name) {
                    if (binding->relocated) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "use of relocated argument"});
                    info.location = {binding->address, binding->type, binding->readonly};
                    if (info.marked && (!info.location.address || info.location.readonly))
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "mutable argument requires a mutable designation"});
                    return info;
                }
        auto global = lookup_global(build, name, expression.span);
        if (!global) return std::unexpected(global.error());
        if (*global) {
            info.location = **global;
            if (info.marked && info.location.readonly)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "mutable argument requires a mutable designation"});
            return info;
        }
    }
    if (info.marked) return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "mutable argument requires an addressable local"});
    return info;
}

core::Result<std::vector<std::pair<IdentifierTable::Symbol, bool>>> ast_lowerer::signature_mutabilities(
    const frontend::ast::decl::Function& declaration, std::span<const std::pair<IdentifierTable::Symbol, bool>> initial) {
    using K = frontend::Token::Kind;
    auto result = std::vector<std::pair<IdentifierTable::Symbol, bool>>(initial.begin(), initial.end());
    const auto& params = context.parameter_lists.at(declaration.parameters.index());
    const auto uses_auto = [&](auto&& self, frontend::ast::Type::ID id) -> bool {
        const auto* syntax = type_syntax(id);
        if (!syntax) return false;
        if (syntax->qualifier == K::kw_auto) return true;
        return std::any_of(syntax->template_arguments.begin(), syntax->template_arguments.end(),
            [&](auto child) { return self(self, child); });
    };
    const auto any_auto = [&](const auto& list) {
        return std::any_of(list.begin(), list.end(), [&](auto id) { return uses_auto(uses_auto, id); });
    };
    if (!declaration.receiver_deduced && !any_auto(params.types) &&
        !any_auto(declaration.return_alternatives) && !any_auto(declaration.failure_types)) return result;
    const auto find = [&](IdentifierTable::Symbol name) {
        return std::find_if(result.begin(), result.end(), [&](const auto& entry) { return entry.first == name; });
    };
    const auto set = [&](IdentifierTable::Symbol name, bool mut) {
        if (name && find(name) == result.end()) result.emplace_back(name, mut);
    };
    if (declaration.has_receiver && !declaration.receiver_deduced)
        set(sources.identifier_table().intern("this"), declaration.receiver_mutable);
    for (usize i = 0; i < params.types.size(); ++i) {
        const auto* syntax = type_syntax(params.types[i]);
        if (syntax && syntax->qualifier == K::kw_auto) continue;
        const bool mut = !syntax || (syntax->qualifier != K::kw_const &&
            (syntax->reference_kind != K::punc_ampersand || syntax->qualifier == K::kw_mut));
        set(params.names[i], mut);
    }
    const auto add_globals = [&](auto&& self, frontend::ast::Type::ID id) -> core::Result<void> {
        const auto* syntax = type_syntax(id);
        if (!syntax) return {};
        if (syntax->qualifier == K::kw_auto && syntax->qualifier_source && find(syntax->qualifier_source) == result.end() &&
            std::find(params.names.begin(), params.names.end(), syntax->qualifier_source) == params.names.end() &&
            !(declaration.has_receiver && syntax->qualifier_source == sources.identifier_table().intern("this"))) {
            auto global = global_mutability(syntax->qualifier_source, declaration.name, declaration.owner_class, declaration.span);
            if (!global) return std::unexpected(global.error());
            if (!*global) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                "auto mutability source is not visible"});
            set(syntax->qualifier_source, **global);
        }
        for (auto part : syntax->template_arguments) {
            auto checked = self(self, part);
            if (!checked) return checked;
        }
        return {};
    };
    for (const auto* list : {&params.types, &declaration.return_alternatives, &declaration.failure_types})
        for (auto id : *list) {
            auto checked = add_globals(add_globals, id);
            if (!checked) return std::unexpected(checked.error());
        }
    for (usize pass = 0; pass < params.types.size(); ++pass)
        for (usize i = 0; i < params.types.size(); ++i) {
            const auto* syntax = type_syntax(params.types[i]);
            if (!syntax || syntax->qualifier != K::kw_auto || find(params.names[i]) != result.end()) continue;
            const auto source = find(syntax->qualifier_source);
            if (source != result.end()) set(params.names[i], source->second);
        }
    return result;
}

core::Result<std::vector<std::pair<IdentifierTable::Symbol, bool>>> ast_lowerer::deduce_mutabilities(
    const frontend::ast::decl::Function& declaration, std::span<const CallArgument> arguments, bool mutable_receiver) {
    using K = frontend::Token::Kind;
    std::vector<std::pair<IdentifierTable::Symbol, bool>> result;
    if (declaration.receiver_deduced) result.emplace_back(sources.identifier_table().intern("this"), mutable_receiver);
    const auto& params = context.parameter_lists.at(declaration.parameters.index());
    const bool pack = !params.types.empty() && type_syntax(params.types.back()) && type_syntax(params.types.back())->pack_expansion;
    const usize fixed = params.types.size() - (pack ? 1 : 0);
    if ((!pack && arguments.size() > fixed) ||
        (arguments.size() < fixed && (params.defaults.size() < fixed || !params.defaults[arguments.size()].kind)))
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, declaration.span, "argument count does not match"});
    for (usize i = 0; i < std::min(fixed, arguments.size()); ++i) {
        const auto* syntax = type_syntax(params.types[i]);
        if (syntax && syntax->qualifier == K::kw_auto && syntax->qualifier_source == params.names[i])
            result.emplace_back(params.names[i], arguments[i].marked);
    }
    auto completed = signature_mutabilities(declaration, result);
    if (!completed) return completed;
    result = std::move(*completed);
    for (usize i = 0; i < arguments.size(); ++i) {
        const auto* syntax = type_syntax(params.types[std::min(i, params.types.size() - 1)]);
        if (!syntax || syntax->reference_kind != K::punc_ampersand) {
            if (arguments[i].marked) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "unexpected mutable argument marker"});
            continue;
        }
        bool mut = syntax->qualifier == K::kw_mut;
        if (syntax->qualifier == K::kw_auto) {
            const auto it = std::find_if(result.begin(), result.end(), [&](const auto& entry) { return entry.first == syntax->qualifier_source; });
            if (it == result.end()) return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "undeduced mutability source"});
            mut = it->second;
        }
        if (!arguments[i].location.address || (mut && (!arguments[i].marked || arguments[i].location.readonly)) ||
            (arguments[i].marked && !mut && syntax->qualifier != K::kw_auto))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span, "reference argument does not satisfy its mutability qualifier"});
    }
    return result;
}

core::Result<Value::ID> ast_lowerer::lower_expression(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    if (cancellation.stop_requested())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "compilation cancelled"});
    const bool full = build.expression_depth++ == 0;
    auto value = lower_expression_body(build, expression, expected);
    --build.expression_depth;
    if (value && full && *value) consume_associated_value(build, *value, expression.span);
    if (value && full && !build.lambda_temporaries.empty() && build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None) {
        auto cleanup = cleanup_lambda_temporaries(build, expression.span, true);
        if (!cleanup) return std::unexpected(cleanup.error());
    }
    return value;
}

core::Result<Value::ID> ast_lowerer::lower_expression_body(FunctionBuild& build, frontend::ast::Expression::ID expression, Type expected) {
    const Type boolean_type = builtin_type(frontend::Token::Kind::kw_bool);
    if (expected == boolean_type) {
        const auto null_kind = context.expressions.kind<frontend::ast::expr::Nullptr>();
        auto value = lower_expression_raw(build, expression, expression.kind == null_kind
            ? builtin_type(frontend::Token::Kind::kw_void, 1) : Type{});
        if (!value || !*value) return value;
        const Type source = build.value_types.at(*value);
        if (source == boolean_type) return value;
        if (implicit_conversion_rank(source, boolean_type)) {
            Function::Instruction conversion{};
            conversion.kind = Function::Instruction::Kind::Conversion;
            conversion.result = make_value(build, boolean_type, expression.span);
            conversion.type = boolean_type;
            conversion.operand_type = source;
            conversion.span = expression.span;
            conversion.arguments = {*value};
            const auto result = conversion.result;
            append_instruction(build, std::move(conversion));
            return result;
        }
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span,
                                           "operand cannot implicitly convert to bool"});
    }
    auto value = lower_expression_raw(build, expression, expected);
    if (!value || !*value || expected == Type{} || expected.reference_access) return value;
    Type designated = build.value_types.at(*value);
    if (!designated.reference_access) {
        if (find_lambda(designated)) {
            const auto* target = program.find(expected.class_type);
            if (target && target->function_signature && expected.pointer_depth == 1)
                return lambda_address(build, designated, expected, expression.span);
        }
        if (!implicit_conversion_rank(designated, expected)) return value;
        return convert_implicit(build, *value, expected, expression.span);
    }
    --designated.pointer_depth;
    designated.reference_access = 0;
    if (!implicit_conversion_rank(designated, expected)) return value;
    auto loaded = make_value(build, designated, expression.span);
    Function::Instruction load{};
    load.kind = Function::Instruction::Kind::Load;
    load.type = designated; load.result = loaded;
    load.span = expression.span; load.arguments = {*value};
    append_instruction(build, std::move(load));
    build.designated_values.emplace(loaded, *value);
    return convert_implicit(build, loaded, expected, expression.span);
}

core::Result<Value::ID> ast_lowerer::convert_implicit(FunctionBuild& build, Value::ID value, Type target, SourceSpan span) {
    const Type source = build.value_types.at(value);
    if (find_lambda(source) && target.pointer_depth == 1) {
        const auto* target_definition = program.find(target.class_type);
        if (target_definition && target_definition->function_signature)
            return lambda_address(build, source, target, span);
    }
    const auto rank = implicit_conversion_rank(source, target);
    if (!rank) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
        "argument cannot be converted to the parameter type"});
    if (*rank == 0) return value;
    Function::Instruction conversion{};
    conversion.kind = Function::Instruction::Kind::Conversion;
    conversion.conversion = Function::Instruction::ConversionKind::NumericPromotion;
    conversion.result = make_value(build, target, span);
    conversion.type = target;
    conversion.operand_type = source;
    conversion.arguments = {value};
    conversion.span = span;
    const auto result = conversion.result;
    append_instruction(build, std::move(conversion));
    return result;
}

core::Result<std::pair<frontend::ast::Declaration::ID, Type>> ast_lowerer::select_function_address(IdentifierTable::Symbol name,
                                                            Type expected, SourceSpan span) {
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
    const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
    const auto& names = sources.identifier_table();
    IdentifierTable::Symbol qualified{};
    if (names.find(name).find("::") == std::string_view::npos) {
        for (const auto& enclosing : declarations) {
            if (enclosing.span.file != span.file || span.offset < enclosing.span.offset ||
                span.offset >= enclosing.span.offset + enclosing.span.length) continue;
            const auto full = names.find(enclosing.name);
            const auto separator = full.rfind("::");
            if (separator != std::string_view::npos)
                qualified = sources.identifier_table().intern(std::string(full.substr(0, separator + 2)) + std::string(names.find(name)));
            break;
        }
    }
    frontend::ast::Declaration::ID selected{};
    Type selected_type{};
    for (usize index = 0; index < declarations.size(); ++index) {
        const auto& fn = declarations[index];
        const frontend::ast::Declaration::ID id{kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, fn.span};
        if ((fn.name != name && fn.name != qualified) || fn.owner_class ||
            !fn.failure_types.empty() || fn.return_alternatives.size() > 1 ||
            !context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty() ||
            !declaration_is_visible(id, span.file, span.offset)) continue;
        auto result = resolve_function_result(fn, {}, fn.span);
        if (!result) return std::unexpected(result.error());
        std::vector<Type> signature{*result};
        for (auto parameter : context.parameter_lists.at(fn.parameters.index()).types) {
            auto type = resolve_type(parameter, {}, fn.span);
            if (!type) return std::unexpected(type.error());
            signature.push_back(*type);
        }
        const Type pointer = intern_function_signature(fn.function_abi == core::intrinsic_binding ? "" : fn.function_abi, std::move(signature), 1);
        if (expected != Type{} && pointer != expected) continue;
        if (selected.index) {
            const auto& prior = context.declarations.get<frontend::ast::decl::Function>(selected);
            const bool same = pointer == selected_type && prior.name == fn.name &&
                prior.native_extern == fn.native_extern && prior.discardable == fn.discardable &&
                (prior.native_symbol.empty() || fn.native_symbol.empty() || prior.native_symbol == fn.native_symbol);
            const bool prior_declaration = prior.external || prior.forward_declaration;
            const bool next_declaration = fn.external || fn.forward_declaration;
            if (!same || (!prior_declaration && !next_declaration))
                return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, span, "ambiguous function address"});
            if (next_declaration) continue;
        }
        selected = id;
        selected_type = pointer;
    }
    if (!selected.index)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "no compatible visible function for address"});
    if (context.declarations.get<frontend::ast::decl::Function>(selected).forward_declaration)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "selected declaration has no visible definition"});
    return std::pair{selected, selected_type};
}

core::Result<Value::ID> ast_lowerer::lower_function_address(FunctionBuild& build, IdentifierTable::Symbol name, Type expected, SourceSpan span) {
    auto match = select_function_address(name, expected, span);
    if (!match) return std::unexpected(match.error());
    const auto [selected, selected_type] = *match;
    sources.mark(span, name, core::SemanticKind::function, false, sources.declaration_name(context.declarations.get<frontend::ast::decl::Function>(selected).span, name, core::SemanticKind::function));
    InstanceKey key{};
    key.declaration = {selected.kind, selected.index};
    key.definition_lookup = {selected.span.file, selected.span.offset};
    const auto [request, inserted] = request_instance(std::move(key), span);
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::FunctionAddress;
    instruction.callee = ensure_function_slot(request);
    instruction.type = selected_type;
    instruction.result = make_value(build, selected_type, span);
    instruction.span = span;
    const auto value = instruction.result;
    append_instruction(build, std::move(instruction));
    return value;
}

core::Result<Value::ID> ast_lowerer::lower_indirect_call(FunctionBuild& build, Value::ID callee,
    std::span<const frontend::ast::Expression::ID> arguments, SourceSpan span) {
    const auto pointer = build.value_types.at(callee);
    if (find_lambda(pointer)) return lower_lambda_call(build, callee, arguments, span);
    const auto* def = program.find(pointer.class_type);
    if (!def || !def->function_signature || pointer.pointer_depth != 1)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "called value is not a function pointer"});
    const auto signature = def->signature_types;
    if (signature.size() != arguments.size() + 1)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "incorrect indirect call argument count"});
    Function::Instruction instruction{};
    instruction.kind = Function::Instruction::Kind::IndirectCall;
    instruction.operand_type = pointer;
    instruction.type = signature.front();
    instruction.span = span;
    instruction.arguments.push_back(callee);
    for (usize i = 0; i < arguments.size(); ++i) {
        auto info = inspect_argument(build, arguments[i]);
        if (!info) return std::unexpected(info.error());
        if (requires_explicit_argument_transfer(signature[i + 1], *info))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, arguments[i].span,
                "passing an existing object by value requires explicit ownership transfer"});
        auto argument = lower_expression(build, arguments[i], signature[i + 1]);
        if (!argument) return argument;
        if (!*argument || build.value_types.at(*argument) != signature[i + 1])
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "incompatible indirect call argument"});
        auto copied = copy_for_value(build, *argument, arguments[i].span);
        if (!copied) return std::unexpected(copied.error());
        instruction.arguments.push_back(*copied);
    }
    if (!is_void_type(instruction.type))
        instruction.result = make_value(build, instruction.type, span);
    auto result = instruction.result;
    append_instruction(build, std::move(instruction));
    return result;
}

} // namespace intermediate
