#include "intermediate/ast_lowerer.hpp"
#include "intermediate/debug_view.hpp"
#include "intermediate/source_rebase.hpp"
#include "intermediate/type/class_identity.hpp"
#include "frontend/ast/decl/variable.hpp"
#include <algorithm>
#include "intermediate/instantiation/instantiator.hpp"

#include <limits>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include "frontend/token_name.hpp"

namespace intermediate {

Program::Program(IdentifierTable& identifiers) : identifiers(identifiers) {
    constexpr std::array builtin_types{
        frontend::Token::Kind::kw_void, frontend::Token::Kind::kw_bool,
        frontend::Token::Kind::kw_i08, frontend::Token::Kind::kw_i16, frontend::Token::Kind::kw_i32,
        frontend::Token::Kind::kw_i64, frontend::Token::Kind::kw_i128,
        frontend::Token::Kind::kw_u08, frontend::Token::Kind::kw_u16, frontend::Token::Kind::kw_u32,
        frontend::Token::Kind::kw_u64, frontend::Token::Kind::kw_u128,
        frontend::Token::Kind::kw_ptrdiff, frontend::Token::Kind::kw_usize,
        frontend::Token::Kind::kw_f32, frontend::Token::Kind::kw_f64,
        frontend::Token::Kind::kw_char, frontend::Token::Kind::kw_wchar, frontend::Token::Kind::kw_dchar
    };

    for (frontend::Token::Kind type : builtin_types) {
        std::string name{frontend::token_name(type)};
        if (name.starts_with("kw_")) {
            name.erase(0, 3);
        }
        register_builtin(type, identifiers.intern(name));
    }
}

const Function* Program::find(Function::ID id) const noexcept {
    if (!id || id.index() >= functions.size()) {
        return nullptr;
    }

    return &functions[id.index()];
}

const ClassDefinition* Program::find(Class::ID id) const noexcept {
    if (!id || id.index() >= classes.size()) {
        return nullptr;
    }

    return &classes[id.index()];
}

const ClassDefinition* Program::find_builtin(frontend::Token::Kind type) const noexcept {
    for (const ClassDefinition& definition : classes) {
        if (!definition.scoped_enum && definition.builtin_type == type) {
            return &definition;
        }
    }
    return nullptr;
}

Class::ID Program::register_builtin(frontend::Token::Kind type, IdentifierTable::Symbol name) {
    if (const ClassDefinition* existing = find_builtin(type)) {
        return existing->id;
    }
    if (classes.size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("IR builtin type registry exhausted");
    }
    const Class::ID id{static_cast<u32>(classes.size() + 1)};
    ClassDefinition& definition = classes.emplace_back();
    definition.id = id;
    definition.name = name;
    definition.builtin_type = type;
    return id;
}

Type Program::result_storage_type(Type result, usize index) const {
    const auto* definition = find(result.class_type);
    auto type = definition->result_alternatives.at(index);
    if (definition->failure_transport && index != 0)
        ++type.pointer_depth;
    return type;
}

Class::ID Program::register_result_type(std::vector<Type> alternatives, IdentifierTable::Symbol name, bool failure_transport) {
    for (const ClassDefinition& definition : classes) {
        if (definition.result_type && definition.failure_transport == failure_transport && definition.result_alternatives == alternatives) {
            return definition.id;
        }
    }

    if (classes.size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("IR result type registry exhausted");
    }

    const Class::ID id{static_cast<u32>(classes.size() + 1)};
    classes.emplace_back();
    ClassDefinition& definition = classes.back();
    definition.id = id;
    definition.name = name;
    definition.result_type = true;
    definition.failure_transport = failure_transport;
    definition.result_alternatives = std::move(alternatives);
    return id;
}

ast_lowerer::ast_lowerer(frontend::ast::ast_context& context, frontend::SourceFileTable& sources,
                         core::Diagnostics& diagnostics, Instantiator& instantiator, Program& program)
    : context(context), sources(sources), diagnostics(diagnostics), instantiator(instantiator), program(program),
      function_names(context.declarations.pool<frontend::ast::decl::Function>()),
      class_names(context.declarations.pool<frontend::ast::decl::Class>()), visibility(sources) {}

struct ast_lowerer::ReplayState {
    std::vector<Function::ID> functions;
    ClassInstanceSlots classes;
    std::vector<frontend::ast::decl::Class::ID> canonical;
    std::vector<ClassSelection> selections;
    std::vector<DependentMemberClass> dependent_members;
    std::unordered_map<InstanceKey, FailureInference, InstanceKey::Hash> inferred;
    std::vector<std::optional<EvaluatedConstant>> constants;
    std::vector<SharedStorage> storage;
    std::vector<ExplicitFunctionSpecialization> specializations;
    usize lambda_count{};
};

std::shared_ptr<const ast_lowerer::ReplayState> ast_lowerer::capture_replay() const {
    // Completed concept keys contain pointers into the revision-local AST;
    // never transfer them. Synthetic closure AST handles are not portable
    // across a regenerated AST and are excluded from dirty replay.
    return std::make_shared<const ReplayState>(ReplayState{
        instance_to_function, instance_to_class, canonical_classes, class_selections,
        dependent_member_classes, inferred_failures, constant_values, shared_storage,
        function_specializations, lambda_closures.size()});
}

std::shared_ptr<const ast_lowerer::ReplayState> ast_lowerer::rebase_replay(
    const ReplayState& previous,const SourceRebase& translation) {
    auto state=std::make_shared<ReplayState>(previous);
    for (auto& member:state->dependent_members)
        if (!translation.span(member.formation) || !translation.span(member.lexical_scope)) return {};
    for (auto& selected:state->selections)
        if (!translation.arguments(selected.arguments) || !translation.arguments(selected.bindings)) return {};
    for (auto& storage:state->storage)
        if (!translation.span(storage.function.span) || !translation.span(storage.declaration) ||
            !translation.arguments(storage.arguments)) return {};
    for (auto& specialization:state->specializations)
        if (!translation.arguments(specialization.arguments)) return {};
    for (auto& value:state->constants)
        if (value && value->pointer && !translation.pointer(*value->pointer)) return {};
    state->inferred.clear();
    for (const auto& [old_key,value]:previous.inferred) {
        auto key=old_key;
        if (!translation.key(key) || !state->inferred.emplace(std::move(key),value).second) return {};
    }
    return state;
}

bool ast_lowerer::replay_bodies(const ReplayState& previous,
    std::span<const usize> dirty_declarations, std::stop_token stop,
    std::vector<Function::ID>& rebuilt, std::string* rejection) {
    const auto reject = [&](std::string reason) {
        if (rejection) *rejection = std::move(reason);
        return false;
    };
    cancellation = stop;
    if (!context.abstract_spaces.empty() || !program.abstract_spaces.empty() ||
        !context.abstract_classes.empty() || !program.abstract_fields.empty() ||
        std::any_of(context.declarations.pool<frontend::ast::decl::Function>().begin(),
            context.declarations.pool<frontend::ast::decl::Function>().end(),
            [](const auto& declaration) { return declaration.abstract_contract; }))
        return reject("abstract contract replay requires full proof-model reconstruction");
    instance_to_function = previous.functions;
    instance_to_class = previous.classes;
    canonical_classes = previous.canonical;
    class_selections = previous.selections;
    dependent_member_classes = previous.dependent_members;
    inferred_failures = previous.inferred;
    constant_values = previous.constants;
    evaluating_constants.resize(constant_values.size());
    shared_storage = previous.storage;
    function_specializations = previous.specializations;
    if (stop.stop_requested()) return reject("cancelled");
    const auto kind = context.declarations.kind<frontend::ast::decl::Function>();
    const auto count = instantiator.requests().size();
    std::vector<bool> found(dirty_declarations.size());
    for (usize index = 0; index < count; ++index) {
        const auto request = instantiator.requests().at(index);
        if (request.key.declaration.kind != kind) continue;
        auto at = std::find(dirty_declarations.begin(), dirty_declarations.end(), request.key.declaration.index.index());
        if (at == dirty_declarations.end()) continue;
        if (stop.stop_requested() || index >= instance_to_function.size() || !instance_to_function[index] ||
            !request.key.owner_arguments.empty() || !request.key.template_arguments.empty()) return reject("dirty body instance shape unsupported");
        found[static_cast<usize>(at - dirty_declarations.begin())] = true;
        const auto slot = instance_to_function[index];
        std::string instance_failure;
        if (!instantiator.replay(request.id, [this](Instantiator&, InstanceRequest::ID id) {
                return lower_instance(id);
            }, &instance_failure)) {
            // Explain which actual semantic queries disappeared. The rejected
            // private instance is never published or used for native emission.
            const auto& observed = instantiator.get(request.id).dependencies;
            for (const auto prior : request.dependencies) {
                if (std::find(observed.begin(), observed.end(), prior) != observed.end()) continue;
                const auto& missing = instantiator.get(prior);
                const auto& declaration = missing.key.declaration;
                IdentifierTable::Symbol name;
                if (declaration.kind == context.declarations.kind<frontend::ast::decl::Function>())
                    name = context.declarations.pool<frontend::ast::decl::Function>().at(declaration.index.index()).name;
                else if (declaration.kind == context.declarations.kind<frontend::ast::decl::Class>())
                    name = context.declarations.pool<frontend::ast::decl::Class>().at(declaration.index.index()).name;
                if (name) instance_failure += " missing " + std::string(sources.identifier_table().find(name));
                if (missing.use_span.file) instance_failure += " at " + sources.get(missing.use_span.file).canonical_path.filename().string() + ":" + std::to_string(missing.use_span.offset);
                if (instance_failure.size() > 4096) break;
            }
            return reject(instance_failure);
        }
        rebuilt.push_back(slot);
    }
    // A changed graph is not yet a safe retained graph: preserve exact
    // reachability and semantic instance identities by replaying in full.
    if (stop.stop_requested()) return reject("cancelled");
    if (!std::all_of(found.begin(), found.end(), [](bool value) { return value; })) return reject("dirty declaration has no existing instance");
    if (shared_storage.size() != previous.storage.size()) return reject("shared storage changed");
    if (!lambda_closures.empty()) return reject("lambda closure graph changed");
    return true;
}

core::Result<void> ast_lowerer::index_class_identities() {
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    auto identities = nominal_class_identities(context, sources);
    if (!identities) return std::unexpected(identities.error());
    canonical_classes = std::move(*identities);
    // Only qualified class declarations whose parent spelling names a type
    // can be associated types. Most compilations have no competing member
    // spellings at all, so do not allocate a speculative semantic registry.
    std::unordered_set<std::string> type_scopes;
    for (const auto& cls : classes)
        type_scopes.emplace(sources.identifier_table().find(cls.name));
    for (const auto& alias : context.type_aliases)
        type_scopes.emplace(sources.identifier_table().find(alias.name));
    std::unordered_map<std::string, std::vector<usize>> competing_members;
    for (usize index = 0; index < classes.size(); ++index) {
        const auto& cls = classes[index];
        if (cls.specialization || !context.template_parameter_lists.at(cls.template_parameters.index()).parameters.empty()) continue;
        const std::string spelling(sources.identifier_table().find(cls.name));
        const auto separator = spelling.rfind("::");
        if (separator == std::string::npos || !type_scopes.contains(spelling.substr(0, separator))) continue;
        competing_members[spelling.substr(separator + 2)].push_back(index);
    }
    std::vector<usize> associated_candidates;
    for (const auto& [member, group] : competing_members) {
        if (group.size() < 2 || std::all_of(group.begin(), group.end(), [&](usize index) {
            return canonical_classes[index] == canonical_classes[group.front()];
        })) continue;
        associated_candidates.insert(associated_candidates.end(), group.begin(), group.end());
    }
    // Resolve candidate owner types in an isolated registry. Distinct aliases
    // of one semantic owner share one nominal class identity. Iterate only
    // when groups merge, because an associated member can itself own members.
    while (!associated_candidates.empty()) {
        auto probe_context = context;
        Program probe_program = program;
        Instantiator probe_instantiator;
        core::Diagnostics probe_diagnostics;
        ast_lowerer probe(probe_context, sources, probe_diagnostics, probe_instantiator, probe_program);
        probe.canonical_classes = canonical_classes;
        struct Association {
            usize declaration;
            Type owner;
            std::string member;
        };
        std::vector<Association> associations;
        for (auto i : associated_candidates) {
            const auto& cls = classes[i];
            const std::string spelling(sources.identifier_table().find(cls.name));
            const auto separator = spelling.rfind("::");
            if (separator == std::string::npos) continue;
            const auto qualifier = sources.identifier_table().intern(spelling.substr(0, separator));
            const bool type_scope = probe.lookup_class(qualifier, cls.span, false).has_value() ||
                std::any_of(context.type_aliases.begin(), context.type_aliases.end(), [&](const auto& alias) {
                    return alias.name == qualifier && probe.alias_is_visible(alias, cls.span);
                });
            if (!type_scope) continue; // Namespace-qualified classes retain their ordinary identity.
            frontend::ast::TypeSyntax syntax{};
            syntax.kind = frontend::ast::TypeSyntax::Kind::Named;
            syntax.name = qualifier;
            syntax.span = cls.span;
            const auto id = probe_context.types.add_dependent({probe_context.type_syntax.add(std::move(syntax))});
            auto owner = probe.resolve_type(id, {}, cls.span);
            // A bare class-template scope is not a concrete associated owner.
            if (!owner || owner->pointer_depth || owner->reference_access) continue;
            associations.push_back({i, *owner, spelling.substr(separator + 2)});
        }
        std::sort(associations.begin(), associations.end(), [](const auto& left, const auto& right) {
            return left.member < right.member;
        });
        bool changed = false;
        usize group_start = 0;
        for (usize i = 0; i < associations.size(); ++i) {
            const auto& left = associations[i];
            if (i && associations[i - 1].member != left.member) group_start = i;
            for (usize j = group_start; j < i; ++j) {
                const auto& right = associations[j];
                if (left.owner != right.owner) continue;
                auto a = canonical_classes[left.declaration];
                auto b = canonical_classes[right.declaration];
                if (a == b) continue;
                const auto& lhs = classes[a.index()];
                const auto& rhs = classes[b.index()];
                if (lhs.enum_base != rhs.enum_base || lhs.unscoped_enum != rhs.unscoped_enum)
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, lhs.span,
                        "conflicting associated type declarations"});
                if (!lhs.incomplete && !rhs.incomplete) {
                    core::Error error{core::ErrorCode::SemanticError, lhs.span, "multiple definitions of associated class"};
                    error.add_label(rhs.span, "previous definition through equivalent type qualifier");
                    return std::unexpected(std::move(error));
                }
                if ((!lhs.incomplete && rhs.incomplete) ||
                    (lhs.incomplete == rhs.incomplete && a.index() < b.index())) std::swap(a, b);
                for (auto& canonical : canonical_classes)
                    if (canonical == a) canonical = b;
                changed = true;
            }
        }
        if (!changed) break;
    }
    for (const auto& spec : classes) {
        if (!spec.specialization) continue;
        const frontend::ast::decl::Class* primary = nullptr;
        const auto kind = context.declarations.kind<frontend::ast::decl::Class>();
        for (const auto& candidate : classes) {
            if (candidate.specialization || candidate.name != spec.name ||
                (candidate.span.file == spec.span.file && candidate.span.offset >= spec.span.offset)) continue;
            if (declaration_is_visible({kind, frontend::ast::Declaration::Index{static_cast<u32>(candidate.id.index() + 1)}, candidate.span},
                                       spec.span.file, spec.span.offset)) {
                if (primary && canonical_classes[primary->id.index()] != canonical_classes[candidate.id.index()])
                    return std::unexpected(core::Error{core::ErrorCode::AmbiguousSyntax, spec.span,
                        "class specialization has ambiguous primary declarations"});
                if (!primary) primary = &candidate;
            }
        }
        const auto error = [&](std::string message) -> core::Result<void> {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, spec.span, std::move(message)});
        };
        if (!primary || context.template_parameter_lists.at(primary->template_parameters.index()).parameters.empty())
            return error("class specialization requires a previously declared primary class template");
        const auto& base_params = context.template_parameter_lists.at(primary->template_parameters.index()).parameters;
        const auto& params = context.template_parameter_lists.at(spec.template_parameters.index()).parameters;
        using P = frontend::ast::TemplateParameterList::Parameter;
        using S = frontend::ast::TypeSyntax;
        const bool primary_pack = base_params.back().pack;
        const auto count = spec.specialization_arguments.size();
        const auto* last = count ? type_syntax(spec.specialization_arguments.back()) : nullptr;
        const bool expansion = last && last->pack_expansion;
        const usize fixed = count - expansion;
        if ((!primary_pack && (expansion ? fixed > base_params.size() : count != base_params.size())) ||
            (primary_pack && !expansion && fixed < base_params.size() - 1))
            return error("incorrect class specialization pattern count");
        if (std::any_of(params.begin(), params.end(), [](const auto& p) { return p.default_type; }))
            return error("specialization parameters cannot have defaults");
        std::vector<bool> deduced(params.size());
        const auto visit = [&](auto&& self, frontend::ast::Type::ID id, bool expanded) -> core::Result<bool> {
            const auto* syntax = type_syntax(id);
            if (!syntax) return false;
            const bool local_expansion = syntax->pack_expansion;
            bool contains_pack = false;
            if (syntax->kind == S::Kind::TemplateParameter || syntax->kind == S::Kind::ValueParameter) {
                for (usize n = 0; n < params.size(); ++n) {
                    if (params[n].name != syntax->name) continue;
                    if (params[n].pack && !(expanded || local_expansion))
                        return std::unexpected(core::Error{core::ErrorCode::SemanticError, spec.span, "unexpanded pack in specialization pattern"});
                    deduced[n] = true;
                    contains_pack = params[n].pack;
                }
            }
            for (usize n = 0; n < syntax->template_arguments.size(); ++n) {
                const auto child = syntax->template_arguments[n];
                const auto* part = type_syntax(child);
                if (part && part->pack_expansion && n + 1 != syntax->template_arguments.size())
                    return std::unexpected(core::Error{core::ErrorCode::SemanticError, spec.span, "specialization pattern expansion must be last"});
                auto found = self(self, child, expanded || local_expansion);
                if (!found) return std::unexpected(found.error());
                if (!part || !part->pack_expansion) contains_pack |= *found;
            }
            if (local_expansion && !contains_pack)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, spec.span, "specialization expansion requires a deducible pack"});
            return contains_pack;
        };
        for (usize n = 0; n < count; ++n) {
            const auto id = spec.specialization_arguments[n];
            const auto* syntax = type_syntax(id);
            if (syntax && syntax->pack_expansion && n + 1 != count)
                return error("specialization pattern expansion must be last");
            const bool value = syntax && (syntax->kind == S::Kind::ValueLiteral || syntax->kind == S::Kind::ValueParameter);
            if (value != (base_params[std::min(n, base_params.size() - 1)].kind == P::Kind::Value))
                return error("class specialization pattern has the wrong argument kind");
            auto found = visit(visit, id, false);
            if (!found) return std::unexpected(found.error());
        }
        if (std::find(deduced.begin(), deduced.end(), false) != deduced.end())
            return error("class specialization has a nondeducible parameter");
        if (params.empty() && !spec.incomplete) {
            std::vector<TemplateArgument> arguments;
            for (usize n = 0; n < count; ++n) {
                const auto& parameter = base_params[std::min(n, base_params.size() - 1)];
                if (parameter.kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                    auto expected = resolve_type(parameter.value_type, {}, spec.span);
                    if (!expected) return std::unexpected(expected.error());
                    auto argument = resolve_value_argument(spec.specialization_arguments[n], *expected, {}, spec.span);
                    if (!argument) return std::unexpected(argument.error());
                    arguments.push_back(*argument);
                } else {
                    auto type = resolve_type(spec.specialization_arguments[n], {}, spec.span);
                    if (!type) return std::unexpected(type.error());
                    TemplateArgument argument {};
                    argument.kind = TemplateArgument::Kind::Type;
                    argument.type = {type->class_type, type->pointer_depth, type->reference_access, type->mutable_pointers};
                    arguments.push_back(argument);
                }
            }
            for (const auto& prior : classes) {
                if (prior.id == spec.id) break;
                if (!prior.specialization || prior.incomplete || prior.name != spec.name ||
                    !context.template_parameter_lists.at(prior.template_parameters.index()).parameters.empty() ||
                    prior.specialization_arguments.size() != arguments.size()) continue;
                auto family = lookup_class(prior.name, prior.span, false);
                if (!family || *family != canonical_classes[primary->id.index()]) continue;
                bool same = true;
                for (usize n = 0; n < arguments.size(); ++n) {
                    if (arguments[n].kind == TemplateArgument::Kind::Type) {
                        auto type = resolve_type(prior.specialization_arguments[n], {}, prior.span);
                        if (!type) return std::unexpected(type.error());
                        if (arguments[n].type != CanonicalType {type->class_type, type->pointer_depth, type->reference_access, type->mutable_pointers}) same = false;
                    } else {
                        auto expected = resolve_type(base_params[std::min(n, base_params.size() - 1)].value_type, {}, prior.span);
                        if (!expected) return std::unexpected(expected.error());
                        auto argument = resolve_value_argument(prior.specialization_arguments[n], *expected, {}, prior.span);
                        if (!argument) return std::unexpected(argument.error());
                        if (*argument != arguments[n]) same = false;
                    }
                }
                if (same) return error("duplicate explicit class specialization definition");
            }
        }
    }
    return {};
}

