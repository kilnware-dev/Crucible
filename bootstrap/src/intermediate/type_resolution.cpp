#include "core/integer_literal.hpp"
#include "intermediate/type_resolution.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include "frontend/source_registration.hpp"
#include "frontend/source.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/decl/variable.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <string>
#include <utility>

namespace intermediate {

std::pair<InstanceRequest::ID, bool> ast_lowerer::request_instance(InstanceKey key, SourceSpan span) {
    const auto lookup = usage_lookup(span);
    if (key.declaration.kind == context.declarations.kind<frontend::ast::decl::Function>() &&
        (!key.owner_arguments.empty() || !key.template_arguments.empty())) {
        key.usage_lookup = {lookup.file, lookup.offset};
    }
    return instantiator.request(std::move(key), lookup);
}

bool ast_lowerer::alias_is_visible(const frontend::ast::TypeAlias& alias, SourceSpan span) const {
    if (alias.private_owner.file &&
        (span.file != alias.private_owner.file || span.offset < alias.private_owner.offset ||
         span.offset - alias.private_owner.offset >= alias.private_owner.length)) return false;
    return frontend::declaration_visible_at(sources, alias.span, alias.exported, span);
}

Type ast_lowerer::builtin_type(frontend::Token::Kind type, u32 pointer_depth) const {
    const ClassDefinition* definition = program.find_builtin(type);
    return definition == nullptr ? Type{} : Type{definition->id, pointer_depth};
}

frontend::Token::Kind ast_lowerer::builtin_kind(Type type) const {
    const ClassDefinition* definition = program.find(type.class_type);
    return definition == nullptr ? frontend::Token::Kind::none : definition->builtin_type;
}

bool ast_lowerer::is_floating_type(Type type) const {
    if (type.pointer_depth || type.reference_access) return false;
    const auto kind = builtin_kind(type);
    return kind == frontend::Token::Kind::kw_f32 || kind == frontend::Token::Kind::kw_f64;
}

bool ast_lowerer::is_floating_literal(frontend::ast::Expression::ID expression) const {
    if (expression.kind != context.expressions.kind<frontend::ast::expr::Integer>()) return false;
    const auto spelling = sources.identifier_table().find(
        context.expressions.get<frontend::ast::expr::Integer>(expression).digits);
    // Hexadecimal digits may contain e/E without an exponent.
    if (spelling.starts_with("0x") || spelling.starts_with("0X"))
        return spelling.find_first_of(".pP") != std::string_view::npos;
    return spelling.find_first_of(".eE") != std::string_view::npos;
}

bool ast_lowerer::is_integer_type(Type type) const {
    const auto* definition = program.find(type.class_type);
    if (type.pointer_depth || (definition && definition->scoped_enum)) return false;
    switch (builtin_kind(type)) {
    case frontend::Token::Kind::kw_i08:
    case frontend::Token::Kind::kw_i16:
    case frontend::Token::Kind::kw_i32:
    case frontend::Token::Kind::kw_i64:
    case frontend::Token::Kind::kw_i128:
    case frontend::Token::Kind::kw_u08:
    case frontend::Token::Kind::kw_u16:
    case frontend::Token::Kind::kw_u32:
    case frontend::Token::Kind::kw_u64:
    case frontend::Token::Kind::kw_u128:
    case frontend::Token::Kind::kw_ptrdiff:
    case frontend::Token::Kind::kw_usize:
    case frontend::Token::Kind::kw_char:
    case frontend::Token::Kind::kw_wchar:
    case frontend::Token::Kind::kw_wwchar:
        return true;
    default:
        return false;
    }
}

bool ast_lowerer::is_void_type(Type type) const {
    return type.pointer_depth == 0 && builtin_kind(type) == frontend::Token::Kind::kw_void;
}

std::optional<usize> ast_lowerer::implicit_conversion_rank(Type source, Type target) const {
    // Exact match (0), promotion (1), conversion (2), user-defined conversion (3).
    if (source == target) return 0;
    if (source.reference_access || target.reference_access) return std::nullopt;
    if (const auto* closure = find_lambda(source); closure && closure->captures.empty() && target.pointer_depth == 1) {
        const auto* signature = program.find(target.class_type);
        if (signature && signature->function_signature && signature->function_abi.empty()) {
            for (const auto& instance : closure->instances) {
                const auto* fn = program.find(instance.function);
                if (fn && !signature->signature_types.empty() && fn->return_type == signature->signature_types.front() &&
                    instance.parameters.size() + 1 == signature->signature_types.size() &&
                    std::equal(instance.parameters.begin(), instance.parameters.end(), signature->signature_types.begin() + 1))
                    return 2;
            }
        }
    }
    const auto boolean = builtin_type(frontend::Token::Kind::kw_bool);
    const auto* source_definition = program.find(source.class_type);
    if (!source.pointer_depth && source_definition && source_definition->unscoped_enum) {
        if (target == builtin_type(source_definition->builtin_type)) return 1;
        if (target == boolean) return 2;
        if (is_integer_type(target)) return 2;
    }
    if (target == boolean && (source.pointer_depth || is_integer_type(source))) return 2;
    const auto* definition = program.find(source.class_type);
    const bool function_pointer = definition && definition->function_signature && source.pointer_depth == 1;
    if (!function_pointer && source.pointer_depth > 0 && target.pointer_depth == 1 &&
        builtin_kind(target) == frontend::Token::Kind::kw_void) return 2;
    return std::nullopt;
}

const frontend::ast::decl::Function& ast_lowerer::function(frontend::ast::decl::Function::ID id) const {
    return context.declarations.pool<frontend::ast::decl::Function>().at(id.index());
}

frontend::ast::decl::Function& ast_lowerer::function(frontend::ast::decl::Function::ID id) {
    return context.declarations.pool<frontend::ast::decl::Function>().at(id.index());
}

frontend::Token::Kind ast_lowerer::reference_kind(frontend::ast::Type::ID type) const {
    if (!type || context.types.get(type).kind != frontend::ast::TypeKind::Dependent)
        return frontend::Token::Kind::none;
    return context.type_syntax.get(context.types.dependent(type).syntax).reference_kind;
}

bool ast_lowerer::dependent_class_visible(Class::ID id) const {
    if (!instantiation_lookup.file) return false;
    const auto* definition = program.find(id);
    if (!definition || !declaration_is_visible(definition->declaration,
            instantiation_lookup.file, instantiation_lookup.offset)) return false;
    // Only already-resolved dependent type identities may use instantiation-site visibility.
    std::vector<Class::ID> visited;
    const auto contains = [&](auto && self, Class::ID candidate) -> bool {
        if (candidate == id) return true;
        if (std::find(visited.begin(), visited.end(), candidate) != visited.end()) return false;
        visited.push_back(candidate);
        const auto* cls = program.find(candidate);
        if (!cls) return false;
        for (const auto& arg : cls->template_arguments)
            if (arg.kind == TemplateArgument::Kind::Type && arg.type.class_type != candidate &&
                self(self, arg.type.class_type)) return true;
        return false;
    };
    for (const auto& arg : active_dependent_arguments)
        if (arg.kind == TemplateArgument::Kind::Type && contains(contains, arg.type.class_type)) return true;
    return false;
}

core::Result<void> ast_lowerer::complete_class(Type type, SourceSpan span) {
    const auto* definition = program.find(type.class_type);
    if (definition && !definition->scoped_enum && !type.pointer_depth && definition->declaration.index &&
        definition->declaration.kind == context.declarations.kind<frontend::ast::decl::Class>() &&
        !declaration_is_visible(definition->declaration, span.file, span.offset) &&
        !dependent_class_visible(type.class_type))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "class definition is not visible"});
    if (definition && definition->incomplete && !type.pointer_depth)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "incomplete class has no object layout"});
    if (!definition || type.pointer_depth || definition->builtin_type != frontend::Token::Kind::none ||
        definition->result_type || definition->layout_complete) return {};
    for (usize index = 0; index < instance_to_class.ids.size(); ++index) {
        if (instance_to_class.ids[index] == type.class_type)
            return ClassInstance::lower(*this, InstanceRequest::ID{static_cast<u32>(index + 1)});
    }
    return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "class layout is unavailable"});
}

