#include "intermediate/type_resolution.hpp"
#include "intermediate/ast_lowerer.hpp"
#include "intermediate/instantiation/instantiator.hpp"

#include "frontend/source_registration.hpp"
#include "frontend/source.hpp"
#include "frontend/ast/expr/nullptr.hpp"
#include "frontend/ast/expr/integer.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace intermediate {

core::Result<frontend::ast::decl::Class::ID> ast_lowerer::lookup_class(
    IdentifierTable::Symbol name, SourceSpan span, bool require_definition) const {
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    const auto kind = context.declarations.kind<frontend::ast::decl::Class>();
    frontend::ast::decl::Class::ID result{};
    bool definition_visible = false;
    for (usize i : class_names.find(name)) {
        const auto& cls = classes[i];
        if (cls.specialization || !declaration_is_visible({kind,
            frontend::ast::Declaration::Index{static_cast<u32>(i + 1)}, cls.span}, span.file, span.offset)) continue;
        const auto candidate = canonical_classes.at(i);
        if (result && result != candidate) {
            core::Error error{core::ErrorCode::AmbiguousSyntax, span,
                "ambiguous type '" + std::string(sources.identifier_table().find(name)) + "'"};
            error.add_label(classes[result.index()].span, "candidate type");
            error.add_label(cls.span, "candidate type");
            return std::unexpected(std::move(error));
        }
        result = candidate;
        definition_visible |= !cls.incomplete || cls.enum_base != frontend::Token::Kind::none;
    }
    if (!result) {
        core::Error error{core::ErrorCode::SemanticError, span,
            "undefined type '" + std::string(sources.identifier_table().find(name)) + "'"};
        for (usize index : class_names.find(name)) {
            const auto& declaration = classes[index];
            if (!declaration.specialization)
                suggest_import(error, declaration.span, span, declaration.exported);
        }
        return std::unexpected(std::move(error));
    }
    if (!definition_visible) {
        for (usize index = 0; index < classes.size(); ++index) {
            const auto& cls = classes[index];
            if (canonical_classes.at(index) == result && (!cls.incomplete || cls.enum_base != frontend::Token::Kind::none) &&
                declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, cls.span},
                    span.file, span.offset)) {
                definition_visible = true;
                break;
            }
        }
    }
    if (require_definition && !definition_visible && context.template_parameter_lists.at(classes[result.index()].template_parameters.index()).parameters.empty())
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "class definition is not visible"});
    return result;
}

core::Result<std::optional<Type>> ast_lowerer::resolve_member_class(Type owner, IdentifierTable::Symbol member,
    SourceSpan span, bool require_definition, bool dependent_owner) {
    if (owner.pointer_depth || owner.reference_access) return std::optional<Type>{};
    const auto* def = program.find(owner.class_type);
    if (!def) return std::optional<Type>{};
    const auto owner_span = def->span;
    const auto owner_name = std::string(sources.identifier_table().find(def->name));
    const auto suffix = "::" + std::string(sources.identifier_table().find(member));
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    const auto kind = context.declarations.kind<frontend::ast::decl::Class>();
    frontend::ast::decl::Class::ID selected{};
    bool definition_visible = false;
    const auto visible = [&](usize index) {
        const auto& nested = classes[index];
        const frontend::ast::Declaration::ID declaration{
            kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, nested.span};
        return declaration_is_visible(declaration, span.file, span.offset) ||
            (dependent_owner && !nested.private_owner.file && specialization_visible_at_formation(declaration));
    };
    for (usize index = 0; index < classes.size(); ++index) {
        const auto& nested = classes[index];
        const std::string name(sources.identifier_table().find(nested.name));
        if (nested.specialization || !name.ends_with(suffix) ||
            !context.template_parameter_lists.at(nested.template_parameters.index()).parameters.empty()) continue;
        if (!visible(index)) continue;
        const auto parent = name.substr(0, name.size() - suffix.size());
        // A physically nested declaration belongs to its selected owner, not
        // another specialization that happens to have the same nominal name.
        bool matches = parent == owner_name && nested.span.file == owner_span.file &&
            nested.span.offset > owner_span.offset && nested.span.offset - owner_span.offset < owner_span.length;
        if (!matches) {
            const auto qualifier = sources.identifier_table().intern(parent);
            // Namespace qualifiers are not type associations. Resolve only
            // actual type declarations, using their own lexical environment.
            const bool type_scope = lookup_class(qualifier, nested.span, false).has_value() ||
                std::any_of(context.type_aliases.begin(), context.type_aliases.end(), [&](const auto& alias) {
                    return alias.name == qualifier && alias_is_visible(alias, nested.span);
                });
            if (!type_scope) continue;
            frontend::ast::TypeSyntax syntax{};
            syntax.kind = frontend::ast::TypeSyntax::Kind::Named;
            syntax.name = qualifier;
            syntax.span = nested.span;
            const auto qualifier_id = context.types.add_dependent({context.type_syntax.add(std::move(syntax))});
            auto target = resolve_type(qualifier_id, {}, nested.span);
            matches = target && *target == owner;
        }
        if (!matches) continue;
        const auto canonical = canonical_classes.at(index);
        if (selected && canonical != selected)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "ambiguous associated member type"});
        selected = canonical;
        definition_visible |= !nested.incomplete || nested.enum_base != frontend::Token::Kind::none;
    }
    if (!selected) return std::optional<Type>{};
    // A visible forward member can have its qualified definition supplied by
    // another imported module; both declarations share the canonical class.
    if (!definition_visible) {
        for (usize index = 0; index < classes.size(); ++index) {
            const auto& nested = classes[index];
            if (canonical_classes.at(index) == selected &&
                (!nested.incomplete || nested.enum_base != frontend::Token::Kind::none) &&
                visible(index)) {
                definition_visible = true;
                break;
            }
        }
    }
    if (require_definition && !definition_visible)
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "member type definition is not visible"});
    const auto& declaration = classes[selected.index()];
    InstanceKey key{};
    key.declaration = {kind, frontend::ast::Declaration::Index{static_cast<u32>(selected.index() + 1)}};
    key.definition_lookup = {declaration.span.file, declaration.span.offset};
    auto [request, inserted] = request_instance(std::move(key), span);
    const auto id = ensure_class_slot(request);
    if (dependent_owner) record_dependent_class(id, span);
    return std::optional<Type>{Type{id, 0}};
}