core::Result<EntityIdentity> ast_lowerer::canonical_attribute_entity(const frontend::ast::EntitySite& site) {
    using Site = frontend::ast::EntitySite;
    using K = Site::Kind;
    using FD = frontend::ast::decl::Function;
    using CD = frontend::ast::decl::Class;
    using DI = frontend::ast::Declaration::Index;
    EntityIdentity identity{};
    identity.kind = site.kind;
    identity.index = site.index;
    identity.owner_kind = site.owner_kind;
    identity.owner_index = site.owner_index;
    const auto invalid = [&]() -> core::Result<EntityIdentity> {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, site.span,
            "attribute has no semantic target"});
    };
    if (site.kind == K::None) return invalid();

    if (site.kind == K::Namespace || site.kind == K::Module) {
        if (!site.name) return invalid();
        identity.scope = site.name;
        identity.index = 0;
        return identity;
    }
    if (site.expression.kind) {
        identity.expression_kind = site.expression.kind;
        identity.expression_index = site.expression.index;
        return identity;
    }
    if (site.statement.kind) {
        identity.statement_kind = site.statement.kind;
        identity.statement_index = site.statement.index;
        return identity;
    }
    if (!site.declaration.index) {
        // Aliases/concepts/constants are non-redeclarable entities with their
        // own AST vector identities. Their template parameters use parent +
        // ordinal, just as ordinary declaration children do.
        switch (site.kind) {
        case K::TypeAlias:
            return site.index < context.type_aliases.size() ? core::Result<EntityIdentity>{identity} : invalid();
        case K::Concept:
            return site.index < context.concepts.size() ? core::Result<EntityIdentity>{identity} : invalid();
        case K::Constant:
            return site.index < context.qualified_constants.size() ? core::Result<EntityIdentity>{identity} : invalid();
        case K::TemplateParameter:
            if (site.owner_kind == K::TypeAlias && site.owner_index < context.type_aliases.size()) return identity;
            if (site.owner_kind == K::Concept && site.owner_index < context.concepts.size()) return identity;
            return invalid();
        default: return invalid();
        }
    }

    identity.declaration = {site.declaration.kind, site.declaration.index};
    if (site.declaration.kind == context.declarations.kind<CD>()) {
        const auto id = canonical_classes.at(site.declaration.index.index());
        identity.declaration.index = DI{static_cast<u32>(id.index() + 1)};
        return identity;
    }
    if (site.declaration.kind == context.declarations.kind<FD>()) {
        const auto& declarations = context.declarations.pool<FD>();
        const auto& target = declarations.at(site.declaration.index.index());
        const auto& target_parameters = context.template_parameter_lists.at(target.template_parameters.index()).parameters;
        const auto canonical_owner = [&](CD::ID owner) {
            return owner ? canonical_classes.at(owner.index()) : CD::ID{};
        };
        // Specializations are distinct declared entities. Ordinary declarations
        // and definitions of the same overload share one identity.
        if (!target.specialization_arguments.empty()) return identity;
        const auto is_declaration = [](const FD& fn) { return fn.forward_declaration || fn.external; };
        const auto preference = [&](const FD& fn) {
            return std::pair{is_declaration(fn), fn.id.index()};
        };
        const FD* canonical = &target;

        // A bare dependent parameter is a provably identical type pattern when
        // the declared parameter and all qualifiers match. Named dependent
        // aliases/expressions need the compiler's missing declaration-level
        // template equivalence; do not identify those through name alone.
        std::vector<TemplateArgument> dependent_parameters(target_parameters.size());
        const TypeSubstitution dependency{dependent_parameters, target_parameters, target.owner_class};
        const auto same_pattern = [&](auto&& self, frontend::ast::Type::ID left,
                                      frontend::ast::Type::ID right, const FD& right_decl) -> bool {
            if (!left || !right) return !left && !right;
            const auto lspan = target.span;
            const auto rspan = right_decl.span;
            const auto& right_parameters = context.template_parameter_lists.at(right_decl.template_parameters.index()).parameters;
            const TypeSubstitution right_dependency{dependent_parameters, right_parameters, right_decl.owner_class};
            const auto template_ordinal = [](const auto& parameters, IdentifierTable::Symbol name) -> std::optional<usize> {
                auto found = std::find_if(parameters.begin(), parameters.end(), [&](const auto& p) { return p.name == name; });
                if (found == parameters.end()) return std::nullopt;
                return static_cast<usize>(found - parameters.begin());
            };
            const auto same_parameter = [&](IdentifierTable::Symbol l, IdentifierTable::Symbol r) {
                const auto li = template_ordinal(target_parameters, l);
                const auto ri = template_ordinal(right_parameters, r);
                return li && ri ? li == ri : !li && !ri && l == r;
            };
            const auto qualifier_source = [&](const FD& decl, IdentifierTable::Symbol symbol)
                -> std::optional<std::pair<usize, bool>> {
                if (!symbol) return std::nullopt;
                auto spelling = sources.identifier_table().find(symbol);
                const bool pointee = spelling.starts_with("*");
                if (pointee) spelling.remove_prefix(1);
                const auto& names = context.parameter_lists.at(decl.parameters.index()).names;
                auto found = std::find_if(names.begin(), names.end(), [&](auto name) {
                    return sources.identifier_table().find(name) == spelling;
                });
                if (found == names.end()) return std::nullopt;
                return std::pair{static_cast<usize>(found - names.begin()), pointee};
            };
            const auto same_qualifier_source = [&](IdentifierTable::Symbol l, IdentifierTable::Symbol r) {
                const auto li = qualifier_source(target, l);
                const auto ri = qualifier_source(right_decl, r);
                return li && ri ? li == ri : !li && !ri && l == r;
            };
            const auto* ls = type_syntax(left);
            const auto* rs = type_syntax(right);
            const auto left_syntax = ls ? std::optional<frontend::ast::TypeSyntax>(*ls) : std::nullopt;
            const auto right_syntax = rs ? std::optional<frontend::ast::TypeSyntax>(*rs) : std::nullopt;
            const auto* l = left_syntax ? &*left_syntax : nullptr;
            const auto* r = right_syntax ? &*right_syntax : nullptr;
            using S = frontend::ast::TypeSyntax;
            using T = frontend::Token::Kind;
            if (l && r && (l->kind == S::Kind::TemplateParameter || l->kind == S::Kind::ValueParameter ||
                           r->kind == S::Kind::TemplateParameter || r->kind == S::Kind::ValueParameter)) {
                if (l->kind != r->kind || !same_parameter(l->name, r->name) || l->pointer_depth != r->pointer_depth ||
                    l->reference_kind != r->reference_kind || l->qualifier != r->qualifier ||
                    l->mutable_pointer_components != r->mutable_pointer_components ||
                    l->const_pointer_components != r->const_pointer_components ||
                    !same_qualifier_source(l->qualifier_source, r->qualifier_source) || l->pack_expansion != r->pack_expansion ||
                    l->member_type != r->member_type || l->value_pattern.kind || r->value_pattern.kind ||
                    !l->template_arguments.empty() || !r->template_arguments.empty() ||
                    l->suffixes.size() != r->suffixes.size()) return false;
                for (usize n = 0; n < l->suffixes.size(); ++n)
                    if (l->suffixes[n].kind != T::punc_star || r->suffixes[n].kind != T::punc_star) return false;
                return true;
            }
            // Named primary class templates are safe only if their lexical
            // lookup selects the same primary and their argument patterns match.
            if (l && r && l->kind == S::Kind::Named && r->kind == S::Kind::Named &&
                !l->template_arguments.empty() && l->template_arguments.size() == r->template_arguments.size()) {
                auto lc = lookup_class(l->name, lspan, false);
                auto rc = lookup_class(r->name, rspan, false);
                if (lc && rc && canonical_owner(*lc) == canonical_owner(*rc) &&
                    l->pointer_depth == r->pointer_depth && l->reference_kind == r->reference_kind &&
                    l->qualifier == r->qualifier &&
                    l->mutable_pointer_components == r->mutable_pointer_components &&
                    l->const_pointer_components == r->const_pointer_components && same_qualifier_source(l->qualifier_source, r->qualifier_source) &&
                    l->member_type == r->member_type && l->pack_expansion == r->pack_expansion &&
                    l->suffixes.size() == r->suffixes.size() && !l->member_type &&
                    !l->value_pattern.kind && !r->value_pattern.kind) {
                    for (usize n = 0; n < l->suffixes.size(); ++n)
                        if (l->suffixes[n].kind != T::punc_star || r->suffixes[n].kind != T::punc_star) return false;
                    for (usize n = 0; n < l->template_arguments.size(); ++n)
                        if (!self(self, l->template_arguments[n], r->template_arguments[n], right_decl)) return false;
                    return true;
                }
            }
            // Do not probe a dependent alias/expression with missing bindings.
            if (type_syntax_depends_on_parameters(left, dependency) ||
                type_syntax_depends_on_parameters(right, right_dependency) ||
                (l && (l->qualifier == T::kw_auto || l->pack_expansion)) ||
                (r && (r->qualifier == T::kw_auto || r->pack_expansion))) return false;
            auto lt = resolve_type(left, {}, lspan);
            auto rt = resolve_type(right, {}, rspan);
            return lt && rt && *lt == *rt;
        };

        for (const auto& candidate : declarations) {
            if (candidate.id == target.id || candidate.name != target.name ||
                canonical_owner(candidate.owner_class) != canonical_owner(target.owner_class) ||
                candidate.kind != target.kind || candidate.has_receiver != target.has_receiver ||
                candidate.receiver_mutable != target.receiver_mutable ||
                candidate.receiver_deduced != target.receiver_deduced ||
                candidate.function_abi != target.function_abi || candidate.native_extern != target.native_extern ||
                candidate.c_variadic != target.c_variadic ||
                candidate.discardable != target.discardable || !candidate.specialization_arguments.empty() ||
                (!candidate.native_symbol.empty() && !target.native_symbol.empty() &&
                 candidate.native_symbol != target.native_symbol) ||
                (!is_declaration(target) && !is_declaration(candidate) && !(target.deleted && candidate.deleted)) ||
                preference(candidate) >= preference(*canonical)) continue;
            const auto& cp = context.template_parameter_lists.at(candidate.template_parameters.index()).parameters;
            if (cp.size() != target_parameters.size()) continue;
            if (!constraint_implies(candidate, target) || !constraint_implies(target, candidate)) continue;

            bool same = false;
            if (target_parameters.empty()) {
                // Use the ordinary overload matcher's exact signature rule.
                std::vector<std::pair<IdentifierTable::Symbol, bool>> receiver;
                if (target.receiver_deduced)
                    receiver.emplace_back(sources.identifier_table().intern("this"), false);
                auto tm = signature_mutabilities(target, receiver);
                auto cm = signature_mutabilities(candidate, receiver);
                if (tm && cm) same = same_function_signature(
                    CandidateMatch{.declaration = target.id, .mutabilities = *tm},
                    CandidateMatch{.declaration = candidate.id, .mutabilities = *cm});
                if (same && target.receiver_deduced) {
                    receiver.front().second = true;
                    tm = signature_mutabilities(target, receiver);
                    cm = signature_mutabilities(candidate, receiver);
                    same = tm && cm && same_function_signature(
                        CandidateMatch{.declaration = target.id, .mutabilities = *tm},
                        CandidateMatch{.declaration = candidate.id, .mutabilities = *cm});
                }
            } else {
                same = target.infer_results == candidate.infer_results &&
                    target.infer_failures == candidate.infer_failures;
                const auto pattern = [&](auto l, auto r) {
                    return same_pattern(same_pattern, l, r, candidate);
                };
                for (usize n = 0; same && n < cp.size(); ++n) {
                    const auto& a = target_parameters[n];
                    const auto& b = cp[n];
                    same = a.kind == b.kind && a.pack == b.pack &&
                        pattern(a.value_type, b.value_type);
                }
                const auto same_types = [&](const auto& l, const auto& r) {
                    return l.size() == r.size() && std::equal(l.begin(), l.end(), r.begin(), pattern);
                };
                same = same && same_types(context.parameter_lists.at(target.parameters.index()).types,
                    context.parameter_lists.at(candidate.parameters.index()).types) &&
                    same_types(target.return_alternatives, candidate.return_alternatives) &&
                    same_types(target.failure_types, candidate.failure_types);
            }
            if (same) canonical = &candidate;
        }
        identity.declaration.index = DI{static_cast<u32>(canonical->id.index() + 1)};
        return identity;
    }
    if (site.declaration.kind == context.declarations.kind<frontend::ast::decl::Variable>()) {
        // Ordinary globals cannot be redeclared; foreign storage declarations
        // may share a native symbol, with compatible type and ABI (as checked by
        // lower_global_variables). Locals retain their individual AST identity.
        const auto& globals = context.globals;
        auto found = std::find_if(globals.begin(), globals.end(), [&](const auto& global) {
            return global.declaration.index == site.declaration.index;
        });
        if (found != globals.end() && !found->foreign_abi.empty()) {
            const auto native_name = [&](IdentifierTable::Symbol symbol) {
                auto spelling = sources.identifier_table().find(symbol);
                const auto separator = spelling.rfind("::");
                return separator == std::string_view::npos ? spelling : spelling.substr(separator + 2);
            };
            const auto native = std::string(native_name(found->name));
            for (const auto& prior : globals) {
                if (prior.foreign_abi != found->foreign_abi || native_name(prior.name) != native ||
                    prior.declaration.index.index() >= identity.declaration.index.index()) continue;
                const auto& left = context.declarations.get<frontend::ast::decl::Variable>(prior.declaration);
                const auto& right = context.declarations.get<frontend::ast::decl::Variable>(found->declaration);
                const auto* ls = type_syntax(left.type);
                const auto* rs = type_syntax(right.type);
                const auto readonly = [](const auto* syntax) {
                    return syntax && syntax->qualifier == frontend::Token::Kind::kw_const;
                };
                if (readonly(ls) != readonly(rs)) continue;
                auto lt = resolve_type(left.type, {}, prior.declaration.span);
                auto rt = resolve_type(right.type, {}, found->declaration.span);
                if (lt && rt && *lt == *rt) identity.declaration.index = prior.declaration.index;
            }
        }
        return identity;
    }
    return identity;
}