const frontend::ast::TypeSyntax* ast_lowerer::type_syntax(frontend::ast::Type::ID type) const {
    if (!type || context.types.get(type).kind != frontend::ast::TypeKind::Dependent) return nullptr;
    return &context.type_syntax.get(context.types.dependent(type).syntax);
}

core::Result<bool> ast_lowerer::qualifier_is_mutable(const frontend::ast::TypeSyntax& syntax,
    TypeSubstitution substitution, SourceSpan span) {
    using K = frontend::Token::Kind;
    if (syntax.qualifier != K::kw_auto) return syntax.qualifier == K::kw_mut;
    auto it = std::find_if(substitution.mutabilities.begin(), substitution.mutabilities.end(),
        [&](const auto& entry) { return entry.first == syntax.qualifier_source; });
    if (it == substitution.mutabilities.end())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "auto mutability source is not visible or has not been deduced"});
    return it->second;
}

core::Result<std::optional<bool>> ast_lowerer::global_mutability(IdentifierTable::Symbol name,
    IdentifierTable::Symbol enclosing, frontend::ast::decl::Class::ID owner, SourceSpan span) {
    using K = frontend::Token::Kind;
    auto& names = sources.identifier_table();
    std::vector<IdentifierTable::Symbol> visited;
    const auto lookup = [&](auto&& self, IdentifierTable::Symbol source, IdentifierTable::Symbol context_name,
                            SourceSpan use) -> core::Result<std::optional<bool>> {
        std::string scope(names.find(context_name));
        auto separator = scope.rfind("::");
        scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
        for (;;) {
            const auto candidate = scope + std::string(names.find(source));
            for (const auto& global : context.globals) {
                if (names.find(global.name) != candidate ||
                    !frontend::declaration_visible_at(sources, global.declaration.span, global.exported, use, true)) continue;
                if (global.private_member && (!owner ||
                    context.declarations.pool<frontend::ast::decl::Class>().at(owner.index()).name != global.owner))
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use, "shared mutability source is private"});
                if (std::find(visited.begin(), visited.end(), global.name) != visited.end())
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use, "circular mutability source"});
                const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
                const auto* syntax = type_syntax(variable.type);
                if (syntax && syntax->qualifier == K::kw_auto) {
                    visited.push_back(global.name);
                    return self(self, syntax->qualifier_source, global.name, global.declaration.span);
                }
                return std::optional<bool>{!syntax || (syntax->qualifier != K::kw_const &&
                    (syntax->reference_kind != K::punc_ampersand || syntax->qualifier == K::kw_mut))};
            }
            if (scope.empty()) break;
            scope.resize(scope.size() - 2);
            separator = scope.rfind("::");
            scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
        }
        return std::optional<bool>{};
    };
    return lookup(lookup, name, enclosing, span);
}

std::vector<std::pair<IdentifierTable::Symbol, bool>> ast_lowerer::lexical_mutabilities(const FunctionBuild& build) {
    auto result = build.mutabilities;
    const auto set = [&](IdentifierTable::Symbol name, bool mut) {
        if (!name) return;
        auto found = std::find_if(result.begin(), result.end(), [&](const auto& entry) { return entry.first == name; });
        if (found == result.end()) result.emplace_back(name, mut);
        else found->second = mut;
    };
    const auto this_name = sources.identifier_table().intern("this");
    for (const auto& scope : build.scopes)
        for (const auto& binding : scope)
            set(binding.name, binding.name == this_name ? !build.readonly_receiver : !binding.readonly);
    return result;
}

core::Result<Type> ast_lowerer::resolve_body_type(FunctionBuild& build, frontend::ast::Type::ID type, SourceSpan span) {
    auto mutabilities = lexical_mutabilities(build);
    // Sources may also be visible global designations, including inside nested type syntax.
    const auto add_globals = [&](auto&& self, frontend::ast::Type::ID id) -> core::Result<void> {
        const auto* syntax = type_syntax(id);
        if (!syntax) return {};
        if (syntax->qualifier == frontend::Token::Kind::kw_auto && syntax->qualifier_source &&
            std::none_of(mutabilities.begin(), mutabilities.end(), [&](const auto& entry) { return entry.first == syntax->qualifier_source; })) {
            auto global = global_mutability(syntax->qualifier_source, build.function.name, build.owner_class, span);
            if (!global) return std::unexpected(global.error());
            if (*global) mutabilities.emplace_back(syntax->qualifier_source, **global);
        }
        for (auto part : syntax->template_arguments) {
            auto result = self(self, part);
            if (!result) return result;
        }
        return {};
    };
    auto globals = add_globals(add_globals, type);
    if (!globals) return std::unexpected(globals.error());
    return resolve_type(type, {build.template_arguments, build.template_parameters, build.owner_class, mutabilities}, span);
}