void ast_lowerer::suggest_import(core::Error& error, SourceSpan definition, SourceSpan use, bool exported) const {
    const auto suggestions = frontend::import_suggestions(sources, use, definition, exported);
    if (suggestions.empty()) return;
    error.add_label(definition, exported ? "exported declaration is not imported here" : "module declaration is not imported here");
    for (const auto& directive : suggestions) {
        error.append_message("; add " + directive);
        error.add_help("Add `" + directive + "` before this use.");
    }
}

bool ast_lowerer::declaration_is_visible(frontend::ast::Declaration::ID declaration, frontend::SourceFile::ID use_file,
                                         usize use_offset) const {
    bool exported = false;
    bool allow_forward = false;
    if (declaration.kind == context.declarations.kind<frontend::ast::decl::Function>()) {
        const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
        if (declaration.index.index() >= functions.size()) return false;
        exported = functions[declaration.index.index()].exported;
        allow_forward = true;
    } else if (declaration.kind == context.declarations.kind<frontend::ast::decl::Class>()) {
        const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
        if (declaration.index.index() >= classes.size()) return false;
        const auto& cls = classes[declaration.index.index()];
        if (cls.private_owner.file && (use_file != cls.private_owner.file || use_offset < cls.private_owner.offset ||
            use_offset - cls.private_owner.offset >= cls.private_owner.length)) return false;
        exported = cls.exported;
        allow_forward = true;
    } else return false;
    return visibility.visible_at(declaration.span, exported,
        SourceSpan{use_offset, 0, use_file}, allow_forward);
}

core::Result<const frontend::ast::NamedConcept*> ast_lowerer::lookup_concept(IdentifierTable::Symbol name, SourceSpan span) const {
    const frontend::ast::NamedConcept* result = nullptr;
    for (const auto& entry : context.concepts) {
        if (entry.name != name) continue;
        if (!visibility.visible_at(entry.span, entry.exported, span, true)) continue;
        if (result) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "ambiguous concept"});
        result = &entry;
    }
    if (!result) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "unknown concept: " + std::string(sources.identifier_table().find(name))});
    return result;
}