core::Result<void> ast_lowerer::register_entity_attribute(const frontend::ast::EntitySite& site,
    AttributeValue::ID key, AttributeValue::ID value, SourceSpan span) {
    auto identity = canonical_attribute_entity(site);
    if (!identity) return std::unexpected(identity.error());
    const auto& current_key = program.attribute_values.at(key.index());
    for (const auto& prior : program.entity_attributes) {
        if (prior.entity != *identity ||
            !attribute_keys_equal(program.attribute_values.at(prior.key.index()), current_key)) continue;
        core::Error error{core::ErrorCode::SemanticError, span, "duplicate attribute key on the same semantic entity"};
        error.add_label(prior.span, "previous attribute with this key");
        return std::unexpected(std::move(error));
    }
    program.entity_attributes.push_back({*identity, key, value, span});
    return {};
}

core::Result<Program> ast_lowerer::lower(std::stop_token stop, const RootFilter& retain_root, const Finalize& finalize) {
    cancellation = stop;
    const auto cancelled = [] {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "compilation cancelled"});
    };
    if (stop.stop_requested()) return cancelled();
    program.abstract_spaces.clear();
    std::set<u32> abstract_space_names;
    for (const auto& space : context.abstract_spaces) {
        if (!space.external && !abstract_space_names.insert(space.name.index()).second)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, space.span,
                "duplicate abstract memory space"});
    }
    for (const auto& space : context.abstract_spaces) {
        if (space.external && !abstract_space_names.contains(space.name.index()))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, space.span,
                "external abstract memory space has no definition"});
        // An external declaration has its own visibility but the same canonical
        // proof-space identity as the definition; no native symbol is emitted.
        program.abstract_spaces.push_back(space.name);
    }
    for (const auto& global : context.globals)
        if (abstract_space_names.contains(global.name.index()))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, global.declaration.span,
                "runtime global conflicts with an abstract memory space"});
    for (const auto& constant : context.qualified_constants)
        if (abstract_space_names.contains(constant.name.index()))
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, constant.span,
                "constant conflicts with an abstract memory space"});
    // A native model must not disappear through ordinary declaration
    // coalescing. With proofs explicitly disabled its ABI remains external.
    const auto& contract_declarations = context.declarations.pool<frontend::ast::decl::Function>();
    std::unordered_map<u32, usize> abstract_name_counts;
    for (const auto& declaration : contract_declarations)
        if (declaration.abstract_contract) abstract_name_counts.emplace(declaration.name.index(), 0);
    for (const auto& declaration : contract_declarations)
        if (auto at = abstract_name_counts.find(declaration.name.index()); at != abstract_name_counts.end()) ++at->second;
    for (const auto& declaration : contract_declarations) {
        if (!declaration.abstract_contract) continue;
        if (abstract_name_counts.at(declaration.name.index()) != 1)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, declaration.span,
                "abstract foreign contract must be the single declaration of its native callable"});
    }
    if (auto indexed = index_class_identities(); !indexed) return std::unexpected(indexed.error());
    program.abstract_fields.clear();
    std::unordered_set<Class::ID, Class::ID::Hash> abstract_owners;
    for (const auto& model : context.abstract_classes) {
        const auto invalid = [&](SourceSpan span, std::string message) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, std::move(message)});
        };
        auto target = resolve_type(model.target, {}, model.span);
        if (!target) return invalid(model.span, "abstract class must name an existing nominal opaque pointer type");
        const auto* definition = program.find(target->class_type);
        if (target->pointer_depth != 1 || target->reference_access || !definition ||
            !definition->incomplete || definition->builtin_type != frontend::Token::Kind::none)
            return invalid(model.span, "abstract class must name an existing nominal opaque pointer type");
        if (!abstract_owners.insert(target->class_type).second)
            return invalid(model.span, "abstract classes cannot share the same opaque type identity");
        std::set<u32> names;
        for (const auto& field : model.fields) {
            if (!names.insert(field.name.index()).second)
                return invalid(field.span, "duplicate abstract field");
            auto type = resolve_type(field.type, {}, field.span);
            if (!type) return std::unexpected(type.error());
            if (type->reference_access || (type->pointer_depth != 1 && (type->pointer_depth ||
                (!is_integer_type(*type) && builtin_kind(*type) != frontend::Token::Kind::kw_bool))))
                return invalid(field.span, "abstract fields currently require scalar values or single pointers");
            program.abstract_fields.push_back({target->class_type, field.name, *type, field.span, model.exported});
        }
    }
    // Check names even when no specialization is requested.
    const auto validate_type = [&](auto && self, frontend::ast::Type::ID id, SourceSpan span) -> core::Result<void> {
        const auto* syntax = type_syntax(id);
        if (!syntax || syntax->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter ||
            syntax->kind == frontend::ast::TypeSyntax::Kind::ValueParameter ||
            syntax->kind == frontend::ast::TypeSyntax::Kind::ValueLiteral || !syntax->lookup_scope.empty()) return {};
        std::span<const frontend::ast::TemplateParameterList::Parameter> expected;
        if (syntax->kind == frontend::ast::TypeSyntax::Kind::Named && syntax->name && !syntax->template_arguments.empty()) {
            auto cls = lookup_class(syntax->name, span, false);
            if (cls) {
                const auto& decl = context.declarations.pool<frontend::ast::decl::Class>()[cls->index()];
                expected = context.template_parameter_lists.at(decl.template_parameters.index()).parameters;
            }
        }
        for (usize i = 0; i < syntax->template_arguments.size(); ++i) {
            if (!expected.empty() && expected[std::min(i, expected.size() - 1)].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) continue;
            auto checked = self(self, syntax->template_arguments[i], span);
            if (!checked) return checked;
        }
        if (syntax->kind == frontend::ast::TypeSyntax::Kind::Named && syntax->name) {
            auto cls = lookup_class(syntax->name, span, false);
            if (!cls) {
                auto resolved = resolve_type(id, {}, span);
                if (!resolved) return std::unexpected(resolved.error());
            }
        }
        return {};
    };
    for (const auto& entry : context.concepts) {
        if (stop.stop_requested()) return cancelled();
        for (const auto& req : entry.requirements) {
            for (const auto* list : {&req.parameters, &req.results, &req.failures})
                for (auto id : *list) {
                    auto checked = validate_type(validate_type, id, req.span);
                    if (!checked) return std::unexpected(checked.error());
                }
        }
    }
    for (const auto& fn : context.declarations.pool<frontend::ast::decl::Function>()) {
        if (stop.stop_requested()) return cancelled();
        if (fn.kind == frontend::ast::decl::Function::Kind::Operator && !fn.owner_class && !fn.has_receiver &&
            context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty()) {
            bool nominal = false;
            for (auto parameter : context.parameter_lists.at(fn.parameters.index()).types) {
                auto type = resolve_type(parameter, {}, fn.span);
                if (!type) return std::unexpected(type.error());
                if (type->reference_access) { type->remove_pointers(); type->reference_access = 0; }
                const auto* cls = program.find(type->class_type);
                nominal |= cls && !type->pointer_depth && (cls->scoped_enum ||
                    (cls->declaration.index && cls->builtin_type == frontend::Token::Kind::none));
            }
            if (!nominal) return std::unexpected(core::Error{core::ErrorCode::SemanticError, fn.span,
                "operator overload requires a non-primitive operand"});
        }
        auto mutability_sources = signature_mutabilities(fn, {});
        if (!mutability_sources) return std::unexpected(mutability_sources.error());
        for (const auto& ref : fn.concept_references) {
            auto entry = lookup_concept(ref.name, ref.span);
            if (!entry) return std::unexpected(entry.error());
            const auto& params = context.template_parameter_lists.at((*entry)->parameters.index()).parameters;
            const bool packed = !params.empty() && params.back().pack;
            bool expanded = false;
            for (auto arg : ref.arguments) {
                const auto* syntax = type_syntax(arg);
                expanded |= syntax && syntax->pack_expansion;
            }
            usize minimum_arguments = 0;
            for (usize index = 0; index < params.size(); ++index)
                if (!params[index].pack && !params[index].default_type) minimum_arguments = index + 1;
            if (!expanded && (ref.arguments.size() < minimum_arguments ||
                (!packed && ref.arguments.size() > params.size())))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, ref.span, "incorrect concept template argument count"});
            for (usize i = 0; i < ref.arguments.size(); ++i) {
                if (!params.empty() && params[std::min(i, params.size() - 1)].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) continue;
                auto checked = validate_type(validate_type, ref.arguments[i], ref.span);
                if (!checked) return std::unexpected(checked.error());
            }
        }
    }
    std::vector<InstanceKey> roots;
    const auto function_kind = context.declarations.kind<frontend::ast::decl::Function>();
    const auto class_kind = context.declarations.kind<frontend::ast::decl::Class>();
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Function>();
    for (const auto& specialization : declarations) {
        if (specialization.specialization_arguments.empty()) continue;
        std::optional<ExplicitFunctionSpecialization> selected;
        const auto& specialized_parameters = context.parameter_lists.at(specialization.parameters.index());
        for (const auto& primary : declarations) {
            if (primary.name != specialization.name || primary.owner_class || !primary.specialization_arguments.empty()) continue;
            const auto& parameters = context.template_parameter_lists.at(primary.template_parameters.index()).parameters;
            if (parameters.empty() || parameters.size() != specialization.specialization_arguments.size()) continue;
            if (!declaration_is_visible({function_kind, frontend::ast::Declaration::Index{static_cast<u32>(primary.id.index() + 1)}, primary.span},
                    specialization.span.file, specialization.span.offset)) continue;
            std::vector<TemplateArgument> arguments;
            bool valid = true;
            for (usize i = 0; i < parameters.size(); ++i) {
                if (parameters[i].pack) { valid = false; break; }
                if (parameters[i].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                    auto type = resolve_type(parameters[i].value_type, {arguments, parameters}, specialization.span);
                    if (!type) { valid = false; break; }
                    auto value = resolve_value_argument(specialization.specialization_arguments[i], *type, {}, specialization.span);
                    if (!value) { valid = false; break; }
                    arguments.push_back(std::move(*value));
                } else {
                    auto type = resolve_type(specialization.specialization_arguments[i], {}, specialization.span);
                    if (!type) { valid = false; break; }
                    arguments.push_back(TemplateArgument{.type = canonical_type(*type)});
                }
            }
            if (!valid) continue;
            const auto& primary_parameters = context.parameter_lists.at(primary.parameters.index());
            if (primary_parameters.types.size() != specialized_parameters.types.size()) continue;
            TypeSubstitution substitution{arguments, parameters};
            for (usize i = 0; i < primary_parameters.types.size(); ++i) {
                auto a = resolve_type(primary_parameters.types[i], substitution, primary.span);
                auto b = resolve_type(specialized_parameters.types[i], {}, specialization.span);
                if (!a || !b || *a != *b) { valid = false; break; }
            }
            if (!valid) continue;
            auto a = resolve_function_result(primary, substitution, primary.span);
            auto b = resolve_function_result(specialization, {}, specialization.span);
            if (!a || !b || *a != *b) continue;
            auto at = resolve_transport(primary, *a, substitution, primary.span);
            auto bt = resolve_transport(specialization, *b, {}, specialization.span);
            if (!at || !bt || *at != *bt) continue;
            if (selected) return std::unexpected(core::Error{core::ErrorCode::SemanticError, specialization.span, "function specialization matches multiple primary templates"});
            selected = ExplicitFunctionSpecialization{primary.id, specialization.id, std::move(arguments)};
        }
        if (!selected) return std::unexpected(core::Error{core::ErrorCode::SemanticError, specialization.span, "explicit function specialization does not match a primary template signature"});
        if (std::any_of(function_specializations.begin(), function_specializations.end(), [&](const auto& other) {
                return other.primary == selected->primary && other.arguments == selected->arguments;
            })) return std::unexpected(core::Error{core::ErrorCode::SemanticError, specialization.span, "duplicate explicit function specialization"});
        function_specializations.push_back(std::move(*selected));
    }
    roots.reserve(declarations.size());
    for (usize index = 0; index < declarations.size(); ++index) {
        if (stop.stop_requested()) return cancelled();
        const auto& declaration = declarations[index];
        if (declaration.owner_class || declaration.forward_declaration) {
            continue;
        }
        const auto& parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
        if (!parameters.empty()) {
            continue;
        }
        const auto& parameter_types = context.parameter_lists.at(declaration.parameters.index()).types;
        const auto& parameter_names = context.parameter_lists.at(declaration.parameters.index()).names;
        bool dynamic_mutability = false;
        for (usize i = 0; i < parameter_types.size(); ++i) {
            const auto* syntax = type_syntax(parameter_types[i]);
            if (syntax && syntax->qualifier == frontend::Token::Kind::kw_auto &&
                syntax->qualifier_source == parameter_names[i]) dynamic_mutability = true;
        }
        if (dynamic_mutability) continue;

        if (!declaration.requirements.empty() || !declaration.concept_references.empty()) {
            auto failures = unsatisfied_requirements(declaration, {});
            if (!failures) return std::unexpected(failures.error());
            if (!failures->empty()) continue;
        }
        InstanceKey key{};
        key.declaration = {function_kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}};
        key.definition_lookup = {declaration.span.file, declaration.span.offset};
        auto mutabilities = signature_mutabilities(declaration, {});
        if (!mutabilities) return std::unexpected(mutabilities.error());
        key.mutabilities = std::move(*mutabilities);
        roots.push_back(std::move(key));
    }

    // A tool may opt out of eagerly instantiating selected roots. Resolve the
    // canonical attribute registry before probing their inferred interfaces,
    // but preserve the normal validation order for ordinary compilations.
    std::unordered_set<frontend::ast::Declaration::Index, frontend::ast::Declaration::Index::Hash> excluded_roots;
    std::unordered_map<u32, usize> root_name_counts;
    if (retain_root) {
        if (auto constants = validate_constants(); !constants) return std::unexpected(constants.error());
        if (auto attributes = validate_attributes(); !attributes) return std::unexpected(attributes.error());
        for (const auto& root : roots) {
            ++root_name_counts[declarations[root.declaration.index.index()].name.index()];
            if (!retain_root(program, root)) excluded_roots.insert(root.declaration.index);
        }
    }

    // Validate ordinary definitions before lowering any function body. Otherwise
    // a call to a duplicate definition can mask the ODR error as ambiguity.
    struct DefinitionSignature {
        const frontend::ast::decl::Function* declaration;
        std::vector<Type> parameters;
        Type result;
        std::vector<Type> failures;
    };
    std::unordered_map<u32, std::vector<DefinitionSignature>> definitions;
    for (const auto& key : roots) {
        if (stop.stop_requested()) return cancelled();
        const auto& declaration = declarations[key.declaration.index.index()];
        if (declaration.external || (!declaration.body.kind && !declaration.deleted)) continue;
        // A unique spelling has no possible conflicting definition. Do not
        // eagerly infer an excluded declaration's return from its body solely
        // to populate an ODR bucket that cannot contain another definition.
        // Overloaded names still undergo the ordinary full signature check.
        if (declaration.infer_results && excluded_roots.contains(key.declaration.index) &&
            root_name_counts.at(declaration.name.index()) == 1) continue;
        DefinitionSignature signature{&declaration, {}, {}, {}};
        for (auto syntax : context.parameter_lists.at(declaration.parameters.index()).types) {
            auto type = resolve_type(syntax, {{}, {}, {}, key.mutabilities}, declaration.span);
            if (!type) return std::unexpected(type.error());
            signature.parameters.push_back(*type);
        }
        auto result = resolve_function_result(declaration, {{}, {}, {}, key.mutabilities}, declaration.span);
        if (!result) return std::unexpected(result.error());
        signature.result = *result;
        for (auto syntax : declaration.failure_types) {
            auto type = resolve_type(syntax, {{}, {}, {}, key.mutabilities}, declaration.span);
            if (!type) return std::unexpected(type.error());
            signature.failures.push_back(*type);
        }
        auto& overloads = definitions[declaration.name.index()];
        for (const auto& prior : overloads) {
            if (prior.parameters != signature.parameters || prior.result != signature.result ||
                prior.declaration->function_abi != declaration.function_abi ||
                prior.declaration->execution_phase != declaration.execution_phase ||
                prior.declaration->native_extern != declaration.native_extern ||
                !constraint_implies(*prior.declaration, declaration) ||
                !constraint_implies(declaration, *prior.declaration)) continue;
            if (prior.declaration->deleted && declaration.deleted) continue;
            core::Error error{core::ErrorCode::SemanticError, declaration.span,
                prior.declaration->deleted || declaration.deleted ? "redeclaration disagrees on deleted status" :
                "multiple definitions of function (ODR violation)"};
            error.add_label(prior.declaration->span, "previous definition");
            return std::unexpected(std::move(error));
        }
        overloads.push_back(std::move(signature));
    }

    std::erase_if(roots, [&](const auto& key) { return declarations[key.declaration.index.index()].deleted ||
        declarations[key.declaration.index.index()].execution_phase == frontend::Token::Kind::kw_meta ||
        excluded_roots.contains(key.declaration.index); });
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    roots.reserve(roots.size() + classes.size());
    for (usize index = 0; index < classes.size(); ++index) {
        if (stop.stop_requested()) return cancelled();
        const auto& declaration = classes[index];
        if (declaration.specialization || canonical_classes[index].index() != index) continue;
        const auto& parameters = context.template_parameter_lists.at(declaration.template_parameters.index()).parameters;
        if (!parameters.empty()) {
            continue;
        }

        InstanceKey key{};
        key.declaration = {class_kind, frontend::ast::Declaration::Index{static_cast<u32>(index + 1)}};
        key.definition_lookup = {declaration.span.file, declaration.span.offset};
        roots.push_back(std::move(key));
    }

    for (const auto& declaration : declarations) {
        if (declaration.kind != frontend::ast::decl::Function::Kind::Destructor || !declaration.owner_class ||
            declaration.deleted || !declaration.body.kind) continue;
        const auto& owner = classes.at(declaration.owner_class.index());
        if (owner.specialization || !context.template_parameter_lists.at(owner.template_parameters.index()).parameters.empty()) continue;
        InstanceKey key {};
        key.declaration = {function_kind, frontend::ast::Declaration::Index {static_cast<u32>(declaration.id.index() + 1)}};
        key.definition_lookup = {declaration.span.file, declaration.span.offset};
        roots.push_back(std::move(key));
    }

    if (!retain_root) {
        if (auto constants = validate_constants(); !constants) return std::unexpected(constants.error());
        if (auto attributes = validate_attributes(); !attributes) return std::unexpected(attributes.error());
    }
    if (finalize) {
        // Test methods are compiler roots even if no ordinary caller uses them.
        for (const auto& attribute : program.entity_attributes) {
            if (attribute.entity.kind != frontend::ast::EntitySite::Kind::Function ||
                attribute.entity.declaration.kind != function_kind || !attribute.entity.declaration.index) continue;
            const auto& key = program.attribute_values.at(attribute.key.index());
            if (key.kind != AttributeValue::Kind::String || key.content != "test") continue;
            const auto& decl = declarations.at(attribute.entity.declaration.index.index());
            if (!decl.owner_class || !decl.has_receiver || decl.forward_declaration || decl.deleted ||
                !context.template_parameter_lists.at(decl.template_parameters.index()).parameters.empty()) continue;
            const auto& owner = classes.at(decl.owner_class.index());
            if (!context.template_parameter_lists.at(owner.template_parameters.index()).parameters.empty()) continue;
            const auto& file = sources.get(decl.span.file);
            if (file.imported_library_source || file.interface_only || file.foreign_source) continue;
            InstanceKey key_instance {};
            key_instance.declaration = attribute.entity.declaration;
            key_instance.definition_lookup = {decl.span.file, decl.span.offset};
            roots.push_back(std::move(key_instance));
        }
    }
    if (auto globals = lower_global_variables(); !globals) return std::unexpected(globals.error());
    const auto process = [this, stop, &cancelled](Instantiator&, InstanceRequest::ID request) -> core::Result<void> {
        if (stop.stop_requested()) return cancelled();
        auto result = lower_instance(request);
        if (result) return result;
        auto error = std::move(result.error());
        const auto& names = sources.identifier_table();
        const auto describe = [&](auto && self, const TemplateArgument& argument) -> std::string {
            const auto* cls = program.find(argument.type.class_type);
            std::string name = cls ? std::string(names.find(cls->name)) : "<unknown>";
            if (cls && !cls->template_arguments.empty()) {
                name += "<";
                for (usize i = 0; i < cls->template_arguments.size(); ++i) {
                    if (i) name += ", ";
                    name += self(self, cls->template_arguments[i]);
                }
                name += ">";
            }
            for (u32 i = argument.type.reference_access ? 1 : 0; i < argument.type.pointer_depth; ++i) name += "*";
            if (argument.type.reference_access) name += "&";
            return name;
        };
        for (auto current = request; current; current = instantiator.get(current).parent) {
            const auto& instance = instantiator.get(current);
            const auto& key = instance.key;
            if (key.template_arguments.empty() && key.owner_arguments.empty()) continue;
            std::string message = "while instantiating ";
            SourceSpan definition{};
            if (key.declaration.kind == context.declarations.kind<frontend::ast::decl::Function>()) {
                const auto& decl = context.declarations.pool<frontend::ast::decl::Function>().at(key.declaration.index.index());
                message += names.find(decl.name);
                definition = decl.span;
            } else if (key.declaration.kind == context.declarations.kind<frontend::ast::decl::Class>()) {
                const auto& decl = context.declarations.pool<frontend::ast::decl::Class>().at(key.declaration.index.index());
                message += names.find(decl.name);
                definition = decl.span;
            }
            message += "<";
            bool first = true;
            for (const auto* args : {&key.owner_arguments, &key.template_arguments}) {
                for (const auto& arg : *args) {
                    if (!first) message += ", ";
                    first = false;
                    message += describe(describe, arg);
                }
            }
            message += ">";
            error.append_message("; " + message);
            error.add_label(instance.use_span.file ? instance.use_span : definition, std::move(message));
        }
        return core::Result<void>{std::unexpected(std::move(error))};
    };
    auto lowered = instantiator.run(roots, process);
    if (!lowered) {
        return std::unexpected(lowered.error());
    }

    if (finalize) {
        if (stop.stop_requested()) return cancelled();
        auto finalized = finalize(*this, program);
        if (!finalized) return std::unexpected(finalized.error());
        // Finalization can request destructors of concrete raised payloads.
        // Complete those ordinary instances before exposing the Program.
        auto completed = instantiator.run({}, process);
        if (!completed) return std::unexpected(completed.error());
        if (stop.stop_requested()) return cancelled();
    }

    // A native symbol cannot be declared with both a fixed and a variadic
    // ABI, or incompatible fixed signatures. Diagnose this before LLVM even
    // for a semantic check that never emits the program.
    const auto native_name = [&](const Function& fn) {
        if (!fn.native_symbol.empty()) return fn.native_symbol;
        const std::string name(sources.identifier_table().find(fn.name));
        const auto separator = name.rfind("::");
        return separator == std::string::npos ? name : name.substr(separator + 2);
    };
    std::unordered_map<std::string, const Function*> variadic_symbols;
    for (const auto& fn : program.functions)
        if (fn.c_variadic) variadic_symbols.try_emplace(native_name(fn), &fn);
    if (!variadic_symbols.empty()) for (const auto& fn : program.functions) {
        if (!fn.external && !fn.native_extern && fn.function_abi.empty() && fn.native_symbol.empty()) continue;
        const auto found = variadic_symbols.find(native_name(fn));
        if (found == variadic_symbols.end() || found->second == &fn) continue;
        const auto& first = *found->second;
        const bool compatible = fn.c_variadic && fn.function_abi == first.function_abi &&
            fn.return_type == first.return_type && fn.parameters.size() == first.parameters.size() &&
            std::equal(fn.parameters.begin(), fn.parameters.end(), first.parameters.begin(),
                [](const auto& a, const auto& b) { return a.type == b.type; });
        if (!compatible) {
            core::Error error{core::ErrorCode::SemanticError, fn.span,
                "conflicting C variadic native function declaration: " + found->first};
            error.add_label(first.span, "variadic declaration");
            return std::unexpected(std::move(error));
        }
    }

    // Resolve debugger metadata only against concrete, completed class layouts.
    // The declaration can be a template; no dependent field expression is run.
    for (const auto& attribute:program.entity_attributes) {
        if (!is_debug_view(program,attribute)) continue;
        auto view=read_debug_view(program,attribute);
        if (!view) return std::unexpected(view.error());
        for (const auto& cls:program.classes) {
            if (!cls.layout_complete || cls.incomplete || !debug_view_matches(attribute,cls)) continue;
            if (auto checked=check_debug_view_fields(program,sources.identifier_table(),attribute,*view,cls);!checked)
                return std::unexpected(checked.error());
        }
    }
    return std::move(program);
}

