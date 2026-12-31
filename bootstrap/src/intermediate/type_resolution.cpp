#include "core/integer_literal.hpp"
#include "frontend/narrow_string.hpp"
#include "intermediate/type_resolution.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include "frontend/source_registration.hpp"
#include "frontend/source.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/numeric.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/size.hpp"
#include "frontend/ast/decl/variable.hpp"

#include <llvm/ADT/SmallString.h>

#include <algorithm>
#include <charconv>
#include <functional>
#include <limits>
#include <string>
#include <utility>

namespace intermediate {

std::vector<SourceSpan> ast_lowerer::formation_context(SourceSpan span) const {
    // Carry only the definition contexts in which the substituted identities
    // were formed across nested dependent requests; unrelated functions
    // must not inherit these contexts.
    std::vector<SourceSpan> result;
    if (!active_dependent_arguments.empty())
        result.assign(dependent_formation_context.begin(), dependent_formation_context.end());
    if (span.file && std::none_of(result.begin(), result.end(), [&](SourceSpan point) {
            return point.file == span.file && point.offset == span.offset;
        })) result.push_back(span);
    return result;
}

std::pair<InstanceRequest::ID, bool> ast_lowerer::request_instance(InstanceKey key, SourceSpan span) {
    const auto lookup = usage_lookup(span);
    auto formation = formation_context(span);
    if (key.declaration.kind == context.declarations.kind<frontend::ast::decl::Function>() &&
        (!key.owner_arguments.empty() || !key.template_arguments.empty())) {
        key.usage_lookup = {lookup.file, lookup.offset};
        const auto& member = function(frontend::ast::decl::Function::ID{
            static_cast<u32>(key.declaration.index.index() + 1)});
        if (member.owner_class && !key.owner_arguments.empty()) {
            // A member's owner arguments were formed with the exact class
            // specialization, not necessarily at the current member use. An
            // implicit lifetime operation can be requested at a nested field
            // declaration even though its concrete arguments were only visible
            // where the enclosing class specialization was formed.
            const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(member.owner_class.index());
            InstanceKey owner_key{};
            owner_key.declaration = {context.declarations.kind<frontend::ast::decl::Class>(),
                frontend::ast::Declaration::Index{static_cast<u32>(member.owner_class.index() + 1)}};
            owner_key.template_arguments = key.owner_arguments;
            owner_key.definition_lookup = {owner.span.file, owner.span.offset};
            if (const auto* instance = instantiator.find(owner_key)) {
                for (auto point : instance->formation_context) {
                    if (point.file && std::none_of(formation.begin(), formation.end(), [&](SourceSpan prior) {
                            return prior.file == point.file && prior.offset == point.offset;
                        })) formation.push_back(point);
                }
            }
        }
    }
    // Formation points augment dependent semantic type resolution only. The
    // member's lexical definition environment and ordinary name lookup remain
    // unchanged.
    return instantiator.request(std::move(key), lookup, std::move(formation));
}

bool ast_lowerer::type_syntax_depends_on_parameters(frontend::ast::Type::ID type, TypeSubstitution substitution) const {
    using namespace frontend::ast;
    using S = TypeSyntax;
    if (!type) return false;
    const auto* syntax = type_syntax(type);
    const auto bound_parameter = [&](IdentifierTable::Symbol name) {
        if (!name) return false;
        for (usize index = 0; index < substitution.parameters.size() && index < substitution.arguments.size(); ++index)
            if (substitution.parameters[index].name == name) return true;
        return false;
    };
    const auto qualified_parameter = [&](IdentifierTable::Symbol name) {
        if (!name) return false;
        const auto spelling = sources.identifier_table().find(name);
        const auto separator = spelling.find("::");
        if (separator == std::string_view::npos) return false;
        for (usize index = 0; index < substitution.parameters.size() && index < substitution.arguments.size(); ++index)
            if (substitution.parameters[index].kind == TemplateParameterList::Parameter::Kind::Type &&
                sources.identifier_table().find(substitution.parameters[index].name) == spelling.substr(0, separator))
                return true;
        return false;
    };
    const auto depends = [&](auto&& self, Expression::ID id) -> bool {
        if (!id.kind) return false;
        if (id.kind == context.expressions.kind<expr::Reference>()) {
            const auto name = context.expressions.get<expr::Reference>(id).name;
            return bound_parameter(name) || qualified_parameter(name);
        }
        if (id.kind == context.expressions.kind<expr::Unary>())
            return self(self, context.expressions.get<expr::Unary>(id).operand);
        if (id.kind == context.expressions.kind<expr::Binary>()) {
            const auto& binary = context.expressions.get<expr::Binary>(id);
            return self(self, binary.left) || self(self, binary.right);
        }
        if (id.kind == context.expressions.kind<expr::Conversion>()) {
            const auto& cast = context.expressions.get<expr::Conversion>(id);
            return type_syntax_depends_on_parameters(cast.target, substitution) || self(self, cast.operand);
        }
        if (id.kind == context.expressions.kind<expr::CountOf>())
            return bound_parameter(context.expressions.get<expr::CountOf>(id).pack);
        if (id.kind == context.expressions.kind<expr::SizeOf>())
            return type_syntax_depends_on_parameters(context.expressions.get<expr::SizeOf>(id).type, substitution);
        if (id.kind == context.expressions.kind<expr::AlignOf>())
            return type_syntax_depends_on_parameters(context.expressions.get<expr::AlignOf>(id).type, substitution);
        return false;
    };
    if (!syntax) {
        if (context.types.get(type).kind != TypeKind::Function) return false;
        const auto& fn = context.types.function(type);
        return type_syntax_depends_on_parameters(fn.result, substitution) ||
            std::any_of(fn.parameters.begin(), fn.parameters.end(), [&](auto parameter) {
                return type_syntax_depends_on_parameters(parameter, substitution);
            });
    }
    if ((syntax->kind == S::Kind::TemplateParameter || syntax->kind == S::Kind::ValueParameter) &&
        bound_parameter(syntax->name)) return true;
    if (qualified_parameter(syntax->value_name) || depends(depends, syntax->value_pattern)) return true;
    if (std::any_of(syntax->suffixes.begin(), syntax->suffixes.end(), [&](const auto& suffix) {
        return depends(depends, suffix.index);
    })) return true;
    return std::any_of(syntax->template_arguments.begin(), syntax->template_arguments.end(), [&](auto argument) {
        return type_syntax_depends_on_parameters(argument, substitution);
    });
}

bool ast_lowerer::specialization_visible_at_formation(frontend::ast::Declaration::ID declaration) const {
    // This helper checks visibility only. The caller must establish that an
    // already lexically resolved primary is being instantiated dependently.
    const auto visible = [&](SourceSpan point) {
        return point.file && declaration_is_visible(declaration, point.file, point.offset) &&
            (declaration.span.file != point.file || declaration.span.offset <= point.offset);
    };
    return visible(instantiation_lookup) ||
        std::any_of(dependent_formation_context.begin(), dependent_formation_context.end(), visible);
}

bool ast_lowerer::selected_member_alias_visible(const frontend::ast::TypeAlias& alias,
    const ClassDefinition& owner, SourceSpan span, bool dependent_owner) const {
    if (alias_is_visible(alias, span)) return true;
    if (!dependent_owner || alias.private_owner.file || !owner.declaration.index || owner.primary_arguments.empty() ||
        !context.declarations.pool<frontend::ast::decl::Class>().at(owner.declaration.index.index()).specialization ||
        !specialization_visible_at_formation(owner.declaration)) return false;
    const auto visible = [&](SourceSpan point) { return point.file && alias_is_visible(alias, point); };
    return visible(instantiation_lookup) ||
        std::any_of(dependent_formation_context.begin(), dependent_formation_context.end(), visible);
}

bool ast_lowerer::alias_is_visible(const frontend::ast::TypeAlias& alias, SourceSpan span) const {
    if (alias.private_owner.file &&
        (span.file != alias.private_owner.file || span.offset < alias.private_owner.offset ||
         span.offset - alias.private_owner.offset >= alias.private_owner.length)) return false;
    return visibility.visible_at(alias.span, alias.exported, span);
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
    case frontend::Token::Kind::kw_dchar:
        return true;
    default:
        return false;
    }
}

bool ast_lowerer::is_void_type(Type type) const {
    return type.pointer_depth == 0 && builtin_kind(type) == frontend::Token::Kind::kw_void;
}

