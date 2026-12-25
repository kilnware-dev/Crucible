#include "core/integer_literal.hpp"
#include "frontend/ast/construction/state.hpp"
#include "core/intrinsic.hpp"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>

namespace frontend::ast {

core::Result<void> ast_builder::build_state::parse_alias(syntax_node::ID declaration_node,
    const std::string& namespace_prefix, bool exported_declaration,
    const std::vector<planned_template_parameter>& enclosing_parameters, SourceSpan private_owner) {
    auto parsed_alias = tree.children(declaration_node);
    const usize offset = parsed_alias.size() == 7 ? 1 : 0;
    std::vector<planned_template_parameter> parameters = enclosing_parameters;
    if (offset) {
        auto parsed = parse_template_parameters(parsed_alias.front().id);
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
    if (declaration_rule == syntax_kind::expression_statement) continue;
    if (declaration_rule == syntax_kind::namespace_declaration ||
        declaration_rule == syntax_kind::module_declaration) {
        if (declaration_rule == syntax_kind::module_declaration && declaration_stack.back().inside_namespace)
            return unsupported(declaration_node, "modules declared within namespaces are not yet supported");
        auto parsed_namespace = tree.children(declaration_node);
        const bool is_module = declaration_rule == syntax_kind::module_declaration;
        if (!is_module && declaration_stack.back().inside_module)
            return unsupported(declaration_node, "namespaces must be declared outside modules");
        mark_child(parsed_namespace.at(1), SK::namespace_name, true);
        std::string child_prefix = namespace_prefix;
        if (!is_module) {
            child_prefix += std::string(sources.identifier_table().find(
                qualified_symbol(parsed_namespace.at(1).id))) + "::";
        }
        declaration_stack.push_back({parsed_namespace.at(3).id, std::move(child_prefix),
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
            auto parameters = parse_template_parameters(parsed.at(0).id);
            if (!parameters) return std::unexpected(parameters.error());
            concept_plan.type_parameters = std::move(*parameters);
            auto result = parse_requirements(parsed.at(4).id, namespace_prefix, concept_plan.type_parameters, concept_plan.requirements);
            if (!result) return std::unexpected(result.error());
            concepts.push_back(std::move(concept_plan));
        }
        continue;
    }
    if (declaration_rule == syntax_kind::scoped_enum) {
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
        plan.enum_base = base->kind;
        plan.unscoped_enum = unscoped;
        mark_child(parsed.at(name_capture), SK::enum_name, true);
        plan.name = qualify_symbol(tokens[tree.position(parsed.at(name_capture).begin()).token_index].text, namespace_prefix);
        if (parsed.back().value.terminal == K::punc_semicolon) {
            plan.incomplete = true;
            classes.push_back(std::move(plan));
            continue;
        }

        // Narrow integer operands promote to i32; otherwise the initializer's
        // contextual integer type is its declared base. The wider working
        // representation permits checked signed arithmetic and final range checks.
        const unsigned promoted_bits = std::max(bits, 32u);
        const bool signed_promoted = bits < 32 || signed_base;
        const unsigned width = 2 * promoted_bits + 2;
        const auto min = signed_base ? llvm::APInt::getSignedMinValue(bits).sext(width) : llvm::APInt(width, 0);
        const auto max = signed_base ? llvm::APInt::getSignedMaxValue(bits).sext(width) : llvm::APInt::getMaxValue(bits).zext(width);
        const auto checked = [&](llvm::APInt value) {
            if (value.slt(min) || value.sgt(max)) throw std::out_of_range("enumerator");
            return value;
        };
        const auto promoted_min = signed_promoted ? llvm::APInt::getSignedMinValue(promoted_bits).sext(width) : llvm::APInt(width, 0);
        const auto promoted_max = signed_promoted ? llvm::APInt::getSignedMaxValue(promoted_bits).sext(width) : llvm::APInt::getMaxValue(promoted_bits).zext(width);
        const auto checked_operand = [&](llvm::APInt value) {
            if (value.slt(promoted_min) || value.sgt(promoted_max)) throw std::out_of_range("integer operand");
            return value;
        };
        const auto from_bits = [&](llvm::APInt value) {
            auto narrowed = value.trunc(promoted_bits);
            return signed_promoted ? narrowed.sext(width) : narrowed.zext(width);
        };
        const auto arithmetic_result = [&](llvm::APInt value) {
            return signed_promoted ? checked_operand(value) : from_bits(value);
        };
        const auto one = llvm::APInt(width, 1);
        llvm::APInt previous(width, 0);
        for (auto enumerator : tree.children(parsed.at(name_capture + 4).id)) {
            auto item = tree.children(enumerator.id);
            mark_child(item.at(0), SK::enum_member, true);
            const auto name = tokens[tree.position(item.at(0).begin()).token_index].text;
            if (std::any_of(plan.enumerators.begin(), plan.enumerators.end(), [&](const auto& e) { return e.first == name; }))
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(enumerator.id), "duplicate enumerator"});
            try {
                llvm::APInt value(width, 0);
                if (item.size() == 1) {
                    if (!plan.enumerators.empty()) value = checked(previous + one);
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
                    std::function<llvm::APInt(int)> evaluate;
                    std::function<llvm::APInt()> primary = [&]() -> llvm::APInt {
                        const auto op = kind();
                        if (op == K::punc_plus || op == K::punc_minus || op == K::punc_tilde) {
                            ++cursor;
                            auto operand = primary();
                            if (op == K::punc_minus) {
                                // Permit the magnitude of the signed minimum as
                                // the immediate operand of unary negation.
                                if (signed_promoted && operand == -promoted_min)
                                    return promoted_min;
                                return arithmetic_result(-checked_operand(operand));
                            }
                            operand = checked_operand(operand);
                            if (op == K::punc_tilde) return from_bits(~operand);
                            return operand;
                        }
                        if (op == K::punc_lparen) {
                            ++cursor;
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
                            return llvm::APInt(width, llvm::StringRef(found->second), 10);
                        }
                        if (op != K::number_literal) throw std::invalid_argument("constant");
                        std::string digits{sources.identifier_table().find(tokens[cursor++].text)};
                        const auto radix = core::normalize_integer_digits(digits);
                        llvm::APInt literal;
                        if (llvm::StringRef(digits).getAsInteger(radix, literal) || literal.getActiveBits() > promoted_bits)
                            throw std::out_of_range("literal");
                        return literal.zextOrTrunc(width);
                    };
                    evaluate = [&](int minimum) -> llvm::APInt {
                        auto left = primary();
                        while (precedence(kind()) >= minimum) {
                            auto op = kind();
                            auto rank = precedence(op);
                            ++cursor;
                            auto right = checked_operand(evaluate(rank + 1));
                            left = checked_operand(left);
                            switch (op) {
                            case K::punc_plus: left += right; break;
                            case K::punc_minus: left -= right; break;
                            case K::punc_star: left *= right; break;
                            case K::punc_slash: case K::punc_percent:
                                if (right.isZero()) throw std::invalid_argument("zero divisor");
                                if (signed_promoted && left == promoted_min && right == -one)
                                    throw std::out_of_range("division quotient");
                                left = op == K::punc_slash ? left.sdiv(right) : left.srem(right); break;
                            case K::punc_pipe: left |= right; break;
                            case K::punc_ampersand: left &= right; break;
                            case K::punc_caret: left ^= right; break;
                            case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron: {
                                if (right.isNegative() || right.getLimitedValue(promoted_bits) >= promoted_bits)
                                    throw std::invalid_argument("shift count");
                                const auto shift = static_cast<unsigned>(right.getZExtValue());
                                left = op == K::punc_lchevron_lchevron ? from_bits(left.shl(shift)) : left.ashr(shift);
                                break;
                            }
                            default: throw std::invalid_argument("operator");
                            }
                            left = arithmetic_result(left);
                        }
                        return left;
                    };
                    value = checked(checked_operand(evaluate(1)));
                    if (cursor != end) throw std::invalid_argument("trailing tokens");
                }
                llvm::SmallString<48> digits;
                value.toString(digits, 10, true);
                plan.enumerators.emplace_back(name, digits.str().str());
                previous = value;
            } catch (const std::exception&) {
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span_of(enumerator.id), "invalid or out-of-range enumerator constant"});
            }
        }
        classes.push_back(std::move(plan));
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
        if (!*enabled) continue;
        function_node = guard.at(2).id;
        function_rule = tree.get(function_node).kind;
    }
    const bool external = function_rule == syntax_kind::foreign_function;
    if (function_rule != syntax_kind::function && function_rule != syntax_kind::fallible_function && !external) {
        continue;
    }
    auto function = parse_function(function_node, namespace_prefix, exported_declaration, external, {}, {});
    if (!function) {
        return std::unexpected(function.error());
    }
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
    // The global main symbol always uses C linkage, even in a library.
    // It may be pulled from a static archive by the platform CRT; an application
    // can instead supply a separately named extern callback to that library.
    if (sources.identifier_table().find(function->name) == "main") {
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
