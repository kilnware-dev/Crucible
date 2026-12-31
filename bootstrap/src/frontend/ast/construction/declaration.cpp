#include "frontend/numeric_literal.hpp"
#include "frontend/ast/construction/state.hpp"
#include "core/intrinsic.hpp"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>

namespace frontend::ast {

core::Result<void> ast_builder::build_state::parse_enum(syntax_node::ID declaration_node, const std::string& namespace_prefix, bool exported_declaration, SourceSpan private_owner) {
        using K = Token::Kind;
        auto parsed = tree.children(declaration_node);
        const bool unscoped = parsed.at(1).value.terminal != K::kw_class;
        const usize name_capture = unscoped ? 1 : 2;
        auto base = token_type(parsed.at(name_capture + 2).id);
        if (!base) return std::unexpected(base.error());
        unsigned bits = 0;
        bool signed_base = false;
        switch (base->kind) {
        case K::kw_i08: signed_base = true; [[fallthrough]];
        case K::kw_u08: bits = 8; break;
        case K::kw_i16: signed_base = true; [[fallthrough]];
        case K::kw_u16: bits = 16; break;
        case K::kw_i32: signed_base = true; [[fallthrough]];
        case K::kw_u32: bits = 32; break;
        case K::kw_i64: signed_base = true; [[fallthrough]];
        case K::kw_u64: bits = 64; break;
        case K::kw_i128: signed_base = true; [[fallthrough]];
        case K::kw_u128: bits = 128; break;
        case K::kw_ptrdiff: signed_base = true; [[fallthrough]];
        case K::kw_usize: bits = sizeof(void*) * 8; break;
        default: break;
        }
        if (!bits || !base->suffixes.empty() || base->qualifier != K::none)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(declaration_node), "enum base must be an unqualified integer type"});
        planned_class plan;
        plan.span = span_of(declaration_node);
        plan.exported = exported_declaration;
        plan.private_owner = private_owner;
        plan.enum_base = base->kind;
        plan.unscoped_enum = unscoped;
        mark_child(parsed.at(name_capture), SK::enum_name, true);
        plan.name = qualify_symbol(tokens[tree.position(parsed.at(name_capture).begin()).token_index].text, namespace_prefix);
        if (parsed.back().value.terminal == K::punc_semicolon) {
            plan.incomplete = true;
            classes.push_back(std::move(plan));
            return {};
        }

        auto previous = NumericLiteral::parse("0");
        for (auto enumerator : tree.children(parsed.at(name_capture + 4).id)) {
            plan.enumerator_spans.push_back(span_of(enumerator.id));
            auto item = tree.children(enumerator.id);
            mark_child(item.at(0), SK::enum_member, true);
            const auto name = tokens[tree.position(item.at(0).begin()).token_index].text;
            if (std::any_of(plan.enumerators.begin(), plan.enumerators.end(), [&](const auto& e) { return e.first == name; }))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(enumerator.id), "duplicate enumerator"});
            try {
                auto value = NumericLiteral::parse("0");
                if (item.size() == 1) {
                    if (!plan.enumerators.empty()) value = previous.binary(K::punc_plus, NumericLiteral::parse("1"));
                } else {
                    const auto& expr = tree.get(item.at(2).id);
                    auto cursor = tree.position(expr.begin).token_index;
                    const auto end = tree.position(expr.end).token_index;
                    auto kind = [&] { return cursor < end ? tokens[cursor].kind : K::end_of_file; };
                    auto precedence = [](K op) {
                        switch (op) {
                        case K::punc_pipe: return 1;
                        case K::punc_caret: return 2;
                        case K::punc_ampersand: return 3;
                        case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron: return 4;
                        case K::punc_plus: case K::punc_minus: return 5;
                        case K::punc_star: case K::punc_slash: case K::punc_percent: return 6;
                        default: return 0;
                        }
                    };
                    std::function<NumericLiteral(int)> evaluate;
                    std::function<NumericLiteral()> primary = [&]() -> NumericLiteral {
                        const auto op = kind();
                        if (op == K::punc_plus || op == K::punc_minus || op == K::punc_tilde) {
                            ++cursor;
                            return primary().unary(op);
                        }
                        if (op == K::punc_lparen) {
                            ++cursor;
                            auto [cast_bits, cast_signed] = numeric_integer_kind(kind());
                            if (cast_bits && cursor + 1 < end && tokens[cursor + 1].kind == K::punc_rparen) {
                                cursor += 2;
                                auto operand = primary();
                                return NumericLiteral::parse(operand.converted_integer(cast_bits, cast_signed, true));
                            }
                            auto result = evaluate(1);
                            if (kind() != K::punc_rparen) throw std::invalid_argument("parenthesis");
                            ++cursor;
                            return result;
                        }
                        if (op == K::identifier) {
                            auto symbol = tokens[cursor++].text;
                            auto found = std::find_if(plan.enumerators.begin(), plan.enumerators.end(),
                                [&](const auto& e) { return e.first == symbol; });
                            if (found == plan.enumerators.end()) throw std::invalid_argument("unknown enumerator");
                            return NumericLiteral::parse(found->second);
                        }
                        if (op != K::number_literal) throw std::invalid_argument("constant");
                        std::string digits{sources.identifier_table().find(tokens[cursor++].text)};
                        return NumericLiteral::parse(digits);
                    };
                    evaluate = [&](int minimum) -> NumericLiteral {
                        auto left = primary();
                        while (precedence(kind()) >= minimum) {
                            auto op = kind();
                            auto rank = precedence(op);
                            ++cursor;
                            left = left.binary(op, evaluate(rank + 1));
                        }
                        return left;
                    };
                    value = evaluate(1);
                    if (cursor != end) throw std::invalid_argument("trailing tokens");
                }
                auto digits = value.converted_integer(bits, signed_base);
                plan.enumerators.emplace_back(name, digits);
                previous = NumericLiteral::parse(digits);
            } catch (const std::exception&) {
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(enumerator.id), "invalid or out-of-range enumerator constant"});
            }
        }
        classes.push_back(std::move(plan));
        return {};
}


