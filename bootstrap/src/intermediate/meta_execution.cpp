#include "intermediate/ast_lowerer.hpp"
#include "frontend/narrow_string.hpp"
#include "frontend/lexer/lexer.hpp"
#include "frontend/source_registration.hpp"
#include "core/integer_literal.hpp"

#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <variant>

namespace intermediate {

core::Result<frontend::ast::Expression::ID> ast_lowerer::expand_literal_function(
    FunctionBuild& build, frontend::ast::Expression::ID expression) {
    using namespace frontend::ast;
    using K = frontend::Token::Kind;
    using E = Expression::ID;
    const auto invocation = context.expressions.get<expr::LiteralInvocation>(expression);
    auto& names = sources.identifier_table();
    const auto error = [&](std::string message) {
        return std::unexpected(core::Error{core::ErrorCode::SemanticError, expression.span, std::move(message)});
    };
    const ast_context::LiteralFunction* selected = nullptr;
    for (const auto& candidate : context.literal_functions) {
        if (candidate.prefix != invocation.prefix ||
            !frontend::declaration_visible_at(sources, candidate.span, candidate.exported, expression.span, true)) continue;
        if (selected) return error("ambiguous literal function");
        selected = &candidate;
    }
    if (!selected) return error("unknown or invisible literal function: " + std::string(names.find(invocation.prefix)));
    const auto original = names.find(invocation.spelling);
    if (!original.starts_with('"') || frontend::string_literal_encoding(original) != frontend::StringLiteralEncoding::narrow)
        return error("custom literal function requires a narrow string literal");
    auto decoded = frontend::decode_narrow_string(original);
    if (!decoded || decoded->size() > 65536) return error("invalid or excessively long custom literal input");
    const auto declaration = *selected;
    struct ScopeToken {};
    struct Identifier { IdentifierTable::Symbol name; };
    struct Emitted { E expression; usize depth, occurrences; };
    using Text = std::shared_ptr<const std::string>;
    using MetaValue = std::variant<std::monostate, u64, bool, Text, ScopeToken, Identifier, Emitted>;
    struct Binding { IdentifierTable::Symbol name; MetaValue value; bool readonly{}; };
    std::vector<std::vector<Binding>> scopes(1);
    usize steps{}, emitted{}, text_bytes = decoded->size();
    scopes.back().push_back({declaration.parameter, std::make_shared<const std::string>(std::move(*decoded)), true});
    const auto fail = [](std::string message) -> void { throw std::runtime_error(std::move(message)); };
    const auto tick = [&]() {
        if (++steps > 200000 || cancellation.stop_requested()) fail("literal meta execution step limit or cancellation");
    };
    const auto find = [&](IdentifierTable::Symbol name) -> Binding& {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
            for (auto binding = scope->rbegin(); binding != scope->rend(); ++binding)
                if (binding->name == name) return *binding;
        throw std::runtime_error("unknown compile-time local: " + std::string(names.find(name)));
    };
    const auto integer = [&](const MetaValue& value) -> u64 {
        if (const auto* n = std::get_if<u64>(&value)) return *n;
        throw std::runtime_error("meta expression requires an integer");
    };
    const auto boolean = [&](const MetaValue& value) -> bool {
        if (const auto* b = std::get_if<bool>(&value)) return *b;
        throw std::runtime_error("meta condition requires a Boolean");
    };
    const auto text = [&](const MetaValue& value) -> const std::string& {
        if (const auto* s = std::get_if<Text>(&value)) return **s;
        throw std::runtime_error("meta expression requires immutable text");
    };
    const auto handle = [&](const MetaValue& value) -> Emitted {
        if (const auto* h = std::get_if<Emitted>(&value)) return *h;
        throw std::runtime_error("meta expression requires an emitted expression handle");
    };
    const auto account_text = [&](usize size) {
        if (size > 65536 || size > 1'048'576 - text_bytes) fail("literal meta text budget exceeded");
        text_bytes += size;
    };
    // Bound the *expanded* expression tree, not merely unique handles. A
    // meta function can reuse the same child in two argument slots; ordinary
    // lowering visits both occurrences. Check before allocating the parent.
    constexpr usize occurrence_limit = 4096;
    const auto reserve_emission = [&](usize nodes, usize depth, usize occurrences) {
        if (occurrences > occurrence_limit) fail("literal meta emitted expression occurrence budget exceeded");
        if (nodes > occurrence_limit - emitted || depth > 64) fail("literal meta emitted expression budget exceeded");
        emitted += nodes;
    };
    const auto emit = [](E id, usize depth = 1, usize occurrences = 1) -> MetaValue {
        return Emitted{id, depth, occurrences};
    };
    const auto add = [&](u64 a, u64 b) -> u64 {
        if (b > std::numeric_limits<u64>::max() - a) fail("meta integer addition overflow");
        return a + b;
    };
    const auto sub = [&](u64 a, u64 b) -> u64 {
        if (a < b) fail("meta integer subtraction overflow");
        return a - b;
    };
    std::function<MetaValue(E)> evaluate;
    evaluate = [&](E id) -> MetaValue {
        tick();
        if (id.kind == context.expressions.kind<expr::Integer>()) {
            auto digits = std::string(names.find(context.expressions.get<expr::Integer>(id).digits));
            auto radix = core::normalize_integer_digits(digits);
            usize end{};
            auto n = std::stoull(digits, &end, radix);
            if (end != digits.size()) fail("meta integer must be an unsigned integer literal");
            return static_cast<u64>(n);
        }
        if (id.kind == context.expressions.kind<expr::Boolean>()) return context.expressions.get<expr::Boolean>(id).value;
        if (id.kind == context.expressions.kind<expr::String>()) {
            auto s = frontend::decode_narrow_string(names.find(context.expressions.get<expr::String>(id).value));
            if (!s) fail("invalid meta narrow string");
            account_text(s->size()); return std::make_shared<const std::string>(std::move(*s));
        }
        if (id.kind == context.expressions.kind<expr::Reference>())
            return find(context.expressions.get<expr::Reference>(id).name).value;
        if (id.kind == context.expressions.kind<expr::Conversion>()) {
            const auto cast = context.expressions.get<expr::Conversion>(id);
            const auto& type = context.types.get(cast.target);
            if (type.kind != TypeKind::Builtin) fail("unsupported meta conversion");
            const auto kind = context.types.builtin(cast.target).kind;
            auto n = integer(evaluate(cast.operand));
            if (kind == K::kw_char && n <= 127) return n;
            if (kind == K::kw_usize) return n;
            fail("unsupported meta conversion");
        }
        if (id.kind == context.expressions.kind<expr::Subscript>()) {
            const auto access = context.expressions.get<expr::Subscript>(id);
            auto source = evaluate(access.object);
            const auto index = integer(evaluate(access.index));
            const auto& s = text(source);
            if (index >= s.size()) fail("meta text index out of bounds");
            return static_cast<u64>(static_cast<unsigned char>(s[index]));
        }
        if (id.kind == context.expressions.kind<expr::Unary>()) {
            const auto unary = context.expressions.get<expr::Unary>(id);
            if (unary.operation == K::punc_exclamation) return !boolean(evaluate(unary.operand));
            if (unary.operation == K::punc_plusplus || unary.operation == K::punc_minusminus) {
                if (unary.operand.kind != context.expressions.kind<expr::Reference>()) fail("meta increment requires a local");
                auto& binding = find(context.expressions.get<expr::Reference>(unary.operand).name);
                if (binding.readonly) fail("cannot modify readonly meta local");
                auto& slot = binding.value;
                auto before = integer(slot);
                auto after = unary.operation == K::punc_plusplus ? add(before, 1) : sub(before, 1);
                slot = after; return unary.postfix ? before : after;
            }
            fail("unsupported meta unary operation");
        }
        if (id.kind == context.expressions.kind<expr::Binary>()) {
            const auto binary = context.expressions.get<expr::Binary>(id);
            const auto op = binary.operation;
            if (op == K::punc_equal || op == K::punc_plusequal || op == K::punc_minusequal) {
                if (binary.left.kind != context.expressions.kind<expr::Reference>()) fail("meta assignment requires a local");
                auto& binding = find(context.expressions.get<expr::Reference>(binary.left).name);
                if (binding.readonly) fail("cannot modify readonly meta local");
                auto value = evaluate(binary.right);
                auto& destination = binding.value;
                if (destination.index() != value.index()) fail("meta assignment changes the local's type");
                if (op == K::punc_plusequal) value = add(integer(destination), integer(value));
                if (op == K::punc_minusequal) value = sub(integer(destination), integer(value));
                destination = value; return value;
            }
            auto left = evaluate(binary.left);
            if (op == K::punc_ampersandampersand) return boolean(left) && boolean(evaluate(binary.right));
            if (op == K::punc_pipepipe) return boolean(left) || boolean(evaluate(binary.right));
            auto right = evaluate(binary.right);
            if (std::holds_alternative<bool>(left)) {
                if (op == K::punc_equalequal) return boolean(left) == boolean(right);
                if (op == K::punc_exclamationequal) return boolean(left) != boolean(right);
                fail("unsupported meta Boolean operation");
            }
            const auto a = integer(left), b = integer(right);
            switch (op) {
            case K::punc_plus: return add(a,b);
            case K::punc_minus: return sub(a,b);
            case K::punc_star: if (a && b > std::numeric_limits<u64>::max()/a) fail("meta integer multiplication overflow"); return a*b;
            case K::punc_slash: if (!b) fail("meta division by zero"); return a/b;
            case K::punc_percent: if (!b) fail("meta division by zero"); return a%b;
            case K::punc_equalequal: return a==b;
            case K::punc_exclamationequal: return a!=b;
            case K::punc_lchevron: return a<b;
            case K::punc_lchevron_equal: return a<=b;
            case K::punc_rchevron: return a>b;
            case K::punc_rchevron_equal: return a>=b;
            default: fail("unsupported meta binary operation");
            }
        }
        if (id.kind == context.expressions.kind<expr::MetaIntrinsic>()) {
            const auto intrinsic = context.expressions.get<expr::MetaIntrinsic>(id);
            const auto& args = intrinsic.arguments;
            auto arity = [&](usize required) { if (args.size() != required) fail("incorrect meta intrinsic argument count"); };
            switch (intrinsic.operation) {
            case K::kw_length: { arity(1); auto s = evaluate(args[0]); return static_cast<u64>(text(s).size()); }
            case K::kw_slice: {
                arity(3); auto s = evaluate(args[0]); const auto& source = text(s);
                auto first = integer(evaluate(args[1])), count = integer(evaluate(args[2]));
                if (first > source.size() || count > source.size() - first) fail("meta text slice out of bounds");
                account_text(count); return std::make_shared<const std::string>(source.substr(first,count));
            }
            case K::kw_identifier: {
                arity(1); auto s = evaluate(args[0]); auto symbol = frontend::identifier_token(text(s), names);
                if (!symbol) fail("meta identifier requires exactly one valid identifier");
                return Identifier{*symbol};
            }
            case K::kw_caller_scope: arity(0); return ScopeToken{};
            case K::kw_lookup: {
                arity(2);
                if (!std::holds_alternative<ScopeToken>(evaluate(args[0]))) fail("meta lookup requires the explicit caller scope");
                auto name = evaluate(args[1]);
                auto identifier = std::get_if<Identifier>(&name);
                if (!identifier) fail("meta lookup requires an identifier");
                auto* binding = lookup_local(build.scopes, build.lookup_scope_floor, identifier->name, LocalLookupMode::read);
                if (!binding) fail("literal interpolation does not name a visible caller local: " + std::string(names.find(identifier->name)));
                if (binding->relocated) fail("literal interpolation names a relocated caller local");
                reserve_emission(1, 1, 1);
                return emit(context.expressions.emplace<expr::Reference>(expression.span, expr::Reference{identifier->name}));
            }
            case K::kw_literal: {
                arity(1); auto value = evaluate(args[0]);
                if (const auto* s = std::get_if<Text>(&value)) {
                    account_text((*s)->size()); reserve_emission(1, 1, 1);
                    return emit(context.expressions.emplace<expr::String>(expression.span, expr::String{.decoded = **s}));
                }
                if (const auto* b = std::get_if<bool>(&value)) {
                    reserve_emission(1, 1, 1);
                    return emit(context.expressions.emplace<expr::Boolean>(expression.span, expr::Boolean{*b}));
                }
                const auto n = integer(value);
                reserve_emission(2, 2, 2);
                E operand = context.expressions.emplace<expr::Integer>(expression.span, expr::Integer{names.intern(std::to_string(n))});
                return emit(context.expressions.emplace<expr::Conversion>(expression.span,
                    expr::Conversion{context.types.builtin_id(K::kw_usize), operand, expr::ConversionKind::Explicit}), 2, 2);
            }
            case K::kw_call: {
                if (args.empty() || args.front().kind != context.expressions.kind<expr::Reference>()) fail("meta call requires a statically named function");
                const auto name = context.expressions.get<expr::Reference>(args.front()).name;
                const std::string spelling(names.find(name));
                expr::Call call{};
                call.source_name = spelling.find("::") == std::string::npos ? names.intern(declaration.scope + spelling) : name;
                if (spelling.find("::") == std::string::npos) { call.unqualified_name = name; call.lookup_scope = declaration.scope; }
                call.lookup_span = id.span;
                usize depth = 1, occurrences = 1;
                for (usize i=1; i<args.size(); ++i) {
                    const auto h = handle(evaluate(args[i]));
                    if (h.occurrences > occurrence_limit - occurrences)
                        fail("literal meta emitted expression occurrence budget exceeded");
                    occurrences += h.occurrences;
                    if (h.depth >= depth) depth = h.depth + 1;
                    call.arguments.push_back(h.expression);
                }
                reserve_emission(1, depth, occurrences);
                return emit(context.expressions.emplace<expr::Call>(expression.span, std::move(call)), depth, occurrences);
            }
            case K::kw_error: { arity(1); auto s = evaluate(args[0]); fail(text(s)); break; }
            default: fail("unsupported meta intrinsic");
            }
        }
        throw std::runtime_error("unsupported expression in literal meta function");
    };
    std::function<std::optional<MetaValue>(Statement::ID)> execute;
    execute = [&](Statement::ID id) -> std::optional<MetaValue> {
        tick();
        if (id.kind == context.statements.kind<stmt::Block>()) {
            const auto block = context.statements.get<stmt::Block>(id);
            scopes.emplace_back();
            for (auto child : block.statements) if (auto result = execute(child)) { scopes.pop_back(); return result; }
            scopes.pop_back(); return std::nullopt;
        }
        if (id.kind == context.statements.kind<stmt::Declaration>()) {
            const auto statement = context.statements.get<stmt::Declaration>(id);
            const auto variable = context.declarations.get<decl::Variable>(statement.declaration);
            if (!variable.initializer.index || variable.has_constructor_initializer || variable.shared || variable.thread_local_storage)
                fail("meta local requires a simple initializer");
            auto value = evaluate(variable.initializer);
            bool readonly = false;
            if (variable.type) {
                if (const auto* syntax = type_syntax(variable.type)) {
                    if (syntax->qualifier != K::none && syntax->qualifier != K::kw_const)
                        fail("unsupported explicit meta local qualifier");
                    readonly = syntax->qualifier == K::kw_const;
                }
                auto type = resolve_body_type(build, variable.type, id.span);
                if (!type) fail("unsupported explicit meta local type");
                const bool valid = (*type == builtin_type(K::kw_usize) && std::holds_alternative<u64>(value)) ||
                    (*type == builtin_type(K::kw_bool) && std::holds_alternative<bool>(value)) ||
                    (*type == builtin_type(K::kw_char,1) && std::holds_alternative<Text>(value));
                if (!valid) fail("meta local initializer has an unsupported or mismatched type");
            }
            for (const auto& binding : scopes.back()) if (binding.name == variable.name) fail("duplicate meta local");
            scopes.back().push_back({variable.name, std::move(value), readonly}); return std::nullopt;
        }
        if (id.kind == context.statements.kind<stmt::Expression>()) {
            evaluate(context.statements.get<stmt::Expression>(id).expression); return std::nullopt;
        }
        if (id.kind == context.statements.kind<stmt::Return>()) {
            auto statement = context.statements.get<stmt::Return>(id);
            if (statement.raised || statement.yielded || !statement.expression.index) fail("literal meta function requires an expression return");
            return evaluate(statement.expression);
        }
        if (id.kind == context.statements.kind<stmt::Conditional>()) {
            auto statement = context.statements.get<stmt::Conditional>(id);
            if (boolean(evaluate(statement.condition))) return execute(statement.then_branch);
            if (statement.else_branch.index) return execute(statement.else_branch);
            return std::nullopt;
        }
        if (id.kind == context.statements.kind<stmt::While>()) {
            auto statement = context.statements.get<stmt::While>(id);
            if (statement.post_test) fail("unsupported post-test meta loop");
            while (boolean(evaluate(statement.condition))) if (auto result = execute(statement.body)) return result;
            return std::nullopt;
        }
        throw std::runtime_error("unsupported statement in literal meta function");
    };
    try {
        auto result = execute(declaration.body);
        if (!result) return error("literal meta function did not return an emitted expression");
        return handle(*result).expression;
    } catch (const std::exception& failure) {
        return error(std::string("literal meta function: ") + failure.what());
    }
}

} // namespace intermediate