std::optional<usize> ast_lowerer::implicit_conversion_rank(Type source, Type target, bool user_defined, SourceSpan use) {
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
    const auto* source_definition = program.find(source.class_type);
    if (!source.pointer_depth && source_definition && source_definition->unscoped_enum) {
        const auto* target_definition = program.find(target.class_type);
        if (target_definition && (target_definition->scoped_enum || target_definition->unscoped_enum)) return std::nullopt;
        if (target == builtin_type(source_definition->builtin_type)) return 1;
        if (is_integer_type(target)) return 2;
    }
    const auto* definition = program.find(source.class_type);
    const bool function_pointer = definition && definition->function_signature && source.pointer_depth == 1;
    if (source.pointer_depth && target.pointer_depth) {
        if (source.class_type == target.class_type && source.pointer_depth == target.pointer_depth &&
            source.permits_pointer_qualification(target)) return 0;
        if (!function_pointer && target.pointer_depth == 1 && builtin_kind(target) == frontend::Token::Kind::kw_void &&
            (!target.mutable_pointee() || source.mutable_pointee())) return 2;
    }
    if (user_defined && !source.pointer_depth && source_definition) {
        auto conversion = select_conversion_function(source, target, use.file ? use : source_definition->span, true);
        if ((conversion && *conversion) || (!conversion && conversion.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))) return 3;
    }
    if (user_defined) {
        const auto* definition = program.find(target.class_type);
        if (definition && !target.pointer_depth && definition->declaration.index && definition->builtin_type == frontend::Token::Kind::none) {
            auto selected = select_implicit_constructor(source, target, use.file ? use : definition->span);
            if ((selected && selected->declaration) || (!selected && selected.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))) return 3;
        }
    }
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

void ast_lowerer::record_dependent_class(Class::ID id, SourceSpan span) {
    if (!instantiation_lookup.file) return;
    const auto* definition = program.find(id);
    if (!definition || !definition->declaration.index ||
        !specialization_visible_at_formation(definition->declaration)) return;
    // Keep the lookup proof with this instantiation and lexical function.
    // Subsequent member operations on an already resolved local object may
    // use its layout, but another template or caller cannot inherit it.
    SourceSpan scope = span;
    bool found_scope = false;
    for (const auto& function : context.declarations.pool<frontend::ast::decl::Function>()) {
        const auto candidate = function.span;
        if (candidate.file != span.file || span.offset < candidate.offset ||
            span.offset - candidate.offset > candidate.length) continue;
        if (!found_scope || candidate.length < scope.length) {
            scope = candidate;
            found_scope = true;
        }
    }
    const auto formation = instantiation_lookup;
    const bool recorded = std::any_of(dependent_member_classes.begin(), dependent_member_classes.end(), [&](const auto& prior) {
        return prior.id == id && prior.formation.file == formation.file && prior.formation.offset == formation.offset &&
            prior.lexical_scope.file == scope.file && prior.lexical_scope.offset == scope.offset;
    });
    if (!recorded) dependent_member_classes.push_back({id, formation, scope});
}

void ast_lowerer::record_dependent_result(Type type, SourceSpan span) {
    const auto* definition = program.find(type.class_type);
    if (!definition) return;
    if (definition->result_type) {
        for (auto alternative : definition->result_alternatives)
            record_dependent_result(alternative, span);
    } else record_dependent_class(type.class_type, span);
}

bool ast_lowerer::dependent_class_visible(Class::ID id, SourceSpan use) const {
    if (!instantiation_lookup.file) return false;
    const auto* definition = program.find(id);
    if (!definition) return false;
    // The particular member identity has already been resolved from dependent
    // owner syntax; formation visibility does not grant lookup of other names.
    const bool resolved_member = std::any_of(dependent_member_classes.begin(), dependent_member_classes.end(), [&](const auto& member) {
        return member.id == id && member.formation.file == instantiation_lookup.file &&
            member.formation.offset == instantiation_lookup.offset &&
            member.lexical_scope.file == use.file && use.offset >= member.lexical_scope.offset &&
            use.offset - member.lexical_scope.offset <= member.lexical_scope.length;
    });
    if (resolved_member && specialization_visible_at_formation(definition->declaration)) return true;
    if (definition->declaration.index && !definition->primary_arguments.empty()) {
        const auto declaration = frontend::ast::decl::Class::ID{
            static_cast<u32>(definition->declaration.index.index() + 1)};
        const auto* selection = selected_class(declaration, definition->template_arguments);
        // The layout belongs to an identity already selected from dependent
        // syntax under the formation visibility rule, not just equal values.
        if (selection && selection->formation_selected &&
            specialization_visible_at_formation(definition->declaration)) return true;
    }
    const auto visible_at = [&](SourceSpan point) {
        return point.file && declaration_is_visible(definition->declaration, point.file, point.offset);
    };
    if (!visible_at(instantiation_lookup) &&
        std::none_of(dependent_formation_context.begin(), dependent_formation_context.end(), visible_at))
        return false;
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
        !dependent_class_visible(type.class_type, span))
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "class definition is not visible"});
    if (definition && definition->incomplete && !type.pointer_depth)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "incomplete class has no object layout"});
    if (!definition || type.pointer_depth || definition->builtin_type != frontend::Token::Kind::none ||
        definition->result_type) return {};
    const auto index = type.class_type.index();
    const auto request = index < instance_to_class.requests.size() ? instance_to_class.requests[index] : InstanceRequest::ID{};
    if (request) {
        // Both cold and cached layout access observes the class identity and
        // the evidence from its lazy formation. Otherwise a cold caller that
        // first completed a class sees edges a replayed caller never records.
        instantiator.observe_dependencies(std::span<const InstanceRequest::ID>{&request, 1});
        if (!definition->layout_complete) return ClassInstance::lower(*this, request);
        if (request.index() < instance_to_class.layout_dependencies.size())
            instantiator.observe_dependencies(instance_to_class.layout_dependencies[request.index()]);
        return {};
    }
    if (definition->layout_complete) return {};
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
    std::vector<const frontend::ast::ast_context::Global*> visited;
    const auto lookup = [&](auto&& self, IdentifierTable::Symbol source, IdentifierTable::Symbol context_name,
                            SourceSpan use) -> core::Result<std::optional<bool>> {
        std::string scope(names.find(context_name));
        auto separator = scope.rfind("::");
        scope = separator == std::string::npos ? "" : scope.substr(0, separator + 2);
        for (;;) {
            const auto candidate = scope + std::string(names.find(source));
            for (const auto& constant : context.qualified_constants)
                if (names.find(constant.name) == candidate &&
                    frontend::declaration_visible_at(sources, constant.span, constant.exported, use, true))
                    return std::optional<bool>{};
            const frontend::ast::ast_context::Global* selected = nullptr;
            for (const auto& global : context.globals) {
                if (names.find(global.name) != candidate ||
                    !frontend::declaration_visible_at(sources, global.declaration.span, global.exported, use, true)) continue;
                if (selected) {
                    if (selected->foreign_abi.empty() || selected->foreign_abi != global.foreign_abi)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, use, "ambiguous global variable"});
                } else selected = &global;
            }
            if (selected) {
                const auto& global = *selected;
                if (global.private_member && (!owner ||
                    context.declarations.pool<frontend::ast::decl::Class>().at(owner.index()).name != global.owner))
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use, "shared mutability source is private"});
                if (std::find(visited.begin(), visited.end(), selected) != visited.end())
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use, "circular mutability source"});
                const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(global.declaration);
                if (variable.readonly_inferred) return std::optional<bool>{false};
                const auto* syntax = type_syntax(variable.type);
                if (syntax && syntax->immediate_qualifier() == K::kw_auto &&
                    !(syntax->pointer_depth && syntax->reference_kind == K::none)) {
                    visited.push_back(selected);
                    return self(self, syntax->qualifier_source, global.name, global.declaration.span);
                }
                return std::optional<bool>{!syntax || (syntax->pointer_depth && syntax->reference_kind == K::none) ||
                    (syntax->reference_kind == K::punc_ampersand
                        ? syntax->immediate_qualifier() == K::kw_mut
                        : syntax->qualifier != K::kw_const)};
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
        for (const auto& binding : scope) {
            set(binding.name, binding.name == this_name ? !build.readonly_receiver : !binding.readonly);
            if (binding.name && binding.type.pointer_depth)
                set(sources.identifier_table().intern("*" + std::string(sources.identifier_table().find(binding.name))),
                    binding.type.mutable_pointee());
        }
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

// Every written pointer or reference adds one designation level. The
// preceding component's qualification controls that designation, including
// the outermost component of an alias or substituted template argument.
// Indexed declarators retain their established behavior until their own
// component qualification is specified; never silently ignore a new one.
static core::Result<Type> qualify_type_components(Type resolved,const frontend::ast::TypeSyntax& syntax,
    bool base_mut,SourceSpan span) {
    using K=frontend::Token::Kind;
    if (!syntax.pointer_depth) return resolved;
    const bool indexed=std::any_of(syntax.suffixes.begin(),syntax.suffixes.end(),
        [](const auto& suffix){return suffix.kind==K::punc_lbracket;});
    if (indexed) {
        if (syntax.mutable_pointer_components || syntax.const_pointer_components)
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,span,
                "explicit pointer component qualification in indexed declarators is not supported"});
        if (syntax.reference_kind==K::punc_dollar) resolved.reference_access=3;
        else if (syntax.reference_kind==K::punc_ampersand) resolved.reference_access=base_mut?2:1;
        else if (syntax.qualifier!=K::none && resolved.pointer_depth) {
            if (resolved.pointer_depth>64)
                return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,span,"qualified pointer depth exceeds representation"});
            resolved.set_mutable_pointee(base_mut);
        }
        return resolved;
    }
    if (resolved.pointer_depth<syntax.pointer_depth)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError,span,"invalid pointer component depth"});
    if (resolved.pointer_depth>64) {
        if (syntax.qualifier!=K::none || syntax.mutable_pointer_components || syntax.const_pointer_components)
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,span,"qualified pointer depth exceeds representation"});
        if (syntax.reference_kind==K::punc_dollar) resolved.reference_access=3;
        else if (syntax.reference_kind==K::punc_ampersand) resolved.reference_access=1;
        return resolved;
    }
    const auto base_depth=resolved.pointer_depth-syntax.pointer_depth;
    // A final pointer component is a value/binding, not a pointee
    // capability. Explicit mut is the ordinary writable binding; const
    // binding syntax is a separate design, so reject rather than ignore.
    if (syntax.reference_kind==K::none &&
        (syntax.const_pointer_components & (u64{1}<<(syntax.pointer_depth-1))))
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature,span,
            "const on the outer pointer binding is not supported"});
    for (u32 i=0;i<syntax.pointer_depth;++i) {
        const bool mut=i==0?base_mut:bool(syntax.mutable_pointer_components & (u64{1}<<(i-1)));
        if (i+1==syntax.pointer_depth && syntax.reference_kind!=K::none) {
            resolved.reference_access=syntax.reference_kind==K::punc_dollar?3:(mut?2:1);
            continue;
        }
        const auto bit=u64{1}<<(base_depth+i);
        if (mut) resolved.mutable_pointers|=bit;
        else resolved.mutable_pointers&=~bit;
    }
    return resolved;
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
    return qualify_type_components(*resolved,*syntax,*mut,span);
}