core::Result<Type> ast_lowerer::resolve_type(frontend::ast::Type::ID type, TypeSubstitution substitution, SourceSpan span) {
    if (const auto* syntax = type_syntax(type); syntax && syntax->pack_expansion)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "pack expansion requires a supported list context"});
    auto resolved = resolve_storage_type(type, substitution, span);
    if (!resolved) return resolved;
    const auto* syntax = type_syntax(type);
    if (!syntax) return resolved;
    using K = frontend::Token::Kind;
    auto mut = qualifier_is_mutable(*syntax, substitution, span);
    if (!mut) return std::unexpected(mut.error());
    if (syntax->reference_kind == K::punc_dollar) {
        resolved->reference_access = 3;
    } else if (syntax->reference_kind == K::punc_ampersand) {
        resolved->reference_access = *mut ? 2 : 1;
    }
    return resolved;
}

usize ast_lowerer::expanded_parameter_count(const frontend::ast::ParameterList& list, TypeSubstitution substitution) const {
    if (list.types.empty()) return 0;
    const auto* syntax = type_syntax(list.types.back());
    if (!syntax || !syntax->pack_expansion) return list.types.size();
    for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i)
        if (substitution.parameters[i].name == syntax->name && substitution.arguments[i].kind == TemplateArgument::Kind::Pack)
            return list.types.size() - 1 + substitution.arguments[i].elements.size();
    return list.types.size();
}

core::Result<Type> ast_lowerer::resolve_parameter_at(const frontend::ast::ParameterList& list,
    usize index, TypeSubstitution substitution, SourceSpan span) {
    if (list.types.empty())
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "parameter index is out of range"});
    const usize last = list.types.size() - 1;
    const auto* syntax = type_syntax(list.types.back());
    if (index < last || !syntax || !syntax->pack_expansion) {
        if (index >= list.types.size())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "parameter index is out of range"});
        return resolve_type(list.types[index], substitution, span);
    }
    using K = frontend::Token::Kind;
    if (syntax->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter && syntax->qualifier != K::kw_auto) {
        for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i) {
            const auto& argument = substitution.arguments[i];
            if (substitution.parameters[i].name != syntax->name || argument.kind != TemplateArgument::Kind::Pack ||
                index - last >= argument.elements.size()) continue;
            auto resolved = materialize_type(argument.elements[index - last].type, span);
            if (!resolved) return resolved;
            resolved->pointer_depth += syntax->pointer_depth;
            if (syntax->reference_kind == K::punc_dollar) resolved->reference_access = 3;
            else if (syntax->reference_kind == K::punc_ampersand)
                resolved->reference_access = syntax->qualifier == K::kw_mut ? 2 : 1;
            return resolved;
        }
    }
    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "invalid function parameter pack"});
}

Type ast_lowerer::intern_function_signature(std::string abi, std::vector<Type> signature, u32 pointers) {
    for (const auto& definition : program.classes) {
        if (definition.function_signature && definition.function_abi == abi && definition.signature_types == signature)
            return Type{definition.id, pointers};
    }
    ClassDefinition definition{};
    definition.id = Class::ID{static_cast<u32>(program.classes.size() + 1)};
    definition.name = sources.identifier_table().intern("$fn." + std::to_string(program.classes.size()));
    definition.function_signature = true;
    definition.incomplete = true;
    definition.function_abi = abi;
    definition.signature_types = std::move(signature);
    const auto id = definition.id;
    program.classes.push_back(std::move(definition));
    return Type{id, pointers};
}

