#include "frontend/ast/expr/numeric.hpp"
#include "frontend/narrow_string.hpp"
#include "intermediate/type_resolution.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "frontend/ast/expr/initializer_list.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include "frontend/source_registration.hpp"
#include "frontend/source.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/member_access.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace intermediate {

bool ast_lowerer::constraint_implies(const frontend::ast::decl::Function& left, const frontend::ast::decl::Function& right) const {
    // Inline requirements are not named predicates; do not infer implication
    // from overlapping operation signatures.
    if (!left.requirements.empty() || !right.requirements.empty()) return left.id == right.id;
    using Term = frontend::ast::decl::Function::ConstraintTerm;
    std::vector<std::string> atoms;
    auto keys = [&](const frontend::ast::decl::Function& declaration) {
        const auto& parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
        const auto type_key = [&](auto && self, frontend::ast::Type::ID type) -> std::string {
            const auto* syntax = type_syntax(type);
            if (!syntax) return "builtin:" + std::to_string(static_cast<unsigned>(context.types.builtin(type).kind));
            std::string key;
            if (syntax->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter ||
                syntax->kind == frontend::ast::TypeSyntax::Kind::ValueParameter) {
                auto parameter = std::find_if(parameters.begin(), parameters.end(), [&](const auto& p) { return p.name == syntax->name; });
                key = std::to_string(static_cast<unsigned>(syntax->kind)) + ":parameter:" + std::to_string(parameter - parameters.begin());
            } else if (syntax->kind == frontend::ast::TypeSyntax::Kind::ValueLiteral && syntax->builtin == frontend::Token::Kind::string_literal) {
                const auto decoded = frontend::decode_narrow_string(sources.identifier_table().find(syntax->name));
                key = "string:";
                constexpr char hex[] = "0123456789abcdef";
                if (decoded) for (unsigned char byte : *decoded) { key += hex[byte >> 4]; key += hex[byte & 15]; }
                else key += std::string(sources.identifier_table().find(syntax->name));
            } else {
                key = std::to_string(static_cast<unsigned>(syntax->kind)) + ":name:" + std::string(sources.identifier_table().find(syntax->name));
            }
            key += "<";
            for (auto argument : syntax->template_arguments) key += self(self, argument) + ";";
            key += ">::" + std::string(sources.identifier_table().find(syntax->member_type)) + ":" + std::to_string(syntax->pointer_depth) + ":" + std::to_string(static_cast<unsigned>(syntax->reference_kind));
            return key;
        };
        std::vector<usize> result;
        for (const auto& reference : declaration.concept_references) {
            auto predicate = lookup_concept(reference.name, reference.span);
            // The declaration identity, not current satisfaction, defines the atom.
            auto key = predicate ? std::to_string((*predicate)->span.file.index()) + ":" + std::to_string((*predicate)->span.offset)
                               : std::string(sources.identifier_table().find(reference.name));
            for (auto argument : reference.arguments) key += ";" + type_key(type_key, argument);
            auto found = std::find(atoms.begin(), atoms.end(), key);
            if (found == atoms.end()) {
                result.push_back(atoms.size());
                atoms.push_back(std::move(key));
            } else {
                result.push_back(static_cast<usize>(found - atoms.begin()));
            }
        }
        return result;
    };
    const auto left_keys = keys(left);
    const auto right_keys = keys(right);
    std::vector<bool> assignment(atoms.size());
    const auto evaluate = [&](const auto& declaration, const auto& indices) {
        const auto term = [&](auto && self, usize index) -> bool {
            auto node = declaration.constraint_terms.at(index);
            switch (node.kind) {
            case Term::Kind::Predicate: return assignment[indices[node.left]];
            case Term::Kind::And: return self(self, node.left) && self(self, node.right);
            case Term::Kind::Or: return self(self, node.left) || self(self, node.right);
            case Term::Kind::Not: return !self(self, node.left);
            }
            return false;
        };
        if (declaration.constraint_terms.empty()) {
            return std::all_of(indices.begin(), indices.end(), [&](usize index) { return assignment[index]; });
        }
        return term(term, declaration.constraint_terms.size() - 1);
    };
    const auto search = [&](auto && self, usize index) -> bool {
        if (index == assignment.size()) return !evaluate(left, left_keys) || evaluate(right, right_keys);
        assignment[index] = false;
        if (!self(self, index + 1)) return false;
        assignment[index] = true;
        return self(self, index + 1);
    };
    return search(search, 0);
}