usize ast_lowerer::expanded_parameter_count(const frontend::ast::ParameterList& list, TypeSubstitution substitution) const {
    const frontend::ast::TypeSyntax* syntax = nullptr;
    for (auto type : list.types)
        if (const auto* part = type_syntax(type); part && part->pack_expansion) { syntax = part; break; }
    if (!syntax) return list.types.size();
    for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i)
        if (substitution.parameters[i].name == syntax->name && substitution.arguments[i].kind == TemplateArgument::Kind::Pack)
            return list.types.size() - 1 + substitution.arguments[i].elements.size();
    return list.types.size();
}

core::Result<Type> ast_lowerer::resolve_parameter_at(const frontend::ast::ParameterList& list,
    usize index, TypeSubstitution substitution, SourceSpan span) {
    if (list.types.empty())
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "parameter index is out of range"});
    usize last = 0;
    const frontend::ast::TypeSyntax* syntax = nullptr;
    for (; last < list.types.size(); ++last)
        if (const auto* part = type_syntax(list.types[last]); part && part->pack_expansion) { syntax = part; break; }
    const auto count = expanded_parameter_count(list, substitution);
    if (index >= count)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "parameter index is out of range"});
    const usize elements = syntax ? count - (list.types.size() - 1) : 0;
    if (!syntax || index < last || index >= last + elements) {
        const auto ordinary = syntax && index >= last ? index - elements + 1 : index;
        return resolve_type(list.types[ordinary], substitution, span);
    }
    using K = frontend::Token::Kind;
    if (syntax->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter && !syntax->member_type && syntax->qualifier != K::kw_auto) {
        for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i) {
            const auto& argument = substitution.arguments[i];
            if (substitution.parameters[i].name != syntax->name || argument.kind != TemplateArgument::Kind::Pack ||
                index - last >= argument.elements.size()) continue;
            auto resolved = materialize_type(argument.elements[index - last].type, span);
            if (!resolved) return resolved;
            resolved->pointer_depth += syntax->pointer_depth;
            return qualify_type_components(*resolved,*syntax,syntax->qualifier==K::kw_mut,span);
        }
    }
    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "invalid function parameter pack"});
}

Type ast_lowerer::initializer_list_element(Type type) const {
    if (type.pointer_depth || type.reference_access) return {};
    const auto* definition = program.find(type.class_type);
    return definition ? definition->initializer_list_element : Type{};
}