core::Result<Type> ast_lowerer::resolve_storage_type(frontend::ast::Type::ID type, TypeSubstitution substitution,
                                              SourceSpan use_span, bool ignore_suffixes) {
    const auto arguments = substitution.arguments;
    const auto parameters = substitution.parameters;
    if (!type) {
        return builtin_type(frontend::Token::Kind::kw_void);
    }

    const frontend::ast::TypeRecord& record = context.types.get(type);
    if (record.kind == frontend::ast::TypeKind::Builtin) {
        return builtin_type(context.types.builtin(type).kind);
    }

    if (record.kind == frontend::ast::TypeKind::Dependent) {
        auto syntax = context.type_syntax.get(context.types.dependent(type).syntax);
        if (ignore_suffixes) {
            syntax.pointer_depth = 0;
            for (const auto& suffix : syntax.suffixes) {
                if (suffix.kind == frontend::Token::Kind::punc_lbracket) break;
                ++syntax.pointer_depth;
            }
            syntax.suffixes.clear();
            syntax.reference_kind = frontend::Token::Kind::none;
        }
        using K = frontend::Token::Kind;
        const auto has_index = std::any_of(syntax.suffixes.begin(), syntax.suffixes.end(),
            [](const auto& suffix) { return suffix.kind == K::punc_lbracket; });
        if (has_index) {
            return resolve_indexed_type(type, syntax, substitution, use_span);
        }
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::Union) {
            std::vector<Type> parts;
            for (auto part : syntax.template_arguments) {
                auto resolved = resolve_type(part, substitution, use_span);
                if (!resolved) return resolved;
                const auto* definition = program.find(resolved->class_type);
                if (!resolved->pointer_depth && !resolved->reference_access && definition && definition->result_type)
                    parts.insert(parts.end(), definition->result_alternatives.begin(), definition->result_alternatives.end());
                else parts.push_back(*resolved);
            }
            for (usize i = 0; i < parts.size(); ++i) {
                if (std::find(parts.begin(), parts.begin() + i, parts[i]) != parts.begin() + i)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, use_span, "duplicate tagged-union alternative"});
                if (!parts[i].pointer_depth && !parts[i].reference_access && !is_void_type(parts[i])) {
                    auto completed = complete_class(parts[i], use_span);
                    if (!completed) return std::unexpected(completed.error());
                }
            }
            auto name = sources.identifier_table().intern("$result." + std::to_string(program.classes.size()));
            return Type{program.register_result_type(std::move(parts), name), syntax.pointer_depth};
        }
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::Function) {
            std::vector<Type> signature;
            for (auto part : syntax.template_arguments) {
                auto resolved = resolve_type(part, substitution, use_span);
                if (!resolved) return resolved;
                const auto* def = program.find(resolved->class_type);
                if ((!resolved->pointer_depth && def && def->incomplete) ||
                    (!signature.empty() && is_void_type(*resolved)))
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "invalid function signature component"});
                signature.push_back(*resolved);
            }
            return intern_function_signature(syntax.function_abi, std::move(signature), syntax.pointer_depth);
        }
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::Named && syntax.name == IdentifierTable::Symbol{} &&
            syntax.builtin != frontend::Token::Kind::none) {
            return builtin_type(syntax.builtin, syntax.pointer_depth);
        }
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::TemplateParameter) {
            for (usize index = 0; index < parameters.size(); ++index) {
                if (parameters[index].name != syntax.name) {
                    continue;
                }

                if (index >= arguments.size() || arguments[index].kind != TemplateArgument::Kind::Type) {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "template argument does not provide a type"});
                }

                auto substituted = materialize_type(arguments[index].type, use_span);
                if (!substituted) {
                    return std::unexpected(substituted.error());
                }
                sources.mark(syntax.span, syntax.name, core::SemanticKind::type_parameter, false,
                    sources.declaration_name(parameters[index].span, parameters[index].name, core::SemanticKind::type_parameter),
                    type_definition(*substituted));
                substituted->pointer_depth += syntax.pointer_depth;
                return *substituted;
            }
        }

        if (syntax.kind == frontend::ast::TypeSyntax::Kind::Named) {
            // Select the nearest lexical scope containing a visible type.
            auto name = syntax.name;
            if (!syntax.lookup_scope.empty()) {
                const std::string spelling(sources.identifier_table().find(name));
                std::string scope = syntax.lookup_scope;
                for (;;) {
                    const auto candidate = sources.identifier_table().intern(scope + spelling);
                    const bool alias_visible = std::any_of(context.type_aliases.begin(), context.type_aliases.end(),
                        [&](const auto& alias) { return alias.name == candidate && alias_is_visible(alias, use_span); });
                    if (alias_visible || lookup_class(candidate, use_span, false)) { name = candidate; break; }
                    if (scope.empty()) break;
                    scope.resize(scope.size() - 2);
                    const auto parent = scope.rfind("::");
                    scope.resize(parent == std::string::npos ? 0 : parent + 2);
                }
            }
            const frontend::ast::TypeAlias* alias_match = nullptr;
            for (const frontend::ast::TypeAlias& alias : context.type_aliases) {
                if (alias.name != name) {
                    continue;
                }

                if (!alias_is_visible(alias, use_span)) {
                    continue;
                }
                if (alias_match != nullptr) {
                    return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, use_span,
                                                       "type alias name is ambiguous in this lookup environment"});
                }
                alias_match = &alias;
            }
            if (alias_match != nullptr) {
                const auto& alias_parameters = context.template_parameter_lists.at(alias_match->template_parameters.index()).parameters;
                std::vector<TemplateArgument> bindings;
                const auto enclosing = alias_match->enclosing_parameter_count;
                if (enclosing) {
                    if (!substitution.owner_class)
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "member alias requires its enclosing class specialization"});
                    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(substitution.owner_class.index());
                    const auto prefix = std::string(sources.identifier_table().find(owner.name)) + "::";
                    if (!sources.identifier_table().find(alias_match->name).starts_with(prefix) ||
                        substitution.arguments.size() < enclosing)
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "member alias requires its enclosing class specialization"});
                    bindings.insert(bindings.end(), substitution.arguments.begin(), substitution.arguments.begin() + enclosing);
                }
                const auto explicit_count = alias_parameters.size() - enclosing;
                if (syntax.template_arguments.size() > explicit_count &&
                    (explicit_count == 0 || !alias_parameters.back().pack))
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "too many alias template arguments"});
                for (usize i = enclosing; i < alias_parameters.size(); ++i) {
                    const auto& parameter = alias_parameters[i];
                    const auto argument_index = i - enclosing;
                    if (parameter.pack) {
                        TemplateArgument pack{.kind = TemplateArgument::Kind::Pack};
                        for (usize j = argument_index; j < syntax.template_arguments.size(); ++j) {
                            auto arg = resolve_type(syntax.template_arguments[j], substitution, use_span);
                            if (!arg) return arg;
                            pack.elements.push_back({.kind = TemplateArgument::Kind::Type, .type = canonical_type(*arg)});
                        }
                        bindings.push_back(std::move(pack));
                    } else if (parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                        if (argument_index >= syntax.template_arguments.size())
                            return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "missing alias value argument"});
                        auto expected = resolve_type(parameter.value_type, {bindings, alias_parameters}, alias_match->span);
                        if (!expected) return expected;
                        auto arg = resolve_value_argument(syntax.template_arguments[argument_index], *expected, substitution, use_span);
                        if (!arg) return std::unexpected(arg.error());
                        bindings.push_back(std::move(*arg));
                    } else {
                        if (argument_index >= syntax.template_arguments.size() && !parameter.default_type)
                            return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "missing alias type argument"});
                        auto arg = argument_index < syntax.template_arguments.size()
                            ? resolve_type(syntax.template_arguments[argument_index], substitution, use_span)
                            : resolve_type(parameter.default_type, {bindings, alias_parameters}, alias_match->span);
                        if (!arg) return arg;
                        bindings.push_back({.kind = TemplateArgument::Kind::Type, .type = canonical_type(*arg)});
                    }
                }
                // Names in the alias body retain definition-site lookup. Only
                // already-resolved argument identities retain use-site visibility.
                LookupGuard guard(instantiation_lookup, usage_lookup(use_span));
                DependentArgumentsGuard dependent_guard(active_dependent_arguments, bindings);
                TypeSubstitution alias_substitution{bindings, alias_parameters, enclosing ? substitution.owner_class : frontend::ast::decl::Class::ID{}};
                auto resolved = resolve_type(alias_match->target, alias_substitution, alias_match->span);
                if (!resolved) {
                    return std::unexpected(resolved.error());
                }
                if (!alias_match->alternatives.empty()) {
                    std::vector<Type> parts{*resolved};
                    for (auto part : alias_match->alternatives) {
                        auto item = resolve_type(part, alias_substitution, alias_match->span);
                        if (!item) return item;
                        parts.push_back(*item);
                    }
                    std::vector<Type> flat;
                    for (auto item : parts) {
                        const auto* def = program.find(item.class_type);
                        if (!item.pointer_depth && !item.reference_access && def && def->result_type)
                            flat.insert(flat.end(), def->result_alternatives.begin(), def->result_alternatives.end());
                        else flat.push_back(item);
                    }
                    parts = std::move(flat);
                    for (usize i = 0; i < parts.size(); ++i) {
                        if (std::find(parts.begin(), parts.begin() + i, parts[i]) != parts.begin() + i)
                            return std::unexpected(core::Error {core::ErrorCode::SemanticError, use_span, "duplicate tagged-union alternative"});
                        if (!parts[i].pointer_depth && !parts[i].reference_access && !is_void_type(parts[i])) {
                            auto completed = complete_class(parts[i], alias_match->span);
                            if (!completed) return std::unexpected(completed.error());
                        }
                    }
                    auto name = sources.identifier_table().intern("$result." + std::to_string(program.classes.size()));
                    return Type{program.register_result_type(std::move(parts), name), syntax.pointer_depth};
                }
                auto alias_name = sources.declaration_name(alias_match->span, alias_match->name, core::SemanticKind::type);
                sources.mark_declared_type(alias_name, type_definition(*resolved));
                sources.mark(syntax.span, syntax.name, core::SemanticKind::class_name, false,
                    alias_name, type_definition(*resolved));
                resolved->pointer_depth += syntax.pointer_depth;
                return *resolved;
            }

            const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
            const auto class_kind = context.declarations.kind<frontend::ast::decl::Class>();
            auto selected = lookup_class(name, use_span, !syntax.pointer_depth);
            if (!selected) return std::unexpected(selected.error());
            const auto declaration_id = *selected;
            const auto& declaration = classes[declaration_id.index()];
            const auto kind = declaration.enum_base == frontend::Token::Kind::none ? core::SemanticKind::class_name : core::SemanticKind::enum_name;
            auto target = sources.declaration_name(declaration.span, declaration.name, kind);
            if (!target.file) target = sources.declaration_name(declaration.span, declaration.name, core::SemanticKind::class_name);
            sources.mark(syntax.span, syntax.name, kind, false, target, target);
            const auto& class_parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
            std::vector<TemplateArgument> current_class_arguments;
            if (substitution.owner_class && syntax.template_arguments.empty() &&
                classes[substitution.owner_class.index()].specialization &&
                classes[substitution.owner_class.index()].name == declaration.name) {
                const auto& owner = classes[substitution.owner_class.index()];
                const auto count = context.template_parameter_lists.at(owner.template_parameters.index()).parameters.size();
                if (substitution.arguments.size() >= count) {
                    InstanceKey owner_key{};
                    owner_key.declaration = {class_kind, frontend::ast::Declaration::Index{static_cast<u32>(owner.id.index() + 1)}};
                    owner_key.definition_lookup = {owner.span.file, owner.span.offset};
                    owner_key.template_arguments.assign(substitution.arguments.begin(), substitution.arguments.begin() + count);
                    auto [request, inserted] = request_instance(std::move(owner_key), use_span);
                    return Type{ensure_class_slot(request), syntax.pointer_depth};
                }
            }
            bool current_specialization = substitution.owner_class == declaration_id && syntax.template_arguments.empty();
            if (current_specialization) {
                for (const auto& class_parameter : class_parameters) {
                    usize parameter_index = 0;
                    while (parameter_index < substitution.parameters.size() &&
                           substitution.parameters[parameter_index].name != class_parameter.name) {
                        ++parameter_index;
                    }
                    if (parameter_index >= substitution.parameters.size() ||
                        parameter_index >= substitution.arguments.size() ||
                        substitution.arguments[parameter_index].kind != (class_parameter.pack ? TemplateArgument::Kind::Pack : class_parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value ? TemplateArgument::Kind::Value : TemplateArgument::Kind::Type)) {
                        current_specialization = false;
                        current_class_arguments.clear();
                        break;
                    }
                    current_class_arguments.push_back(substitution.arguments[parameter_index]);
                }
            }
            if (syntax.template_arguments.size() > class_parameters.size() &&
                (class_parameters.empty() || !class_parameters.back().pack)) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span,
                    "class template received " + std::to_string(syntax.template_arguments.size()) +
                    " argument(s) but declares " + std::to_string(class_parameters.size())});
            }

            InstanceKey key{};
            key.declaration = {class_kind, frontend::ast::Declaration::Index{static_cast<u32>(declaration_id.index() + 1)}};
            key.definition_lookup = {declaration.span.file, declaration.span.offset};
            for (usize index = 0; index < class_parameters.size(); ++index) {
                if (class_parameters[index].pack && !current_specialization) {
                    TemplateArgument pack{.kind = TemplateArgument::Kind::Pack};
                    for (usize element = index; element < syntax.template_arguments.size(); ++element) {
                        auto argument = resolve_type(syntax.template_arguments[element], substitution, use_span);
                        if (!argument) return std::unexpected(argument.error());
                        pack.elements.push_back(TemplateArgument{.kind = TemplateArgument::Kind::Type, .type = canonical_type(*argument)});
                    }
                    key.template_arguments.push_back(std::move(pack));
                } else if (index < syntax.template_arguments.size() &&
                    class_parameters[index].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                    auto expected = resolve_type(class_parameters[index].value_type, {key.template_arguments, class_parameters}, use_span);
                    if (!expected) return std::unexpected(expected.error());
                    auto value = resolve_value_argument(syntax.template_arguments[index], *expected, substitution, use_span);
                    if (!value) return std::unexpected(value.error());
                    key.template_arguments.push_back(std::move(*value));
                } else if (index < syntax.template_arguments.size()) {
                    auto argument = resolve_type(syntax.template_arguments[index], substitution, use_span);
                    if (!argument) {
                        return std::unexpected(argument.error());
                    }
                    key.template_arguments.push_back(TemplateArgument{.kind = TemplateArgument::Kind::Type,
                                                                      .type = canonical_type(*argument)});
                } else if (current_specialization) {
                    key.template_arguments.push_back(current_class_arguments[index]);
                } else if (class_parameters[index].default_type) {
                    auto argument = resolve_type(class_parameters[index].default_type,
                        TypeSubstitution{key.template_arguments, class_parameters}, use_span);
                    if (!argument) {
                        return std::unexpected(argument.error());
                    }
                    key.template_arguments.push_back(TemplateArgument{.kind = TemplateArgument::Kind::Type,
                                                                      .type = canonical_type(*argument)});
                } else {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span,
                                                       "missing template argument for this class"});
                }
            }
            auto selection = select_class_specialization(declaration_id, key.template_arguments, use_span);
            if (!selection) return std::unexpected(selection.error());
            if (selection->selected != declaration_id) {
                const auto& selected_definition = classes[selection->selected.index()];
                key.declaration.index = frontend::ast::Declaration::Index{static_cast<u32>(selection->selected.index() + 1)};
                key.definition_lookup = {selected_definition.span.file, selected_definition.span.offset};
                key.template_arguments = selection->bindings;
            }
            if (classes[selection->selected.index()].incomplete &&
                classes[selection->selected.index()].enum_base == frontend::Token::Kind::none && !syntax.pointer_depth)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "selected class definition is incomplete"});
            const auto [request, inserted] = request_instance(std::move(key), use_span);
            static_cast<void>(inserted);
            const Class::ID class_instance = ensure_class_slot(request);
            const frontend::ast::Declaration::ID class_declaration{
                class_kind, frontend::ast::Declaration::Index{static_cast<u32>(declaration_id.index() + 1)}, declaration.span};
            return Type{class_instance, syntax.pointer_depth};
        }

        return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "unresolved type name in function signature"});
    }

    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, use_span, "function signature type is not supported by the IR"});
}