core::Result<std::vector<core::SourceLabel>> ast_lowerer::unsatisfied_requirements(
    const frontend::ast::decl::Function& declaration, TypeSubstitution substitution) {
    std::vector<core::SourceLabel> failures;
    const auto& interner = sources.identifier_table();
    const auto type_list = [&](const std::vector<frontend::ast::Type::ID>& types, TypeSubstitution subst,
                               SourceSpan span) -> core::Result<std::vector<Type>> {
        std::vector<Type> result;
        for (auto type : types) {
            const auto* syntax = type_syntax(type);
            if (syntax && syntax->pack_expansion) {
                if (syntax->kind != frontend::ast::TypeSyntax::Kind::TemplateParameter ||
                    syntax->pointer_depth || !syntax->suffixes.empty() ||
                    syntax->qualifier != frontend::Token::Kind::none)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "only bare type pack expansion is supported here"});
                usize index = 0;
                while (index < subst.parameters.size() && subst.parameters[index].name != syntax->name) ++index;
                if (index >= subst.arguments.size() || subst.arguments[index].kind != TemplateArgument::Kind::Pack)
                    return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "expansion requires a type parameter pack"});
                for (const auto& element : subst.arguments[index].elements) {
                    auto resolved = materialize_type(element.type, span);
                    if (!resolved) return std::unexpected(resolved.error());
                    result.push_back(*resolved);
                }
                continue;
            }
            auto resolved = resolve_type(type, subst, span);
            if (!resolved) return std::unexpected(resolved.error());
            result.push_back(*resolved);
        }
        return result;
    };
    auto evaluate_predicate = [&](const auto& reference) -> core::Result<std::vector<core::SourceLabel>> {
        auto concept_decl = lookup_concept(reference.name, reference.span);
        if (!concept_decl) return std::unexpected(concept_decl.error());
        const auto& params = context.template_parameter_lists.at((*concept_decl)->parameters.index()).parameters;
        std::vector<TemplateArgument> args;
        const bool has_values = std::any_of(params.begin(), params.end(), [](const auto& parameter) {
            return parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value;
        });
        if (has_values) {
            using P = frontend::ast::TemplateParameterList::Parameter;
            usize next = 0;
            for (const auto& parameter : params) {
                const auto bind = [&](frontend::ast::Type::ID syntax) -> core::Result<TemplateArgument> {
                    if (parameter.kind == P::Kind::Value) {
                        auto expected = resolve_type(parameter.value_type, {args, params}, reference.span);
                        if (!expected) return std::unexpected(expected.error());
                        return resolve_value_argument(syntax, *expected, substitution, reference.span);
                    }
                    auto type = resolve_type(syntax, substitution, reference.span);
                    if (!type) return std::unexpected(type.error());
                    return TemplateArgument{.type = canonical_type(*type)};
                };
                if (parameter.pack) {
                    TemplateArgument pack{.kind = TemplateArgument::Kind::Pack};
                    while (next < reference.arguments.size()) {
                        auto element = bind(reference.arguments[next++]);
                        if (!element) return std::unexpected(element.error());
                        pack.elements.push_back(std::move(*element));
                    }
                    args.push_back(std::move(pack));
                } else if (next < reference.arguments.size()) {
                    auto argument = bind(reference.arguments[next++]);
                    if (!argument) return std::unexpected(argument.error());
                    args.push_back(std::move(*argument));
                } else if (parameter.default_type) {
                    auto argument = resolve_template_default(parameter, {args, params});
                    if (!argument) return std::unexpected(argument.error());
                    args.push_back(std::move(*argument));
                } else break;
            }
            if (args.size() != params.size() || next != reference.arguments.size())
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, reference.span, "incorrect concept template argument count"});
        } else {
            auto supplied = type_list(reference.arguments, substitution, reference.span);
            if (!supplied) return std::unexpected(supplied.error());
            usize next = 0;
            for (const auto& parameter : params) {
                if (parameter.pack) {
                    TemplateArgument pack{.kind = TemplateArgument::Kind::Pack};
                    while (next < supplied->size())
                        pack.elements.push_back(TemplateArgument{.type = canonical_type((*supplied)[next++])});
                    args.push_back(std::move(pack));
                } else if (next < supplied->size()) {
                    args.push_back(TemplateArgument{.type = canonical_type((*supplied)[next++])});
                } else if (parameter.default_type) {
                    auto argument = resolve_template_default(parameter, {args, params});
                    if (!argument) return std::unexpected(argument.error());
                    args.push_back(std::move(*argument));
                } else break;
            }
            if (args.size() != params.size() || next != supplied->size()) {
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, reference.span, "incorrect concept template argument count"});
            }
        }
        const instantiation::LookupPoint lookup{reference.span.file, reference.span.offset};
        for (const auto& active : active_concepts) {
            if (active.declaration == *concept_decl && active.arguments == args && active.lookup == lookup) {
                if (concept_negation_depth != active.negation_depth) {
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, reference.span, "negated recursive concept evaluation"});
                }
                return std::vector<core::SourceLabel>{};
            }
        }
        // The root evaluation is independent of any outer coinductive
        // assumption. In nested checks even a previously completed result
        // could mask a recursive edge (especially one through negation).
        const bool cacheable = active_concepts.empty() && concept_layout_depth == 0;
        const auto functions_count = context.declarations.pool<frontend::ast::decl::Function>().size();
        if (cacheable && (concept_cache_class_count != program.classes.size() ||
                          concept_cache_function_count != functions_count)) {
            invalidate_concepts();
            concept_cache_class_count = program.classes.size();
            concept_cache_function_count = functions_count;
        }
        ConceptKey key {*concept_decl, args, lookup};
        if (cacheable) {
            if (const auto found = completed_concepts.find(key); found != completed_concepts.end())
                return found->second;
        }
        const auto epoch = concept_cache_epoch;
        active_concepts.push_back({*concept_decl, args, lookup, concept_negation_depth});
        auto expanded = declaration;
        // A named predicate is evaluated at its occurrence, independently of
        // the concept definition and the caller of the constrained function.
        expanded.span = reference.span;
        LookupGuard evaluation_lookup(instantiation_lookup, reference.span);
        expanded.concept_references.clear();
        expanded.constraint_terms.clear();
        expanded.requirements = (*concept_decl)->requirements;
        auto rejected = unsatisfied_requirements(expanded, TypeSubstitution{args, params, {}, {}});
        active_concepts.pop_back();
        if (cacheable && rejected && epoch == concept_cache_epoch &&
            concept_cache_class_count == program.classes.size() &&
            concept_cache_function_count == context.declarations.pool<frontend::ast::decl::Function>().size()) {
            // Both success and non-satisfaction are final at a root. Never
            // cache ill-formed evaluations or provisional nested results.
            if (completed_concepts.size() >= 4096) invalidate_concepts();
            completed_concepts.emplace(std::move(key), *rejected);
        }
        return rejected;
    };
    if (!declaration.constraint_terms.empty()) {
        using Kind = frontend::ast::decl::Function::ConstraintTerm::Kind;
        const auto evaluate = [&](auto && self, usize index) -> core::Result<std::vector<core::SourceLabel>> {
            const auto term = declaration.constraint_terms.at(index);
            if (term.kind == Kind::Predicate) return evaluate_predicate(declaration.concept_references.at(term.left));
            if (term.kind == Kind::Not) {
                ++concept_negation_depth;
                auto result = self(self, term.left);
                --concept_negation_depth;
                if (!result) return result;
                if (!result->empty()) return std::vector<core::SourceLabel>{};
                return std::vector<core::SourceLabel>{{declaration.span, "negated concept was satisfied"}};
            }
            auto left = self(self, term.left);
            if (!left) return left;
            if (term.kind == Kind::And && !left->empty()) return left;
            if (term.kind == Kind::Or && left->empty()) return left;
            auto right = self(self, term.right);
            if (!right) return right;
            if (term.kind == Kind::Or && !right->empty()) right->insert(right->end(), left->begin(), left->end());
            return right;
        };
        auto rejected = evaluate(evaluate, declaration.constraint_terms.size() - 1);
        if (!rejected) return rejected;
        failures = std::move(*rejected);
    } else {
        for (const auto& reference : declaration.concept_references) {
            auto rejected = evaluate_predicate(reference);
            if (!rejected) return rejected;
            failures.insert(failures.end(), rejected->begin(), rejected->end());
        }
    }
    for (const auto& requirement : declaration.requirements) {
        const auto evaluation_span = declaration.span;
        if (requirement.expression.kind) {
            auto result = evaluate_constant_expression(requirement.expression, builtin_type(frontend::Token::Kind::kw_bool),
                requirement.expression_scope, substitution, requirement.span, evaluation_span);
            if (!result) return std::unexpected(result.error());
            if (result->integer == "0") failures.push_back({requirement.span, "Boolean requirement is false"});
            continue;
        }
        if (!requirement.name && requirement.owner_type && !requirement.required_member_type) {
            // A direct named type requirement may ask for a capability supplied
            // by the target's declaration environment, without constructing a
            // runtime class or allowing that marker in ordinary object types.
            const auto* syntax = type_syntax(requirement.owner_type);
            using S = frontend::ast::TypeSyntax;
            using K = frontend::Token::Kind;
            if (syntax && syntax->kind == S::Kind::Named && !syntax->pointer_depth && !syntax->member_type &&
                syntax->reference_kind == K::none && syntax->qualifier == K::none && syntax->template_arguments.empty() &&
                syntax->suffixes.empty() && sources.has_target_type(interner.find(syntax->name))) continue;
        }
        auto target = resolve_type(requirement.owner_type, substitution, evaluation_span);
        if (!requirement.name && requirement.owner_type) {
            if (!target) {
                failures.push_back({requirement.span, "required type is not visible"});
                continue;
            }
            if (requirement.required_member_type) {
                const auto* definition = program.find(target->class_type);
                bool present = false;
                if (definition && !target->pointer_depth && !target->reference_access &&
                    definition->declaration.index && !definition->incomplete) {
                    const frontend::ast::decl::Class::ID owner{
                        static_cast<u32>(definition->declaration.index.index() + 1)};
                    const auto member = sources.identifier_table().intern(std::string(interner.find(definition->name)) +
                        "::" + std::string(interner.find(requirement.required_member_type)));
                    // Only the selected specialization supplies member types.
                    const auto arguments = definition->template_arguments;
                    for (const auto& alias : context.type_aliases) {
                        if (alias.enclosing_class != owner || alias.name != member ||
                            !selected_member_alias_visible(alias, *program.find(target->class_type), evaluation_span,
                                type_syntax_depends_on_parameters(requirement.owner_type, substitution))) continue;
                        const auto& params = context.template_parameter_lists.at(alias.template_parameters.index()).parameters;
                        if (params.size() != alias.enclosing_parameter_count ||
                            arguments.size() != params.size()) continue;
                        LookupGuard alias_lookup(instantiation_lookup, usage_lookup(evaluation_span));
                        DependentArgumentsGuard dependent_guard(active_dependent_arguments, arguments);
                        auto resolved = resolve_type(alias.target, {arguments, params, owner}, alias.span);
                        if (!resolved) continue;
                        bool valid = true;
                        for (auto part : alias.alternatives)
                            if (!resolve_type(part, {arguments, params, owner}, alias.span)) { valid = false; break; }
                        present = valid;
                        if (present) break;
                    }
                    if (!present) {
                        auto nested = resolve_member_class(*target, requirement.required_member_type, evaluation_span, false,
                            type_syntax_depends_on_parameters(requirement.owner_type, substitution));
                        if (!nested) return std::unexpected(nested.error());
                        present = nested->has_value();
                    }
                }
                if (!present) failures.push_back({requirement.span, "required member type is not visible"});
            }
            continue;
        }
        if (!target) return std::unexpected(target.error());
        auto parameters = type_list(requirement.parameters, substitution, evaluation_span);
        if (!parameters) return std::unexpected(parameters.error());
        auto results = type_list(requirement.results, substitution, evaluation_span);
        if (!results) return std::unexpected(results.error());
        auto raised = type_list(requirement.failures, substitution, evaluation_span);
        if (!raised) return std::unexpected(raised.error());
        const auto failure_matches = [&](const std::vector<Type>& actual) {
            return (requirement.any_additional_failures || actual.size() == raised->size()) &&
                std::all_of(raised->begin(), raised->end(), [&](Type required) {
                    return std::find(actual.begin(), actual.end(), required) != actual.end();
                });
        };
        const auto flatten = [&](std::vector<Type>& types) {
            std::vector<Type> flat;
            for (auto type : types) {
                const auto* def = program.find(type.class_type);
                if (!type.pointer_depth && !type.reference_access && def && def->result_type)
                    flat.insert(flat.end(), def->result_alternatives.begin(), def->result_alternatives.end());
                else flat.push_back(type);
            }
            types = std::move(flat);
        };
        flatten(*results);
        if (results->empty()) results->push_back(builtin_type(frontend::Token::Kind::kw_void));

        const auto* definition = program.find(target->class_type);
        const std::string name{interner.find(requirement.name)};
        const std::string target_name = definition ? std::string{interner.find(definition->name)} : "<unknown>";
        std::vector<std::string> rejections;
        const auto reject = [&](std::string reason) {
            if (std::find(rejections.begin(), rejections.end(), reason) == rejections.end())
                rejections.push_back(std::move(reason));
        };
        usize witnesses = 0;
        bool deleted = false;
        bool constructor_failure_match = true;
        const auto* constructor_owner = type_syntax(requirement.owner_type);
        const bool construction = constructor_owner &&
            constructor_owner->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter &&
            constructor_owner->name == requirement.name && !requirement.has_receiver &&
            requirement.results.empty();
        if (construction) {
            if (!is_void_type(*target) && (target->pointer_depth || builtin_kind(*target) != frontend::Token::Kind::none)) {
                if (parameters->empty() || (parameters->size() == 1 &&
                    implicit_conversion_rank(parameters->front(), *target))) {
                    if (failure_matches({})) witnesses = 1;
                    else reject("constructor failure set does not match");
                }
                else reject("no permitted primitive construction");
            } else if (definition && !definition->result_type && !definition->incomplete) {
                // The constructor target is a previously substituted type identity,
                // not an unqualified name looked up at the caller. Its complete
                // declaration supplies the object layout; operation lookup remains
                // confined to that class and the predicate's lexical environment.
                if (auto completed = complete_class(*target, definition->span); !completed) {
                    reject("class definition is unavailable");
                } else {
                    const auto cls = *program.find(target->class_type);
                    struct Match { frontend::ast::decl::Function::ID id; std::vector<usize> ranks; };
                    std::vector<Match> matches;
                    bool has_constructor = false;
                    for (auto id : cls.methods) {
                        const auto& method = function(id);
                        if (method.kind != frontend::ast::decl::Function::Kind::Constructor) continue;
                        has_constructor = true;
                        const auto& list = context.parameter_lists.at(method.parameters.index());
                        if (list.types.size() != parameters->size() ||
                            !context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) continue;
                        const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
                        const auto& generic = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
                        const TypeSubstitution witness{cls.template_arguments, generic, owner.id};
                        auto actual = type_list(list.types, witness, method.span);
                        if (!actual) continue;
                        Match match{id, {}};
                        for (usize i = 0; i < actual->size(); ++i) {
                            auto rank = implicit_conversion_rank((*parameters)[i], (*actual)[i]);
                            if (!rank) break;
                            match.ranks.push_back(*rank);
                        }
                        if (match.ranks.size() == parameters->size()) matches.push_back(std::move(match));
                    }
                    for (const auto& match : matches) {
                        bool dominated = false;
                        for (const auto& other : matches) {
                            if (other.id == match.id || other.ranks == match.ranks) continue;
                            if (std::equal(other.ranks.begin(), other.ranks.end(), match.ranks.begin(),
                                [](usize a, usize b) { return a <= b; })) { dominated = true; break; }
                        }
                        if (dominated) continue;
                        ++witnesses;
                        const auto& method = function(match.id);
                        if (!method.body.kind || (method.private_member && declaration.owner_class != method.owner_class)) {
                            deleted = true;
                            continue;
                        }
                        const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
                        const auto& generic = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
                        const TypeSubstitution witness {cls.template_arguments, generic, owner.id};
                        auto actual_raised = type_list(method.failure_types, witness, method.span);
                        if (!actual_raised || !failure_matches(*actual_raised)) {
                            reject("constructor failure set does not match");
                            constructor_failure_match = false;
                        }
                    }
                    if (!has_constructor && parameters->empty()) {
                        auto defaults = default_construction_failures(*target, evaluation_span);
                        if (!defaults) reject("generated default construction is unavailable");
                        else if (failure_matches(*defaults)) witnesses = 1;
                        else reject("constructor failure set does not match");
                    }
                    if (!witnesses) reject("no viable constructor");
                    if (deleted) reject("selected constructor is deleted or inaccessible");
                }
            } else reject("target is not a constructible object type");
        } else if (!requirement.owner_type) {
            const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
            const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
            for (usize index = 0; index < functions.size(); ++index) {
                const auto& operation = functions[index];
                if (operation.name != requirement.name || operation.owner_class || operation.has_receiver || operation.forward_declaration) continue;
                if (!declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, operation.span}, declaration.span.file, declaration.span.offset)) continue;
                const auto& params = context.parameter_lists.at(operation.parameters.index());
                const auto& generic = context.template_parameter_lists.at(operation.template_parameters.index()).parameters;
                if (params.types.size() != parameters->size()) continue;
                std::vector<TemplateArgument> deduced(generic.size());
                bool viable = true;
                for (usize i = 0; i < generic.size(); ++i) {
                    if (generic[i].pack || generic[i].kind != frontend::ast::TemplateParameterList::Parameter::Kind::Type) {
                        viable = false;
                        break;
                    }
                    for (usize j = 0; j < params.types.size(); ++j) {
                        const auto* syntax = type_syntax(params.types[j]);
                        if (!syntax || syntax->kind != frontend::ast::TypeSyntax::Kind::TemplateParameter ||
                            syntax->name != generic[i].name || syntax->pointer_depth) continue;
                        const auto actual = canonical_type((*parameters)[j]);
                        if (deduced[i].type.class_type && deduced[i].type != actual) viable = false;
                        deduced[i].type = actual;
                    }
                    if (!deduced[i].type.class_type) viable = false;
                }
                if (!viable) continue;
                const TypeSubstitution witness{deduced, generic};
                auto actual = type_list(params.types, witness, operation.span);
                bool qualifiers_match = true;
                for (usize i = 0; i < params.types.size(); ++i) {
                    const auto* lhs = type_syntax(params.types[i]);
                    const auto* rhs = i < requirement.parameters.size() ? type_syntax(requirement.parameters[i]) : nullptr;
                    qualifiers_match &= (lhs && lhs->qualifier == frontend::Token::Kind::kw_mut) == (rhs && rhs->qualifier == frontend::Token::Kind::kw_mut);
                }
                if (!qualifiers_match) { reject("parameter mutability does not match"); continue; }
                if (!actual || *actual != *parameters) { reject("ordinary parameter types do not match"); continue; }
                auto actual_results = type_list(operation.return_alternatives, witness, operation.span);
                auto actual_raised = type_list(operation.failure_types, witness, operation.span);
                if (actual_results) flatten(*actual_results);
                if (actual_results && actual_results->empty()) actual_results->push_back(builtin_type(frontend::Token::Kind::kw_void));
                if (!actual_results || !actual_raised || *actual_results != *results || !failure_matches(*actual_raised)) { reject("return form does not match"); continue; }
                auto rejected = unsatisfied_requirements(operation, witness);
                if (!rejected) return rejected;
                if (!rejected->empty()) continue;
                ++witnesses;
                deleted |= !operation.body.kind && !operation.external;
            }
        } else if (definition && !target->pointer_depth && !target->reference_access && !definition->result_type) {
            const auto qualified = target_name + "::" + name;
            auto operations = definition->methods;
            // The bootstrap represents type-associated static functions as qualified
            // namespace-scope functions (e.g. usize::to_string). They are visible
            // only in the constrained declaration's definition environment.
            if (!requirement.has_receiver) {
                const auto& functions = context.declarations.pool<frontend::ast::decl::Function>();
                const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
                for (usize index = 0; index < functions.size(); ++index) {
                    const auto& operation = functions[index];
                    if (operation.owner_class || operation.has_receiver || interner.find(operation.name) != qualified)
                        continue;
                    const frontend::ast::Declaration::ID id{kind,
                        frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}, operation.span};
                    if (declaration_is_visible(id, declaration.span.file, declaration.span.offset))
                        operations.push_back(operation.id);
                }
            }
            for (auto id : operations) {
                const auto& method = function(id);
                if (interner.find(method.name) != qualified ||
                    method.kind != frontend::ast::decl::Function::Kind::Ordinary ||
                    (method.private_member && declaration.owner_class != method.owner_class)) continue;
                if (method.has_receiver != requirement.has_receiver) {
                    reject("static/instance receiver does not match");
                    continue;
                }
                if (method.has_receiver && !method.receiver_deduced &&
                    method.receiver_mutable != requirement.receiver_mutable) {
                    reject("receiver mutability does not match");
                    continue;
                }
                // This bootstrap does not yet instantiate member-function templates.
                if (!context.template_parameter_lists.at(method.template_parameters.index()).parameters.empty()) {
                    reject("generic member witnesses are not supported");
                    continue;
                }
                const auto& method_params = context.parameter_lists.at(method.parameters.index());
                if (method_params.types.size() != parameters->size()) {
                    reject("ordinary parameter count does not match");
                    continue;
                }
                std::vector<std::pair<IdentifierTable::Symbol, bool>> mutabilities;
                if (method.receiver_deduced)
                    mutabilities.emplace_back(sources.identifier_table().intern("this"), requirement.receiver_mutable);
                for (usize i = 0; i < method_params.types.size(); ++i) {
                    const auto* syntax = type_syntax(method_params.types[i]);
                    if (syntax && syntax->qualifier == frontend::Token::Kind::kw_auto &&
                        syntax->qualifier_source == method_params.names[i])
                        mutabilities.emplace_back(method_params.names[i], (*parameters)[i].reference_access == 2);
                }
                TypeSubstitution witness{{}, {}, {}, mutabilities};
                if (method.owner_class) {
                    const auto& owner = context.declarations.pool<frontend::ast::decl::Class>().at(method.owner_class.index());
                    const auto& owner_params = context.template_parameter_lists.at(owner.template_parameters.index()).parameters;
                    witness = TypeSubstitution{definition->template_arguments, owner_params, owner.id, mutabilities};
                }
                LookupGuard witness_lookup(instantiation_lookup, witness.parameters.empty() ? SourceSpan{} : usage_lookup(declaration.span));
                auto actual_parameters = type_list(method_params.types, witness, method.span);
                if (!actual_parameters || *actual_parameters != *parameters) {
                    reject("ordinary parameter types do not match");
                    continue;
                }
                bool qualifiers_match = true;
                for (usize i = 0; i < method_params.types.size(); ++i) {
                    const auto* lhs = type_syntax(method_params.types[i]);
                    const auto* rhs = i < requirement.parameters.size() ? type_syntax(requirement.parameters[i]) : nullptr;
                    if (lhs && lhs->qualifier == frontend::Token::Kind::kw_auto) continue;
                    qualifiers_match &= (lhs && lhs->qualifier == frontend::Token::Kind::kw_mut) == (rhs && rhs->qualifier == frontend::Token::Kind::kw_mut);
                }
                if (!qualifiers_match) { reject("parameter mutability does not match"); continue; }
                auto actual_results = type_list(method.return_alternatives, witness, method.span);
                auto actual_raised = type_list(method.failure_types, witness, method.span);
                if (!actual_results || !actual_raised) {
                    reject("operation return form could not be resolved");
                    continue;
                }
                flatten(*actual_results);
                if (actual_results->empty()) actual_results->push_back(builtin_type(frontend::Token::Kind::kw_void));
                if (*actual_results != *results || !failure_matches(*actual_raised)) {
                    reject("return form does not match");
                    continue;
                }
                // A witness is eligible only when its own constraint is satisfied.
                auto rejected = unsatisfied_requirements(method, witness);
                if (!rejected) return rejected;
                if (!rejected->empty()) continue;
                ++witnesses;
                deleted |= !method.body.kind && !method.external;
            }
        }
        if (witnesses == 1 && !deleted && constructor_failure_match) continue;
        std::string cause;
        if (witnesses > 1) cause = "matching operations are ambiguous";
        else if (deleted) cause = construction ? "selected constructor is deleted or inaccessible" : "matching operation is deleted";
        else if (rejections.empty()) cause = "no accessible operation with that name";
        else {
            for (const auto& rejection : rejections) {
                if (!cause.empty()) cause += "; ";
                cause += rejection;
            }
        }
        std::string signature = (requirement.owner_type ? target_name + "::" : "") + name + "(";
        if (requirement.has_receiver) signature += requirement.receiver_mutable ? "mut this" : "this";
        const auto append_types = [&](const std::vector<Type>& types,
                                      const std::vector<frontend::ast::Type::ID>& syntax_types,
                                      std::string_view separator) {
            for (usize index = 0; index < types.size(); ++index) {
                if (index) signature += separator;
                const auto type = types[index];
                if (type.reference_access == 2) signature += "mut ";
                const auto* cls = program.find(type.class_type);
                const auto* syntax = index < syntax_types.size() ? type_syntax(syntax_types[index]) : nullptr;
                // Prefer the required declaration's spelling (e.g. std::string) to an expanded alias.
                if (syntax && syntax->kind == frontend::ast::TypeSyntax::Kind::Named &&
                    syntax->name && syntax->template_arguments.empty())
                    signature += interner.find(syntax->name);
                else
                    signature += cls ? interner.find(cls->name) : std::string_view{"<unknown>"};
                for (u32 depth = type.reference_access ? 1 : 0; depth < type.pointer_depth; ++depth)
                    signature += "*";
                if (type.reference_access) signature += "&";
            }
        };
        if (!parameters->empty()) {
            if (requirement.has_receiver) signature += ", ";
            append_types(*parameters, requirement.parameters, ", ");
        }
        signature += ") -> ";
        append_types(*results, requirement.results, " | ");
        if (!raised->empty() || requirement.any_additional_failures) {
            signature += " ! ";
            append_types(*raised, requirement.failures, " | ");
            if (requirement.any_additional_failures) signature += raised->empty() ? "var" : " | var";
        }
        const auto* owner_syntax = type_syntax(requirement.owner_type);
        failures.push_back({requirement.span, std::string{interner.find(declaration.name)} + " [" +
            (owner_syntax ? std::string{interner.find(owner_syntax->name)} + " = " + target_name : "free operation") + "]: required " + signature + ": " + cause});
    }
    return failures;
}

} // namespace intermediate