bool ast_lowerer::same_function_signature(const CandidateMatch& lhs, const CandidateMatch& rhs) {
    const auto& a = function(lhs.declaration);
    const auto& b = function(rhs.declaration);
    const auto& ap = context.template_parameter_lists.at(a.template_parameters.index()).parameters;
    const auto& bp = context.template_parameter_lists.at(b.template_parameters.index()).parameters;
    if (ap.size() != bp.size() || a.name != b.name || a.owner_class != b.owner_class ||
        a.function_abi != b.function_abi || a.native_extern != b.native_extern || a.c_variadic != b.c_variadic ||
        a.discardable != b.discardable ||
        (!a.native_symbol.empty() && !b.native_symbol.empty() && a.native_symbol != b.native_symbol)) return false;
    // Equal argument positions do not make unlike template parameter
    // kinds or value types into redeclarations of one template.
    for (usize i = 0; i < ap.size(); ++i) {
        if (ap[i].kind != bp[i].kind || ap[i].pack != bp[i].pack) return false;
        if (ap[i].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
            auto av = resolve_type(ap[i].value_type, {lhs.arguments, ap, {}, lhs.mutabilities}, a.span);
            auto bv = resolve_type(bp[i].value_type, {rhs.arguments, bp, {}, rhs.mutabilities}, b.span);
            if (!av || !bv || *av != *bv) return false;
        }
    }
    const auto& at = context.parameter_lists.at(a.parameters.index()).types;
    const auto& bt = context.parameter_lists.at(b.parameters.index()).types;
    if (at.size() != bt.size()) return false;
    for (usize i = 0; i < at.size(); ++i) {
        const auto* a_syntax = type_syntax(at[i]);
        const auto* b_syntax = type_syntax(bt[i]);
        const auto qualifier = [](const auto* syntax) { return syntax ? syntax->qualifier : frontend::Token::Kind::none; };
        if (qualifier(a_syntax) != qualifier(b_syntax)) return false;
        if (!ap.empty()) {
            if (bool(a_syntax) != bool(b_syntax)) return false;
            if (a_syntax) {
                using S = frontend::ast::TypeSyntax;
                if (a_syntax->kind != b_syntax->kind ||
                    a_syntax->member_type != b_syntax->member_type ||
                    a_syntax->pack_expansion != b_syntax->pack_expansion ||
                    a_syntax->pointer_depth != b_syntax->pointer_depth ||
                    a_syntax->reference_kind != b_syntax->reference_kind) return false;
                if (a_syntax->kind == S::Kind::TemplateParameter || a_syntax->kind == S::Kind::ValueParameter) {
                    const auto ordinal = [](const auto& parameters, IdentifierTable::Symbol name) {
                        auto found = std::find_if(parameters.begin(), parameters.end(), [&](const auto& parameter) {
                            return parameter.name == name;
                        });
                        return found == parameters.end() ? parameters.size() : static_cast<usize>(found - parameters.begin());
                    };
                    const auto left = ordinal(ap, a_syntax->name);
                    const auto right = ordinal(bp, b_syntax->name);
                    if (left == ap.size() || right == bp.size() || left != right) return false;
                } else if (a_syntax->name != b_syntax->name) return false;
            }
        }
        auto a_type = resolve_type(at[i], {lhs.arguments, ap, {}, lhs.mutabilities}, a.span);
        auto b_type = resolve_type(bt[i], {rhs.arguments, bp, {}, rhs.mutabilities}, b.span);
        if (!a_type || !b_type || *a_type != *b_type) return false;
    }
    auto ar = resolve_function_result(a, {lhs.arguments, ap, {}, lhs.mutabilities}, a.span);
    auto br = resolve_function_result(b, {rhs.arguments, bp, {}, rhs.mutabilities}, b.span);
    if (!ar || !br || *ar != *br || a.failure_types.size() != b.failure_types.size()) return false;
    for (usize i = 0; i < a.failure_types.size(); ++i) {
        auto af = resolve_type(a.failure_types[i], {lhs.arguments, ap, {}, lhs.mutabilities}, a.span);
        auto bf = resolve_type(b.failure_types[i], {rhs.arguments, bp, {}, rhs.mutabilities}, b.span);
        if (!af || !bf || *af != *bf) return false;
    }
    return true;
}

bool ast_lowerer::requires_explicit_argument_transfer(Type target, const CallArgument& argument) {
    if (argument.consuming || argument.location.type != target || target.pointer_depth || target.reference_access ||
        builtin_kind(target) != frontend::Token::Kind::none) return false;
    const auto kind = argument.expression.kind;
    if (kind != context.expressions.kind<frontend::ast::expr::Reference>() &&
        kind != context.expressions.kind<frontend::ast::expr::MemberAccess>() &&
        kind != context.expressions.kind<frontend::ast::expr::Subscript>()) return false;
    const auto allowed = implicit_copyable(target, argument.expression.span);
    return !allowed || !*allowed;
}