const ast_lowerer::ClassSelection* ast_lowerer::selected_class(frontend::ast::decl::Class::ID declaration,
    std::span<const TemplateArgument> bindings) const {
    for (const auto& selection : class_selections)
        if (selection.selected == declaration && std::ranges::equal(selection.bindings, bindings)) return &selection;
    return nullptr;
}

core::Result<TemplateArgument> ast_lowerer::resolve_value_argument(frontend::ast::Type::ID id,
    Type expected, TypeSubstitution substitution, SourceSpan span) {
    using S = frontend::ast::TypeSyntax;
    using K = frontend::Token::Kind;
    const auto* syntax = type_syntax(id);
    const auto error = [&](std::string message) -> core::Result<TemplateArgument> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, std::move(message)});
    };
    if (!syntax || !is_integer_type(expected) || expected.reference_access)
        return error("expected an integral compile-time template argument");
    if (syntax->kind == S::Kind::ValueParameter) {
        for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i)
            if (substitution.parameters[i].name == syntax->name) {
                const auto& value = substitution.arguments[i];
                if (value.kind == TemplateArgument::Kind::Value && value.type == canonical_type(expected)) return value;
                return error("value template argument has the wrong type");
            }
        return error("unbound value template parameter");
    }
    if (syntax->kind != S::Kind::ValueLiteral) return error("expected a compile-time value");
    std::string digits(sources.identifier_table().find(syntax->name));
    const auto radix = core::normalize_integer_digits(digits);
    u64 value{};
    auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value, radix);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
        return error("invalid or out-of-range integral template argument");
    auto size = size_of_type(expected, span);
    if (!size) return std::unexpected(size.error());
    const auto kind = builtin_kind(expected);
    const bool signed_type = kind == K::kw_i08 || kind == K::kw_i16 || kind == K::kw_i32 ||
        kind == K::kw_i64 || kind == K::kw_i128 || kind == K::kw_ptrdiff;
    const usize bits = *size * 8 - (signed_type ? 1 : 0);
    if (bits < 64 && value >= (u64{1} << bits)) return error("integral template argument is out of range");
    TemplateArgument result{.kind = TemplateArgument::Kind::Value, .type = canonical_type(expected)};
    for (usize i = 0; i < *size; ++i) {
        result.value.push_back(static_cast<u08>(value & 255));
        value >>= 8;
    }
    return result;
}

