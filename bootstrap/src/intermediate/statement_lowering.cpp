#include "frontend/ast/expr/numeric.hpp"
#include "core/integer_literal.hpp"
#include <functional>
#include <limits>
#include <set>
#include "intermediate/statement_lowering.hpp"
#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/expr/member_access.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/declaration.hpp"
#include "frontend/ast/stmt/return.hpp"
#include "frontend/ast/stmt/expression.hpp"
#include "frontend/ast/stmt/conditional.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/stmt/for.hpp"
#include "frontend/ast/stmt/loop_control.hpp"

namespace intermediate {

core::Result<void> ast_lowerer::lower_variable(FunctionBuild& build,
    const frontend::ast::decl::Variable& variable, SourceSpan span) {
    // Establish the variable (including a selected implicit conversion)
    // before ending the receiving full expression and its temporaries.
    const bool full = build.expression_depth++ == 0;
    const auto prior_bindings = build.scopes.back().size();
    auto lowered = lower_variable_body(build, variable, span);
    --build.expression_depth;
    if (lowered && variable.initializer.kind && variable.initializer.index &&
        !variable.has_constructor_initializer && build.scopes.back().size() == prior_bindings + 1)
        debug_binding(build, build.scopes.back().back());
    if (lowered && full && !build.expression_temporaries.empty() &&
        build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None)
        return cleanup_expression_temporaries(build, span, true);
    return lowered;
}

core::Result<void> ast_lowerer::lower_variable_body(FunctionBuild& build,
    const frontend::ast::decl::Variable& variable, SourceSpan span) {
    Type expected_type{};
    if (variable.type) {
        auto resolved = resolve_body_type(build, variable.type, span);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }

        expected_type = *resolved;
    }
    bool readonly_binding = variable.readonly_inferred;
    if (const auto* syntax = type_syntax(variable.type)) {
        readonly_binding = !syntax->pointer_depth && syntax->qualifier == frontend::Token::Kind::kw_const;
        if (!syntax->pointer_depth && syntax->qualifier == frontend::Token::Kind::kw_auto) {
            auto mutabilities = lexical_mutabilities(build);
            if (std::none_of(mutabilities.begin(), mutabilities.end(), [&](const auto& entry) { return entry.first == syntax->qualifier_source; })) {
                auto global = global_mutability(syntax->qualifier_source, build.function.name, build.owner_class, span);
                if (!global) return std::unexpected(global.error());
                if (*global) mutabilities.emplace_back(syntax->qualifier_source, **global);
            }
            auto mut = qualifier_is_mutable(*syntax, {build.template_arguments, build.template_parameters, build.owner_class, mutabilities}, span);
            if (!mut) return std::unexpected(mut.error());
            readonly_binding = !*mut;
        }
    }
    if (expected_type.reference_access) {
        if (!variable.initializer.kind || !variable.initializer.index || variable.has_constructor_initializer)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, "reference requires an initializer"});
        auto address = bind_reference(build, variable.initializer, expected_type);
        if (!address) return std::unexpected(address.error());
        Type designated = expected_type;
        designated.reference_access = 0;
        designated.remove_pointers();
        build.scopes.back().push_back(LocalBinding{variable.name, {}, *address, designated, false, true, expected_type.reference_access == 1});
        describe_local(build.scopes.back().back(), span, core::SemanticKind::variable);
        return {};
    }
    if (variable.has_constructor_initializer || !variable.initializer.kind || !variable.initializer.index) {
        if (expected_type == Type{}) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, span,
                                               "construction requires an explicit type"});
        }
        auto constructed = lower_object_construction(build, variable, expected_type, span);
        if (constructed && variable.type && !build.scopes.back().empty()) {
            if (readonly_binding)
                build.scopes.back().back().readonly = true;
        }
        return constructed;
    }

    if (expected_type != Type{}) {
        const ClassDefinition* definition = program.find(expected_type.class_type);
        if (expected_type.pointer_depth == 0 && definition != nullptr && definition->builtin_type == frontend::Token::Kind::none) {
            auto constructed = lower_object_construction(build, variable, expected_type, span);
        if (constructed && variable.type && !build.scopes.back().empty()) {
            if (readonly_binding)
                build.scopes.back().back().readonly = true;
        }
        return constructed;
        }
    }

    if (expected_type == Type{} && frontend::ast::is_meta_numeric(context, variable.initializer)) {
        try {
            if (!frontend::ast::evaluate_meta_numeric(context, sources.identifier_table(), variable.initializer).boolean)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "inferred variable requires a concrete numeric type"});
        } catch (const std::exception& e) {
            return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, e.what()});
        }
    }
    auto value = lower_expression(build, variable.initializer, expected_type);
    if (!value) {
        return std::unexpected(value.error());
    }

    if (!*value && build.function.blocks.at(build.current_block.index()).terminator.kind !=
        Function::BasicBlock::Terminator::Kind::None) return {};
    if (!*value) return std::unexpected(core::Error {core::ErrorCode::SemanticError, span, "initializer requires a value"});
    const Type value_type = build.value_types.at(*value);

    if (expected_type != Type{} && value_type != expected_type) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, variable.initializer.span, "initializer has the wrong type: expected " + diagnostic_type(expected_type) + ", got " + diagnostic_type(value_type)});
    }

    auto local = allocate_local(build, variable.name, value_type, *value, span);
    if (!local) {
        return std::unexpected(local.error());
    }
    if (readonly_binding)
        build.scopes.back().back().readonly = true;
    return {};
}