std::optional<usize> ast_lowerer::argument_conversion_rank(Type source, Type target, const CallArgument& argument, bool user_defined, FunctionBuild* caller) {
    if (argument.expression.kind == context.expressions.kind<frontend::ast::expr::InitializerList>()) {
        if (!caller || argument.marked || argument.consuming) return std::nullopt;
        return initializer_list_conversion_rank(*caller, argument.expression, target);
    }
    if (argument.marked && target.reference_access != 2) return std::nullopt;
    if (target.reference_access) {
        auto designated = target;
        designated.remove_pointers();
        designated.reference_access = 0;
        if (argument.location.address && argument.location.type == designated &&
            ((target.reference_access == 3) == argument.consuming)) return 0;
        return std::nullopt;
    }
    if (requires_explicit_argument_transfer(target, argument)) return std::nullopt;
    if (source != Type{}) {
        if (auto rank = implicit_conversion_rank(source, target, false)) return rank;
        if (user_defined && source != builtin_type(frontend::Token::Kind::kw_bool) && target != builtin_type(frontend::Token::Kind::kw_bool)) {
            if (const auto* definition = program.find(source.class_type); !source.pointer_depth && definition && definition->declaration.index &&
                builtin_kind(source) == frontend::Token::Kind::none) {
                auto conversion = select_conversion_function(source, target, argument.expression.span, true);
                if ((conversion && *conversion) || (!conversion && conversion.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))) return 3;
            }
            auto selected = select_implicit_constructor(source, target, argument.expression.span, &argument);
            if ((selected && selected->declaration) || (!selected && selected.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))) return 3;
        }
        const auto* closure = find_lambda(source);
        const auto* pointer = program.find(target.class_type);
        if (!closure || !closure->captures.empty() || !pointer || !pointer->function_signature ||
            !pointer->function_abi.empty() || target.pointer_depth != 1 || pointer->signature_types.empty())
            return std::nullopt;
        const auto signature = pointer->signature_types;
        const auto params = std::span<const Type>(signature).subspan(1);
        auto resolved = lambda_signature(*closure, params, {}, argument.expression.span);
        if (!resolved || !std::equal(params.begin(), params.end(), resolved->first.begin(), resolved->first.end()))
            return std::nullopt;
        const auto& lambda = context.expressions.get<frontend::ast::expr::Lambda>(closure->expression);
        for (const auto& instance : closure->instances) {
            if (instance.parameters == resolved->first && instance.arguments == resolved->second) {
                const auto* call = program.find(instance.function);
                if (call) return call->return_type == signature.front() ? std::optional<usize>{2} : std::nullopt;
            }
        }
        // Uninstantiated deduced results are validated when the selected
        // conversion is emitted. Do not speculatively lower function bodies
        // for every overload candidate.
        if (lambda.deduce_result) return 2;
        auto parameters = closure->enclosing_parameters;
        auto arguments = closure->enclosing_arguments;
        if (lambda.template_parameters) {
            const auto& generic = context.template_parameter_lists.at(lambda.template_parameters.index()).parameters;
            parameters.insert(parameters.end(), generic.begin(), generic.end());
            arguments.insert(arguments.end(), resolved->second.begin(), resolved->second.end());
        }
        auto result = resolve_type(lambda.result, {arguments, parameters, closure->owner, closure->mutabilities}, argument.expression.span);
        return result && *result == signature.front() ? std::optional<usize>{2} : std::nullopt;
    }
    if (argument.function_name) {
        const auto* definition = program.find(target.class_type);
        if (definition && definition->function_signature && target.pointer_depth == 1 &&
            select_function_address(argument.function_name, target, argument.expression.span)) return 0;
    } else if (argument.expression.kind == context.expressions.kind<frontend::ast::expr::Nullptr>()) {
        if (target.pointer_depth) return 0;
    } else if (frontend::ast::is_meta_numeric(context, argument.expression)) {
        try {
            const auto value = frontend::ast::evaluate_meta_numeric(context, sources.identifier_table(), argument.expression);
            if (value.boolean) return target == builtin_type(frontend::Token::Kind::kw_bool) ? std::optional<usize> {0} : std::nullopt;
            if (is_floating_type(target)) return 0;
            if (is_integer_type(target)) {
                const auto* definition = program.find(target.class_type);
                if (definition && (definition->scoped_enum || definition->unscoped_enum)) return std::nullopt;
                const auto [bits, signed_type] = frontend::numeric_integer_kind(builtin_kind(target));
                if (!bits) return std::nullopt;
                value.converted_integer(bits, signed_type);
                return 0;
            }
        } catch (const std::exception&) { return std::nullopt; }
    }
    if (user_defined) {
        auto selected = select_implicit_constructor(source, target, argument.expression.span, &argument);
        if ((selected && selected->declaration) || (!selected && selected.error().code() == core::make_error_code(core::ErrorCode::AmbiguousSyntax))) return 3;
    }
    return std::nullopt;
}

// Only direct C ABI variadic calls use default argument promotions.
// Leave all ordinary implicit conversion rules unchanged.
std::optional<Type> ast_lowerer::c_variadic_argument_type(Type source, bool promote) const {
    using K = frontend::Token::Kind;
    if (source == Type{} || source.reference_access) return std::nullopt;
    const auto* definition = program.find(source.class_type);
    if (!definition || definition->function_signature) return std::nullopt;
    if (source.pointer_depth) return source;
    if (definition->scoped_enum || definition->unscoped_enum) return std::nullopt;
    switch (builtin_kind(source)) {
    case K::kw_i32: case K::kw_u32: case K::kw_i64: case K::kw_u64:
    case K::kw_usize: case K::kw_ptrdiff: case K::kw_f64:
        return source;
    case K::kw_f32:
        return promote ? builtin_type(K::kw_f64) : source;
    case K::kw_bool: case K::kw_i08: case K::kw_i16:
    case K::kw_u08: case K::kw_u16: case K::kw_char: case K::kw_wchar:
        if (promote) return builtin_type(K::kw_i32);
        return std::nullopt;
    case K::kw_dchar:
        if (promote) return builtin_type(K::kw_u32);
        return std::nullopt;
    default:
        return std::nullopt;
    }
}

