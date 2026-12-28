#include "intermediate/ast_lowerer.hpp"

#include "frontend/ast/decl/variable.hpp"
#include "frontend/ast/expr/binary.hpp"
#include "frontend/ast/expr/boolean.hpp"
#include "frontend/ast/expr/conversion.hpp"
#include "frontend/ast/expr/integer.hpp"
#include "frontend/ast/expr/reference.hpp"
#include "frontend/ast/expr/unary.hpp"
#include "frontend/ast/stmt/block.hpp"
#include "frontend/ast/stmt/declaration.hpp"
#include "frontend/ast/stmt/discard.hpp"
#include "frontend/ast/stmt/expression.hpp"
#include "frontend/ast/stmt/return.hpp"

#include <algorithm>

namespace intermediate {
namespace {
using K = frontend::Token::Kind;
using namespace frontend::ast;

bool scalar_kind(K kind, bool allow_void = false) {
    switch (kind) {
    case K::kw_i08: case K::kw_i16: case K::kw_i32: case K::kw_i64: case K::kw_i128:
    case K::kw_u08: case K::kw_u16: case K::kw_u32: case K::kw_u64: case K::kw_u128:
    case K::kw_char: case K::kw_wchar: case K::kw_dchar: case K::kw_ptrdiff: case K::kw_usize:
    case K::kw_bool: case K::kw_f32: case K::kw_f64: return true;
    case K::kw_void: return allow_void;
    default: return false;
    }
}

bool same_statement(Statement::ID a, Statement::ID b) {
    return a.kind == b.kind && a.index == b.index;
}

bool contains_span(SourceSpan outer, SourceSpan inner) {
    return outer.file && outer.file == inner.file && inner.length &&
        inner.offset >= outer.offset && inner.offset - outer.offset < outer.length &&
        inner.length <= outer.length - (inner.offset - outer.offset);
}

bool assignment(K op) {
    switch (op) {
    case K::punc_equal: case K::punc_plusequal: case K::punc_minusequal:
    case K::punc_starequal: case K::punc_slashequal: case K::punc_percentequal:
    case K::punc_ampersandequal: case K::punc_pipeequal: case K::punc_caretequal:
    case K::punc_lchevron_lchevron_equal: case K::punc_rchevron_rchevron_equal: return true;
    default: return false;
    }
}

bool scalar_binary(K op) {
    switch (op) {
    case K::punc_plus: case K::punc_minus: case K::punc_star: case K::punc_slash:
    case K::punc_percent: case K::punc_ampersand: case K::punc_pipe: case K::punc_caret:
    case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron:
    case K::punc_equalequal: case K::punc_exclamationequal: case K::punc_lchevron:
    case K::punc_rchevron: case K::punc_lchevron_equal: case K::punc_rchevron_equal:
        return true;
    default: return false;
    }
}
} // namespace

core::Result<void> ast_lowerer::lower_recovery_body(FunctionBuild& build,
    const frontend::ast::decl::Function& declaration, DiagnosticReplay& replay) {
    using namespace frontend::ast;
    using Outcome = DiagnosticReplay::Outcome;
    using Symbol = IdentifierTable::Symbol;
    auto stop = [&](Outcome outcome, Statement::ID statement = {}) -> core::Result<void> {
        replay.outcome = outcome;
        replay.statement = statement;
        // Never complete this instance, validate its IR, or return a Program.
        return std::unexpected(replay.original);
    };
    const auto scalar = [&](Type type, bool allow_void = false) {
        const auto* cls = program.find(type.class_type);
        return cls && !cls->scoped_enum && !cls->unscoped_enum && !type.pointer_depth &&
            !type.reference_access && scalar_kind(builtin_kind(type), allow_void);
    };
    const auto scalar_syntax = [&](frontend::ast::Type::ID id, bool allow_void = false) {
        if (!id) { return false; }
        const auto& record = context.types.get(id);
        if (record.kind == TypeKind::Builtin) {
            return scalar_kind(context.types.builtin(id).kind, allow_void);
        }
        const auto* syntax = type_syntax(id);
        return syntax && syntax->kind == TypeSyntax::Kind::Named &&
            scalar_kind(syntax->builtin, allow_void) && !syntax->pointer_depth &&
            syntax->reference_kind == K::none && !syntax->pack_expansion &&
            !syntax->value_pattern.kind && syntax->template_arguments.empty() &&
            syntax->suffixes.empty() && !syntax->qualifier_source && !syntax->member_type &&
            !syntax->value_name && syntax->lookup_scope.empty() && syntax->value_lookup_scope.empty() &&
            syntax->function_abi.empty() && (syntax->qualifier == K::none ||
            syntax->qualifier == K::kw_const || syntax->qualifier == K::kw_mut);
    };
    const auto ordinary = [&](const decl::Function& fn) {
        return fn.kind == decl::Function::Kind::Ordinary && !fn.owner_class && !fn.has_receiver &&
            context.template_parameter_lists.at(fn.template_parameters.index()).parameters.empty() &&
            fn.specialization_arguments.empty() && !fn.explicit_constraint && fn.requirements.empty() &&
            fn.concept_references.empty() && fn.constraint_terms.empty() && !fn.infer_results &&
            !fn.infer_failures && fn.return_alternatives.size() <= 1 && fn.failure_types.empty();
    };
    if (!ordinary(declaration) || declaration.body.kind != context.statements.kind<stmt::Block>() ||
        !scalar(build.ordinary_return_type, true) || build.scopes.size() != 1 || build.lookup_scope_floor ||
        !build.root_block_pending || !build.parameter_packs.empty()) {
        return stop(Outcome::frontier, declaration.body);
    }

    struct Binding {
        Declaration::ID declaration;
        std::optional<usize> parameter;
        bool usable_scalar{};
        bool poison{};
    };
    std::unordered_map<Symbol, Binding, Symbol::Hash> bindings;
    const auto& parameters = context.parameter_lists.at(declaration.parameters.index());
    if (parameters.names.size() != build.scopes.front().size() ||
        parameters.names.size() != build.function.parameters.size()) {
        return stop(Outcome::frontier, declaration.body);
    }
    for (usize index = 0; index < parameters.names.size(); ++index) {
        const auto& local = build.scopes.front()[index];
        auto type = build.function.parameters[index].type;
        auto base = type;
        base.remove_pointers(type.pointer_depth);
        if (!local.name || local.name != parameters.names[index] || !local.parameter ||
            local.borrowed || local.relocated || type.reference_access || !scalar(base) ||
            !bindings.emplace(local.name, Binding{{}, index, scalar(type), false}).second) {
            return stop(Outcome::frontier, declaration.body);
        }
    }

    // Only this whitelist can reach the ordinary lowerer with omitted bindings.
    // Unknown syntax stops checking; it must never fall back to another lookup.
    bool dependent{};
    const auto use_local = [&](Symbol name) {
        const auto found = bindings.find(name);
        if (found == bindings.end() || !found->second.usable_scalar) { return false; }
        dependent |= found->second.poison;
        return true;
    };
    const auto safe_call = [&](const expr::Call& call) {
        if (!call.source_name || call.source_name != call.unqualified_name ||
            !call.lookup_scope.empty() || call.receiver.index || call.callee_expression.index ||
            call.type_owner || call.mutable_receiver || call.indirect_receiver ||
            call.explicit_template_list || !call.explicit_arguments.empty() || call.callee) {
            return false;
        }
        const auto name = call.source_name;
        const auto spelling = sources.identifier_table().find(name);
        const auto letter = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; };
        if (spelling.empty() || !letter(spelling.front()) || !std::ranges::all_of(spelling,
            [&](char ch) { return letter(ch) || (ch >= '0' && ch <= '9'); })) { return false; }
        // A poisoned designator is still a local name, never a global function.
        if (bindings.contains(name)) { return use_local(name); }
        const auto named = [&](const auto& entry) { return entry.name == name; };
        if (std::ranges::any_of(context.globals, named) || std::ranges::any_of(context.type_aliases, named) ||
            std::ranges::any_of(context.qualified_constants, named) ||
            std::ranges::any_of(context.declarations.pool<decl::Class>(), named)) { return false; }
        for (const auto& candidate : context.declarations.pool<decl::Function>()) {
            if (candidate.name != name) { continue; }
            if (!ordinary(candidate) || candidate.external || candidate.native_extern || candidate.dynamic_import ||
                candidate.forward_declaration || !scalar_syntax(candidate.return_type, true)) { return false; }
            const auto& list = context.parameter_lists.at(candidate.parameters.index());
            if (!std::ranges::all_of(list.types, [&](auto type) { return scalar_syntax(type); }) ||
                std::ranges::any_of(list.defaults, [](auto expr) { return bool(expr.kind); })) { return false; }
        }
        // With no matching declaration, the real name lookup may issue an error.
        // No aliased local can be mutated through any admitted call.
        return true;
    };
    auto expression_admitted = [&](auto&& self, Expression::ID expression, usize depth) -> bool {
        if (depth >= 128 || cancellation.stop_requested() || !expression.kind || !expression.index) { return false; }
        if (expression.kind == context.expressions.kind<expr::Integer>() ||
            expression.kind == context.expressions.kind<expr::Boolean>()) { return true; }
        if (expression.kind == context.expressions.kind<expr::Reference>()) {
            return use_local(context.expressions.get<expr::Reference>(expression).name);
        }
        if (expression.kind == context.expressions.kind<expr::Conversion>()) {
            const auto& conversion = context.expressions.get<expr::Conversion>(expression);
            return scalar_syntax(conversion.target) && self(self, conversion.operand, depth + 1);
        }
        if (expression.kind == context.expressions.kind<expr::Unary>()) {
            const auto& unary = context.expressions.get<expr::Unary>(expression);
            return !unary.postfix && (unary.operation == K::punc_plus || unary.operation == K::punc_minus ||
                unary.operation == K::punc_exclamation || unary.operation == K::punc_tilde) &&
                self(self, unary.operand, depth + 1);
        }
        if (expression.kind == context.expressions.kind<expr::Binary>()) {
            const auto& binary = context.expressions.get<expr::Binary>(expression);
            return scalar_binary(binary.operation) && self(self, binary.left, depth + 1) &&
                self(self, binary.right, depth + 1);
        }
        if (expression.kind == context.expressions.kind<expr::Call>()) {
            const auto& call = context.expressions.get<expr::Call>(expression);
            return safe_call(call) && std::ranges::all_of(call.arguments,
                [&](auto argument) { return self(self, argument, depth + 1); });
        }
        return false;
    };