core::Result<Type> ast_lowerer::initializer_list_type(Type element, SourceSpan span) {
    const auto* element_definition = program.find(element.class_type);
    if (!element_definition || element.reference_access || is_void_type(element) ||
        (element_definition->function_signature && !element.pointer_depth) ||
        element.pointer_depth == std::numeric_limits<u32>::max())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "initializer_list requires an object element type"});
    for (const auto& definition : program.classes)
        if (definition.initializer_list_element.class_type && definition.initializer_list_element == element)
            return Type{definition.id, 0};

    ClassDefinition definition{};
    definition.id = Class::ID{static_cast<u32>(program.classes.size() + 1)};
    definition.name = sources.identifier_table().intern("initializer_list");
    definition.span = span;
    definition.initializer_list_element = element;
    auto data = element;
    ++data.pointer_depth;
    data.set_mutable_pointee(false);
    // Internal fields deliberately have no source-level member names. Only
    // the read-only accessor operations are exposed.
    definition.fields.push_back({{}, data, span, false, true});
    definition.fields.push_back({{}, builtin_type(frontend::Token::Kind::kw_usize), span, false, true});
    definition.layout_complete = true;
    const auto id = definition.id;
    program.classes.push_back(std::move(definition));
    return Type{id, 0};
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
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::ValueLiteral &&
            (syntax.builtin == frontend::Token::Kind::string_literal || syntax.builtin == frontend::Token::Kind::kw_nullptr || syntax.builtin == frontend::Token::Kind::kw_true || syntax.builtin == frontend::Token::Kind::kw_false))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "value template argument is not a type"});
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
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::InitializerList) {
            if (syntax.template_arguments.size() != 1)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span,
                    "initializer_list requires exactly one element type"});
            auto element = resolve_type(syntax.template_arguments.front(), substitution, use_span);
            if (!element) return element;
            auto list = initializer_list_type(*element, use_span);
            if (!list) return list;
            list->pointer_depth += syntax.pointer_depth;
            return *list;
        }
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::Transport) {
            std::vector<Type> parts;
            for (auto part : syntax.template_arguments) {
                auto resolved = resolve_type(part, substitution, use_span);
                if (!resolved) return resolved;
                if (!parts.empty()) {
                    if (is_void_type(*resolved) || resolved->reference_access ||
                        std::find(parts.begin() + 1, parts.end(), *resolved) != parts.end())
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, use_span, "invalid or duplicate function failure type"});
                }
                parts.push_back(*resolved);
            }
            auto name = sources.identifier_table().intern("$failure." + std::to_string(program.classes.size()));
            return Type {program.register_result_type(std::move(parts), name, true), syntax.pointer_depth};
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
        if (syntax.kind == frontend::ast::TypeSyntax::Kind::TemplateParameter && !syntax.member_type) {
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

        if (syntax.member_type) {
            // Resolve the class-template-id by ordinary lexical rules first.
            // Its selected definition alone supplies the member alias.
            auto owner_syntax = syntax;
            owner_syntax.member_type = {};
            owner_syntax.pointer_depth = 0;
            owner_syntax.reference_kind = K::none;
            owner_syntax.qualifier = K::none;
            owner_syntax.mutable_pointer_components=0;
            owner_syntax.const_pointer_components=0;
            owner_syntax.suffixes.clear();
            auto owner_id = context.types.add_dependent({context.type_syntax.add(std::move(owner_syntax))});
            const bool dependent_owner = type_syntax_depends_on_parameters(owner_id, substitution);
            auto owner = resolve_type(owner_id, substitution, use_span);
            if (!owner) return owner;
            const auto* definition = program.find(owner->class_type);
            if (!definition || owner->pointer_depth || !definition->declaration.index)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "member type requires a class owner"});
            const auto cls = frontend::ast::decl::Class::ID{static_cast<u32>(definition->declaration.index.index() + 1)};
            const auto name = sources.identifier_table().intern(std::string(sources.identifier_table().find(definition->name)) +
                "::" + std::string(sources.identifier_table().find(syntax.member_type)));
            for (const auto& alias : context.type_aliases) {
                if (alias.enclosing_class != cls || alias.name != name || !selected_member_alias_visible(alias, *definition, use_span, dependent_owner)) continue;
                const auto& params = context.template_parameter_lists.at(alias.template_parameters.index()).parameters;
                const auto arguments = definition->template_arguments;
                if (params.size() != alias.enclosing_parameter_count || params.size() != arguments.size()) continue;
                TypeSubstitution owner_substitution{arguments, params, cls};
                auto result = resolve_type(alias.target, owner_substitution, alias.span);
                if (!result) return result;
                if (!alias.alternatives.empty()) {
                    std::vector<Type> parts{*result};
                    for (auto part : alias.alternatives) {
                        auto resolved = resolve_type(part, owner_substitution, alias.span);
                        if (!resolved) return resolved;
                        parts.push_back(*resolved);
                    }
                    const auto name = sources.identifier_table().intern("$result." + std::to_string(program.classes.size()));
                    result = Type{program.register_result_type(std::move(parts), name), 0};
                }
                result->pointer_depth += syntax.pointer_depth;
                return result;
            }
            auto nested = resolve_member_class(*owner, syntax.member_type, use_span, !syntax.pointer_depth, dependent_owner);
            if (!nested) return std::unexpected(nested.error());
            if (*nested) {
                (**nested).pointer_depth += syntax.pointer_depth;
                return **nested;
            }
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "required member type is not visible"});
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
                    if (alias_visible) { name = candidate; break; }
                    auto visible_class = lookup_class(candidate, use_span, false);
                    if (visible_class) { name = candidate; break; }
                    if (visible_class.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))
                        return std::unexpected(visible_class.error());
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
                            if (parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                                auto expected = resolve_type(parameter.value_type, {bindings, alias_parameters}, alias_match->span);
                                if (!expected) return expected;
                                auto arg = resolve_value_argument(syntax.template_arguments[j], *expected, substitution, use_span);
                                if (!arg) return std::unexpected(arg.error());
                                pack.elements.push_back(std::move(*arg));
                            } else {
                                auto arg = resolve_type(syntax.template_arguments[j], substitution, use_span);
                                if (!arg) return arg;
                                pack.elements.push_back({.kind = TemplateArgument::Kind::Type, .type = canonical_type(*arg)});
                            }
                        }
                        bindings.push_back(std::move(pack));
                    } else if (parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                        if (argument_index >= syntax.template_arguments.size()) {
                            auto argument = resolve_template_default(parameter, {bindings, alias_parameters});
                            if (!argument) return std::unexpected(argument.error());
                            bindings.push_back(std::move(*argument));
                            continue;
                        }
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
            if (!selected && selected.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))
                return std::unexpected(selected.error());
            if (syntax.template_arguments.empty()) {
                const std::string spelling(sources.identifier_table().find(name));
                const auto separator = spelling.rfind("::");
                if (separator != std::string::npos) {
                    const auto qualifier = sources.identifier_table().intern(spelling.substr(0, separator));
                    const bool alias_scope = std::any_of(context.type_aliases.begin(), context.type_aliases.end(), [&](const auto& alias) {
                        return alias.name == qualifier && alias_is_visible(alias, use_span);
                    });
                    // Preserve native qualified lookup for directly declared
                    // nested classes and namespace members. Alias qualifiers
                    // and alternate names require semantic owner matching.
                    if (alias_scope || (!selected && lookup_class(qualifier, use_span, false))) {
                        frontend::ast::TypeSyntax qualifier_syntax{};
                        qualifier_syntax.kind = frontend::ast::TypeSyntax::Kind::Named;
                        qualifier_syntax.name = qualifier;
                        qualifier_syntax.span = syntax.span;
                        const auto owner_id = context.types.add_dependent({context.type_syntax.add(std::move(qualifier_syntax))});
                        auto owner = resolve_type(owner_id, substitution, use_span);
                        if (owner) {
                            auto member = resolve_member_class(*owner,
                                sources.identifier_table().intern(spelling.substr(separator + 2)), use_span, !syntax.pointer_depth);
                            if (!member) return std::unexpected(member.error());
                            if (*member) {
                                (**member).pointer_depth += syntax.pointer_depth;
                                return **member;
                            }
                        }
                    }
                }
            }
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
                        const auto* expanded = type_syntax(syntax.template_arguments[element]);
                        if (expanded && expanded->pack_expansion) {
                            std::vector<usize> packs;
                            const auto add_pack = [&](IdentifierTable::Symbol name) {
                                for (usize p = 0; p < substitution.parameters.size() && p < substitution.arguments.size(); ++p)
                                    if (substitution.parameters[p].name == name && substitution.arguments[p].kind == TemplateArgument::Kind::Pack &&
                                        std::find(packs.begin(), packs.end(), p) == packs.end()) packs.push_back(p);
                            };
                            const auto collect_value = [&](auto&& self, frontend::ast::Expression::ID id) -> void {
                                using namespace frontend::ast;
                                if (id.kind == context.expressions.kind<expr::Reference>())
                                    add_pack(context.expressions.get<expr::Reference>(id).name);
                                else if (id.kind == context.expressions.kind<expr::Unary>())
                                    self(self, context.expressions.get<expr::Unary>(id).operand);
                                else if (id.kind == context.expressions.kind<expr::Binary>()) {
                                    const auto b = context.expressions.get<expr::Binary>(id);
                                    self(self, b.left); self(self, b.right);
                                }
                            };
                            const auto collect = [&](auto&& self, frontend::ast::Type::ID id) -> void {
                                const auto* part = type_syntax(id);
                                if (!part) return;
                                add_pack(part->name);
                                if (part->value_pattern.kind) collect_value(collect_value, part->value_pattern);
                                for (auto nested : part->template_arguments) self(self, nested);
                            };
                            collect(collect, syntax.template_arguments[element]);
                            if (packs.empty()) return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "expansion requires a matching parameter pack"});
                            const auto count = substitution.arguments[packs.front()].elements.size();
                            for (auto p : packs)
                                if (substitution.arguments[p].elements.size() != count)
                                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "pack expansion lengths disagree"});
                            auto pattern = *expanded;
                            pattern.pack_expansion = false;
                            const auto pattern_id = context.type_syntax.add(std::move(pattern));
                            const auto element_type = context.types.add_dependent({pattern_id});
                            auto bindings = std::vector<TemplateArgument>(substitution.arguments.begin(), substitution.arguments.end());
                            for (usize n = 0; n < count; ++n) {
                                for (auto p : packs) bindings[p] = substitution.arguments[p].elements[n];
                                TypeSubstitution individual{bindings, substitution.parameters, substitution.owner_class, substitution.mutabilities};
                                if (class_parameters[index].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                                    auto expected = resolve_type(class_parameters[index].value_type, {key.template_arguments, class_parameters}, use_span);
                                    if (!expected) return std::unexpected(expected.error());
                                    auto value = resolve_value_argument(element_type, *expected, individual, use_span);
                                    if (!value) return std::unexpected(value.error());
                                    pack.elements.push_back(std::move(*value));
                                } else {
                                    auto type = resolve_type(element_type, individual, use_span);
                                    if (!type) return std::unexpected(type.error());
                                    pack.elements.push_back(TemplateArgument{.type = canonical_type(*type)});
                                }
                            }
                        } else if (class_parameters[index].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                            auto expected = resolve_type(class_parameters[index].value_type, {key.template_arguments, class_parameters}, use_span);
                            if (!expected) return std::unexpected(expected.error());
                            auto argument = resolve_value_argument(syntax.template_arguments[element], *expected, substitution, use_span);
                            if (!argument) return std::unexpected(argument.error());
                            pack.elements.push_back(std::move(*argument));
                        } else {
                            auto argument = resolve_type(syntax.template_arguments[element], substitution, use_span);
                            if (!argument) return std::unexpected(argument.error());
                            pack.elements.push_back(TemplateArgument{.kind = TemplateArgument::Kind::Type, .type = canonical_type(*argument)});
                        }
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
                    auto argument = resolve_template_default(class_parameters[index],
                        TypeSubstitution{key.template_arguments, class_parameters});
                    if (!argument) return std::unexpected(argument.error());
                    key.template_arguments.push_back(std::move(*argument));
                } else {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span,
                                                       "missing template argument for this class"});
                }
            }
            const bool dependent = (current_specialization && !current_class_arguments.empty()) ||
                std::any_of(syntax.template_arguments.begin(), syntax.template_arguments.end(), [&](auto argument) {
                    return type_syntax_depends_on_parameters(argument, substitution);
                });
            auto selection = select_class_specialization(declaration_id, key.template_arguments, use_span, dependent);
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

core::Result<TemplateArgument> ast_lowerer::resolve_template_default(const frontend::ast::TemplateParameterList::Parameter& parameter,
    TypeSubstitution substitution) {
    using P = frontend::ast::TemplateParameterList::Parameter;
    if (!parameter.default_type)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, parameter.span, "missing template argument"});
    // Defaults can reference prior bindings, not the current/later parameters
    // even when deduction already populated a later argument slot.
    for (usize index = 0; index < substitution.parameters.size(); ++index) {
        const auto& declared = substitution.parameters[index];
        if (declared.name == parameter.name && declared.span.file == parameter.span.file &&
            declared.span.offset == parameter.span.offset && declared.span.length == parameter.span.length) {
            substitution.arguments = substitution.arguments.first(std::min(index, substitution.arguments.size()));
            substitution.parameters = substitution.parameters.first(index);
            break;
        }
    }
    if (parameter.kind == P::Kind::Value) {
        auto expected = resolve_type(parameter.value_type, substitution, parameter.span);
        if (!expected) return std::unexpected(expected.error());
        return resolve_value_argument(parameter.default_type, *expected, substitution, parameter.span, true);
    }
    auto type = resolve_type(parameter.default_type, substitution, parameter.span);
    if (!type) return std::unexpected(type.error());
    return TemplateArgument{.type = canonical_type(*type)};
}

core::Result<TemplateArgument> ast_lowerer::resolve_value_argument(frontend::ast::Type::ID id,
    Type expected, TypeSubstitution substitution, SourceSpan span) {
    return resolve_value_argument(id, expected, substitution, span, false);
}