core::Result<std::vector<CandidateMatch>> ast_lowerer::visible_candidates(
    frontend::ast::Expression::ID expression, const frontend::ast::expr::Call& call,
    std::span<const Type> argument_types, std::span<const CallArgument> designations, FunctionBuild* caller) {
    const auto& interner = sources.identifier_table();
    const auto lookup_span = call.lookup_span.file ? call.lookup_span : expression.span;
    const frontend::SourceFile::ID use_file = lookup_span.file;
    const usize use_offset = lookup_span.offset;
    std::vector<CandidateMatch> matches;
    std::vector<core::SourceLabel> constraint_failures;
    std::optional<core::Error> explicit_argument_error;
    std::optional<core::Error> variadic_argument_error;
    const auto caller_mutabilities = caller ? lexical_mutabilities(*caller)
        : std::vector<std::pair<IdentifierTable::Symbol, bool>>{};
    const TypeSubstitution caller_substitution = caller ? TypeSubstitution{
        caller->template_arguments, caller->template_parameters, caller->owner_class, caller_mutabilities} : TypeSubstitution{};
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
    const frontend::ast::Declaration::Kind declaration_kind = context.declarations.kind<frontend::ast::decl::Function>();

    // Resolve the lexical name before overload viability is considered. A visible
    // declaration in an inner scope hides the entire outer overload set.
    auto lookup_name = call.source_name;
    if (call.unqualified_name && !call.lookup_scope.empty()) {
        const std::string spelling{interner.find(call.unqualified_name)};
        auto scope = call.lookup_scope;
        for (;;) {
            lookup_name = sources.identifier_table().intern(scope + spelling);
            bool visible = false;
            for (usize index = 0; index < declarations.size(); ++index) {
                const auto& candidate = declarations[index];
                if (candidate.name == lookup_name && declaration_is_visible({declaration_kind,
                    frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, candidate.span},
                    use_file, use_offset)) { visible = true; break; }
            }
            if (visible || scope.empty()) break;
            scope.resize(scope.size() - 2);
            const auto parent = scope.rfind("::");
            scope.resize(parent == std::string::npos ? 0 : parent + 2);
        }
    } else if (call.unqualified_name && call.unqualified_name != call.source_name &&
        interner.find(call.unqualified_name).find("::") == std::string_view::npos) {
        const std::string leaf{interner.find(call.unqualified_name)};
        std::string qualified{interner.find(call.source_name)};
        const auto has_visible_name = [&](IdentifierTable::Symbol name) {
            for (usize index = 0; index < declarations.size(); ++index) {
                const auto& candidate = declarations[index];
                if (candidate.name == name && declaration_is_visible({declaration_kind,
                    frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, candidate.span},
                    use_file, use_offset)) return true;
            }
            return false;
        };
        while (!has_visible_name(lookup_name)) {
            const auto separator = qualified.rfind("::");
            if (separator == std::string::npos) break;
            qualified.resize(separator);
            const auto parent = qualified.rfind("::");
            qualified = parent == std::string::npos ? leaf : qualified.substr(0, parent + 2) + leaf;
            lookup_name = sources.identifier_table().intern(qualified);
        }
    }

    bool visible_symbol = false;
    for (usize index = 0; index < declarations.size(); ++index) {
        const auto& candidate = declarations[index];
        if (candidate.name != lookup_name || candidate.has_receiver || !candidate.specialization_arguments.empty()) {
            continue;
        }

        const frontend::ast::Declaration::ID candidate_id{
            declaration_kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, candidate.span};
        if (!declaration_is_visible(candidate_id, use_file, use_offset)) {
            continue;
        }

        visible_symbol = true;
        const auto& template_parameters = context.template_parameter_lists.at(candidate.template_parameters.index()).parameters;
        const auto& parameter_list = context.parameter_lists.at(candidate.parameters.index());
        if (candidate.c_variadic) {
            // Fixed parameters keep ordinary matching. The trailing operands
            // are not Cinnabar parameter packs and do not change the instance.
            const usize fixed = parameter_list.types.size();
            if (call.explicit_template_list || argument_types.size() < fixed) continue;
            auto mutabilities = deduce_mutabilities(candidate, designations.first(fixed), false);
            if (!mutabilities) continue;
            std::vector<usize> ranks(argument_types.size(), std::numeric_limits<usize>::max());
            bool viable = true;
            for (usize i = 0; i < fixed; ++i) {
                auto target = resolve_type(parameter_list.types[i], TypeSubstitution{}, candidate.span);
                if (!target || !c_variadic_argument_type(*target, false)) { viable = false; break; }
                auto rank = argument_conversion_rank(argument_types[i], *target, designations[i], true, caller);
                if (!rank) { viable = false; break; }
                ranks[i] = *rank;
            }
            if (!viable) continue;
            for (usize i = fixed; i < argument_types.size(); ++i) {
                if (designations[i].marked || designations[i].consuming ||
                    !c_variadic_argument_type(argument_types[i], true)) {
                    variadic_argument_error = core::Error{core::ErrorCode::SemanticError, call.arguments[i].span,
                        "C variadic argument requires a typed supported scalar or object pointer value"};
                    viable = false;
                    break;
                }
            }
            if (viable)
                matches.push_back({frontend::ast::decl::Function::ID{static_cast<u32>(index + 1)}, {},
                    std::move(ranks), std::move(*mutabilities)});
            continue;
        }
        usize pack_position = 0;
        std::optional<frontend::ast::TypeSyntax> pack_syntax;
        for (; pack_position < parameter_list.types.size(); ++pack_position)
            if (const auto* syntax = type_syntax(parameter_list.types[pack_position]); syntax && syntax->pack_expansion) { pack_syntax = *syntax; break; }
        const bool pack = pack_syntax.has_value();
        const usize fixed = parameter_list.types.size() - (pack ? 1 : 0);
        if ((!pack && argument_types.size() > fixed) ||
            (argument_types.size() < fixed && (parameter_list.defaults.size() < fixed || !parameter_list.defaults[argument_types.size()].kind))) continue;

        if (candidate.explicit_constraint) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, candidate.span,
                                               "constrained overload selection is not implemented yet"});
        }

        auto mutabilities = deduce_mutabilities(candidate, designations, false);
        if (!mutabilities) continue;
        std::vector<TemplateArgument> arguments;
        arguments.reserve(template_parameters.size());
        bool viable = true;
        std::vector<usize> conversion_ranks(argument_types.size());
        if (call.explicit_template_list && template_parameters.empty()) continue;
        usize explicit_index = 0;
        std::vector<bool> explicitly_bound;
        for (const auto& parameter : template_parameters) {
            const bool value_parameter = parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value;
            TemplateArgument argument{.kind = TemplateArgument::Kind::Type};
            explicitly_bound.push_back(!parameter.pack && explicit_index < call.explicit_arguments.size());
            const auto bind = [&](frontend::ast::Type::ID syntax) -> core::Result<TemplateArgument> {
                if (value_parameter) {
                    auto expected = resolve_type(parameter.value_type, {arguments, template_parameters}, candidate.span);
                    if (!expected) return std::unexpected(expected.error());
                    return resolve_value_argument(syntax, *expected, caller_substitution, expression.span);
                }
                auto type = caller ? resolve_body_type(*caller, syntax, expression.span)
                                   : resolve_type(syntax, caller_substitution, expression.span);
                if (!type) return std::unexpected(type.error());
                return TemplateArgument{.kind = TemplateArgument::Kind::Type, .type = canonical_type(*type)};
            };
            if (parameter.pack) {
                argument.kind = TemplateArgument::Kind::Pack;
                while (explicit_index < call.explicit_arguments.size()) {
                    auto element = bind(call.explicit_arguments[explicit_index++]);
                    if (!element) {
                        if (!explicit_argument_error) explicit_argument_error = std::move(element.error());
                        viable = false;
                        break;
                    }
                    argument.elements.push_back(std::move(*element));
                }
            } else if (explicit_index < call.explicit_arguments.size()) {
                auto bound = bind(call.explicit_arguments[explicit_index++]);
                if (!bound) {
                    if (!explicit_argument_error) explicit_argument_error = std::move(bound.error());
                    viable = false;
                    break;
                }
                argument = std::move(*bound);
            } else if (value_parameter && !parameter.default_type) { viable = false; break; }
            arguments.push_back(std::move(argument));
        }
        if (!viable || explicit_index != call.explicit_arguments.size()) continue;

        const usize pack_count = pack && argument_types.size() >= fixed ? argument_types.size() - fixed : 0;
        for (usize ordinary = 0; viable && ordinary < std::min(fixed, argument_types.size()); ++ordinary) {
            const usize parameter_index = pack && ordinary >= pack_position ? ordinary + pack_count : ordinary;
            const usize declared_index = pack && ordinary >= pack_position ? ordinary + 1 : ordinary;
            const frontend::ast::Type::ID parameter_type = parameter_list.types[declared_index];
            // Braced elements never deduce a type. Rank them once the other
            // arguments and defaults have established the concrete target.
            if (designations[parameter_index].expression.kind == context.expressions.kind<frontend::ast::expr::InitializerList>()) continue;
            const auto& type_record = context.types.get(parameter_type);
            if (type_record.kind == frontend::ast::TypeKind::Builtin) {
                auto resolved_parameter = resolve_type(parameter_type, TypeSubstitution{}, expression.span);
                if (!resolved_parameter) viable = false;
                else if (auto rank = argument_conversion_rank(argument_types[parameter_index], *resolved_parameter, designations[parameter_index], true, caller))
                    conversion_ranks[parameter_index] = *rank;
                else viable = false;

                continue;
            }
            if (type_record.kind != frontend::ast::TypeKind::Dependent) {
                viable = false;
                continue;
            }
            const auto& syntax = context.type_syntax.get(context.types.dependent(parameter_type).syntax);
            if (syntax.kind == frontend::ast::TypeSyntax::Kind::InitializerList) {
                // A typed list argument can contribute its known element type,
                // unlike a braced list that has not acquired a target type yet.
                if (syntax.template_arguments.size() != 1) { viable = false; continue; }
                const auto* pattern = type_syntax(syntax.template_arguments.front());
                if (pattern && pattern->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter &&
                    !pattern->pointer_depth && pattern->reference_kind == frontend::Token::Kind::none && pattern->suffixes.empty()) {
                    auto element = initializer_list_element(argument_types[parameter_index]);
                    usize binding = 0;
                    while (binding < template_parameters.size() && template_parameters[binding].name != pattern->name) ++binding;
                    if (element != Type{} && binding < arguments.size() && !explicitly_bound[binding]) {
                        const auto concrete = canonical_type(element);
                        if (arguments[binding].type.class_type && arguments[binding].type != concrete) { viable = false; continue; }
                        arguments[binding].type = concrete;
                    }
                }
                continue; // all list targets rank after deduction/defaults
            }
            if (syntax.kind == frontend::ast::TypeSyntax::Kind::Named || syntax.kind == frontend::ast::TypeSyntax::Kind::Function) {
                LookupGuard guard(instantiation_lookup, template_parameters.empty() ? SourceSpan{} : usage_lookup(expression.span));
                if (syntax.kind == frontend::ast::TypeSyntax::Kind::Named && syntax.template_arguments.size() == 1) {
                    const auto* pattern = type_syntax(syntax.template_arguments.front());
                    const auto* actual = program.find(argument_types[parameter_index].class_type);
                    if (pattern && pattern->pack_expansion && actual && actual->template_arguments.size() == 1 &&
                        actual->template_arguments.front().kind == TemplateArgument::Kind::Pack) {
                        usize binding = 0;
                        while (binding < template_parameters.size() && template_parameters[binding].name != pattern->name) ++binding;
                        if (binding < arguments.size() && arguments[binding].kind == TemplateArgument::Kind::Pack) {
                            if (!arguments[binding].elements.empty() && arguments[binding] != actual->template_arguments.front()) { viable = false; continue; }
                            arguments[binding] = actual->template_arguments.front();
                        }
                    }
                }
                auto resolved_alias = resolve_type(parameter_type, TypeSubstitution{arguments, template_parameters, {}, *mutabilities}, candidate.span);
                if (!resolved_alias) {
                    viable = false;
                    continue;
                }
                if (resolved_alias->reference_access) {
                    Type designated = *resolved_alias;
                    designated.remove_pointers();
                    designated.reference_access = 0;
                    if (designations[parameter_index].location.type != designated ||
                        ((resolved_alias->reference_access == 3) != designations[parameter_index].consuming)) viable = false;
                } else if (auto rank = argument_conversion_rank(argument_types[parameter_index], *resolved_alias, designations[parameter_index], true, caller)) {
                    conversion_ranks[parameter_index] = *rank;
                } else viable = false;
                continue;
            }
            if (syntax.kind != frontend::ast::TypeSyntax::Kind::TemplateParameter) {
                viable = false;
                continue;
            }
            usize template_index = 0;
            while (template_index < template_parameters.size() && template_parameters[template_index].name != syntax.name) ++template_index;
            if (template_index >= template_parameters.size()) {
                viable = false;
                continue;
            }
            TemplateArgument& deduced = arguments[template_index];
            if (explicitly_bound[template_index] || deduced.kind == TemplateArgument::Kind::Pack) {
                auto resolved = resolve_type(parameter_type, {arguments, template_parameters, {}, *mutabilities}, candidate.span);
                if (!resolved) viable = false;
                else if (auto rank = argument_conversion_rank(argument_types[parameter_index], *resolved, designations[parameter_index], true, caller))
                    conversion_ranks[parameter_index] = *rank;
                else viable = false;
                continue;
            }
            Type actual = argument_types[parameter_index];
            const bool reference = syntax.reference_kind != frontend::Token::Kind::none;
            if (reference) actual = designations[parameter_index].location.type;
            if (actual == Type{}) continue;
            const auto pointers = syntax.pointer_depth - (reference && syntax.pointer_depth ? 1 : 0);
            if (actual.pointer_depth < pointers) { viable = false; continue; }
            actual.remove_pointers(pointers);
            const CanonicalType actual_type = canonical_type(actual);
            const bool already_deduced = static_cast<bool>(deduced.type.class_type);
            if (already_deduced && deduced.type != actual_type) {
                viable = false;
                continue;
            }
            deduced.type = actual_type;
        }
        if (viable && pack) {
            usize pack_index = 0;
            while (pack_index < template_parameters.size() && template_parameters[pack_index].name != pack_syntax->name) ++pack_index;
            if (pack_index == template_parameters.size() || arguments[pack_index].kind != TemplateArgument::Kind::Pack) continue;
            auto& elements = arguments[pack_index].elements;
            const bool trailing_pack = pack_position == fixed;
            if (!trailing_pack && elements.size() != pack_count) viable = false;
            if (trailing_pack && elements.size() <= pack_count) {
                for (usize j = pack_position + elements.size(); j < pack_position + pack_count; ++j) {
                    const bool ref = pack_syntax->reference_kind != frontend::Token::Kind::none;
                    Type actual = ref ? designations[j].location.type : argument_types[j];
                    const auto pointers = pack_syntax->pointer_depth - (ref ? 1 : 0);
                    if (actual == Type{} || actual.pointer_depth < pointers) { viable = false; break; }
                    actual.remove_pointers(pointers);
                    elements.push_back(TemplateArgument{.type = canonical_type(actual)});
                }
            }
            if (elements.size() != (argument_types.size() > fixed ? argument_types.size() - fixed : 0)) viable = false;
            for (usize j = pack_position; viable && j < pack_position + pack_count; ++j) {
                auto resolved = resolve_parameter_at(parameter_list, j, {arguments, template_parameters, {}, *mutabilities}, candidate.span);
                if (!resolved) viable = false;
                else if (auto rank = argument_conversion_rank(argument_types[j], *resolved, designations[j], true, caller)) conversion_ranks[j] = *rank;
                else viable = false;
            }
        }
        if (!viable) {
            continue;
        }

        for (usize index = 0; viable && index < arguments.size(); ++index) {
            if (arguments[index].kind == TemplateArgument::Kind::Pack || arguments[index].type.class_type) continue;
            const auto& parameter = template_parameters[index];
            if (!parameter.default_type) {
                viable = false;
                break;
            }
            LookupGuard guard(instantiation_lookup, usage_lookup(expression.span));
            auto argument = resolve_template_default(parameter, TypeSubstitution{arguments, template_parameters});
            if (!argument) return std::unexpected(argument.error());
            arguments[index] = std::move(*argument);
        }

        for (usize ordinary = 0; viable && ordinary < std::min(fixed, argument_types.size()); ++ordinary) {
            const usize j = pack && ordinary >= pack_position ? ordinary + pack_count : ordinary;
            const usize declared_index = pack && ordinary >= pack_position ? ordinary + 1 : ordinary;
            const auto* syntax = type_syntax(parameter_list.types[declared_index]);
            const bool initializer_list = designations[j].expression.kind == context.expressions.kind<frontend::ast::expr::InitializerList>();
            if (!initializer_list && (!syntax || (syntax->kind != frontend::ast::TypeSyntax::Kind::TemplateParameter &&
                syntax->kind != frontend::ast::TypeSyntax::Kind::InitializerList))) continue;
            auto resolved = resolve_type(parameter_list.types[declared_index], {arguments, template_parameters, {}, *mutabilities}, candidate.span);
            if (!resolved) { viable = false; break; }
            if (auto rank = argument_conversion_rank(argument_types[j], *resolved, designations[j], true, caller))
                conversion_ranks[j] = *rank;
            else viable = false;
        }

        if (viable && (!candidate.requirements.empty() || !candidate.concept_references.empty())) {
            auto formation = formation_context(usage_lookup(expression.span));
            FormationContextGuard formation_guard(dependent_formation_context, formation);
            LookupGuard guard(instantiation_lookup, template_parameters.empty() ? SourceSpan{} : usage_lookup(expression.span));
            DependentArgumentsGuard dependent_guard(active_dependent_arguments, arguments);
            auto failures = unsatisfied_requirements(candidate, TypeSubstitution{arguments, template_parameters, {}, *mutabilities});
            if (!failures) return std::unexpected(failures.error());
            if (!failures->empty()) {
                constraint_failures.insert(constraint_failures.end(), failures->begin(), failures->end());
                viable = false;
            }
        }
        if (viable) {
            matches.push_back({frontend::ast::decl::Function::ID{static_cast<u32>(index + 1)}, std::move(arguments),
                               std::move(conversion_ranks), std::move(*mutabilities)});
        }
    }

    if (matches.empty()) {
        std::string name{interner.find(lookup_name)};
        if (!constraint_failures.empty()) {
            core::Error error{core::ErrorCode::ConceptNotSatisfied, expression.span,
                "concept constraints not satisfied for '" + name + "': " + constraint_failures.front().message};
            for (const auto& failure : constraint_failures) error.add_label(failure.span, failure.message);
            error.add_help("Provide an accessible operation matching each required signature, or select a different overload.");
            return std::unexpected(std::move(error));
        }
        if (explicit_argument_error) return std::unexpected(std::move(*explicit_argument_error));
        if (variadic_argument_error) return std::unexpected(std::move(*variadic_argument_error));
        core::Error error{core::ErrorCode::SemanticError, expression.span,
            visible_symbol ? "no visible overload of '" + name + "' matches these arguments" :
                             "undefined symbol '" + name + "'"};
        std::string actual = "argument types: (";
        for (usize i = 0; i < argument_types.size(); ++i) {
            if (i) actual += ", ";
            const auto type = argument_types[i];
            const auto* cls = program.find(type.class_type);
            actual += cls ? interner.find(cls->name) : std::string_view{"untyped literal"};
            for (u32 depth = 0; depth < type.pointer_depth; ++depth) actual += "*";
        }
        if (visible_symbol) error.add_note(actual + ")");
        // A registered declaration is not necessarily imported. Distinguish
        // missing visibility from an incompatible visible overload.
        for (usize index = 0; index < declarations.size(); ++index) {
            const auto& candidate = declarations[index];
            if (candidate.name != lookup_name) continue;
            const frontend::ast::Declaration::ID id{declaration_kind,
                frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, candidate.span};
            if (!declaration_is_visible(id, use_file, use_offset)) {
                suggest_import(error, candidate.span, expression.span, candidate.exported);
            }
        }
        if (!visible_symbol) {
            for (const auto& cls : context.declarations.pool<frontend::ast::decl::Class>())
                if ((cls.name == lookup_name || cls.name == call.source_name) && !cls.specialization)
                    suggest_import(error, cls.span, expression.span, cls.exported);
        } else error.add_help("Check the argument types and parameter count for the intended overload.");
        return std::unexpected(std::move(error));
    }
    // Redeclarations are one overload. Prefer a definition to a prototype;
    // do not collapse two definitions or differently constrained templates.
    // The approved tie-break covers a single dependent pointer pattern
    // versus an otherwise equivalent bare type-parameter pattern. Do not
    // impose an ordering on unrelated specializations or constraints.
    const auto more_specific_pointer = [&](const auto& a, const auto& b) {
        const auto& ap = context.template_parameter_lists.at(a.template_parameters.index()).parameters;
        const auto& bp = context.template_parameter_lists.at(b.template_parameters.index()).parameters;
        const auto& at = context.parameter_lists.at(a.parameters.index()).types;
        const auto& bt = context.parameter_lists.at(b.parameters.index()).types;
        if (ap.size() != 1 || bp.size() != 1 || ap.front().pack || bp.front().pack ||
            at.size() != 1 || bt.size() != 1) return false;
        const auto* lhs = type_syntax(at.front());
        const auto* rhs = type_syntax(bt.front());
        using S = frontend::ast::TypeSyntax;
        using K = frontend::Token::Kind;
        return lhs && rhs && lhs->kind == S::Kind::TemplateParameter &&
            rhs->kind == S::Kind::TemplateParameter && lhs->name == ap.front().name &&
            rhs->name == bp.front().name && lhs->reference_kind == K::none &&
            rhs->reference_kind == K::none && lhs->qualifier == rhs->qualifier &&
            lhs->pointer_depth > rhs->pointer_depth &&
            lhs->suffixes.size() == lhs->pointer_depth && rhs->suffixes.size() == rhs->pointer_depth &&
            std::all_of(lhs->suffixes.begin(), lhs->suffixes.end(), [](const auto& s) { return s.kind == K::punc_star; }) &&
            std::all_of(rhs->suffixes.begin(), rhs->suffixes.end(), [](const auto& s) { return s.kind == K::punc_star; });
    };
    std::vector<CandidateMatch> ordered;
    for (usize i = 0; i < matches.size(); ++i) {
        const auto& candidate = function(matches[i].declaration);
        bool dominated = false;
        for (usize j = 0; j < matches.size() && !dominated; ++j) {
            if (i == j) continue;
            const auto& ranks = matches[i].ranks;
            const auto& other_ranks = matches[j].ranks;
            if (ranks != other_ranks) {
                bool no_worse = true;
                for (usize k = 0; k < ranks.size(); ++k)
                    if (other_ranks[k] > ranks[k]) { no_worse = false; break; }
                if (no_worse) dominated = true;
                continue;
            }
            const auto& other = function(matches[j].declaration);
            // Equal fixed-argument ranks prefer a non-variadic overload.
            if (candidate.c_variadic != other.c_variadic) {
                if (candidate.c_variadic) dominated = true;
                continue;
            }
            const bool other_implies = constraint_implies(other, candidate);
            const bool candidate_implies = constraint_implies(candidate, other);
            if (other_implies && !candidate_implies) dominated = true;
            if (other_implies && candidate_implies) {
                if (more_specific_pointer(other, candidate)) {
                    dominated = true;
                    continue;
                }
                const bool candidate_declaration = candidate.forward_declaration || candidate.external;
                const bool other_declaration = other.forward_declaration || other.external;
                if (((candidate_declaration && (!other_declaration || j < i)) ||
                    (candidate.deleted && other.deleted && j < i)) && same_function_signature(matches[i], matches[j])) {
                    dominated = true;
                } else if (!context.template_parameter_lists.at(candidate.template_parameters.index()).parameters.empty() &&
                    context.template_parameter_lists.at(other.template_parameters.index()).parameters.empty()) {
                    dominated = true;
                }
            }
        }
        if (!dominated) ordered.push_back(matches[i]);
    }
    matches = std::move(ordered);
    if (matches.size() != 1) {
        return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, expression.span, "call is ambiguous between visible overloads"});
    }
    if (function(matches.front().declaration).forward_declaration) {
        auto& selected = matches.front();
        const auto prototype = selected.declaration;
        for (usize index = 0; index < declarations.size(); ++index) {
            const auto& definition = declarations[index];
            if (definition.forward_declaration || !definition.body.kind) continue;
            const frontend::ast::Declaration::ID id{declaration_kind,
                frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, definition.span};
            if (!declaration_is_visible(id, use_file, use_offset)) continue;
            auto candidate = selected;
            candidate.declaration = frontend::ast::decl::Function::ID{static_cast<u32>(index + 1)};
            if (same_function_signature(selected, candidate)) {
                selected.default_declaration = prototype;
                selected.declaration = candidate.declaration;
                break;
            }
        }
        if (selected.declaration == prototype)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, "selected declaration has no visible definition"});
    }

    auto& chosen = matches.front();
    for (const auto& entry : function_specializations) {
        if (entry.primary != chosen.declaration || entry.arguments != chosen.arguments) continue;
        const auto& specialized = function(entry.specialization);
        if (!declaration_is_visible({declaration_kind, frontend::ast::Declaration::Index{static_cast<u32>(entry.specialization.index() + 1)}, specialized.span}, use_file, use_offset)) continue;
        chosen.declaration = entry.specialization;
        chosen.arguments.clear();
        break;
    }
    return matches;
}