std::string ast_lowerer::diagnostic_type(Type type) const {
    const auto* cls = program.find(type.class_type);
    std::string name = cls ? std::string(sources.identifier_table().find(cls->name)) : "<unknown>";
    if (cls && !cls->template_arguments.empty()) {
        name += "<";
        for (usize i = 0; i < cls->template_arguments.size(); ++i) {
            if (i) name += ", ";
            const auto& arg = cls->template_arguments[i].type;
            name += diagnostic_type(Type{arg.class_type, arg.pointer_depth, arg.reference_access, arg.mutable_pointers});
        }
        name += ">";
    }
    for (u32 i=0;i<type.pointer_depth;++i) {
        const bool reference=type.reference_access && i+1==type.pointer_depth;
        const bool mut=reference?type.reference_access==2:(i<64 && (type.mutable_pointers&(u64{1}<<i)));
        if (mut) {
            if (i==0) name="mut "+name;
            else {
                // Insert before the immediately preceding pointer component.
                const auto star=name.rfind('*');
                if (star!=std::string::npos) name.insert(star," mut");
            }
        }
        name+=reference?(type.reference_access==3?"$":"&"):"*";
    }
    return name;
}

Function::ID ast_lowerer::ensure_function_slot(InstanceRequest::ID request) {
    if (instance_to_function.size() <= request.index()) {
        instance_to_function.resize(request.index() + 1);
    }

    if (instance_to_function[request.index()]) {
        return instance_to_function[request.index()];
    }

    if (program.functions.size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("IR function storage exhausted");
    }

    const Function::ID id{static_cast<u32>(program.functions.size() + 1)};
    program.functions.push_back(Function{.id = id});
    instance_to_function[request.index()] = id;
    return id;
}