core::Result<void> ast_builder::build_state::parse_alias(syntax_node::ID declaration_node,
    const std::string& namespace_prefix, bool exported_declaration,
    const std::vector<planned_template_parameter>& enclosing_parameters, SourceSpan private_owner) {
    auto parsed_alias = tree.children(declaration_node);
    const usize offset = parsed_alias.size() == 7 ? 1 : 0;
    std::vector<planned_template_parameter> parameters = enclosing_parameters;
    if (offset) {
        auto parsed = parse_template_parameters(parsed_alias.front().id, namespace_prefix);
        if (!parsed) return std::unexpected(parsed.error());
        parameters.insert(parameters.end(), parsed->begin(), parsed->end());
        auto head = tree.children(parsed_alias.front().id);
        if (head.size() != 4 || parsed->empty())
            return unsupported(declaration_node, "alias template requires an unconstrained nonempty template head");
    }
    auto target = token_type(parsed_alias.at(3 + offset).id);
    if (!target) {
        return std::unexpected(target.error());
    }
    const usize name_index = tree.position(parsed_alias.at(1 + offset).begin()).token_index;
    mark_token(name_index, SK::type, true);
    auto qualified = qualify_type(*target, namespace_prefix, parameters);
    if (qualified.inline_class) {
        if (!qualified.pointer_depth || qualified.reference_kind != Token::Kind::none)
            return unsupported(declaration_node, "inline incomplete class requires a pointer");
        planned_class opaque{};
        opaque.name = qualified.name;
        opaque.span = span_of(declaration_node);
        opaque.incomplete = true;
        if (std::none_of(classes.begin(), classes.end(), [&](const auto& c) { return c.name == opaque.name; }))
            classes.push_back(std::move(opaque));
    }
    aliases.push_back({qualify_symbol(tokens[name_index].text, namespace_prefix),
                       qualified, span_of(declaration_node), exported_declaration});
    aliases.back().template_parameters = parameters;
    aliases.back().enclosing_parameter_count = enclosing_parameters.size();
    aliases.back().private_owner = private_owner;
    auto tail_id = parsed_alias.at(4 + offset).id;
    for (;;) {
        auto tail = tree.children(tail_id);
        if (tail.empty()) break;
        auto part = token_type(tail.at(1).id);
        if (!part) return std::unexpected(part.error());
        aliases.back().alternatives.push_back(qualify_type(*part, namespace_prefix, parameters));
        tail_id = tail.at(2).id;
    }
    return {};
}