core::Result<CandidateMatch> ast_lowerer::select_free_bitwise_operator(frontend::Token::Kind operation,
    std::span<const Type> operands, IdentifierTable::Symbol enclosing, SourceSpan span) {
    using K = frontend::Token::Kind;
    std::string spelling = operation == K::punc_pipe ? "operator|" : operation == K::punc_ampersand ? "operator&" :
        operation == K::punc_caret ? "operator^" : "operator~";
    if (std::none_of(operands.begin(), operands.end(), [&](Type type) {
        const auto* cls = program.find(type.class_type);
        return !type.pointer_depth && !type.reference_access && cls && cls->scoped_enum;
    })) return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, span,
        "free bitwise operator lowering for non-enumeration operands is not implemented yet"});
    const auto& names = sources.identifier_table();
    std::string scope(names.find(enclosing));
    const auto parent = scope.rfind("::");
    scope = parent == std::string::npos ? std::string{} : scope.substr(0, parent + 2);
    frontend::ast::expr::Call call{};
    call.source_name = call.unqualified_name = sources.identifier_table().intern(spelling);
    call.lookup_scope = std::move(scope);
    std::vector<CallArgument> designations(operands.size());
    for (auto& argument : designations) argument.expression.span = span;
    // These are already evaluated by-value operands. Reference-bound free
    // operators require designations and are not provided by this lowering.
    frontend::ast::Expression::ID site{}; site.span = span;
    auto matches = visible_candidates(site, call, operands, designations);
    if (!matches) return std::unexpected(matches.error());
    const auto& selected = matches->front();
    const auto& decl = function(selected.declaration);
    if (decl.deleted || decl.kind != frontend::ast::decl::Function::Kind::Operator)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
            "selected bitwise operator is unavailable"});
    return selected;
}

} // namespace intermediate