Class::ID ast_lowerer::ensure_class_slot(InstanceRequest::ID request) {
    if (instance_to_class.ids.size() <= request.index()) {
        instance_to_class.ids.resize(request.index() + 1);
    }

    if (instance_to_class.ids[request.index()]) {
        return instance_to_class.ids[request.index()];
    }

    if (program.classes.size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("IR class storage exhausted");
    }

    const Class::ID id{static_cast<u32>(program.classes.size() + 1)};
    const InstanceRequest& queued = instantiator.get(request);
    const usize declaration_index = queued.key.declaration.index.index();
    const auto& declarations = context.declarations.pool<frontend::ast::decl::Class>();
    if (declaration_index >= declarations.size()) {
        throw std::logic_error("class instance refers to an invalid AST declaration");
    }

    const frontend::ast::decl::Class& declaration = declarations[declaration_index];
    ClassDefinition definition{};
    definition.id = id;
    definition.declaration = {context.declarations.kind<frontend::ast::decl::Class>(),
                              queued.key.declaration.index, declaration.span};
    definition.name = declaration.name;
    definition.template_arguments = queued.key.template_arguments;
    if (const auto* selection = selected_class(declaration.id, queued.key.template_arguments))
        definition.primary_arguments = selection->arguments;
    definition.methods = declaration.methods;
    definition.span = declaration.span;
    definition.exported = declaration.exported;
    definition.incomplete = declaration.incomplete && declaration.enum_base == frontend::Token::Kind::none;
    if (declaration.enum_base != frontend::Token::Kind::none) {
        definition.scoped_enum = true;
        definition.unscoped_enum = declaration.unscoped_enum;
        definition.builtin_type = declaration.enum_base;
        for (const auto& [name, value] : declaration.enumerators)
            definition.constants.push_back({name, Type{definition.id, 0}, value});
        definition.layout_complete = true;
    }
    program.classes.push_back(std::move(definition));
    instance_to_class.ids[request.index()] = id;
    if (instance_to_class.requests.size() <= id.index())
        instance_to_class.requests.resize(id.index() + 1);
    instance_to_class.requests[id.index()] = request;
    return id;
}