core::Result<TemplateArgument> ast_lowerer::resolve_value_argument(frontend::ast::Type::ID id,
    Type expected, TypeSubstitution substitution, SourceSpan span, bool default_argument) {
    using S = frontend::ast::TypeSyntax;
    using K = frontend::Token::Kind;
    const auto* raw = type_syntax(id);
    // Resolving a selected operator may materialize new type syntax and grow
    // its storage; do not retain a pointer into that storage across evaluation.
    const auto owned = raw ? std::optional<S>{*raw} : std::nullopt;
    const auto* syntax = owned ? &*owned : nullptr;
    const auto error = [&](std::string message) -> core::Result<TemplateArgument> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, std::move(message)});
    };
    const auto* expected_class = program.find(expected.class_type);
    const bool enumeration = expected_class && expected_class->scoped_enum && !expected_class->unscoped_enum && !expected.pointer_depth && !expected.reference_access;
    const bool pointer = expected.pointer_depth == 1 && !expected.reference_access && !expected.mutable_pointee() &&
        builtin_kind(expected) == K::kw_char;
    const bool boolean = !expected.pointer_depth && !expected.reference_access && builtin_kind(expected) == K::kw_bool;
    if (!syntax || (!is_integer_type(expected) && !enumeration && !pointer && !boolean) || expected.reference_access)
        return error("expected an integral, Boolean, enumeration or readonly char pointer compile-time template argument");
    const auto encode = [&](const EvaluatedConstant& constant) -> core::Result<TemplateArgument> {
        if (constant.type != expected) return error("value template argument has the wrong type");
        if (pointer) {
            if (!constant.pointer) return error("expected a symbolic readonly string pointer constant");
            auto canonical = *constant.pointer;
            // Value-parameter identity is content-based, not address-based.
            canonical.source_file = {}; canonical.source_offset = 0;
            return TemplateArgument{.kind = TemplateArgument::Kind::Value, .type = canonical_type(expected), .pointer = std::move(canonical)};
        }
        if (constant.pointer) return error("pointer constant cannot initialize an integral template parameter");
        if (boolean) {
            if (constant.integer != "0" && constant.integer != "1") return error("invalid Boolean template value");
            return TemplateArgument{.kind = TemplateArgument::Kind::Value, .type = canonical_type(expected),
                .value = {static_cast<u08>(constant.integer == "1")}};
        }
        auto size = size_of_type(expected, span);
        if (!size) return std::unexpected(size.error());
        llvm::APInt value;
        llvm::StringRef digits(constant.integer);
        const bool negative = digits.consume_front("-");
        if (digits.getAsInteger(10, value)) return error("invalid constant template argument");
        value = value.zextOrTrunc(static_cast<unsigned>(*size * 8));
        if (negative) value = -value;
        TemplateArgument result{.kind = TemplateArgument::Kind::Value, .type = canonical_type(expected)};
        for (usize index = 0; index < *size; ++index)
            result.value.push_back(static_cast<u08>((value.getBitWidth() == 8 ? value : value.lshr(static_cast<unsigned>(index * 8)).trunc(8)).getZExtValue()));
        return result;
    };
    const auto decode = [&](const TemplateArgument& argument) -> EvaluatedConstant {
        const auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(expected));
        llvm::APInt value(bits, 0);
        for (usize byte = 0; byte < argument.value.size(); ++byte)
            value |= llvm::APInt(bits, argument.value[byte]).shl(static_cast<unsigned>(byte * 8));
        llvm::SmallString<48> digits;
        value.toString(digits, 10, signed_type);
        return {expected, digits.str().str()};
    };
    if (syntax->kind == S::Kind::ValueLiteral && (syntax->builtin == K::kw_true || syntax->builtin == K::kw_false)) {
        if (!boolean) return error("Boolean literal requires a Boolean value parameter");
        return encode({expected, syntax->builtin == K::kw_true ? "1" : "0"});
    }
    if (syntax->kind == S::Kind::ValueLiteral && (syntax->builtin == K::string_literal || syntax->builtin == K::kw_nullptr)) {
        if (!pointer) return error("string or null pointer literal requires a readonly char pointer value parameter");
        if (syntax->builtin == K::kw_nullptr) return encode({expected, {}, PointerConstant{.null = true}});
        auto decoded = frontend::decode_narrow_string(sources.identifier_table().find(syntax->name));
        if (!decoded) return error("expected a valid narrow string literal");
        return encode({expected, {}, PointerConstant{.code_units = std::move(*decoded)}});
    }
    if (syntax->kind == S::Kind::Union) {
        if (pointer || boolean) return error("bitwise operation on pointer or Boolean template argument is prohibited");
        std::optional<TemplateArgument> result;
        for (auto part : syntax->template_arguments) {
            auto value = resolve_value_argument(part, expected, substitution, span);
            if (!value) return std::unexpected(value.error());
            if (!result) result = *value;
            else if (enumeration) {
                const EvaluatedConstant operands[] = {decode(*result), decode(*value)};
                const auto enclosing = sources.identifier_table().intern(syntax->value_lookup_scope + "$argument");
                auto combined = evaluate_constant_operator(K::punc_pipe, operands, enclosing, syntax->span);
                if (!combined) return std::unexpected(combined.error());
                auto encoded = encode(*combined);
                if (!encoded) return encoded;
                result = *encoded;
            } else for (usize byte = 0; byte < result->value.size(); ++byte)
                result->value[byte] |= value->value[byte];
        }
        if (!result) return error("empty bitwise template argument");
        return *result;
    }
    if (syntax->kind == S::Kind::Named && syntax->name && !syntax->pointer_depth && syntax->reference_kind == K::none && syntax->template_arguments.empty()) {
        const auto enclosing = sources.identifier_table().intern(syntax->value_lookup_scope + "$argument");
        auto found = lookup_constant(syntax->value_name ? syntax->value_name : syntax->name, enclosing, syntax->span);
        if (!found) return std::unexpected(found.error());
        if (!*found) {
            auto enumerator = lookup_enum_constant(syntax->value_name ? syntax->value_name : syntax->name, enclosing, syntax->span);
            if (!enumerator) return std::unexpected(enumerator.error());
            if (*enumerator) return encode(**enumerator);
            return error("expected a compile-time constant template argument");
        }
        auto constant = evaluate_constant(**found);
        if (!constant) return std::unexpected(constant.error());
        return encode(*constant);
    }
    if (syntax->kind == S::Kind::ValueParameter) {
        for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i)
            if (substitution.parameters[i].name == syntax->name) {
                const auto& value = substitution.arguments[i];
                if (value.kind == TemplateArgument::Kind::Value && value.type == canonical_type(expected)) return value;
                return error("value template argument has the wrong type");
            }
        return error("unbound value template parameter");
    }
    if (syntax->kind == S::Kind::ValuePattern && (enumeration || pointer || boolean || default_argument)) {
        auto constant = evaluate_constant_expression(syntax->value_pattern, expected,
            sources.identifier_table().intern(syntax->value_lookup_scope + "$argument"), substitution, span);
        if (!constant) return std::unexpected(constant.error());
        return encode(*constant);
    }
    if (syntax->kind == S::Kind::ValuePattern) {
        using namespace frontend::ast;
        const auto evaluate = [&](auto&& self, Expression::ID id) -> frontend::NumericLiteral {
            if (id.kind == context.expressions.kind<expr::Integer>())
                return frontend::NumericLiteral::parse(std::string(sources.identifier_table().find(context.expressions.get<expr::Integer>(id).digits)));
            if (id.kind == context.expressions.kind<expr::Reference>()) {
                const auto name = context.expressions.get<expr::Reference>(id).name;
                for (usize i = 0; i < substitution.parameters.size() && i < substitution.arguments.size(); ++i) {
                    const auto& value = substitution.arguments[i];
                    if (substitution.parameters[i].name != name || value.kind != TemplateArgument::Kind::Value) continue;
                    auto type = materialize_type(value.type, span);
                    if (!type) throw std::invalid_argument("invalid value parameter type");
                    const auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(*type));
                    if (!bits) throw std::invalid_argument("value pattern requires an integral parameter");
                    llvm::APInt number(bits, 0);
                    for (usize n = 0; n < value.value.size(); ++n)
                        number = number | llvm::APInt(bits, value.value[n]).shl(static_cast<unsigned>(n * 8));
                    return frontend::NumericLiteral::integer(bits + 1, signed_type ? number.sext(bits + 1) : number.zext(bits + 1));
                }
                throw std::invalid_argument("unbound value parameter");
            }
            if (id.kind == context.expressions.kind<expr::Unary>()) {
                const auto u = context.expressions.get<expr::Unary>(id);
                return self(self, u.operand).unary(u.operation);
            }
            if (id.kind == context.expressions.kind<expr::Binary>()) {
                const auto b = context.expressions.get<expr::Binary>(id);
                return self(self, b.left).binary(b.operation, self(self, b.right));
            }
            throw std::invalid_argument("value pattern is not an integral constant expression");
        };
        try {
            const auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(expected));
            auto number = evaluate(evaluate, syntax->value_pattern);
            number.converted_integer(bits, signed_type);
            auto value = number.integral();
            if (number.width < bits) value = value.sext(bits);
            else if (number.width > bits) value = value.trunc(bits);
            TemplateArgument result{.kind = TemplateArgument::Kind::Value, .type = canonical_type(expected)};
            for (unsigned n = 0; n < bits; n += 8)
                result.value.push_back(static_cast<u08>((bits == 8 ? value : value.ashr(n).trunc(8)).getZExtValue()));
            return result;
        } catch (const std::exception& exception) { return error(exception.what()); }
    }
    if (syntax->kind != S::Kind::ValueLiteral) return error("expected a compile-time value");
    if (boolean) return error("Boolean value parameters require a Boolean template argument");
    if (enumeration) return error("enum value parameters require a value of the same enumeration type");
    if (pointer) return error("pointer value parameters require a readonly char pointer constant");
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
    frontend::ast::decl::Class::ID primary, const std::vector<TemplateArgument>& arguments, SourceSpan span, bool dependent) {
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
    // Class constraints are evaluated at their declaration site but substituted
    // arguments retain the context where this actual class-id was formed.
    auto formation = formation_context(span);
    // A dependent class-id can be formed while resolving a selected member's
    // signature, before its function worklist request establishes a formation
    // guard. Retain the actual use context before constraint evaluation changes
    // the lexical lookup environment.
    const auto use = usage_lookup(span);
    if (dependent && use.file && std::none_of(formation.begin(), formation.end(), [&](SourceSpan point) {
            return point.file == use.file && point.offset == use.offset;
        })) formation.push_back(use);
    FormationContextGuard formation_guard(dependent_formation_context, formation);
    LookupGuard lookup_guard(instantiation_lookup, use);
    DependentArgumentsGuard dependent_guard(active_dependent_arguments, arguments);
    auto primary_constraints = unsatisfied_requirements(base.constraint, {arguments, primary_parameters, primary});
    if (!primary_constraints) return std::unexpected(primary_constraints.error());
    if (!primary_constraints->empty()) {
        auto error = core::Error{core::ErrorCode::SemanticError, span, "primary class constraint is not satisfied"};
        for (const auto& label : *primary_constraints) error.add_label(label.span, label.message);
        return std::unexpected(std::move(error));
    }

    // Keep declaration patterns symbolic for ordering. Canonical packs are
    // flattened only within their argument list; each selected declaration
    // receives one canonical binding per template parameter, including packs.
    struct Pattern {
        std::optional<usize> variable;
        bool pack_variable{};
        // A finite expansion of a symbolic pack has distinct, indexed elements.
        std::optional<usize> pack_index;
        bool expansion{};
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
                const auto* selection = selected_class(decl.id, cls->template_arguments);
                if (selection || !cls->template_arguments.empty()) {
                    result.family = selection ? selection->primary : canonical_classes[decl.id.index()];
                    const auto& children = selection ? selection->arguments : cls->template_arguments;
                    for (const auto& child : children) {
                        if (child.kind == TemplateArgument::Kind::Pack) {
                            for (const auto& element : child.elements) result.children.push_back(self(self, element));
                        } else result.children.push_back(self(self, child));
                    }
                }
            }
        }
        return result;
    };
    std::vector<Pattern> actual;
    for (const auto& argument : arguments) {
        if (argument.kind == TemplateArgument::Kind::Pack) {
            for (const auto& element : argument.elements) actual.push_back(actual_pattern(actual_pattern, element));
        } else actual.push_back(actual_pattern(actual_pattern, argument));
    }
    const auto same_pattern = [&](auto&& self, const Pattern& a, const Pattern& b) -> bool {
        if (a.variable != b.variable || a.pack_variable != b.pack_variable || a.pack_index != b.pack_index || a.expansion != b.expansion ||
            a.pointers != b.pointers || a.family != b.family ||
            a.concrete.kind != b.concrete.kind || a.children.size() != b.children.size()) return false;
        if (!a.variable && !a.family && a.concrete != b.concrete) return false;
        for (usize i = 0; i < a.children.size(); ++i)
            if (!self(self, a.children[i], b.children[i])) return false;
        return true;
    };
    struct Binding {
        std::optional<Pattern> scalar;
        std::optional<std::vector<Pattern>> pack;
    };
    // A trailing symbolic expansion represents arbitrarily many independent
    // elements. An accepting list cannot require a longer fixed prefix, and
    // must accept the expansion itself. Track its symbolic tail in pack
    // bindings, so repeated pack occurrences must agree in length and content.
    const auto accepts = [&](const std::vector<Pattern>& accepting, const std::vector<Pattern>& supplied,
                             const std::vector<P>& parameters) -> std::optional<std::vector<Binding>> {
        std::vector<Binding> bound(parameters.size());
        std::vector<std::optional<Pattern>*> active(parameters.size(), nullptr);
        const auto collect = [&](auto&& self, const Pattern& pattern, std::vector<usize>& packs) -> void {
            if (pattern.variable && pattern.pack_variable &&
                std::find(packs.begin(), packs.end(), *pattern.variable) == packs.end()) packs.push_back(*pattern.variable);
            for (const auto& child : pattern.children) if (!child.expansion) self(self, child, packs);
        };
        std::function<bool(const Pattern&, const Pattern&, bool)> match;
        std::function<bool(const std::vector<Pattern>&, const std::vector<Pattern>&, bool)> match_list;
        match = [&](const Pattern& pattern, const Pattern& argument, bool symbolic_element) -> bool {
            if (pattern.concrete.kind != argument.concrete.kind || pattern.pointers > argument.pointers) return false;
            if (pattern.variable) {
                Pattern value = argument;
                value.pointers -= pattern.pointers;
                value.concrete.type.pointer_depth = value.pointers;
                value.expansion = false;
                const auto n = *pattern.variable;
                auto* slot = pattern.pack_variable ? active[n] : &bound[n].scalar;
                if (!slot) return false;
                // A scalar repeated in an expansion cannot stand for an
                // arbitrary element of a supplied symbolic pack.
                if (!pattern.pack_variable && symbolic_element) {
                    std::vector<usize> packs;
                    collect(collect, argument, packs);
                    if (!packs.empty()) return false;
                }
                if (*slot) return same_pattern(same_pattern, **slot, value);
                *slot = std::move(value);
                return true;
            }
            if (argument.variable || pattern.pointers != argument.pointers || pattern.family != argument.family) return false;
            if (!pattern.family) return pattern.concrete == argument.concrete;
            return match_list(pattern.children, argument.children, symbolic_element);
        };
        match_list = [&](const std::vector<Pattern>& patterns, const std::vector<Pattern>& values, bool symbolic_element) -> bool {
            const bool expand = !patterns.empty() && patterns.back().expansion;
            const bool supplied_expand = !values.empty() && values.back().expansion;
            const usize prefix = patterns.size() - expand;
            const usize supplied_prefix = values.size() - supplied_expand;
            if (prefix > supplied_prefix || (!expand && (supplied_expand || prefix != supplied_prefix))) return false;
            for (usize i = 0; i < prefix; ++i)
                if (!match(patterns[i], values[i], symbolic_element)) return false;
            if (!expand) return true;
            std::vector<usize> packs;
            collect(collect, patterns.back(), packs);
            if (packs.empty()) return false;
            std::vector<std::vector<Pattern>> elements(packs.size());
            for (usize i = prefix; i < values.size(); ++i) {
                std::vector<std::optional<Pattern>> element(packs.size());
                std::vector<std::optional<Pattern>*> previous;
                for (usize n = 0; n < packs.size(); ++n) {
                    previous.push_back(active[packs[n]]);
                    active[packs[n]] = &element[n];
                }
                const bool matched = match(patterns.back(), values[i], symbolic_element || values[i].expansion);
                for (usize n = 0; n < packs.size(); ++n) active[packs[n]] = previous[n];
                if (!matched) return false;
                for (usize n = 0; n < packs.size(); ++n) {
                    if (!element[n]) return false;
                    element[n]->expansion = values[i].expansion;
                    elements[n].push_back(std::move(*element[n]));
                }
            }
            for (usize n = 0; n < packs.size(); ++n) {
                auto& slot = bound[packs[n]].pack;
                if (slot) {
                    if (slot->size() != elements[n].size()) return false;
                    for (usize i = 0; i < slot->size(); ++i)
                        if (!same_pattern(same_pattern, (*slot)[i], elements[n][i])) return false;
                } else slot = std::move(elements[n]);
            }
            return true;
        };
        if (!match_list(accepting, supplied, false)) return std::nullopt;
        for (usize n = 0; n < parameters.size(); ++n)
            if (parameters[n].pack ? !bound[n].pack : !bound[n].scalar) return std::nullopt;
        return bound;
    };

    // In a fixed-arity primary, a trailing expansion has a statically
    // determined length. Use distinct symbolic elements at those positions
    // instead of comparing it as an unbounded sequence. Apply the same rule
    // recursively to nested class-template patterns.
    const auto indexed = [&](auto&& self, Pattern& pattern, usize index) -> void {
        if (pattern.pack_variable) pattern.pack_index = index;
        for (auto& child : pattern.children) if (!child.expansion) self(self, child, index);
    };
    const auto symbolic_arguments = [&](auto&& self, std::vector<Pattern> patterns, C::ID family) -> std::vector<Pattern> {
        const auto& parameters = context.template_parameter_lists.at(declarations[family.index()].template_parameters.index()).parameters;
        if (!patterns.empty() && patterns.back().expansion && !parameters.empty() && !parameters.back().pack) {
            auto tail = std::move(patterns.back());
            patterns.pop_back();
            const usize remaining = parameters.size() - patterns.size();
            tail.expansion = false;
            for (usize i = 0; i < remaining; ++i) {
                auto element = tail;
                indexed(indexed, element, i);
                patterns.push_back(std::move(element));
            }
        }
        for (auto& pattern : patterns)
            if (pattern.family) pattern.children = self(self, std::move(pattern.children), pattern.family);
        return patterns;
    };

    struct Candidate {
        C::ID id;
        std::vector<Pattern> patterns;
        std::vector<TemplateArgument> bindings;
        bool formation_selected{};
    };
    std::vector<Candidate> candidates;
    for (const auto& spec : declarations) {
        if (!spec.specialization || spec.name != base.name) continue;
        const frontend::ast::Declaration::ID declaration{kind,
            frontend::ast::Declaration::Index{static_cast<u32>(spec.id.index() + 1)}, spec.span};
        const bool lexical_visibility = declaration_is_visible(declaration, span.file, span.offset) &&
            (spec.span.file != span.file || spec.span.offset <= span.offset);
        if (!lexical_visibility && !(dependent && specialization_visible_at_formation(declaration))) continue;
        const auto family = lookup_class(spec.name, spec.span, false);
        if (!family || *family != primary) continue;
        const auto& params = context.template_parameter_lists.at(spec.template_parameters.index()).parameters;
        const auto pattern_of = [&](auto&& self, frontend::ast::Type::ID id, const Pattern* example, const P& expected)
                -> core::Result<std::optional<Pattern>> {
            const auto* stored = type_syntax(id);
            const auto owned = stored ? std::optional<frontend::ast::TypeSyntax>(*stored) : std::nullopt;
            const auto* syntax = owned ? &*owned : nullptr;
            const bool expansion = syntax && syntax->pack_expansion;
            if (syntax && (syntax->kind == S::Kind::TemplateParameter || syntax->kind == S::Kind::ValueParameter)) {
                for (usize n = 0; n < params.size(); ++n) {
                    if (params[n].name != syntax->name) continue;
                    Pattern result;
                    result.variable = n;
                    result.pack_variable = params[n].pack;
                    result.expansion = expansion;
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
            if (expected.kind == P::Kind::Value) {
                if (!syntax || syntax->kind != S::Kind::ValueLiteral) return std::optional<Pattern>{};
                auto expected_type = example ? materialize_type(example->concrete.type, spec.span) : resolve_type(expected.value_type, {}, spec.span);
                if (!expected_type) return std::unexpected(expected_type.error());
                auto value = resolve_value_argument(id, *expected_type, {}, spec.span);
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
                if (example && example->family != *family) return std::optional<Pattern>{};
                Pattern result;
                result.family = *family;
                result.pointers = syntax->pointer_depth;
                result.expansion = expansion;
                const auto& family_params = context.template_parameter_lists.at(declarations[family->index()].template_parameters.index()).parameters;
                if (family_params.empty()) return std::optional<Pattern>{};
                const usize count = syntax->template_arguments.size();
                const auto* last = type_syntax(syntax->template_arguments.back());
                const bool trailing = last && last->pack_expansion;
                if ((!family_params.back().pack && (trailing ? count - 1 > family_params.size() : count != family_params.size())) ||
                    (family_params.back().pack && !trailing && count < family_params.size() - 1)) return std::optional<Pattern>{};
                for (usize n = 0; n < count; ++n) {
                    const auto* child_example = example && n < example->children.size() ? &example->children[n] : nullptr;
                    auto child = self(self, syntax->template_arguments[n], child_example, family_params[std::min(n, family_params.size() - 1)]);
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
        Candidate candidate{spec.id, {}, {}, !lexical_visibility};
        const usize pattern_count = spec.specialization_arguments.size();
        const auto* last = pattern_count ? type_syntax(spec.specialization_arguments.back()) : nullptr;
        const bool expansion = last && last->pack_expansion;
        if (pattern_count - expansion > actual.size() || (!expansion && pattern_count != actual.size())) continue;
        bool valid = true;
        for (usize n = 0; n < pattern_count; ++n) {
            auto pattern = pattern_of(pattern_of, spec.specialization_arguments[n], n < actual.size() ? &actual[n] : nullptr,
                                      primary_parameters[std::min(n, primary_parameters.size() - 1)]);
            if (!pattern) return std::unexpected(pattern.error());
            if (!*pattern) { valid = false; break; }
            candidate.patterns.push_back(std::move(**pattern));
        }
        if (!valid) continue;
        auto bindings = accepts(candidate.patterns, actual, params);
        if (!bindings) continue;
        for (const auto& bound : *bindings) {
            if (bound.pack) {
                TemplateArgument pack{.kind = TemplateArgument::Kind::Pack};
                for (const auto& element : *bound.pack) pack.elements.push_back(element.concrete);
                candidate.bindings.push_back(std::move(pack));
            } else candidate.bindings.push_back(bound.scalar->concrete);
        }
        for (usize n = 0; n < params.size(); ++n) {
            if (params[n].kind != P::Kind::Value) continue;
            auto expected = resolve_type(params[n].value_type, {candidate.bindings, params}, spec.span);
            if (!expected) return std::unexpected(expected.error());
            const auto& binding = candidate.bindings[n];
            if (params[n].pack) {
                if (std::any_of(binding.elements.begin(), binding.elements.end(), [&](const auto& element) {
                    return element.type != canonical_type(*expected);
                })) { valid = false; break; }
            } else if (binding.type != canonical_type(*expected)) { valid = false; break; }
        }
        if (!valid) continue;
        auto constraints = unsatisfied_requirements(spec.constraint, {candidate.bindings, params, spec.id});
        if (!constraints) return std::unexpected(constraints.error());
        if (constraints->empty()) {
            bool merged = false;
            for (auto& prior : candidates) {
                const auto& previous = declarations[prior.id.index()];
                const auto& previous_params = context.template_parameter_lists.at(previous.template_parameters.index()).parameters;
                if (!accepts(prior.patterns, symbolic_arguments(symbolic_arguments, candidate.patterns, primary), previous_params) ||
                    !accepts(candidate.patterns, symbolic_arguments(symbolic_arguments, prior.patterns, primary), params) ||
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
            const bool b_accepts_a = accepts(b.patterns, symbolic_arguments(symbolic_arguments, a.patterns, primary), context.template_parameter_lists.at(right.template_parameters.index()).parameters).has_value();
            const bool a_accepts_b = accepts(a.patterns, symbolic_arguments(symbolic_arguments, b.patterns, primary), context.template_parameter_lists.at(left.template_parameters.index()).parameters).has_value();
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
        selected.formation_selected = winner->formation_selected;
    }
    for (auto& previous : class_selections) {
        if (previous.primary != primary || previous.arguments != arguments) continue;
        if (previous.selected != selected.selected || previous.bindings != selected.bindings)
            return fail("class template specialization changed after instantiation");
        previous.formation_selected |= selected.formation_selected;
        return previous;
    }
    class_selections.push_back(selected);
    return selected;
}

core::Result<Type> ast_lowerer::resolve_function_result(const frontend::ast::decl::Function& declaration,
    TypeSubstitution substitution, SourceSpan use_span, const std::vector<Type>* provisional) {
    auto mutabilities = signature_mutabilities(declaration, substitution.mutabilities);
    if (!mutabilities) return std::unexpected(mutabilities.error());
    substitution.mutabilities = *mutabilities;
    std::vector<Type> alternatives;
    alternatives.reserve(declaration.return_alternatives.size());
    for (frontend::ast::Type::ID result_type : declaration.return_alternatives) {
        auto resolved = resolve_type(result_type, substitution, use_span);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        const auto* definition = program.find(resolved->class_type);
        if (!resolved->pointer_depth && definition && definition->array_element.class_type) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, use_span, "function cannot return an array type"});
        }
        if (!resolved->pointer_depth && definition && definition->result_type)
            alternatives.insert(alternatives.end(), definition->result_alternatives.begin(), definition->result_alternatives.end());
        else alternatives.push_back(*resolved);
    }

    for (usize i = 0; i < alternatives.size(); ++i)
        if (std::find(alternatives.begin(), alternatives.begin() + i, alternatives[i]) != alternatives.begin() + i)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, use_span, "duplicate tagged-union alternative"});
    if (declaration.infer_results) {
        if (!provisional) {
            auto state = infer_interfaces(declaration, substitution, use_span);
            if (!state) return std::unexpected(state.error());
            if ((*state)->active && (*state)->ordinary.empty() && alternatives.empty())
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, use_span, "recursive result inference requires a concrete seed"});
            provisional = &(*state)->ordinary;
        }
        for (auto type : *provisional)
            if (std::find(alternatives.begin(), alternatives.end(), type) == alternatives.end())
                alternatives.push_back(type);
    }
    if (alternatives.empty()) return builtin_type(frontend::Token::Kind::kw_void);
    if (alternatives.size() == 1) return alternatives.front();

    const IdentifierTable::Symbol result_name = sources.identifier_table().intern(
        "$result." + std::to_string(program.classes.size()));
    const Class::ID result_id = program.register_result_type(std::move(alternatives), result_name);
    return Type{result_id, 0};
}