core::Result<void> ast_lowerer::lower_switch_statement(FunctionBuild& build, frontend::ast::Statement::ID statement_id) {
    using K = frontend::Token::Kind;
    using Term = Function::BasicBlock::Terminator;
    using I = Function::Instruction;
    using namespace frontend::ast;
    const auto& selection = context.statements.get<stmt::Switch>(statement_id);
    const auto& statements = context.statements.get<stmt::Block>(selection.body).statements;
    const auto label_kind = context.statements.kind<stmt::SwitchLabel>();
    const auto error = [](SourceSpan span, std::string message) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, span, std::move(message)});
    };
    auto selector = lower_expression(build, selection.selector);
    if (!selector) return std::unexpected(selector.error());
    if (!*selector) return error(selection.selector.span, "switch selector must be an integer");
    const auto selector_type = build.value_types.at(*selector);
    auto type = selector_type;
    const auto* definition = program.find(type.class_type);
    const bool scoped_selector = definition && definition->scoped_enum && !definition->unscoped_enum && !type.pointer_depth;
    if (definition && definition->scoped_enum && !type.pointer_depth) {
        type = builtin_type(definition->builtin_type);
        I conversion{};
        conversion.kind = I::Kind::Conversion;
        conversion.conversion = I::ConversionKind::Explicit;
        conversion.type = type;
        conversion.operand_type = selector_type;
        conversion.arguments = {*selector};
        conversion.result = make_value(build, type, selection.selector.span);
        conversion.span = selection.selector.span;
        selector = conversion.result;
        append_instruction(build, std::move(conversion));
    }
    if (!is_integer_type(type)) return error(selection.selector.span, "switch selector must be an integer or enum");
    auto size = size_of_type(type, selection.selector.span);
    if (!size) return std::unexpected(size.error());
    const auto kind = builtin_kind(type);
    const bool signed_type = kind == K::kw_i08 || kind == K::kw_i16 || kind == K::kw_i32 ||
        kind == K::kw_i64 || kind == K::kw_i128 || kind == K::kw_ptrdiff;
    const auto bits = *size * 8;
    // Evaluate case expressions without emitting their evaluation into live code.
    // References must lower to compile-time integer constants, never to loads.
    std::function<std::optional<i64>(Expression::ID)> constant = [&](Expression::ID expression) -> std::optional<i64> {
        const auto parse = [](std::string digits) -> std::optional<i64> {
            try {
                const auto radix = core::normalize_integer_digits(digits);
                usize used = 0;
                auto value = std::stoll(digits, &used, radix);
                if (used == digits.size()) return value;
            } catch (const std::exception&) {}
            return std::nullopt;
        };
        if (expression.kind == context.expressions.kind<expr::Integer>())
            return parse(std::string(sources.identifier_table().find(context.expressions.get<expr::Integer>(expression).digits)));
        if (expression.kind == context.expressions.kind<expr::Reference>()) {
            FunctionBuild probe = build;
            const auto block = add_block(probe);
            probe.current_block = block;
            auto value = lower_expression(probe, expression);
            if (!value || !*value) return std::nullopt;
            const auto value_type = probe.value_types.at(*value);
            const auto* definition = program.find(value_type.class_type);
            if (!is_integer_type(value_type) && !(definition && definition->scoped_enum && !value_type.pointer_depth))
                return std::nullopt;
            const auto& instructions = probe.function.blocks.at(block.index()).instructions;
            if (instructions.size() != 1 || instructions.front().kind != I::Kind::Integer) return std::nullopt;
            return parse(instructions.front().integer);
        }
        if (expression.kind == context.expressions.kind<expr::Conversion>()) {
            const auto& conversion = context.expressions.get<expr::Conversion>(expression);
            auto value = constant(conversion.operand);
            if (!value) return std::nullopt;
            auto target = resolve_body_type(build, conversion.target, expression.span);
            if (!target || target->pointer_depth) return std::nullopt;
            auto* def = program.find(target->class_type);
            if (def && def->scoped_enum) *target = builtin_type(def->builtin_type);
            if (!is_integer_type(*target)) return std::nullopt;
            auto width = size_of_type(*target, expression.span);
            if (!width) return std::nullopt;
            const auto k = builtin_kind(*target);
            const bool sign = k == K::kw_i08 || k == K::kw_i16 || k == K::kw_i32 || k == K::kw_i64 || k == K::kw_i128 || k == K::kw_ptrdiff;
            const auto n = *width * 8;
            // Keep the switch constant evaluator range checked, including casts.
            if ((!sign && *value < 0) || (n < 64 && (sign ?
                (*value < -(i64{1} << (n - 1)) || *value >= (i64{1} << (n - 1))) :
                static_cast<u64>(*value) >= (u64{1} << n)))) return std::nullopt;
            return value;
        }
        if (expression.kind == context.expressions.kind<expr::Unary>()) {
            const auto& unary = context.expressions.get<expr::Unary>(expression);
            auto value = constant(unary.operand);
            if (!value) return std::nullopt;
            if (unary.operation == K::punc_plus) return value;
            if (unary.operation == K::punc_tilde) return ~*value;
            if (unary.operation == K::punc_minus && *value != std::numeric_limits<i64>::min()) return -*value;
            return std::nullopt;
        }
        if (expression.kind != context.expressions.kind<expr::Binary>()) return std::nullopt;
        const auto& binary = context.expressions.get<expr::Binary>(expression);
        const auto left = constant(binary.left), right = constant(binary.right);
        if (!left || !right) return std::nullopt;
        const i64 a = *left, b = *right;
        constexpr i64 min = std::numeric_limits<i64>::min(), max = std::numeric_limits<i64>::max();
        switch (binary.operation) {
        case K::punc_plus:
            if ((b > 0 && a > max - b) || (b < 0 && a < min - b)) return std::nullopt;
            return a + b;
        case K::punc_minus:
            if ((b > 0 && a < min + b) || (b < 0 && a > max + b)) return std::nullopt;
            return a - b;
        case K::punc_star:
            if (a > 0 ? (b > max / a || b < min / a) :
                a < 0 && (b > 0 ? a < min / b : b < 0 && a < max / b)) return std::nullopt;
            return a * b;
        case K::punc_slash: case K::punc_percent:
            if (!b || (a == min && b == -1)) return std::nullopt;
            return binary.operation == K::punc_slash ? a / b : a % b;
        case K::punc_pipe: return a | b;
        case K::punc_ampersand: return a & b;
        case K::punc_caret: return a ^ b;
        case K::punc_lchevron_lchevron:
            if (a < 0 || b < 0 || b >= 63 || a > (max >> b)) return std::nullopt;
            return a << b;
        case K::punc_rchevron_rchevron:
            if (b < 0 || b >= 64) return std::nullopt;
            return a >> b;
        default: return std::nullopt;
        }
    };
    struct Label { usize index; std::optional<i64> value; Function::BasicBlock::ID target; };
    std::vector<Label> labels;
    bool initialized = false, has_default = false;
    std::set<i64> values;
    const auto dispatch_origin = build.current_block;
    const auto exit = add_block(build);
    for (usize index = 0; index < statements.size(); ++index) {
        const auto child = statements[index];
        if (child.kind == context.statements.kind<stmt::Declaration>()) initialized = true;
        if (child.kind != label_kind) continue;
        if (initialized) return error(child.span, "switch entry bypasses variable initialization; enclose the earlier case in braces");
        const auto expression = context.statements.get<stmt::SwitchLabel>(child).value;
        std::optional<i64> value;
        if (expression.kind) {
            FunctionBuild probe = build;
            probe.current_block = add_block(probe);
            auto checked = lower_expression(probe, expression);
            if (!checked) return std::unexpected(checked.error());
            if (!*checked) return error(child.span, "case requires a constant value");
            const auto case_type = probe.value_types.at(*checked);
            const auto* case_def = program.find(case_type.class_type);
            if (scoped_selector ? case_type != selector_type :
                (case_def && case_def->scoped_enum && !case_def->unscoped_enum && !case_type.pointer_depth))
                return error(child.span, "case requires an explicit conversion to the selector's type");
            value = constant(expression);
            if (!value) return error(child.span, "case requires a representable integer constant expression");
            if ((!signed_type && *value < 0) || (bits < 64 && (signed_type ?
                (*value < -(i64{1} << (bits - 1)) || *value >= (i64{1} << (bits - 1))) :
                static_cast<u64>(*value) >= (u64{1} << bits)))) return error(child.span, "case constant is outside the selector's range");
            if (!values.insert(*value).second) return error(child.span, "duplicate switch case value");
        } else {
            if (has_default) return error(child.span, "duplicate switch default label");
            has_default = true;
        }
        labels.push_back({index, value, add_block(build)});
    }
    auto fallback = exit;
    for (const auto& label : labels) if (!label.value) fallback = label.target;
    // A literal selector has a single statically possible entry, though every
    // label above is validated independently.
    std::optional<i64> known;
    if (selection.selector.kind == context.expressions.kind<expr::Integer>() ||
        selection.selector.kind == context.expressions.kind<expr::Reference>()) known = constant(selection.selector);
    build.current_block = dispatch_origin;
    if (known) {
        auto target = fallback;
        for (const auto& label : labels) if (label.value == known) target = label.target;
        build.function.blocks.at(build.current_block.index()).terminator = Term{.kind = Term::Kind::Branch, .target = target, .span = statement_id.span};
    } else {
        for (const auto& label : labels) {
            if (!label.value) continue;
            const auto number = make_value(build, type, statement_id.span);
            I literal{};
            literal.kind = I::Kind::Integer; literal.type = type; literal.result = number;
            literal.integer = std::to_string(*label.value); literal.span = statement_id.span;
            append_instruction(build, std::move(literal));
            const auto boolean = builtin_type(K::kw_bool);
            const auto equal = make_value(build, boolean, statement_id.span);
            I compare{};
            compare.kind = I::Kind::Binary; compare.type = boolean; compare.operand_type = type;
            compare.result = equal; compare.operation = K::punc_equalequal;
            compare.arguments = {*selector, number}; compare.span = statement_id.span;
            append_instruction(build, std::move(compare));
            const auto test = build.current_block;
            const auto next = add_block(build);
            build.function.blocks.at(test.index()).terminator = Term{.kind = Term::Kind::ConditionalBranch,
                .condition = equal, .target = label.target, .alternate_target = next, .span = statement_id.span};
            build.current_block = next;
        }
        build.function.blocks.at(build.current_block.index()).terminator = Term{.kind = Term::Kind::Branch, .target = fallback, .span = statement_id.span};
    }
    build.loop_targets.push_back({exit, {}, build.scopes.size(), true, {}, build.expression_temporaries.size()});
    build.scopes.emplace_back();
    // No dispatch enters the instructions preceding the first label.
    build.current_block = add_block(build);
    usize next_label = 0;
    std::vector<Function::BasicBlock::ID> implicit_end;
    for (usize index = 0; index < statements.size(); ++index) {
        const auto child = statements[index];
        if (next_label < labels.size() && labels[next_label].index == index) {
            const auto target = labels[next_label++].target;
            if (build.function.blocks.at(build.current_block.index()).terminator.kind == Term::Kind::None) {
                if (next_label > 1) implicit_end.push_back(build.current_block);
                build.function.blocks.at(build.current_block.index()).terminator = Term {.kind = Term::Kind::Unreachable, .span = child.span};
            }
            build.loop_targets.back().fallthrough_target = next_label < labels.size() ? labels[next_label].target : Function::BasicBlock::ID {};
            build.current_block = target;
            build.function.has_return = false;
        } else {
            if (build.function.blocks.at(build.current_block.index()).terminator.kind != Term::Kind::None)
                return error(child.span, "unreachable statement in switch");
            auto lowered = lower_statement(build, child);
            if (!lowered) return lowered;
        }
    }
    if (build.function.blocks.at(build.current_block.index()).terminator.kind == Term::Kind::None) {
        if (next_label) implicit_end.push_back(build.current_block);
        build.function.blocks.at(build.current_block.index()).terminator = Term {.kind = Term::Kind::Unreachable, .span = statement_id.span};
    }
    build.scopes.pop_back();
    build.loop_targets.pop_back();
    // Check actual CFG reachability, including fallthrough and breaks.
    std::vector<Function::BasicBlock::ID> work{build.function.blocks.front().id};
    std::unordered_set<Function::BasicBlock::ID, Function::BasicBlock::ID::Hash> visited;
    while (!work.empty()) {
        const auto block = work.back(); work.pop_back();
        if (!block || !visited.insert(block).second || block == exit) continue;
        const auto& term = build.function.blocks.at(block.index()).terminator;
        if (term.kind == Term::Kind::Branch || term.kind == Term::Kind::ConditionalBranch) work.push_back(term.target);
        if (term.kind == Term::Kind::ConditionalBranch) work.push_back(term.alternate_target);
    }
    for (auto block : implicit_end) if (visited.contains(block))
        return error(statement_id.span, "reachable switch case must explicitly transfer control");
    build.current_block = exit;
    build.function.has_return = !visited.contains(exit);
    if (build.function.has_return) build.function.blocks.at(exit.index()).terminator.kind = Term::Kind::Unreachable;
    return {};
}