core::Result<ast_lowerer::ClassSelection> ast_lowerer::select_class_specialization(
    frontend::ast::decl::Class::ID primary, const std::vector<TemplateArgument>& arguments, SourceSpan span) {
    using C = frontend::ast::decl::Class;
    using P = frontend::ast::TemplateParameterList::Parameter;
    using S = frontend::ast::TypeSyntax;
    const auto& declarations = context.declarations.pool<C>();
    const auto& base = declarations[primary.index()];
    const auto& primary_parameters = context.template_parameter_lists.at(base.template_parameters.index()).parameters;
    const auto kind = context.declarations.kind<C>();
    const auto fail = [&](std::string message) -> core::Result<ClassSelection> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, std::move(message)});
    };
    if (primary_parameters.empty()) return ClassSelection{primary, primary, arguments, arguments};
    auto primary_constraints = unsatisfied_requirements(base.constraint, {arguments, primary_parameters, primary});
    if (!primary_constraints) return std::unexpected(primary_constraints.error());
    if (!primary_constraints->empty()) {
        auto error = core::Error{core::ErrorCode::SemanticError, span, "primary class constraint is not satisfied"};
        for (const auto& label : *primary_constraints) error.add_label(label.span, label.message);
        return std::unexpected(std::move(error));
    }

    // A symbolic pattern has either a variable, a concrete leaf, or a class
    // constructor with subpatterns. The actual argument is retained separately
    // to recover canonical substitutions, rather than inventing surrogate types.
    struct Pattern {
        std::optional<usize> variable;
        TemplateArgument concrete;
        C::ID family;
        u32 pointers{};
        std::vector<Pattern> children;
    };
    const auto actual_pattern = [&](auto&& self, const TemplateArgument& arg) -> Pattern {
        Pattern result;
        result.concrete = arg;
        result.pointers = arg.type.pointer_depth;
        if (arg.kind == TemplateArgument::Kind::Type) {
            const auto* cls = program.find(arg.type.class_type);
            if (cls && cls->declaration.kind == kind && cls->declaration.index) {
                const auto& decl = declarations[cls->declaration.index.index()];
                if (const auto* selection = selected_class(decl.id, cls->template_arguments)) {
                    result.family = selection->primary;
                    for (const auto& child : selection->arguments) result.children.push_back(self(self, child));
                } else if (!cls->template_arguments.empty()) {
                    result.family = canonical_classes[decl.id.index()];
                    for (const auto& child : cls->template_arguments) result.children.push_back(self(self, child));
                }
            }
        }
        return result;
    };
    std::vector<Pattern> actual;
    for (const auto& argument : arguments) actual.push_back(actual_pattern(actual_pattern, argument));
    const auto same_pattern = [&](auto&& self, const Pattern& a, const Pattern& b) -> bool {
        if (a.variable != b.variable || a.pointers != b.pointers || a.family != b.family ||
            a.concrete.kind != b.concrete.kind || a.children.size() != b.children.size()) return false;
        if (!a.variable && !a.family && a.concrete != b.concrete) return false;
        for (usize i = 0; i < a.children.size(); ++i)
            if (!self(self, a.children[i], b.children[i])) return false;
        return true;
    };
    // Does the accepting pattern accept every symbolic argument in supplied?
    // Repeated variables must bind to precisely the same symbolic subtree.
    const auto accepts = [&](const std::vector<Pattern>& accepting, const std::vector<Pattern>& supplied,
                             usize count) -> std::optional<std::vector<std::optional<Pattern>>> {
        std::vector<std::optional<Pattern>> bound(count);
        const auto match = [&](auto&& self, const Pattern& pattern, const Pattern& argument) -> bool {
            if (pattern.concrete.kind != argument.concrete.kind || pattern.pointers > argument.pointers) return false;
            if (pattern.variable) {
                Pattern value = argument;
                value.pointers -= pattern.pointers;
                value.concrete.type.pointer_depth = value.pointers;
                auto& slot = bound.at(*pattern.variable);
                if (slot) return same_pattern(same_pattern, *slot, value);
                slot = std::move(value);
                return true;
            }
            if (argument.variable || pattern.pointers != argument.pointers || pattern.family != argument.family) return false;
            if (!pattern.family) return pattern.concrete == argument.concrete;
            if (pattern.children.size() != argument.children.size()) return false;
            for (usize i = 0; i < pattern.children.size(); ++i)
                if (!self(self, pattern.children[i], argument.children[i])) return false;
            return true;
        };
        if (accepting.size() != supplied.size()) return std::nullopt;
        for (usize i = 0; i < accepting.size(); ++i)
            if (!match(match, accepting[i], supplied[i])) return std::nullopt;
        if (std::any_of(bound.begin(), bound.end(), [](const auto& value) { return !value; })) return std::nullopt;
        return bound;
    };

    struct Candidate {
        C::ID id;
        std::vector<Pattern> patterns;
        std::vector<TemplateArgument> bindings;
    };
    std::vector<Candidate> candidates;
    for (const auto& spec : declarations) {
        if (!spec.specialization || spec.name != base.name) continue;
        if (!declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(spec.id.index() + 1)}, spec.span}, span.file, span.offset) ||
            (spec.span.file == span.file && spec.span.offset > span.offset)) continue;
        const auto& params = context.template_parameter_lists.at(spec.template_parameters.index()).parameters;
        if (spec.specialization_arguments.size() != arguments.size())
            return fail("incorrect class specialization pattern count");
        if (std::any_of(params.begin(), params.end(), [](const auto& p) { return p.pack || p.default_type; }))
            return fail("specialization parameter packs and defaults are not supported");
        const auto pattern_of = [&](auto&& self, frontend::ast::Type::ID id, const Pattern& example)
                -> core::Result<std::optional<Pattern>> {
            const auto* syntax = type_syntax(id);
            if (syntax && (syntax->kind == S::Kind::TemplateParameter || syntax->kind == S::Kind::ValueParameter)) {
                for (usize n = 0; n < params.size(); ++n) {
                    if (params[n].name != syntax->name) continue;
                    Pattern result;
                    result.variable = n;
                    result.concrete.kind = params[n].kind == P::Kind::Value ? TemplateArgument::Kind::Value : TemplateArgument::Kind::Type;
                    result.pointers = syntax->pointer_depth;
                    if (syntax->reference_kind != frontend::Token::Kind::none ||
                        std::any_of(syntax->suffixes.begin(), syntax->suffixes.end(), [](const auto& suffix) {
                            return suffix.kind == frontend::Token::Kind::punc_lbracket;
                        })) return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, spec.span, "non-pointer specialization suffix is not supported"});
                    return std::optional<Pattern>{std::move(result)};
                }
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, spec.span, "unknown specialization parameter"});
            }
            if (example.concrete.kind == TemplateArgument::Kind::Value) {
                if (!syntax || syntax->kind != S::Kind::ValueLiteral) return std::optional<Pattern>{};
                auto value = resolve_value_argument(id, {example.concrete.type.class_type, 0}, {}, spec.span);
                if (!value) return std::unexpected(value.error());
                return std::optional<Pattern>{actual_pattern(actual_pattern, *value)};
            }
            if (syntax && syntax->kind == S::Kind::ValueLiteral) return std::optional<Pattern>{};
            if (syntax && !syntax->template_arguments.empty() && syntax->kind == S::Kind::Named) {
                auto name = syntax->name;
                auto family = lookup_class(name, spec.span, false);
                auto scope = syntax->lookup_scope;
                while (!scope.empty()) {
                    auto scoped = sources.identifier_table().intern(scope + std::string(sources.identifier_table().find(name)));
                    auto found = lookup_class(scoped, spec.span, false);
                    if (found) { family = found; break; }
                    scope.resize(scope.size() - 2);
                    const auto parent = scope.rfind("::");
                    scope.resize(parent == std::string::npos ? 0 : parent + 2);
                }
                if (!family) return std::unexpected(family.error());
                if (example.family != *family || example.children.size() != syntax->template_arguments.size()) return std::optional<Pattern>{};
                Pattern result;
                result.family = *family;
                result.pointers = syntax->pointer_depth;
                for (usize n = 0; n < example.children.size(); ++n) {
                    auto child = self(self, syntax->template_arguments[n], example.children[n]);
                    if (!child) return std::unexpected(child.error());
                    if (!*child) return std::optional<Pattern>{};
                    result.children.push_back(std::move(**child));
                }
                return std::optional<Pattern>{std::move(result)};
            }
            auto type = resolve_type(id, {}, spec.span);
            if (!type) return std::unexpected(type.error());
            return std::optional<Pattern>{actual_pattern(actual_pattern, TemplateArgument{.type = canonical_type(*type)})};
        };
        Candidate candidate{spec.id, {}, {}};
        for (usize n = 0; n < arguments.size(); ++n) {
            auto pattern = pattern_of(pattern_of, spec.specialization_arguments[n], actual[n]);
            if (!pattern) return std::unexpected(pattern.error());
            if (!*pattern) break;
            candidate.patterns.push_back(std::move(**pattern));
        }
        auto bindings = accepts(candidate.patterns, actual, params.size());
        if (!bindings) continue;
        for (const auto& bound : *bindings) candidate.bindings.push_back(bound->concrete);
        bool valid = true;
        for (usize n = 0; n < params.size(); ++n) {
            if (params[n].kind != P::Kind::Value) continue;
            auto expected = resolve_type(params[n].value_type, {candidate.bindings, params}, spec.span);
            if (!expected) return std::unexpected(expected.error());
            if (candidate.bindings[n].type != canonical_type(*expected)) { valid = false; break; }
        }
        if (!valid) continue;
        auto constraints = unsatisfied_requirements(spec.constraint, {candidate.bindings, params, spec.id});
        if (!constraints) return std::unexpected(constraints.error());
        if (constraints->empty()) {
            bool merged = false;
            for (auto& prior : candidates) {
                const auto& previous = declarations[prior.id.index()];
                if (!accepts(prior.patterns, candidate.patterns, prior.bindings.size()) ||
                    !accepts(candidate.patterns, prior.patterns, candidate.bindings.size()) ||
                    !constraint_implies(previous.constraint, spec.constraint) ||
                    !constraint_implies(spec.constraint, previous.constraint)) continue;
                if (!previous.incomplete && !spec.incomplete)
                    return fail("multiple definitions of class template specialization");
                if (previous.incomplete && !spec.incomplete) prior = std::move(candidate);
                merged = true;
                break;
            }
            if (!merged) candidates.push_back(std::move(candidate));
        }
    }

    ClassSelection selected{primary, primary, arguments, arguments};
    if (!candidates.empty()) {
        const auto better = [&](const Candidate& a, const Candidate& b) {
            const auto& left = declarations[a.id.index()];
            const auto& right = declarations[b.id.index()];
            if (a.bindings.empty() != b.bindings.empty()) return a.bindings.empty();
            const bool b_accepts_a = accepts(b.patterns, a.patterns, b.bindings.size()).has_value();
            const bool a_accepts_b = accepts(a.patterns, b.patterns, a.bindings.size()).has_value();
            if (b_accepts_a != a_accepts_b) return b_accepts_a;
            return b_accepts_a && constraint_implies(left.constraint, right.constraint) &&
                !constraint_implies(right.constraint, left.constraint);
        };
        const Candidate* winner = nullptr;
        for (const auto& candidate : candidates) {
            bool dominated = false;
            for (const auto& other : candidates)
                if (&other != &candidate && better(other, candidate)) { dominated = true; break; }
            if (dominated) continue;
            if (winner) return fail("ambiguous class template specialization");
            winner = &candidate;
        }
        if (!winner) return fail("ambiguous class template specialization");
        selected.selected = winner->id;
        selected.bindings = winner->bindings;
    }
    for (const auto& previous : class_selections) {
        if (previous.primary != primary || previous.arguments != arguments) continue;
        if (previous.selected != selected.selected || previous.bindings != selected.bindings)
            return fail("class template specialization changed after instantiation");
        return previous;
    }
    class_selections.push_back(selected);
    return selected;
}