void ast_lowerer::append_instruction(FunctionBuild& build, Function::Instruction instruction) {
    auto& block=build.function.blocks.at(build.current_block.index());
    using I=Function::Instruction;
    if (program.state_proofs && (instruction.kind==I::Kind::Call || instruction.kind==I::Kind::IndirectCall)) {
        // A materialized class value passed by value becomes the callee's
        // parameter. Its caller-side construction storage is no longer a
        // second live object. End that identity at the handoff, without
        // emitting a second destructor or changing the native call ABI.
        for (usize index=instruction.kind==I::Kind::IndirectCall?1:0;index<instruction.arguments.size();++index) {
            const auto arg=instruction.arguments[index];
            const auto value=build.value_types.find(arg);
            const auto origin=build.construction_storage.find(arg);
            if (value==build.value_types.end() || origin==build.construction_storage.end() ||
                value->second.pointer_depth || value->second.reference_access ||
                build.failure_storage.contains(origin->second)) continue;
            const auto address=origin->second;
            const auto marked=std::any_of(build.function.lifetime_ends.rbegin(),build.function.lifetime_ends.rend(),[&](const auto& event) {
                return event.block==build.current_block && event.before_instruction==block.instructions.size() &&
                    event.address==address && event.kind==Function::LifetimeEnd::Kind::Scope;
            });
            if (!marked) build.function.lifetime_ends.push_back({build.current_block,block.instructions.size(),address,
                instruction.span,Function::LifetimeEnd::Kind::Scope});
        }
    }
    block.instructions.push_back(std::move(instruction));
}

Function::BasicBlock::ID ast_lowerer::add_block(FunctionBuild& build) {
    if (build.function.blocks.size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("IR basic block storage exhausted");
    }

    const Function::BasicBlock::ID id{static_cast<u32>(build.function.blocks.size() + 1)};
    build.function.blocks.push_back(Function::BasicBlock{.id = id});
    build.current_block = id;
    return id;
}

} // namespace intermediate