core::Result<void> ast_lowerer::lower_statement(FunctionBuild& build, frontend::ast::Statement::ID statement_id) {
    if (cancellation.stop_requested())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, {}, "compilation cancelled"});
    const auto block_kind = context.statements.kind<frontend::ast::stmt::Block>();
    const auto return_kind = context.statements.kind<frontend::ast::stmt::Return>();
    const auto declaration_kind = context.statements.kind<frontend::ast::stmt::Declaration>();
    const auto expression_kind = context.statements.kind<frontend::ast::stmt::Expression>();
    const auto conditional_kind = context.statements.kind<frontend::ast::stmt::Conditional>();
    const auto discard_kind = context.statements.kind<frontend::ast::stmt::Discard>();
    const auto for_kind = context.statements.kind<frontend::ast::stmt::For>();
    const auto break_kind = context.statements.kind<frontend::ast::stmt::Break>();
    const auto continue_kind = context.statements.kind<frontend::ast::stmt::Continue>();
    const auto while_kind = context.statements.kind<frontend::ast::stmt::While>();
    if (statement_id.kind == context.statements.kind<frontend::ast::stmt::Switch>()) {
        return lower_switch_statement(build, statement_id);
    }
    if (statement_id.kind == context.statements.kind<frontend::ast::stmt::MetaLocalType>())
        return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, statement_id.span,
            "local type declarations within meta iterations require distinct expansion identities"});
    if (statement_id.kind == context.statements.kind<frontend::ast::stmt::MetaIteration>()) {
        using Parameter = frontend::ast::TemplateParameterList::Parameter;
        const auto iteration = context.statements.get<frontend::ast::stmt::MetaIteration>(statement_id);
        const auto found = std::find_if(build.template_parameters.begin(), build.template_parameters.end(),
            [&](const auto& parameter) { return parameter.name == iteration.pack; });
        const auto index = static_cast<usize>(found - build.template_parameters.begin());
        if (found == build.template_parameters.end() || index >= build.template_arguments.size() ||
            found->kind != Parameter::Kind::Type || !found->pack ||
            build.template_arguments[index].kind != TemplateArgument::Kind::Pack)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, statement_id.span,
                "meta iteration requires a type parameter pack"});

        // Copy the sequence before adding bindings. A nested expansion can
        // reallocate the substitution vectors, so preserve the actual outer
        // buffers until the iteration finishes; its spans remain valid.
        const auto elements = build.template_arguments[index].elements;
        for (usize ordinal = 0; ordinal < elements.size(); ++ordinal) {
            auto parameters = build.template_parameters;
            auto arguments = build.template_arguments;
            parameters.push_back(Parameter{.kind = Parameter::Kind::Type,
                .name = iteration.binding, .span = statement_id.span});
            arguments.push_back(elements[ordinal]);
            build.template_parameters.swap(parameters);
            build.template_arguments.swap(arguments);
            core::Result<void> result;
            build.meta_expansion_path.emplace_back(iteration.binding, ordinal);
            {
                DependentArgumentsGuard guard(active_dependent_arguments, build.template_arguments);
                result = lower_statement(build, iteration.body);
            }
            build.meta_expansion_path.pop_back();
            build.template_parameters.swap(parameters);
            build.template_arguments.swap(arguments);
            if (!result) return result;
        }
        return {};
    }
    if (statement_id.kind == for_kind) {
        return lower_for_statement(build, statement_id);
    }
    if (statement_id.kind == while_kind) {
        return lower_while_statement(build, statement_id);
    }
    if (statement_id.kind == break_kind || statement_id.kind == continue_kind) {
        auto target = build.loop_targets.rbegin();
        const bool fallthrough = statement_id.kind == break_kind &&
            context.statements.get<frontend::ast::stmt::Break>(statement_id).fallthrough;
        if (fallthrough) {
            while (target != build.loop_targets.rend() && !target->switch_target) ++target;
            if (target == build.loop_targets.rend() || !target->fallthrough_target)
                return std::unexpected(core::Error {core::ErrorCode::SemanticError, statement_id.span, "fallthrough requires a following switch label"});
        }
        if (statement_id.kind == continue_kind) {
            while (target != build.loop_targets.rend() && !target->continue_target) ++target;
        }
        if (target == build.loop_targets.rend()) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, statement_id.span,
                                               "break or continue has no enclosing destination"});
        }

        for (const auto& associated : build.associated_scopes)
            if (target->scope_depth <= associated.index && !associated.permits_exit)
                return std::unexpected(core::Error{core::ErrorCode::SemanticError, statement_id.span,
                    "break or continue cannot leave a value-producing associated block"});
        auto cleanup = lower_transfer_destruction(build, target->scope_depth,
            target->expression_temporary_floor, statement_id.span);
        if (!cleanup) {
            return cleanup;
        }
        auto& terminator = build.function.blocks.at(build.current_block.index()).terminator;
        terminator.kind = Function::BasicBlock::Terminator::Kind::Branch;
        terminator.target = fallthrough ? target->fallthrough_target : statement_id.kind == break_kind
            ? target->break_target : target->continue_target;
        terminator.span = statement_id.span;
        return {};
    }
    if (statement_id.kind == block_kind) {
        const auto& block = context.statements.get<frontend::ast::stmt::Block>(statement_id);
        const bool root_scope = build.root_block_pending;
        build.root_block_pending = false;
        if (!root_scope) {
            build.scopes.emplace_back();
        }

        bool debug_scope = false;
        if (!root_scope && !build.debug_scope_stack.empty() && build.function.blocks.size() == 1 &&
            build.debug_scope_stack.back().second + 1 == build.scopes.size() &&
            build.associated_scopes.empty() && build.meta_expansion_path.empty()) {
            auto& scopes = build.function.debug_scopes;
            const auto parent = build.debug_scope_stack.back().first;
            const auto outer = scopes[parent].span;
            const auto inner = statement_id.span;
            if (inner.file == outer.file && inner.offset > outer.offset &&
                inner.offset + inner.length < outer.offset + outer.length) {
                const auto index = scopes.size();
                scopes.push_back({inner, parent, build.function.blocks.front().instructions.size(), 0});
                build.debug_scope_stack.emplace_back(index, build.scopes.size());
                debug_scope = true;
            }
        }

        for (frontend::ast::Statement::ID child : block.statements) {
            if (build.function.blocks.at(build.current_block.index()).terminator.kind !=
                Function::BasicBlock::Terminator::Kind::None) {
                // Ordinary unreachable code is still checked and participates in interface inference.
                // Keep it disconnected from the executable path.
                build.current_block = add_block(build);
            }

            auto lowered = lower_statement(build, child);
            if (!lowered) {
                return lowered;
            }
        }

        if (build.function.blocks.at(build.current_block.index()).terminator.kind ==
            Function::BasicBlock::Terminator::Kind::None) {
            const usize scope_index = root_scope ? 0 : build.scopes.size() - 1;
            auto cleanup = lower_scope_destruction(build, scope_index, statement_id.span);
            if (!cleanup) {
                return cleanup;
            }
        }

        if ((root_scope && !build.debug_scope_stack.empty()) || debug_scope) {
            build.function.debug_scopes[build.debug_scope_stack.back().first].end =
                build.function.blocks.front().instructions.size();
            build.debug_scope_stack.pop_back();
        }
        if (!root_scope) {
            build.scopes.pop_back();
        }

        return {};
    }
    if (statement_id.kind == return_kind) {
        const auto& returned = context.statements.get<frontend::ast::stmt::Return>(statement_id);
        if (returned.yielded) return lower_yield(build, returned.expression, statement_id.span);
        return returned.raised ? lower_raise(build, returned.expression, statement_id.span) : lower_return(build, returned.expression, statement_id.span);
    }
    if (statement_id.kind == declaration_kind) {
        const auto& statement = context.statements.get<frontend::ast::stmt::Declaration>(statement_id);
        if (statement.declaration.kind != context.declarations.kind<frontend::ast::decl::Variable>()) {
            return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, statement_id.span, "this declaration statement is not lowerable yet"});
        }

        const auto& variable = context.declarations.get<frontend::ast::decl::Variable>(statement.declaration);
        return variable.shared ? lower_shared_variable(build, variable, statement_id.span)
                               : lower_variable(build, variable, statement_id.span);
    }
    if (statement_id.kind == expression_kind) {
        const auto& statement = context.statements.get<frontend::ast::stmt::Expression>(statement_id);
        return lower_unused_expression(build, statement.expression);
    }
    if (statement_id.kind == discard_kind) {
        const auto& statement = context.statements.get<frontend::ast::stmt::Discard>(statement_id);
        if (statement.expression.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
            const auto& unary = context.expressions.get<frontend::ast::expr::Unary>(statement.expression);
            if (unary.operation == frontend::Token::Kind::punc_dollar) {
                // Trivial indirect destruction is an object-lifetime effect,
                // not a relocation load of the object's potentially
                // uninitialized value. Keep other relocation paths unchanged.
                if (program.state_proofs && !statement.abandon) {
                    frontend::ast::Expression::ID base;
                    if (unary.operand.kind == context.expressions.kind<frontend::ast::expr::Subscript>())
                        base = context.expressions.get<frontend::ast::expr::Subscript>(unary.operand).object;
                    else if (unary.operand.kind == context.expressions.kind<frontend::ast::expr::Unary>()) {
                        const auto& dereference=context.expressions.get<frontend::ast::expr::Unary>(unary.operand);
                        if (dereference.operation == frontend::Token::Kind::punc_star) base=dereference.operand;
                    }
                    if (base.kind) {
                        auto info=inspect_argument(build,base);
                        if (!info) return std::unexpected(info.error());
                        auto pointer=info->location.type;
                        if (pointer.pointer_depth && pointer.mutable_pointee()) {
                            auto designated=pointer; designated.remove_pointers();
                            const auto kind=builtin_kind(designated);
                            if (designated.pointer_depth || (kind != frontend::Token::Kind::none && kind != frontend::Token::Kind::kw_void)) {
                                auto location=lower_lvalue(build,unary.operand);
                                if (!location) return std::unexpected(location.error());
                                if (location->readonly) return std::unexpected(core::Error{core::ErrorCode::SemanticError,
                                    unary.operand.span,"cannot discard immutable storage"});
                                build.function.lifetime_transitions.push_back({build.current_block,
                                    build.function.blocks.at(build.current_block.index()).instructions.size(),
                                    location->address,{},location->type,unary.operand.span,false});
                                return destroy_object(build,location->type,location->address,unary.operand.span);
                            }
                        }
                    }
                }
                const auto member_kind = context.expressions.kind<frontend::ast::expr::MemberAccess>();
                if (unary.operand.kind == member_kind) {
                    auto root = unary.operand;
                    bool root_indirect=false;
                    while (root.kind == member_kind) {
                        const auto& member=context.expressions.get<frontend::ast::expr::MemberAccess>(root);
                        root_indirect=member.indirect;
                        root=member.object;
                    }
                    auto info = inspect_argument(build, root);
                    if (!info) {
                        return std::unexpected(info.error());
                    }
                    // A real arrow member designation may originate in a
                    // mutable pointer lvalue rather than a complete local.
                    // Lower the actual field path and retain the same checked
                    // MemberRelinquish/End transition; the proof must still
                    // establish the current live subobject and its parent.
                    const auto root_type=info->location.type;
                    const bool member_root=(!root_indirect && !root_type.pointer_depth) ||
                        (root_indirect && root_type.pointer_depth==1 && root_type.mutable_pointee());
                    if (info->location.address && member_root) {
                        auto source = relocate_location(build, unary.operand, program.state_proofs);
                        if (!source) {
                            return std::unexpected(source.error());
                        }
                        const auto mark_member=[&](Value::ID address,Function::LifetimeEnd::Kind kind) {
                            if (program.state_proofs) build.function.lifetime_ends.push_back({build.current_block,
                                build.function.blocks.at(build.current_block.index()).instructions.size(),address,statement_id.span,kind});
                        };
                        mark_member(source->address,Function::LifetimeEnd::Kind::MemberRelinquish);
                        Type pointer = source->type;
                        ++pointer.pointer_depth;
                        const auto address = make_value(build, pointer, statement.expression.span);
                        Function::Instruction allocation{};
                        allocation.kind = Function::Instruction::Kind::Allocate;
                        allocation.result = address;
                        allocation.type = pointer;
                        allocation.operand_type = source->type;
                        allocation.span = statement.expression.span;
                        append_instruction(build, std::move(allocation));
                        auto moved = move_object(build, source->type, address, source->address, statement.expression.span);
                        if (!moved) return moved;
                        mark_member(source->address,Function::LifetimeEnd::Kind::MemberEnd);
                        mark_member(address,Function::LifetimeEnd::Kind::DirectRelinquish);
                        if (statement.abandon) {
                            mark_member(address,Function::LifetimeEnd::Kind::Abandon);
                            return moved;
                        }
                        auto destroyed=destroy_object(build,source->type,address,statement.expression.span);
                        if (destroyed) mark_member(address,Function::LifetimeEnd::Kind::Discard);
                        return destroyed;
                    }
                }
                // An explicit complete-object lifetime end is not a physical
                // relocation. A direct identity transfers its responsibility;
                // an ordinary pointer/reference must not already have a bearer.
                const bool named=unary.operand.kind==context.expressions.kind<frontend::ast::expr::Reference>();
                bool direct=false;
                if (named) {
                    const auto name=context.expressions.get<frontend::ast::expr::Reference>(unary.operand).name;
                    if (const auto* local=lookup_local(build.scopes,build.lookup_scope_floor,name,LocalLookupMode::addressable))
                        direct=!local->borrowed && !local->temporary_union_owner;
                }
                const bool indirect=unary.operand.kind==context.expressions.kind<frontend::ast::expr::Unary>() &&
                    context.expressions.get<frontend::ast::expr::Unary>(unary.operand).operation==frontend::Token::Kind::punc_star;
                const bool modeled=program.state_proofs && (named || indirect ||
                    unary.operand.kind==context.expressions.kind<frontend::ast::expr::Subscript>());
                auto source = relocate_location(build, unary.operand, modeled);
                if (!source) return std::unexpected(source.error());
                const auto mark=[&](Function::LifetimeEnd::Kind kind) {
                    if (modeled) build.function.lifetime_ends.push_back({build.current_block,
                        build.function.blocks.at(build.current_block.index()).instructions.size(),source->address,
                        statement_id.span,kind});
                };
                mark(direct?Function::LifetimeEnd::Kind::DirectRelinquish:Function::LifetimeEnd::Kind::IndirectRelinquish);
                if (statement.abandon) {
                    mark(Function::LifetimeEnd::Kind::Abandon);
                    return {};
                }
                auto destroyed=destroy_object(build, source->type, source->address, statement.expression.span);
                if (destroyed) mark(Function::LifetimeEnd::Kind::Discard);
                return destroyed;
            }
        }
        if (statement.abandon)
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, statement.expression.span,
                "abandon requires a responsibility-bearing temporary reference"});
        const bool full = build.expression_depth++ == 0;
        auto value = lower_expression(build, statement.expression);
        --build.expression_depth;
        if (!value) {
            return std::unexpected(value.error());
        }
        auto destroyed = destroy_unused_value(build, *value, statement.expression.span);
        if (!destroyed) return destroyed;
        if (full && !build.expression_temporaries.empty() &&
            build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None)
            return cleanup_expression_temporaries(build, statement.expression.span, true);
        return {};
    }
    if (statement_id.kind == conditional_kind) {
        const auto& conditional = context.statements.get<frontend::ast::stmt::Conditional>(statement_id);
        auto condition = lower_expression(build, conditional.condition, builtin_type(frontend::Token::Kind::kw_bool));
        if (!condition) {
            return std::unexpected(condition.error());
        }
        if (build.value_types.at(*condition) != builtin_type(frontend::Token::Kind::kw_bool)) {
            return std::unexpected(core::Error{core::ErrorCode::SemanticError, conditional.condition.span,
                                               "if condition must have type bool"});
        }

        const Function::BasicBlock::ID origin = build.current_block;
        const Function::BasicBlock::ID then_block = add_block(build);
        const Function::BasicBlock::ID else_block = conditional.else_branch.kind ? add_block(build) : Function::BasicBlock::ID{};
        const Function::BasicBlock::ID merge_block = add_block(build);
        auto& branch = build.function.blocks.at(origin.index()).terminator;
        const bool known = conditional.condition.kind == context.expressions.kind<frontend::ast::expr::Boolean>();
        const bool known_true = known && context.expressions.get<frontend::ast::expr::Boolean>(conditional.condition).value;
        branch.kind = known ? Function::BasicBlock::Terminator::Kind::Branch :
            Function::BasicBlock::Terminator::Kind::ConditionalBranch;
        branch.condition = known ? Value::ID{} : *condition;
        const auto false_target = conditional.else_branch.kind ? else_block : merge_block;
        branch.target = known && !known_true ? false_target : then_block;
        branch.alternate_target = known ? Function::BasicBlock::ID{} : false_target;
        branch.span = statement_id.span;
        const auto incoming_scopes = build.scopes;

        build.function.has_return = false;
        build.current_block = then_block;
        auto then_result = lower_statement(build, conditional.then_branch);
        if (!then_result) {
            return then_result;
        }
        const bool then_continues = (!known || known_true) &&
            build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None;
        const auto then_scopes = build.scopes;
        if (build.function.blocks.at(build.current_block.index()).terminator.kind ==
            Function::BasicBlock::Terminator::Kind::None) {
            build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
                .kind = Function::BasicBlock::Terminator::Kind::Branch,
                .target = merge_block,
                .span = statement_id.span};
        }

        build.scopes = incoming_scopes;
        bool else_continues = !known || !known_true;
        if (conditional.else_branch.kind) {
            build.function.has_return = false;
            build.current_block = else_block;
            auto else_result = lower_statement(build, conditional.else_branch);
            if (!else_result) {
                return else_result;
            }
            else_continues = else_continues &&
                build.function.blocks.at(build.current_block.index()).terminator.kind == Function::BasicBlock::Terminator::Kind::None;
            if (build.function.blocks.at(build.current_block.index()).terminator.kind ==
                Function::BasicBlock::Terminator::Kind::None) {
                build.function.blocks.at(build.current_block.index()).terminator = Function::BasicBlock::Terminator{
                    .kind = Function::BasicBlock::Terminator::Kind::Branch,
                    .target = merge_block,
                    .span = statement_id.span};
            }
        }

        if (then_continues && else_continues) {
            for (usize i = 0; i < incoming_scopes.size(); ++i)
                for (usize j = 0; j < incoming_scopes[i].size(); ++j)
                    if (then_scopes[i][j].relocated != build.scopes[i][j].relocated)
                        return std::unexpected(core::Error {core::ErrorCode::SemanticError, statement_id.span,
                            "inconsistent relocation or destruction responsibility at control-flow join"});
        }
        if (then_continues && !else_continues) build.scopes = then_scopes;
        build.current_block = merge_block;
        build.function.has_return = !then_continues && !else_continues;
        if (build.function.has_return) {
            build.function.blocks.at(merge_block.index()).terminator.kind = Function::BasicBlock::Terminator::Kind::Unreachable;
        }
        return {};
    }
    return std::unexpected(core::Error{core::ErrorCode::UnsupportedFeature, statement_id.span, "statement kind is not lowerable yet"});
}


} // namespace intermediate