    // Preserve original AST identities even if the ordinary IR binding is absent.
    // A missing binding exists only in this side table, never as fabricated IR.
    const auto children = context.statements.get<stmt::Block>(declaration.body).statements;
    build.root_block_pending = false;
    usize next_failed{};
    for (usize index = 0; index < children.size(); ++index) {
        const auto child = children[index];
        if (cancellation.stop_requested()) { return stop(Outcome::cancelled); }
        if (build.scopes.size() != 1 || build.lookup_scope_floor ||
            build.function.blocks.at(build.current_block.index()).terminator.kind !=
                Function::BasicBlock::Terminator::Kind::None) { return stop(Outcome::frontier, child); }
        dependent = false;
        Symbol declared{}, written{};
        Declaration::ID declaration_id{};
        bool admitted{};
        if (child.kind == context.statements.kind<stmt::Declaration>()) {
            declaration_id = context.statements.get<stmt::Declaration>(child).declaration;
            if (declaration_id.kind == context.declarations.kind<decl::Variable>()) {
                const auto& variable = context.declarations.get<decl::Variable>(declaration_id);
                declared = variable.name;
                admitted = declared && !bindings.contains(declared) && scalar_syntax(variable.type) &&
                    !variable.shared && !variable.thread_local_storage && !variable.has_constructor_initializer &&
                    variable.constructor_arguments.empty() && !variable.constructor_dispatch.kind &&
                    expression_admitted(expression_admitted, variable.initializer, 0);
            }
        } else if (child.kind == context.statements.kind<stmt::Expression>()) {
            const auto expression = context.statements.get<stmt::Expression>(child).expression;
            if (expression.kind == context.expressions.kind<expr::Binary>() &&
                assignment(context.expressions.get<expr::Binary>(expression).operation)) {
                const auto& binary = context.expressions.get<expr::Binary>(expression);
                if (binary.left.kind == context.expressions.kind<expr::Reference>()) {
                    written = context.expressions.get<expr::Reference>(binary.left).name;
                    admitted = use_local(written) && expression_admitted(expression_admitted, binary.right, 0);
                }
            } else {
                admitted = expression_admitted(expression_admitted, expression, 0);
            }
        } else if (child.kind == context.statements.kind<stmt::Discard>()) {
            const auto& discard = context.statements.get<stmt::Discard>(child);
            admitted = !discard.abandon && expression_admitted(expression_admitted, discard.expression, 0);
        } else if (child.kind == context.statements.kind<stmt::Return>() && index + 1 == children.size()) {
            const auto& returned = context.statements.get<stmt::Return>(child);
            admitted = !returned.raised && !returned.yielded && (!returned.expression.kind ||
                expression_admitted(expression_admitted, returned.expression, 0));
        }
        if (!admitted) { return stop(cancellation.stop_requested() ? Outcome::cancelled : Outcome::frontier, child); }
        const bool skip = next_failed < replay.failed.size() && same_statement(child, replay.failed[next_failed]);
        if (skip) { ++next_failed; }
        if (skip || dependent) {
            if (declared) { bindings.emplace(declared, Binding{declaration_id, {}, true, true}); }
            if (written) { bindings.at(written).poison = true; }
            continue;
        }
        const auto count = build.scopes.front().size();
        auto lowered = lower_statement(build, child);
        if (!lowered) {
            if (cancellation.stop_requested()) { return stop(Outcome::cancelled); }
            if (next_failed != replay.failed.size() || !contains_span(child.span, lowered.error().span())) {
                return stop(Outcome::frontier, child);
            }
            replay.error = std::move(lowered.error());
            return stop(Outcome::error, child);
        }
        if (declared) {
            if (build.scopes.size() != 1 || build.scopes.front().size() != count + 1) {
                return stop(Outcome::frontier, child);
            }
            const auto& local = build.scopes.front().back();
            if (local.name != declared || local.borrowed || local.relocated || !scalar(local.type) ||
                lookup_local(build.scopes, 0, declared, LocalLookupMode::all) != &local) {
                return stop(Outcome::frontier, child);
            }
            bindings.emplace(declared, Binding{declaration_id, {}, true, false});
        }
    }
    return stop(next_failed == replay.failed.size() ? Outcome::complete : Outcome::frontier, declaration.body);
}
} // namespace intermediate