void ast_lowerer::include_inferred_result(FunctionBuild& build, Type type) {
    if (!build.result_probe) return;
    if (const auto* definition = program.find(type.class_type); definition && definition->result_type &&
        !definition->failure_transport && !type.pointer_depth) {
        const auto alternatives = definition->result_alternatives;
        for (auto part : alternatives) include_inferred_result(build, part);
        return;
    }
    if (std::find(build.result_probe->begin(), build.result_probe->end(), type) == build.result_probe->end()) {
        build.result_probe->push_back(type);
        ++inference_generation;
    }
}

core::Result<void> ast_lowerer::include_inferred_failure(FunctionBuild& build, Type type, SourceSpan span) {
    if (std::find(build.failure_types.begin(), build.failure_types.end(), type) != build.failure_types.end()) return {};
    if (!build.failure_probe || is_void_type(type) || type.reference_access)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "invalid inferred failure payload"});
    build.failure_types.push_back(type);
    if (std::find(build.failure_probe->begin(), build.failure_probe->end(), type) == build.failure_probe->end()) {
        build.failure_probe->push_back(type);
        ++inference_generation;
    }
    auto alternatives = build.failure_types;
    alternatives.insert(alternatives.begin(), build.ordinary_return_type);
    const auto name = sources.identifier_table().intern("$failure." + std::to_string(program.classes.size()));
    build.function.return_type = Type {program.register_result_type(std::move(alternatives), name, true), 0};
    return {};
}