core::Result<Type> ast_lowerer::resolve_function_result(const frontend::ast::decl::Function& declaration,
    TypeSubstitution substitution, SourceSpan use_span) {
    auto mutabilities = signature_mutabilities(declaration, substitution.mutabilities);
    if (!mutabilities) return std::unexpected(mutabilities.error());
    substitution.mutabilities = *mutabilities;
    if (declaration.return_alternatives.empty()) {
        return builtin_type(frontend::Token::Kind::kw_void);
    }

    std::vector<Type> alternatives;
    alternatives.reserve(declaration.return_alternatives.size());
    for (frontend::ast::Type::ID result_type : declaration.return_alternatives) {
        auto resolved = resolve_type(result_type, substitution, use_span);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        const auto* definition = program.find(resolved->class_type);
        if (!resolved->pointer_depth && definition && definition->array_count) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "function cannot return an array type"});
        }
        if (!resolved->pointer_depth && definition && definition->result_type)
            alternatives.insert(alternatives.end(), definition->result_alternatives.begin(), definition->result_alternatives.end());
        else alternatives.push_back(*resolved);
    }

    if (alternatives.size() == 1) {
        return alternatives.front();
    }
    for (usize i = 0; i < alternatives.size(); ++i)
        if (std::find(alternatives.begin(), alternatives.begin() + i, alternatives[i]) != alternatives.begin() + i)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, use_span, "duplicate tagged-union alternative"});

    const IdentifierTable::Symbol result_name = sources.identifier_table().intern(
        "$result." + std::to_string(program.classes.size()));
    const Class::ID result_id = program.register_result_type(std::move(alternatives), result_name);
    return Type{result_id, 0};
}

