#include "intermediate/ast_lowerer.hpp"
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
    : context(context), sources(sources), diagnostics(diagnostics), instantiator(instantiator), program(program) {}

core::Result<void> ast_lowerer::index_class_identities() {
    const auto& classes = context.declarations.pool<frontend::ast::decl::Class>();
    canonical_classes.resize(classes.size());
    for (usize i = 0; i < classes.size(); ++i) {
        usize canonical = i;
        if (classes[i].specialization) {
            canonical_classes[i] = classes[i].id;
            continue;
        }
        for (usize j = 0; j < classes.size(); ++j) {
            if (classes[j].specialization || classes[i].name != classes[j].name) continue;
            if (classes[i].enum_base != classes[j].enum_base || classes[i].unscoped_enum != classes[j].unscoped_enum)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, classes[j].span,
                    "conflicting type declarations"});
            if (i != j && !classes[i].incomplete && !classes[j].incomplete) {
                core::Error error{core::ErrorCode::SemanticError, classes[j].span,
                    "multiple definitions of " + std::string(classes[i].enum_base == frontend::Token::Kind::none ? "class '" : "enum '") + std::string(sources.identifier_table().find(classes[j].name)) + "'"};
                error.add_label(classes[i].span, "previous definition");
                return std::unexpected(std::move(error));
            }
            if ((!classes[j].incomplete && classes[canonical].incomplete) ||
                (classes[j].incomplete == classes[canonical].incomplete && j < canonical)) canonical = j;
        }
        canonical_classes[i] = frontend::ast::decl::Class::ID{static_cast<u32>(canonical + 1)};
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
                primary = &candidate;
                break;
            }
        }
        const auto error = [&](std::string message) -> core::Result<void> {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, spec.span, std::move(message)});
        };
        if (!primary || context.template_parameter_lists.at(primary->template_parameters.index()).parameters.empty())
            return error("class specialization requires a previously declared primary class template");
        const auto& base_params = context.template_parameter_lists.at(primary->template_parameters.index()).parameters;
        const auto& params = context.template_parameter_lists.at(spec.template_parameters.index()).parameters;
        if (base_params.size() != spec.specialization_arguments.size())
            return error("incorrect class specialization pattern count");
        if (std::any_of(base_params.begin(), base_params.end(), [](const auto& p) { return p.pack; }) ||
            std::any_of(params.begin(), params.end(), [](const auto& p) { return p.pack || p.default_type; }))
            return error("specialization parameter packs and defaults are not supported");
        std::vector<bool> deduced(params.size());
        const auto visit = [&](auto&& self, frontend::ast::Type::ID id) -> void {
            const auto* syntax = type_syntax(id);
            if (!syntax) return;
            if (syntax->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter ||
                syntax->kind == frontend::ast::TypeSyntax::Kind::ValueParameter)
                for (usize n = 0; n < params.size(); ++n)
                    if (params[n].name == syntax->name) deduced[n] = true;
            for (auto child : syntax->template_arguments) self(self, child);
        };
        for (usize n = 0; n < base_params.size(); ++n) {
            const auto id = spec.specialization_arguments[n];
            const auto* syntax = type_syntax(id);
            const bool value = syntax && (syntax->kind == frontend::ast::TypeSyntax::Kind::ValueLiteral ||
                syntax->kind == frontend::ast::TypeSyntax::Kind::ValueParameter);
            if (value != (base_params[n].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value))
                return error("class specialization pattern has the wrong argument kind");
            visit(visit, id);
        }
        if (std::find(deduced.begin(), deduced.end(), false) != deduced.end())
            return error("class specialization has a nondeducible parameter");
        if (params.empty() && !spec.incomplete) {
            std::vector<TemplateArgument> arguments;
            for (usize n = 0; n < base_params.size(); ++n) {
                if (base_params[n].kind == frontend::ast::TemplateParameterList::Parameter::Kind::Value) {
                    auto expected = resolve_type(base_params[n].value_type, {}, spec.span);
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
                bool same = true;
                for (usize n = 0; n < arguments.size(); ++n) {
                    if (arguments[n].kind == TemplateArgument::Kind::Type) {
                        auto type = resolve_type(prior.specialization_arguments[n], {}, prior.span);
                        if (!type) return std::unexpected(type.error());
                        if (arguments[n].type != CanonicalType {type->class_type, type->pointer_depth, type->reference_access, type->mutable_pointers}) same = false;
                    } else {
                        auto expected = resolve_type(base_params[n].value_type, {}, prior.span);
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

core::Result<Program> ast_lowerer::lower(std::stop_token stop) {
    cancellation = stop;
    const auto cancelled = [] {
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "compilation cancelled"});
    };
    if (stop.stop_requested()) return cancelled();
    if (auto indexed = index_class_identities(); !indexed) return std::unexpected(indexed.error());
    // Check names even when no specialization is requested.
    const auto validate_type = [&](auto && self, frontend::ast::Type::ID id, SourceSpan span) -> core::Result<void> {
        const auto* syntax = type_syntax(id);
        if (!syntax || syntax->kind == frontend::ast::TypeSyntax::Kind::TemplateParameter ||
            syntax->kind == frontend::ast::TypeSyntax::Kind::ValueParameter ||
            syntax->kind == frontend::ast::TypeSyntax::Kind::ValueLiteral || !syntax->lookup_scope.empty()) return {};
        for (auto arg : syntax->template_arguments) {
            auto checked = self(self, arg, span);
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
            if (!expanded && (ref.arguments.size() < params.size() - (packed ? 1 : 0) ||
                (!packed && ref.arguments.size() != params.size())))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, ref.span, "incorrect concept template argument count"});
            for (auto arg : ref.arguments) {
                auto checked = validate_type(validate_type, arg, ref.span);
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

    std::erase_if(roots, [&](const auto& key) { return declarations[key.declaration.index.index()].deleted; });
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

    if (auto constants = validate_constants(); !constants) return std::unexpected(constants.error());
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
    for (u32 i = type.reference_access ? 1 : 0; i < type.pointer_depth; ++i) name += "*";
    if (type.reference_access) name += "&";
    if (type.reference_access == 2 || type.mutable_pointers) name = "mut " + name;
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
    return id;
}

void ast_lowerer::append_instruction(FunctionBuild& build, Function::Instruction instruction) {
    build.function.blocks.at(build.current_block.index()).instructions.push_back(std::move(instruction));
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