core::Result<void> ast_lowerer::probe_failure_set(const InstanceKey& key, FailureInference& state, SourceSpan span) {
    if (state.active || state.stable || state.round == inference_round) {
        instantiator.observe_dependencies(state.dependencies);
        return {};
    }
    if (cancellation.stop_requested())
        return std::unexpected(core::Error {core::ErrorCode::UnsupportedFeature, span, "compilation cancelled"});
    auto dependencies = instantiator.capture_dependencies(state.dependencies);
    state.active = true;
    state.round = inference_round;
    struct Active {
        bool& active;
        ~Active() { active = false; }
    } active {state.active};

    // Probe with normal overload, construction and expression lowering. Keep
    // canonical types, but discard all executable IR and storage allocated by
    // the probe. No provisional transport may escape into executable code.
    const auto saved_functions = program.functions.size();
    const auto saved_globals = program.globals.size();
    const auto saved_shared_storage = shared_storage.size();
    const auto saved_named = program.named_storage.size();
    const auto saved_startup = program.startup_functions.size();
    auto saved_slots = instance_to_function;
    auto saved_tls = program.thread_local_slots;
    auto saved_accessors = program.thread_local_accessors;
    std::vector<std::vector<LambdaInstance>> saved_lambda_instances;
    saved_lambda_instances.reserve(lambda_closures.size());
    for (const auto& closure : lambda_closures)
        saved_lambda_instances.push_back(closure.instances);
    const auto saved_warnings = diagnostics.warnings.size();
    const auto saved_information = diagnostics.information.size();
    auto [request, inserted] = request_instance(key, span);
    static_cast<void>(inserted);
    const auto& declaration = function(frontend::ast::decl::Function::ID {static_cast<u32>(key.declaration.index.index() + 1)});
    auto result = lower_instance(request, declaration.infer_failures ? &state.inferred : nullptr,
        declaration.infer_results ? &state.ordinary : nullptr);
    program.functions.resize(saved_functions);
    program.globals.resize(saved_globals);
    shared_storage.resize(saved_shared_storage);
    program.named_storage.resize(saved_named);
    program.startup_functions.resize(saved_startup);
    program.thread_local_slots = std::move(saved_tls);
    program.thread_local_accessors = std::move(saved_accessors);
    instance_to_function = std::move(saved_slots);
    // The probe preserves canonical classes and queued specialization keys.
    // Preserve the corresponding closure descriptors, but not any executable
    // lambda instances created in the discarded function IR.
    for (usize index = 0; index < lambda_closures.size(); ++index) {
        if (index < saved_lambda_instances.size())
            lambda_closures[index].instances = std::move(saved_lambda_instances[index]);
        else
            lambda_closures[index].instances.clear();
    }
    diagnostics.warnings.resize(saved_warnings);
    diagnostics.information.resize(saved_information);
    return result;
}