core::Result<Type> ast_lowerer::resolve_transport(const frontend::ast::decl::Function& declaration,
    Type ordinary, TypeSubstitution substitution, SourceSpan span) {
    if (declaration.failure_types.empty()) return ordinary;
    auto mutabilities = signature_mutabilities(declaration, substitution.mutabilities);
    if (!mutabilities) return std::unexpected(mutabilities.error());
    substitution.mutabilities = *mutabilities;
    if (!declaration.function_abi.empty())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
            "raised failures cannot be transported by a foreign ABI"});
    // Native external linkage (including a CBI declaration) uses the same
    // typed transport as a definition; external does not imply a foreign ABI.
    std::vector<Type> alternatives{ordinary};
    for (auto syntax : declaration.failure_types) {
        auto type = resolve_type(syntax, substitution, span);
        if (!type) return type;
        if (is_void_type(*type) || std::find(alternatives.begin() + 1, alternatives.end(), *type) != alternatives.end())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "invalid or duplicate failure type"});
        if (type->reference_access)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "failure payload must be an object type"});
        if (!type->pointer_depth && builtin_kind(*type) == frontend::Token::Kind::none) {
            auto complete = complete_class(*type, span);
            if (!complete) return std::unexpected(complete.error());
            const auto* payload = program.find(type->class_type);
            if (!payload || payload->incomplete || payload->result_type || payload->function_signature)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "failure payload must be a complete object type"});
        }
        alternatives.push_back(*type);
    }
    // The transport wraps the entire ordinary result in slot zero. Call-site
    // metadata distinguishes a raised outcome from an ordinary tagged union.
    auto name = sources.identifier_table().intern("$failure." + std::to_string(program.classes.size()));
    return Type{program.register_result_type(std::move(alternatives), name, true), 0};
}

} // namespace intermediate