core::Result<void> ast_builder::build_state::parse_declarations(syntax_node::ID root) {
if (tree.get(root).kind != syntax_kind::translation_unit) {
    return unsupported(root, "expected a translation unit");
}
auto unit = tree.children(root);

struct declaration_scope {
    syntax_node::ID declarations;
    std::string prefix;
    bool inside_namespace{};
    bool inside_module{};
    usize next{};
    bool exported{};
    std::string abi;
};
std::vector<declaration_scope> declaration_stack{{unit.at(0).id, std::string{}}};

for (;;) {
    if (declaration_stack.empty()) {
        break;
    }
    auto& scope = declaration_stack.back();
    auto entries = tree.children(scope.declarations);
    if (scope.next == entries.size()) {
        declaration_stack.pop_back();
        continue;
    }
    auto entry = tree.children(entries.at(scope.next++).id);
    const bool explicit_export = entry.front().is_token();
    const bool exported_declaration = scope.exported || explicit_export;
    auto declaration_node = entry.at(explicit_export ? 1 : 0).id;
    const std::string namespace_prefix = scope.prefix;
    std::string abi = scope.abi;
    if (tree.get(declaration_node).kind == syntax_kind::extern_context) {
        auto parts = tree.children(declaration_node);
        abi = sources.identifier_table().find(tokens[tree.position(parts.at(1).begin()).token_index].text);
        if (abi != "\"C\"" && abi != "\"system\"" && abi != core::intrinsic_binding)
            return unsupported(declaration_node, "unknown foreign ABI");
        declaration_node = parts.at(2).id;
    }
    bool thread_local_storage = false;
    if (tree.get(declaration_node).kind == syntax_kind::statement) {
        auto parts = tree.children(declaration_node);
        thread_local_storage = parts.front().is_token() && parts.front().value.terminal == Token::Kind::kw_thread_local;
        if (thread_local_storage) declaration_node = parts.at(1).id;
    }
    const auto declaration_rule = tree.get(declaration_node).kind;
    if (declaration_rule == syntax_kind::declaration_block) {
        declaration_stack.push_back({tree.children(declaration_node).at(1).id, namespace_prefix,
            scope.inside_namespace, scope.inside_module, 0, exported_declaration, abi});
        continue;
    }
    if (declaration_rule == syntax_kind::abstract_global) {
        if (!abi.empty() || thread_local_storage)
            return unsupported(declaration_node, "abstract memory spaces cannot declare runtime linkage or thread storage");
        const auto parts = tree.children(declaration_node);
        const bool external = parts.size() == 5 && parts.front().value.terminal == Token::Kind::kw_extern;
        const auto identifier = parts.at(external ? 3 : 2);
        const auto symbol = tokens[tree.position(identifier.begin()).token_index].text;
        const auto name = qualify_symbol(symbol, namespace_prefix);
        mark_child(identifier, SK::variable, !external);
        context.abstract_spaces.push_back({name, span_of(declaration_node), exported_declaration, external});
        continue;
    }
    if (declaration_rule == syntax_kind::abstract_class) {
        if (!abi.empty() || thread_local_storage)
            return unsupported(declaration_node, "abstract classes cannot declare native linkage or thread storage");
        const auto wrapper = tree.children(declaration_node);
        const auto parts = tree.children(wrapper.at(1).id);
        if (parts.size() != 5 || !parts.front().is_token() ||
            parts.front().value.terminal != Token::Kind::kw_class)
            return unsupported(declaration_node, "abstract class requires a named field-only definition");
        const auto name = qualify_symbol(qualified_symbol(parts.at(1).id), namespace_prefix);
        mark_child(parts.at(1), SK::class_name, true);
        TypeSyntax target{};
        target.kind = TypeSyntax::Kind::Named;
        target.builtin = Token::Kind::identifier;
        target.name = name;
        target.span = span_of(parts.at(1).id);
        ast_context::AbstractClass model{name, context.types.add_dependent({context.type_syntax.add(target)}),
            span_of(declaration_node), exported_declaration, {}};
        for (const auto& member : tree.children(parts.at(3).id)) {
            const auto field = tree.children(member.id);
            if (field.size() != 3 || field.front().is_token() ||
                tree.get(field.front().id).kind != syntax_kind::type ||
                !field.at(1).is_token() || field.at(1).value.terminal != Token::Kind::identifier)
                return unsupported(member.id, "abstract class members must be typed proof-only fields");
            auto type = token_type(field.front().id);
            if (!type) return std::unexpected(type.error());
            const auto symbol = tokens[tree.position(field.at(1).begin()).token_index].text;
            mark_child(field.at(1), SK::property, true);
            model.fields.push_back({symbol, materialize_type(qualify_type(*type, namespace_prefix, {}), {}), span_of(member.id)});
        }
        context.abstract_classes.push_back(std::move(model));
        continue;
    }
    if (declaration_rule == syntax_kind::expression_statement) continue;
    if (declaration_rule == syntax_kind::namespace_declaration ||
        declaration_rule == syntax_kind::module_declaration) {
        if (declaration_rule == syntax_kind::module_declaration && declaration_stack.back().inside_namespace)
            return unsupported(declaration_node, "modules declared within namespaces are not yet supported");
        auto parsed_namespace = tree.children(declaration_node);
        const bool is_module = declaration_rule == syntax_kind::module_declaration;
        const bool shorthand = is_module && parsed_namespace.size() == 6;
        mark_child(parsed_namespace.at(shorthand ? 2 : 1), SK::namespace_name, true);
        std::string child_prefix = namespace_prefix;
        if (!is_module || shorthand) {
            child_prefix += std::string(sources.identifier_table().find(
                shorthand ? tokens[tree.position(parsed_namespace.at(2).begin()).token_index].text : qualified_symbol(parsed_namespace.at(1).id))) + "::";
        }
        const auto declaration_span = span_of(declaration_node);
        if (!tree.attributes.empty()) {
            auto entity_name = child_prefix;
            if (is_module) {
                const auto registered = std::find_if(source.modules.begin(), source.modules.end(), [&](const auto& module) {
                    return module.offset == declaration_span.offset;
                });
                if (registered != source.modules.end()) entity_name = registered->name;
                else entity_name = namespace_prefix + std::string(sources.identifier_table().find(
                    tokens[tree.position(parsed_namespace.at(shorthand ? 2 : 1).begin()).token_index].text));
            } else if (entity_name.ends_with("::")) entity_name.resize(entity_name.size() - 2);
            active_namespace_prefix = namespace_prefix;
            active_type_scope = namespace_prefix;
            active_type_parameters.clear();
            attach_attributes(EntitySite{.kind = is_module ? EntitySite::Kind::Module : EntitySite::Kind::Namespace,
                .name = sources.identifier_table().intern(entity_name), .span = declaration_span},
                attribute_scope());
        }
        declaration_stack.push_back({parsed_namespace.at(shorthand ? 4 : 3).id, std::move(child_prefix),
            declaration_stack.back().inside_namespace || !is_module,
            declaration_stack.back().inside_module || is_module, 0, exported_declaration, abi});
        continue;
    }
    if (abi == core::intrinsic_binding &&
        declaration_rule != syntax_kind::function &&
        declaration_rule != syntax_kind::foreign_function &&
        declaration_rule != syntax_kind::guarded_function)
        return unsupported(declaration_node, "intrinsic contexts may only contain function declarations");
    if (declaration_rule == syntax_kind::dynamic_function) {
        auto variable = plan_dynamic(declaration_node, abi);
        if (!variable) return std::unexpected(variable.error());
        globals.push_back({std::move(*variable), namespace_prefix, exported_declaration});
        continue;
    }
    if (declaration_rule == syntax_kind::meta_literal_declaration) {
        auto parts = tree.children(declaration_node);
        const auto token = [&](usize i) { return tokens[tree.position(parts.at(i).begin()).token_index].text; };
        if (sources.identifier_table().find(token(4)) != "\"\"")
            return unsupported(declaration_node, "literal function declaration requires an empty string name");
        auto body = plan_block(parts.at(12).id);
        if (!body) return std::unexpected(body.error());
        literal_functions.push_back({token(3), token(8), namespace_prefix, span_of(declaration_node),
            span_of(parts.at(12).id), std::move(*body), exported_declaration});
        continue;
    }
    if (declaration_rule == syntax_kind::qualified_constant) {
        auto parts = tree.children(declaration_node);
        auto type = token_type(parts.at(2).id);
        if (!type) return std::unexpected(type.error());
        auto name = qualify_symbol(qualified_symbol(parts.at(3).id), namespace_prefix);
        if (!established_scope(sources.identifier_table().find(name))) {
            name = sources.identifier_table().intern(namespace_prefix + std::string(sources.identifier_table().find(name)));
            if (!established_scope(sources.identifier_table().find(name)))
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, span_of(declaration_node), "qualified constant type is not declared"});
        }
        if (auto valid = validate_expression(parts.at(5).id); !valid) return valid;
        mark_child(parts.at(3), SK::variable, true);
        constants.push_back({name, qualify_type(*type, namespace_prefix, {}), parts.at(5).id,
            span_of(declaration_node), namespace_prefix, exported_declaration});
        continue;
    }
    if (declaration_rule == syntax_kind::variable) {
        auto variable = plan_variable(declaration_node);
        if (!variable) return std::unexpected(variable.error());
        variable->thread_local_storage = thread_local_storage;
        if (thread_local_storage && !abi.empty())
            return unsupported(declaration_node, "foreign thread-local storage is not supported");
        const bool foreign_declaration = !abi.empty() && !variable->expression && !variable->has_constructor_initializer;
        if (!abi.empty() && variable->type == Token::Kind::none)
            return unsupported(declaration_node, "foreign variables require an explicit type");
        globals.push_back({std::move(*variable), namespace_prefix, exported_declaration,
            false, {}, abi, foreign_declaration});
        continue;
    }
    if (declaration_rule == syntax_kind::named_concept) {
        auto parsed = tree.children(declaration_node);
        if (parsed.size() == 6) {
            planned_function concept_plan;
            concept_plan.span = span_of(declaration_node);
            concept_plan.exported = exported_declaration;
            concept_plan.name = qualify_symbol(tokens[tree.position(parsed.at(2).begin()).token_index].text, namespace_prefix);
            auto parameters = parse_template_parameters(parsed.at(0).id, namespace_prefix);
            if (!parameters) return std::unexpected(parameters.error());
            concept_plan.type_parameters = std::move(*parameters);
            auto result = parse_requirements(parsed.at(4).id, namespace_prefix, concept_plan.type_parameters, concept_plan.requirements);
            if (!result) return std::unexpected(result.error());
            concepts.push_back(std::move(concept_plan));
        } else {
            planned_function concept_plan;
            concept_plan.span = span_of(declaration_node);
            concept_plan.exported = exported_declaration;
            concept_plan.name = qualify_symbol(tokens[tree.position(parsed.at(1).begin()).token_index].text, namespace_prefix);
            auto requirements = parsed.at(3).id;
            while (!tree.children(requirements).empty()) {
                auto req = tree.children(requirements);
                planned_requirement type_requirement {};
                type_requirement.span = span_of(requirements);
                type_requirement.owner_type.kind = Token::Kind::identifier;
                type_requirement.owner_type.name = qualified_symbol(req.at(0).id);
                type_requirement.owner_type.span = type_requirement.span;
                type_requirement.owner_type = qualify_type(type_requirement.owner_type, namespace_prefix, {});
                // No operation name: the requirement asks only for the type.
                concept_plan.requirements.push_back(std::move(type_requirement));
                requirements = req.at(2).id;
            }
            concepts.push_back(std::move(concept_plan));
        }
        continue;
    }
    if (declaration_rule == syntax_kind::scoped_enum) {
        auto result = parse_enum(declaration_node, namespace_prefix, exported_declaration);
        if (!result) return result;
        continue;
    }
    if (declaration_rule == syntax_kind::type_alias) {
        auto result = parse_alias(declaration_node, namespace_prefix, exported_declaration);
        if (!result) return result;
        continue;
    }
    if (declaration_rule == syntax_kind::class_declaration) {
        auto result = parse_class(declaration_node, namespace_prefix, exported_declaration);
        if (!result) return std::unexpected(result.error());
        continue;
    }
    if (declaration_rule == syntax_kind::virtual_function)
        return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(declaration_node), "virtual member must be declared in its class body"});
    auto function_node = declaration_node;
    auto function_rule = declaration_rule;
    if (declaration_rule == syntax_kind::guarded_function) {
        auto guard = tree.children(declaration_node);
        auto visible = [&](const EnvironmentEntry& entry, SourceSpan use) {
            return frontend::declaration_visible_at(sources, entry.span, entry.exported, use);
        };
        std::function<core::Result<bool>(syntax_node::ID)> evaluate;
        evaluate = [&](syntax_node::ID id) -> core::Result<bool> {
            auto expr = tree.children(id);
            const auto& captures = expr;
            if (tree.get(id).kind == syntax_kind::guard_primary) {
                if (captures.size() == 2) { auto value = evaluate(captures.at(1).id); if (!value) return value; return !*value; }
                if (captures.size() == 3) return evaluate(captures.at(1).id);
                std::string name(sources.identifier_table().find(qualified_symbol(captures.at(0).id)));
                const EnvironmentEntry* concept_entry = nullptr;
                for (const auto& entry : environment) {
                    if (!entry.concept_declaration || !visible(entry, span_of(id))) continue;
                    if (entry.name != (name.find("::") == std::string::npos && !namespace_prefix.empty() ? namespace_prefix + name : name)) continue;
                    if (concept_entry) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span_of(id), "ambiguous concept: " + name});
                    concept_entry = &entry;
                }
                if (!concept_entry) return std::unexpected(core::Error{core::ErrorCode::SemanticError, span_of(id), "unknown concept: " + name});
                auto prefix = concept_entry->name.substr(0, concept_entry->name.rfind("::") == std::string::npos ? 0 : concept_entry->name.rfind("::") + 2);
                for (const auto& requirement : concept_entry->requirements) {
                    // Exported, unconditional declarations form the target-wide capability environment.
                    if (std::none_of(environment.begin(), environment.end(), [&](const auto& entry) {
                        return !entry.concept_declaration && ((entry.exported && !frontend::symbol_context(sources.get(entry.span.file), entry.span.offset) && requirement.find("::") != std::string::npos) || visible(entry, concept_entry->span)) &&
                            (entry.name == requirement || entry.name == prefix + requirement);
                    })) return false;
                }
                return true;
            }
            auto lhs = evaluate(captures.at(0).id);
            if (!lhs || captures.size() == 1) return lhs;
            auto rhs = evaluate(captures.at(2).id);
            if (!rhs) return rhs;
            return tree.get(id).kind == syntax_kind::guard_conjunction ? *lhs && *rhs : *lhs || *rhs;
        };
        auto enabled = evaluate(guard.at(1).id);
        if (!enabled) return std::unexpected(enabled.error());
        if (!*enabled) { discard_attributes_in(span_of(guard.at(2).id)); continue; }
        function_node = guard.at(2).id;
        function_rule = tree.get(function_node).kind;
    }
    const bool abstract_helper = function_rule == syntax_kind::abstract_helper;
    if (abstract_helper) {
        function_node=tree.children(function_node).back().id;
        function_rule=tree.get(function_node).kind;
        if (function_rule!=syntax_kind::function || !abi.empty())
            return unsupported(function_node,"abstract proof helper requires an ordinary function body without native linkage");
    }
    const bool implicit_function = function_rule == syntax_kind::implicit_function;
    if (implicit_function) {
        function_node = tree.children(function_node).back().id;
        function_rule = tree.get(function_node).kind;
    }
    const bool external = function_rule == syntax_kind::foreign_function;
    if (function_rule != syntax_kind::phase_function && function_rule != syntax_kind::meta_inline_function && function_rule != syntax_kind::function && function_rule != syntax_kind::fallible_function && function_rule != syntax_kind::operator_function &&
        function_rule != syntax_kind::deleted_function && !external) {
        continue;
    }
    auto function = parse_function(function_node, namespace_prefix, exported_declaration, external, {}, {});
    if (!function) {
        return std::unexpected(function.error());
    }
    if (abstract_helper) {
        if (function->forward_declaration || function->deleted || function->has_receiver || function->c_variadic ||
            function->infer_results || function->infer_failures || !function->failure_types.empty() ||
            (!function->result_types.empty() && (function->result_types.size()!=1 || function->result_types[0].kind!=Token::Kind::kw_void || !function->result_types[0].suffixes.empty())))
            return unsupported(function_node,"abstract proof helper requires a body with no native result, receiver or failures");
        function->abstract_contract=true;
    }
    if (implicit_function) {
        if (!function->qualified_conversion)
            return unsupported(function_node, "implicit namespace-scope function requires a qualified conversion");
        function->implicit_constructor = true;
    }
    if (function->execution_phase != Token::Kind::none && !abi.empty())
        return unsupported(function_node, "phase-qualified functions are not foreign bindings");
    if (!external && !abi.empty()) {
        if ((abi != core::intrinsic_binding && !function->template_parameters.empty()) ||
            !function->failure_types.empty() || function->has_receiver || function->result_types.size() > 1)
            return unsupported(function_node, "foreign functions require a non-template signature without failures or a receiver");
        function->function_abi = abi;
        if (function->forward_declaration) {
            function->external = true;
            function->forward_declaration = false;
            function->deleted = false;
        }
    }
    if (function->c_variadic && (!function->external || function->function_abi != "\"C\"" ||
        function->native_extern || function->has_receiver || function->infer_results ||
        function->infer_failures || !function->failure_types.empty() || function->result_types.size() != 1))
        return unsupported(function_node, "C variadic declarations require extern \"C\" linkage, no body and a fixed ordinary result");
    // The global main symbol always uses C linkage, even in a library.
    // It may be pulled from a static archive by the platform CRT; an application
    // can instead supply a separately named extern callback to that library.
    if (sources.identifier_table().find(function->name) == "main") {
        if (function->infer_failures || !function->failure_types.empty())
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, function->span,
                "main cannot declare a raised failure interface"});
        if (!function->function_abi.empty() && function->function_abi != "\"C\"")
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, function->span, "main requires the C ABI"});
        function->function_abi = "\"C\"";
        function->native_extern = false;
        if (function->forward_declaration) {
            function->external = true;
            function->forward_declaration = false;
            function->deleted = false;
        }
    }
    if (function->function_abi == core::intrinsic_binding) {
        if (!function->external || function->has_receiver || !function->failure_types.empty())
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, function->span,
                "intrinsic bindings are declarations without a body, receiver or raised failures"});
        if (core::find_intrinsic(sources.identifier_table().find(function->name)) == core::Intrinsic::None)
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, function->span,
                "unknown compiler intrinsic"});
        for (const auto& parameter : function->parameters)
            if (core::find_intrinsic(sources.identifier_table().find(function->name)) == core::Intrinsic::PopulationCount &&
                (parameter.type.qualifier == Token::Kind::kw_mut || parameter.type.qualifier == Token::Kind::kw_auto))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, function->span,
                    "population_count requires an ordinary value parameter"});
    }
    functions.push_back(std::move(*function));
}

return {};
}

} // namespace frontend::ast