core::Result<std::vector<Type>> ast_lowerer::infer_failure_set(const frontend::ast::decl::Function& declaration,
    TypeSubstitution substitution, SourceSpan span) {
    auto state = infer_interfaces(declaration, substitution, span);
    if (!state) return std::unexpected(state.error());
    return (*state)->inferred;
}

core::Result<ast_lowerer::FailureInference*> ast_lowerer::infer_interfaces(const frontend::ast::decl::Function& declaration,
    TypeSubstitution substitution, SourceSpan span) {
    if (!declaration.body.kind)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "inferred failure interface requires a definition"});
    InstanceKey key {};
    key.declaration = {context.declarations.kind<frontend::ast::decl::Function>(),
        frontend::ast::Declaration::Index {static_cast<u32>(declaration.id.index() + 1)}};
    key.definition_lookup = {declaration.span.file, declaration.span.offset};
    usize owner_count = 0;
    if (declaration.owner_class) {
        const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(declaration.owner_class.index());
        owner_count = context.template_parameter_lists.at(owner.template_parameters.index()).parameters.size();
    }
    if (owner_count > substitution.arguments.size())
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "missing owner arguments for inferred failure interface"});
    key.owner_arguments.assign(substitution.arguments.begin(), substitution.arguments.begin() + owner_count);
    key.template_arguments.assign(substitution.arguments.begin() + owner_count, substitution.arguments.end());
    key.mutabilities.assign(substitution.mutabilities.begin(), substitution.mutabilities.end());
    if (!key.owner_arguments.empty() || !key.template_arguments.empty()) {
        const auto lookup = usage_lookup(span);
        key.usage_lookup = {lookup.file, lookup.offset};
    }

    auto& state = inferred_failures[key];
    if (state.active || state.stable) {
        instantiator.observe_dependencies(state.dependencies);
        return &state;
    }
    if (inference_running) {
        auto result = probe_failure_set(key, state, span);
        if (!result) return std::unexpected(result.error());
        return &state;
    }

    inference_running = true;
    struct Running {
        bool& value;
        ~Running() { value = false; }
    } running {inference_running};
    // Recursive dependencies first observe their accumulated lower bound.
    // Revisit the graph whenever any probe discovers another payload type.
    for (;;) {
        ++inference_round;
        const auto previous = inference_generation;
        auto result = probe_failure_set(key, state, span);
        if (previous != inference_generation) continue;
        if (!result) return std::unexpected(result.error());
        for (auto& [instance, entry] : inferred_failures)
            if (entry.round == inference_round && !entry.active) entry.stable = true;
        return &state;
    }
}

core::Result<Type> ast_lowerer::resolve_transport(const frontend::ast::decl::Function& declaration,
    Type ordinary, TypeSubstitution substitution, SourceSpan span, const std::vector<Type>* provisional) {
    if (declaration.failure_types.empty() && !declaration.infer_failures) return ordinary;
    auto mutabilities = signature_mutabilities(declaration, substitution.mutabilities);
    if (!mutabilities) return std::unexpected(mutabilities.error());
    substitution.mutabilities = *mutabilities;
    if (!declaration.function_abi.empty())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
            "raised failures cannot be transported by a foreign ABI"});
    // Native external linkage (including a CBI declaration) uses the same
    // typed transport as a definition; external does not imply a foreign ABI.
    // Resolve signature names in their declaration context while retaining the
    // concrete arguments and use site needed by dependent payload types.
    LookupGuard signature_lookup(instantiation_lookup,
        substitution.arguments.empty() ? instantiation_lookup : usage_lookup(span));
    DependentArgumentsGuard dependent_guard(active_dependent_arguments,
        substitution.arguments.empty() ? active_dependent_arguments : substitution.arguments);
    std::vector<Type> alternatives{ordinary};
    for (auto syntax : declaration.failure_types) {
        auto type = resolve_type(syntax, substitution, declaration.span);
        if (!type) return type;
        if (is_void_type(*type) || std::find(alternatives.begin() + 1, alternatives.end(), *type) != alternatives.end())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "invalid or duplicate failure type"});
        if (type->reference_access)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "failure payload must be an object type"});
        if (!type->pointer_depth && builtin_kind(*type) == frontend::Token::Kind::none) {
            auto complete = complete_class(*type, declaration.span);
            if (!complete) return std::unexpected(complete.error());
            const auto* payload = program.find(type->class_type);
            if (!payload || payload->incomplete || payload->result_type || payload->function_signature)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "failure payload must be a complete object type"});
        }
        alternatives.push_back(*type);
    }
    if (declaration.infer_failures) {
        auto inferred = provisional ? core::Result<std::vector<Type>> {*provisional} :
            infer_failure_set(declaration, substitution, span);
        if (!inferred) return std::unexpected(inferred.error());
        for (auto type : *inferred) {
            if (is_void_type(type) || type.reference_access)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "inferred failure payload must be an object type"});
            if (std::find(alternatives.begin() + 1, alternatives.end(), type) == alternatives.end())
                alternatives.push_back(type);
        }
    }
    if (alternatives.size() == 1) return ordinary;
    // The transport wraps the entire ordinary result in slot zero. Call-site
    // metadata distinguishes a raised outcome from an ordinary tagged union.
    auto name = sources.identifier_table().intern("$failure." + std::to_string(program.classes.size()));
    return Type{program.register_result_type(std::move(alternatives), name, true), 0};
}

} // namespace intermediate
