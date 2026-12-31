#include "frontend/parser/parser.hpp"

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <span>

namespace frontend {

using L = syntax_kind;
using K = Token::Kind;

class descent {
    using ID = syntax_node::ID;
    using Rule = syntax_kind;

    struct parse_abort {};
    const TokenBuffer& tokens;
    parse_result result;
    usize cursor{};
    usize depth{};
    bool half{};
    bool allow_associated_block{true};
    bool in_template_default{};
    bool in_abstract_contract{};
    // Only local syntax ambiguities (type/expression and template/call)
    // speculate. A failed lookahead rolls back every allocation it made.
    struct checkpoint {
        usize cursor, nodes, children, splits, suppressions, attributes;
        bool half;
    };

    checkpoint save() const {
        return {cursor, result.tree.nodes.size(), result.tree.edges.size(), result.tree.split_positions.size(), result.tree.warning_suppressions.size(), result.tree.attributes.size(), half};
    }

    void restore(checkpoint c) {
        cursor = c.cursor;
        half = c.half;
        result.tree.nodes.resize(c.nodes);
        result.tree.edges.resize(c.children);
        result.tree.split_positions.resize(c.splits);
        result.tree.warning_suppressions.resize(c.suppressions);
        result.tree.attributes.resize(c.attributes);
        result.failure.reset();
    }

    K ahead(usize n = 1) const {
        return cursor + n < tokens.size() ? tokens[cursor + n].kind : K::end_of_file;
    }

    bool at_close() const {
        return peek() == K::punc_rchevron || peek() == K::punc_rchevron_rchevron;
    }

    [[noreturn]] void fail(std::initializer_list<K> kinds = {}, const char* detail = "") {
        result.failure = parse_failure{cursor, std::vector<K>(kinds), half ? 1u : 0u, context, detail};
        throw parse_abort{};
    }

    usize position() {
        if (!half) return cursor;
        // A single physical >> token has two logical closing-token spans.
        if (result.tree.split_positions.empty() || result.tree.split_positions.back().token_index != cursor)
            result.tree.split_positions.push_back({cursor, K::punc_rchevron});
        return result.tree.token_count + result.tree.split_positions.size();
    }

    const char* context = "declaration";
    struct nesting {
        descent& p;
        explicit nesting(descent& p) : p(p) {
            if (p.depth >= 128) p.fail({}, "syntax nesting limit exceeded (128 parser levels)");
            ++p.depth;
        }
        ~nesting() { --p.depth; }
    };
    struct context_scope {
        descent& p;
        const char* previous;
        context_scope(descent& p, const char* value) : p(p), previous(p.context) { p.context = value; }
        ~context_scope() { p.context = previous; }
    };

    K peek() const { return half ? K::punc_rchevron : cursor < tokens.size() ? tokens[cursor].kind : K::end_of_file; }
    ID node(syntax_node n) {
        if (result.tree.nodes.size() >= std::numeric_limits<u32>::max()) throw parse_abort{};
        result.tree.nodes.push_back(n);
        return ID{static_cast<u32>(result.tree.nodes.size())};
    }
    ID take(K kind) {
        bool splitting = kind == K::punc_rchevron && peek() == K::punc_rchevron_rchevron;
        if ((!splitting && peek() != kind) || cursor>=tokens.size()) fail({kind});
        syntax_node n;
        n.begin = position();
        if (splitting) half = true;
        else { ++cursor; half = false; }
        n.end = position();
        n.terminal = kind;
        return node(n);
    }
    void skip_comma() {
        if (peek() != K::punc_comma) fail({K::punc_comma});
        ++cursor;
    }
    ID make(Rule kind, std::span<const ID> children) {
        if (result.tree.edges.size() + children.size() > std::numeric_limits<u32>::max())
            fail({}, "syntax tree capacity exceeded");
        syntax_node n;
        n.kind = kind;
        n.begin = children.empty() ? position() : result.tree.get(children.front()).begin;
        n.end = children.empty() ? position() : result.tree.get(children.back()).end;
        n.first_child = static_cast<u32>(result.tree.edges.size());
        n.child_count = static_cast<u32>(children.size());
        result.tree.edges.insert(result.tree.edges.end(), children.begin(), children.end());
        return node(n);
    }
    ID make(Rule rule, std::initializer_list<ID> children) { return make(rule, std::span<const ID>(children.begin(), children.size())); }

    ID attribute_table() {
        nesting limit(*this);
        std::vector<ID> entries{take(K::punc_lbrace)};
        while (peek()!=K::punc_rbrace) {
            auto key=expression();auto colon=take(K::punc_colon);
            auto value=peek()==K::punc_lbrace?attribute_table():expression();
            entries.push_back(make(L::attribute_table_entry,{key,colon,value}));
            if (peek()!=K::punc_comma) break;
            skip_comma();
        }
        entries.push_back(take(K::punc_rbrace));
        return make(L::attribute_table,entries);
    }
    std::vector<ID> attribute_prefix() {
        std::vector<ID> attributes;
        while (peek() == K::punc_hash) {
            context_scope where(*this, "attribute");
            auto hash = take(K::punc_hash);
            auto open = take(K::punc_lbracket);
            auto key = expression();
            if (peek() == K::punc_colon) {
                auto separator = take(K::punc_colon);
                auto value = peek()==K::punc_lbrace?attribute_table():expression();
                auto close = take(K::punc_rbracket);
                attributes.push_back(make(L::attribute, {hash, open, key, separator, value, close}));
            } else {
                auto close = take(K::punc_rbracket);
                attributes.push_back(make(L::attribute, {hash, open, key, close}));
            }
        }
        return attributes;
    }
    void attach_attributes(std::span<const ID> attributes, ID target) {
        for (auto attribute : attributes) {
            auto parts = result.tree.child_ids(attribute);
            result.tree.attributes.push_back({target, attribute, parts[2], parts.size() == 6 ? parts[4] : ID{}});
        }
    }
    ID declaration_target(ID target) {
        // Unwrap only syntactic modifiers, never a nested named entity.
        for (;;) {
            auto kind = result.tree.get(target).kind;
            auto parts = result.tree.children(target);
            if (kind == L::extern_context || kind == L::guarded_function || kind == L::implicit_function)
                target = parts.back().id;
            else if (kind == L::statement && !parts.empty())
                target = parts.back().id;
            else return target;
        }
    }
    bool attribute_declaration_target(ID target) {
        return result.tree.get(target).kind != L::expression_statement &&
            result.tree.get(target).kind != L::source_registration &&
            result.tree.get(target).kind != L::file_import &&
            result.tree.get(target).kind != L::declaration_block;
    }

    // Build right-recursive lists backwards, without recursive calls
    // proportional to the number of declarations, fields or parameters.
    ID list(Rule rule, std::vector<std::vector<ID>>& items) {
        auto tail = make(rule, {});
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            it->push_back(tail);
            tail = make(rule, *it);
        }
        return tail;
    }
    ID qualified(Rule rule, bool conversion_qualifier = false) {
        auto first = take(rule == L::qualified_name && builtin(peek()) ? peek() : K::identifier);
        std::vector<std::vector<ID>> parts;
        while (peek() == K::punc_coloncolon && !(conversion_qualifier && ahead() == K::kw_operator))
            parts.push_back({take(K::punc_coloncolon), take(K::identifier)});
        return make(rule, {first, list(L::qualified_name_tail, parts)});
    }
    bool builtin(K k) const {
        switch (k) {
        case K::kw_void: case K::kw_bool: case K::kw_i08: case K::kw_i16:
        case K::kw_i32: case K::kw_i64: case K::kw_i128: case K::kw_u08:
        case K::kw_u16: case K::kw_u32: case K::kw_u64: case K::kw_u128:
        case K::kw_ptrdiff: case K::kw_usize: case K::kw_f32: case K::kw_f64:
        case K::kw_char: case K::kw_wchar: case K::kw_dchar: return true;
        default: return false;
        }
    }
    bool is(K k, std::initializer_list<K> ks) const { return std::find(ks.begin(), ks.end(), k) != ks.end(); }
    ID type_arguments() {
        std::vector<ID> args;
        do {
            if (!args.empty()) skip_comma();
            if (peek() == K::punc_lparen && !is(ahead(), {K::kw_fn, K::kw_extern})) {
                auto open = take(K::punc_lparen);
                auto value = expression();
                auto close = take(K::punc_rparen);
                auto pattern = make(L::parenthesized_expression, {open, value, close});
                args.push_back(make(L::argument_pack_expansion, {pattern, take(K::punc_ellipsis)}));
            } else if (is(peek(), {K::string_literal, K::kw_nullptr, K::kw_true, K::kw_false})) {
                args.push_back(take(peek()));
            } else {
                // A pipe-separated argument retains its ambiguous union shape.
                // The expected template parameter determines type union vs value OR.
                const auto part = [&]() -> ID {
                    if (peek() != K::number_literal) return type();
                    const auto literal = take(K::number_literal);
                    return make(L::type, {make(L::type_atom, {literal}), pointer_tail()});
                };
                if (peek() == K::number_literal && ahead() != K::punc_pipe) {
                    args.push_back(take(K::number_literal));
                } else {
                    const auto first = part();
                    std::vector<ID> parts{first};
                    while (peek() == K::punc_pipe) {
                        parts.push_back(take(K::punc_pipe));
                        parts.push_back(part());
                    }
                    args.push_back(parts.size() == 1 ? first : make(L::type, parts));
                }
            }
        } while (peek() == K::punc_comma);
        return make(L::type_arguments, args);
    }
    ID template_name(ID name) {
        auto open = take(K::punc_lchevron);
        if (at_close()) return make(L::template_type, {name, open, take(K::punc_rchevron)});
        return make(L::template_type, {name, open, type_arguments(), take(K::punc_rchevron)});
    }
    ID identifier_splice() {
        return make(L::identifier_splice, {take(K::kw_identifier), take(K::punc_lparen), expression(), take(K::punc_rparen)});
    }
    ID member_name(bool allow_splice = false) {
        if (allow_splice && peek() == K::kw_identifier) return identifier_splice();
        if (allow_splice && peek() == K::kw_operator && is(ahead(), {K::punc_plusplus, K::punc_minusminus})) {
            auto name = make(L::operator_name, {take(K::kw_operator), take(peek())});
            if (peek() != K::punc_lparen) fail({K::punc_lparen}, "operator name requires a call");
            return name;
        }
        auto name = take(K::identifier);
        if (peek() != K::punc_lchevron) return name;
        // A relational expression such as object.field < limit must not be
        // consumed as a template argument list. Use the same speculative call
        // disambiguation as a free function and retain the member-name node
        // as a single child, including the complete explicit argument list.
        auto saved = save();
        try {
            auto templ = template_name(name);
            if (peek() == K::punc_lparen) return templ;
        } catch (const parse_abort&) {
        }
        restore(saved);
        return name;
    }
    ID initializer_list_argument() {
        nesting guard(*this);
        context_scope where(*this, "initializer list argument");
        auto open = take(K::punc_lbrace);
        std::vector<ID> elements;
        while (peek() != K::punc_rbrace) {
            elements.push_back(argument());
            if (peek() != K::punc_comma) break;
            take(K::punc_comma);
        }
        auto list = make(L::arguments, elements);
        return make(L::initializer_list, {open, list, take(K::punc_rbrace)});
    }
    ID argument() {
        if (peek() == K::punc_at || peek() == K::punc_dollar) {
            auto saved = save();
            auto marker = take(peek());
            if (peek() == K::identifier && ahead() == K::punc_ellipsis) {
                auto reference = make(L::reference, {qualified(L::qualified_name)});
                auto operand = make(L::marked_argument, {marker, reference});
                return make(L::argument_pack_expansion, {operand, take(K::punc_ellipsis)});
            }
            restore(saved);
        }
        if (peek() == K::identifier && ahead() == K::punc_ellipsis) {
            auto reference = make(L::reference, {qualified(L::qualified_name)});
            return make(L::argument_pack_expansion, {reference, take(K::punc_ellipsis)});
        }
        auto operand = expression();
        if (peek() == K::punc_ellipsis)
            return make(L::argument_pack_expansion, {operand, take(K::punc_ellipsis)});
        return operand;
    }
    ID arguments() {
        context_scope where(*this, "argument list");
        std::vector<ID> args;
        if (peek() != K::punc_rparen) {
            do {
                if (!args.empty()) skip_comma();
                args.push_back(peek() == K::punc_lbrace ? initializer_list_argument() : argument());
            } while (peek() == K::punc_comma);
        }
        return make(L::arguments, args);
    }
    ID call_suffix(ID callee) {
        return make(L::call, {callee, take(K::punc_lparen), arguments(), take(K::punc_rparen)});
    }
    ID lambda_expression() {
        auto open = take(K::punc_lbracket);
        std::vector<ID> captures;
        if (peek() != K::punc_rbracket) {
            do {
                if (!captures.empty()) skip_comma();
                auto attributes = attribute_prefix();
                std::vector<ID> capture;
                if (is(peek(), {K::punc_ampersand, K::punc_dollar, K::punc_equal}))
                    capture.push_back(take(peek()));
                if (peek() == K::identifier) {
                    capture.push_back(take(K::identifier));
                    if (peek() == K::punc_equal) {
                        capture.push_back(take(K::punc_equal));
                        capture.push_back(expression());
                    }
                }
                if (capture.empty()) fail({}, "expected a lambda capture");
                auto target = make(L::lambda_capture, capture);
                // A default capture mode is not itself a named capture entity.
                if (!attributes.empty() && std::none_of(capture.begin(), capture.end(), [&](ID id) {
                        return result.tree.get(id).terminal == K::identifier;
                    })) fail({}, "attribute requires a named lambda capture");
                attach_attributes(attributes, target);
                captures.push_back(target);
            } while (peek() == K::punc_comma);
        }
        auto capture_list = make(L::lambda_captures, captures);
        auto close = take(K::punc_rbracket);
        auto templ = peek() == K::kw_template ? make(L::lambda_template, {template_head()}) : make(L::lambda_template, {});
        auto params_open = take(K::punc_lparen);
        std::vector<ID> params;
        if (peek() != K::punc_rparen) {
            do {
                if (!params.empty()) skip_comma();
                params.push_back(parameter());
            } while (peek() == K::punc_comma);
        }
        auto param_list = make(L::lambda_parameters, params);
        auto params_close = take(K::punc_rparen);
        auto returned = peek() == K::punc_arrow
            ? make(L::lambda_result, {take(K::punc_arrow), peek() == K::kw_var ? take(K::kw_var) : type()})
            : make(L::lambda_result, {});
        std::vector<ID> parts {open, capture_list, close, templ, params_open, param_list, params_close, returned, block()};
        return make(L::lambda_expression, parts);
    }
    ID primary() {
        nesting guard(*this); context_scope where(*this, "expression");
        ID value;
        ID marked;
        auto k = peek();
        if (k == K::kw_meta || k == K::kw_exec) {
            const auto phase = take(k);
            const auto invocation = primary();
            if (result.tree.get(invocation).kind != L::call) fail({}, "phase qualifier requires a function call");
            return make(L::phase_call, {phase, invocation});
        }
        if (k == K::punc_at && ahead() == K::punc_lparen) {
            marked = take(k);
            k = peek();
        } else if (k == K::punc_at && ahead() != K::identifier && ahead() != K::kw_this)
            return make(L::prefix_expression, {take(k), primary()});
        if (is(k, {K::punc_dollar, K::punc_star, K::punc_ampersand, K::punc_minus, K::punc_plus, K::punc_plusplus, K::punc_minusminus, K::punc_exclamation, K::punc_tilde}))
            return make(L::prefix_expression, {take(k), primary()});
        if (k == K::punc_hash) {
            auto attributes = attribute_prefix();
            if (peek() != K::punc_lbracket) fail({}, "attribute requires an entity");
            value = lambda_expression();
            attach_attributes(attributes, value);
        } else if (k == K::punc_lbracket) value = lambda_expression();
        else if (k == K::number_literal || k == K::character_literal) value = make(L::integer, {take(k)});
        else if (k == K::kw_true || k == K::kw_false) value = make(L::boolean_literal, {take(k)});
        else if (k == K::kw_nullptr) value = make(L::null_literal, {take(k)});
        else if (k == K::string_literal) value = make(L::string_literal, {take(k)});
        else if (k == K::identifier && ahead() == K::string_literal &&
                 tokens[cursor].offset + tokens[cursor].length == tokens[cursor+1].offset) {
            value = make(L::literal_invocation, {take(K::identifier), take(K::string_literal)});
        } else if (k == K::kw_identifier || (k >= K::kw_length && k <= K::kw_error)) {
            value = make(L::meta_intrinsic, {take(k), take(K::punc_lparen), arguments(), take(K::punc_rparen)});
        }
        else if (k == K::kw_sizeof || k == K::kw_alignof || k == K::kw_countof)
            return make(k == K::kw_countof ? L::countof_expression : L::type_query_expression, {take(k), take(K::punc_lparen), k == K::kw_countof?take(K::identifier):type(), take(K::punc_rparen)});
        else if (k == K::kw_new)
            return make(L::new_expression, {take(k), type(), take(K::punc_lparen), arguments(), take(K::punc_rparen), take(K::punc_at), take(K::punc_lparen), expression(), take(K::punc_rparen)});
        else if (k == K::punc_lparen) {
            auto open = take(k); auto saved = save(); ID t;
            bool definite_type = builtin(peek()) || is(peek(), {K::kw_initializer_list, K::kw_const, K::kw_mut, K::kw_class, K::kw_fn, K::kw_extern});
            if (!definite_type && peek() == K::identifier && ahead() == K::punc_rparen) {
                const auto name = tokens[cursor].text;
                for (usize i = 1; i < cursor; ++i) {
                    if (tokens[i].kind != K::identifier || tokens[i].text != name) continue;
                    if (is(tokens[i-1].kind, {K::kw_using, K::kw_class, K::kw_enum, K::kw_typename})) definite_type = true;
                }
            }
            try { t = type(); take(K::punc_rparen); if (!starts_expression(peek()) || (!definite_type && cursor == saved.cursor+2 && is(peek(), {K::punc_plus, K::punc_minus, K::punc_star, K::punc_ampersand}))) t = {}; } catch (const parse_abort&) { t = {}; }
            restore(saved);
            if (t) return make(L::cast_expression, {open, type(), take(K::punc_rparen), primary()});
            auto e = expression(); auto close = take(K::punc_rparen);
            if (peek() == K::punc_lparen) {
                if (result.tree.get(e).kind == L::prefix_expression)
                    value = make(L::call, {open, e, close, take(K::punc_lparen), arguments(), take(K::punc_rparen)});
            }
            if (!value) value = make(L::parenthesized_expression, {open, e, close});
        } else if (k == K::identifier || builtin(k) || k == K::kw_this || k == K::punc_at) {
            if (k == K::punc_at) marked = take(k);
            if (peek() == K::kw_this) value = take(K::kw_this);
            else {
                auto name = qualified(L::qualified_name);
                if (peek() == K::punc_lchevron && !builtin(k)) {
                    auto saved = save(); ID templ;
                    // Reuse the qualified-name children under the type-name rule.
                    auto parts = result.tree.child_ids(name);
                    auto a = parts[0], b = parts[1];
                    try { templ = template_name(make(L::qualified_type_name, {a, b})); if (peek() != K::punc_lparen && peek() != K::punc_coloncolon) templ = {}; } catch (const parse_abort&) { templ = {}; }
                    if (templ && peek() == K::punc_coloncolon) {
                        auto owner = make(L::type, {make(L::type_atom, {templ}), make(L::pointer_tail, {})});
                        value = make(L::type_associated_call, {owner, take(K::punc_coloncolon), member_name(),
                            take(K::punc_lparen), arguments(), take(K::punc_rparen)});
                    } else if (templ) value = call_suffix(templ);
                    else restore(saved);
                }
                if (!value) value = peek() == K::punc_lparen?call_suffix(name):make(L::reference, {name});
            }
            if (marked && result.tree.get(value).kind == L::call && peek() != K::punc_dot && peek() != K::punc_arrow && peek() != K::punc_lbracket) {
                value = make(L::mutable_call, {marked, value});
                marked = {};
            }
        } else fail({}, "expected an expression");
        for (; ; ) {
            if (peek() == K::punc_lparen && is_expression_callee(result.tree.get(value).kind)) value = call_suffix(value);
            else if (peek() == K::punc_dot || peek() == K::punc_arrow) {
                const auto receiver = result.tree.get(value).kind;
                const bool self = result.tree.get(value).terminal == K::kw_this;
                auto dot = take(peek());
                if (peek() == K::punc_tilde && !(receiver == L::reference || receiver == L::member_access || receiver == L::subscript_expression))
                    fail({}, "destructor call requires a reference, member or subscript receiver");
                if (peek() == K::punc_tilde) value = make(L::member_call, {value, dot, take(K::punc_tilde), take(K::identifier), take(K::punc_lparen), take(K::punc_rparen)});
                else {
                    auto name = member_name(true);
                    if (peek() == K::punc_lparen) {
                        if (result.tree.get(name).kind == L::identifier_splice)
                            fail({}, "identifier splices in member calls are not yet implemented");
                        auto open = take(K::punc_lparen);
                        auto args = arguments();
                        auto close = take(K::punc_rparen);
                        if (marked) {
                            value = make(L::member_call, {marked, value, dot, name, open, args, close});
                            marked = {};
                        } else value = make(L::member_call, {value, dot, name, open, args, close});
                    } else {
                        value = make(L::member_access, {value, dot, name});
                    }
                }
            } else if (peek() == K::punc_lbracket) {
                const auto receiver = result.tree.get(value).kind;
                if (receiver != L::reference && receiver != L::member_access && receiver != L::member_call && receiver != L::call && receiver != L::subscript_expression)
                    fail({}, "subscript requires a reference, call, member or subscript receiver");
                value = make(L::subscript_expression, {value, take(K::punc_lbracket), expression(), take(K::punc_rbracket)});
            }
            else if (is(peek(), {K::punc_plusplus, K::punc_minusminus})) {
                auto operation = take(peek());
                value = make(L::postfix_expression, {value, operation});
            }
            else if (allow_associated_block && peek() == K::punc_lbrace)
                value = make(L::associated_block, {result.tree.get(value).kind == L::token
                    ? make(L::this_expression, {value}) : value, block()});
            else break;
        }
        // `@` qualifies a mutable designation as an expression as well as a
        // call receiver. Keep the receiver-call form above, but preserve the
        // marker as a unary operation for returns, arguments, and other uses.
        if (result.tree.get(value).kind == L::token) value = make(L::this_expression, {value});
        if (marked) value = make(L::prefix_expression, {marked, value});
        return value;
    }
    bool is_expression_callee(L kind) const {
        return kind == L::call || kind == L::lambda_expression ||
            kind == L::parenthesized_expression || kind == L::member_access || kind == L::subscript_expression;
    }
    bool starts_expression(K k) const {
        return builtin(k) || k == K::kw_meta || k == K::kw_exec || k == K::kw_identifier || (k >= K::kw_length && k <= K::kw_error) || is(k, {K::identifier, K::number_literal, K::character_literal, K::string_literal, K::kw_true, K::kw_false, K::kw_nullptr, K::kw_this, K::kw_new, K::kw_sizeof, K::kw_alignof, K::kw_countof, K::punc_hash, K::punc_lparen, K::punc_lbracket, K::punc_at, K::punc_star, K::punc_ampersand, K::punc_dollar, K::punc_minus, K::punc_plus, K::punc_exclamation, K::punc_tilde, K::punc_plusplus, K::punc_minusminus});
    }
    ID dispatch(ID lhs) {
        auto op = take(K::punc_questionquestion);
        if (peek() == K::punc_lbrace) return make(L::result_dispatch, {lhs, op, take(K::punc_lbrace), dispatch_branches(), take(K::punc_rbrace)});
        if (peek() == K::punc_lparen) {
            std::vector<ID> parts {lhs, op, take(K::punc_lparen), type(), take(K::punc_rparen)};
            if (peek() == K::punc_lbrace) {
                parts.push_back(take(K::punc_lbrace));
                parts.push_back(dispatch_branches());
                parts.push_back(take(K::punc_rbrace));
            }
            return make(L::result_dispatch, parts);
        }
        return make(L::result_dispatch, {lhs, op, type()});
    }
    ID binary(int level, ID initial = {}) {
        static const std::initializer_list<K> ops[] = {{K::punc_star, K::punc_slash, K::punc_percent}, {K::punc_plus, K::punc_minus}, {K::punc_lchevron_lchevron, K::punc_rchevron_rchevron}, {K::punc_lchevron, K::punc_rchevron, K::punc_lchevron_equal, K::punc_rchevron_equal}, {K::punc_equalequal, K::punc_exclamationequal}, {K::punc_ampersand}, {K::punc_caret}, {K::punc_pipe}, {K::punc_ampersandampersand}, {K::punc_pipepipe}};
        if (level<0) return initial?initial:primary();
        ID lhs;
        if (level == 1 && initial && peek() == K::punc_questionquestion) lhs = dispatch(initial);
        else lhs = binary(level-1, initial);
        while (is(peek(), ops[level])) {
            if (in_template_default && at_close()) {
                if (!starts_expression(ahead())) break;
                // A lambda parameter list follows its closing template
                // angle; unlike a relational RHS, it is not an expression.
                auto saved = save();
                try {
                    auto op = take(peek()); auto rhs = binary(level-1);
                    lhs = make(L::binary_expression, {lhs, op, rhs});
                } catch (const parse_abort&) { restore(saved); break; }
            } else {
                auto op = take(peek()); auto rhs = binary(level-1);
                lhs = make(L::binary_expression, {lhs, op, rhs});
            }
            if (level == 3 || level == 4) break;
        }
        return lhs;
    }
    ID assignment() {
        nesting guard(*this);
        auto first = primary();
        if (is(peek(), {K::punc_equal, K::punc_plusequal, K::punc_minusequal, K::punc_starequal, K::punc_slashequal, K::punc_percentequal, K::punc_ampersandequal, K::punc_pipeequal, K::punc_caretequal, K::punc_lchevron_lchevron_equal, K::punc_rchevron_rchevron_equal})) {
            const bool brace_operand = in_abstract_contract && peek() == K::punc_plusequal && ahead() == K::punc_lbrace;
            auto operation = take(peek());
            return make(L::binary_expression, {first, operation, brace_operand ? initializer_list_argument() : assignment()});
        }
        auto condition = binary(9, first);
        if (peek() == K::punc_question) {
            auto question = take(K::punc_question);
            auto yes = assignment();
            auto colon = take(K::punc_colon);
            auto no = assignment();
            return make(L::binary_expression, {condition, question, make(L::binary_expression, {yes, colon, no})});
        }
        return condition;
    }
    ID expression(bool allow_block = true) {
        struct restore_context {
            bool& setting;
            bool previous;
            ~restore_context() { setting = previous; }
        } restore {allow_associated_block, allow_associated_block};
        allow_associated_block = allow_block;
        return assignment();
    }
    ID pointer_tail() {
        std::vector<std::vector<ID>> parts;
        for (; ; ) {
            if ((peek() == K::kw_mut || peek() == K::kw_const) && ahead() == K::punc_star)
                parts.push_back({take(peek()), take(K::punc_star)});
            else if (peek() == K::punc_star || peek() == K::punc_ampersand || peek() == K::punc_dollar)
                parts.push_back({take(peek())});
            else if (peek() == K::punc_lbracket)
                parts.push_back({take(K::punc_lbracket), expression(), take(K::punc_rbracket)});
            else if (peek() == K::punc_ellipsis) {
                parts.push_back({take(K::punc_ellipsis)});
                break;
            }
            else break;
        }
        return list(L::pointer_tail, parts);
    }
    ID type(bool member_types = true) {
        nesting guard(*this);
        context_scope where(*this, "type");
        if (peek() == K::kw_auto && ahead() == K::punc_lparen) {
            auto qualifier = take(K::kw_auto), open = take(K::punc_lparen);
            if (peek() == K::punc_star) {
                auto source = make(L::prefix_expression, {take(K::punc_star), take(K::identifier)});
                return make(L::type, {qualifier, open, source, take(K::punc_rparen), type()});
            }
            return make(L::type, {qualifier, open, take(peek() == K::kw_this?K::kw_this:K::identifier), take(K::punc_rparen), type()});
        }
        if (peek() == K::kw_mut || peek() == K::kw_const || peek() == K::kw_auto)
            return make(L::type, {take(peek()), type()});
        if (peek() == K::kw_fn || peek() == K::kw_extern)
            return make(L::type, {function_type()});
        ID atom;
        if (builtin(peek())) atom = make(L::type_atom, {take(peek())});
        else if (peek() == K::kw_initializer_list) {
            auto name = take(K::kw_initializer_list);
            atom = make(L::type_atom, {template_name(name)});
        }
        else if (peek() == K::identifier) {
            auto name = qualified(L::qualified_type_name);
            if (peek() == K::punc_lchevron) {
                name = template_name(name);
                if (member_types && peek() == K::punc_coloncolon) {
                    auto separator = take(K::punc_coloncolon);
                    atom = make(L::type_atom, {name, separator, take(K::identifier)});
                } else atom = make(L::type_atom, {name});
            } else atom = make(L::type_atom, {name});
        }
        else if (peek() == K::kw_class)
            atom = make(L::type_atom, {take(K::kw_class), take(K::identifier)});
        else if (peek() == K::punc_lparen)
            atom = make(L::type_atom, {take(K::punc_lparen), function_type(), take(K::punc_rparen)});
        else fail({}, "expected a type name or function type");
        return make(L::type, {atom, pointer_tail()});
    }
    ID declaration_type() {
        auto first = type();
        if (peek() != K::punc_pipe) return first;
        std::vector<ID> parts{first};
        while (peek() == K::punc_pipe) {
            parts.push_back(take(K::punc_pipe));
            parts.push_back(type());
        }
        return make(L::type, parts);
    }
    ID function_type() {
        context_scope where(*this, "function pointer signature");
        std::vector<ID> children;
        if (peek() == K::kw_extern) {
            children.push_back(take(K::kw_extern));
            children.push_back(take(K::string_literal));
        }
        children.push_back(take(K::kw_fn));
        children.push_back(take(K::punc_lparen));
        if (peek() == K::punc_rparen) children.push_back(make(L::function_type_parameters, {}));
        else {
            auto args = type_arguments();
            children.push_back(make(L::function_type_parameters, {args}));
        }
        children.push_back(take(K::punc_rparen));
        children.push_back(take(K::punc_arrow));
        auto ordinary = declaration_type();
        if (peek() == K::punc_exclamation)
            ordinary = make(L::type, {ordinary, failure_type()});
        children.push_back(ordinary);
        return make(L::function_type, children);
    }
    ID result_tail(Rule rule = L::return_type_tail) {
        std::vector<std::vector<ID>> parts;
        while (peek() == K::punc_pipe) parts.push_back({take(K::punc_pipe), peek() == K::kw_var ? take(K::kw_var) : type()});
        return list(rule, parts);
    }
    ID parameter() {
        auto attributes = attribute_prefix();
        auto target = parameter_body();
        attach_attributes(attributes, target);
        return target;
    }
    ID parameter_body() {
        if (peek() == K::kw_this) return make(L::parameter, {take(K::kw_this)});
        if ((peek() == K::kw_mut || peek() == K::kw_auto) && ahead() == K::kw_this) return make(L::parameter, {take(peek()), take(K::kw_this)});
        auto t = declaration_type();
        if (peek() == K::identifier) {
            auto name = take(K::identifier);
            if (peek() == K::punc_equal) return make(L::parameter, {t, name, take(K::punc_equal), expression()});
            return make(L::parameter, {t, name});
        }
        return make(L::parameter, {t});
    }
    ID parameters(bool allow_c_variadic = false) {
        context_scope where(*this, "parameter list");
        std::vector<ID> params;
        if (peek() != K::punc_rparen) {
            do {
                if (!params.empty()) skip_comma();
                if (peek() == K::punc_ellipsis) {
                    if (!allow_c_variadic || params.empty())
                        fail({}, "C variadic declaration requires a named fixed parameter before ...");
                    params.push_back(take(K::punc_ellipsis));
                    if (peek() != K::punc_rparen)
                        fail({K::punc_rparen}, "C variadic marker must be last");
                    break;
                }
                params.push_back(parameter());
            } while (peek() == K::punc_comma);
        }
        return make(L::parameters, params);
    }
    ID foreign_function() {
        context_scope where(*this, "foreign function declaration");
        std::vector<ID> parts{take(K::kw_extern)};
        bool foreign = peek() == K::string_literal;
        if (foreign) parts.push_back(take(K::string_literal));
        const bool abstract_contract = peek() == K::kw_abstract;
        if (abstract_contract) {
            if (!foreign) fail({}, "abstract foreign contract requires explicit linkage");
            parts.push_back(take(K::kw_abstract));
        }
        if (!abstract_contract && peek() == K::kw_dynamic) return dynamic_function(parts);
        parts.push_back(take(K::kw_fn));
        parts.push_back(take(K::identifier));
        parts.push_back(take(K::punc_lparen));
        parts.push_back(parameters(true));
        parts.push_back(take(K::punc_rparen));
        std::vector<ID> returned;
        if (peek() == K::punc_arrow) {
            returned.push_back(take(K::punc_arrow));
            if (peek() == K::kw_discard) returned.push_back(take(K::kw_discard));
            returned.push_back(type());
            returned.push_back(result_tail());
        }
        parts.push_back(make(foreign ? L::foreign_return_type : L::return_type, returned));
        if (abstract_contract) {
            struct Restore { bool& flag; bool prior; ~Restore() { flag = prior; } } restore{in_abstract_contract, in_abstract_contract};
            in_abstract_contract = true;
            parts.push_back(block());
        } else parts.push_back(peek() == K::punc_lbrace ? block() : take(K::punc_semicolon));
        return make(L::foreign_function, parts);
    }
    ID qualified_constant() {
        auto meta = take(K::kw_meta);
        auto constant = take(K::kw_const);
        auto value_type = type();
        const bool primitive_qualifier = builtin(peek());
        auto name = qualified(L::qualified_name);
        if (primitive_qualifier && result.tree.child_ids(result.tree.child_ids(name)[1]).empty())
            fail({K::punc_coloncolon}, "primitive type qualifier requires a constant name");
        return make(L::qualified_constant, {meta, constant, value_type, name,
            take(K::punc_equal), expression(), take(K::punc_semicolon)});
    }
    ID variable(bool semicolon = true) {
        context_scope where(*this, "variable declaration");
        std::vector<ID> parts;
        if (peek() == K::kw_var || (peek() == K::kw_const && ahead() == K::kw_var)) {
            if (peek() == K::kw_const) parts.push_back(take(K::kw_const));
            for (auto item : {take(K::kw_var), take(K::identifier), take(K::punc_equal), expression()})
                parts.push_back(item);
        }
        else {
            parts = {declaration_type(), take(K::identifier)};
            if (peek() == K::punc_equal) {
                parts.push_back(take(K::punc_equal));
                if (peek() == K::punc_lbrace) {
                    parts.push_back(take(K::punc_lbrace));
                    std::vector<ID> elements;
                    if (peek() != K::punc_rbrace) {
                        do {
                            if (!elements.empty()) take(K::punc_comma);
                            if (peek() == K::punc_rbrace) break;
                            elements.push_back(argument());
                        } while (peek() == K::punc_comma);
                    }
                    parts.push_back(make(L::arguments, elements));
                    parts.push_back(take(K::punc_rbrace));
                } else parts.push_back(expression());
            }
            else if (peek() == K::punc_lparen) {
                parts.push_back(take(K::punc_lparen)); parts.push_back(arguments()); parts.push_back(take(K::punc_rparen));
                if (peek() == K::punc_questionquestion) { parts.push_back(take(K::punc_questionquestion)); parts.push_back(take(K::punc_lbrace)); parts.push_back(dispatch_branches()); parts.push_back(take(K::punc_rbrace)); }
            }
        }
        if (semicolon) parts.push_back(take(K::punc_semicolon));
        return make(L::variable, parts);
    }
    bool declaration_ahead() {
        if (peek() == K::kw_var || peek() == K::kw_mut || peek() == K::kw_const || peek() == K::kw_auto) return true;
        if (!builtin(peek()) && !is(peek(), {K::identifier, K::kw_initializer_list, K::kw_class, K::kw_fn, K::kw_extern, K::punc_lparen})) return false;
        auto saved = save(); bool yes = false;
        try { declaration_type(); yes = peek() == K::identifier; } catch (const parse_abort&) {}
        restore(saved); return yes;
    }
    ID expression_statement() {
        std::vector<usize> ignored;
        while (peek() == K::kw_ignore) {
            take(K::kw_ignore);
            take(K::punc_lparen);
            ignored.push_back(cursor);
            take(K::identifier);
            take(K::punc_rparen);
        }
        if (peek() == K::punc_semicolon) {
            if (!ignored.empty()) fail({}, "#ignore requires an expression");
            return make(L::expression_statement, {take(K::punc_semicolon)});
        }
        const auto begin = cursor;
        auto value = expression();
        auto outer = value;
        while (result.tree.get(outer).kind == L::parenthesized_expression)
            outer = result.tree.child_ids(outer)[1];
        const auto statement = result.tree.get(outer).kind == L::associated_block
            ? make(L::expression_statement, {value})
            : make(L::expression_statement, {value, take(K::punc_semicolon)});
        for (auto identifier : ignored)
            result.tree.warning_suppressions.push_back({identifier, begin, cursor});
        return statement;
    }
    bool dispatch_label_ahead() {
        return peek() == K::kw_case || peek() == K::kw_default ||
            (is(peek(), {K::kw_return, K::kw_raise}) && ahead() == K::kw_default);
    }
    ID statements(bool dispatch_body = false) {
        std::vector<std::vector<ID>> items;
        while (!is(peek(), {K::punc_rbrace, K::kw_case, K::kw_default, K::end_of_file}) &&
            !(dispatch_body && dispatch_label_ahead())) items.push_back({statement()});
        return list(L::statements, items);
    }
    ID block() {
        nesting guard(*this); context_scope where(*this, "block");
        return make(L::block, {take(K::punc_lbrace), statements(), take(K::punc_rbrace)});
    }
    ID dispatch_branches() {
        std::vector<ID> branches;
        do {
            std::vector<ID> p;
            if (peek() == K::kw_case) { p = {take(K::kw_case), type()}; if (peek() == K::identifier) p.push_back(take(K::identifier)); }
            else {
                if (is(peek(), {K::kw_return, K::kw_raise})) p.push_back(take(peek()));
                p.push_back(take(K::kw_default));
                if (peek() == K::identifier) p.push_back(take(K::identifier));
            }
            p.push_back(take(K::punc_colon)); p.push_back(make(L::dispatch_statements, {statement(), statements(true)}));
            branches.push_back(make(L::dispatch_branch, p));
        } while (dispatch_label_ahead());
        auto tail = make(L::dispatch_branches, {branches.back()});
        for (usize i = branches.size()-1; i>0; --i) tail = make(L::dispatch_branches, {branches[i-1], tail});
        return tail;
    }
    ID statement() {
        auto attributes = attribute_prefix();
        auto statement = statement_body();
        if (!attributes.empty()) {
            auto target = declaration_target(statement);
            if (!is_entity_statement(result.tree.get(target).kind))
                fail({}, "attribute requires a declaration");
            attach_attributes(attributes, target);
        }
        return statement;
    }
    bool is_entity_statement(L kind) const {
        return kind == L::variable || kind == L::class_declaration ||
            kind == L::scoped_enum || kind == L::type_alias;
    }
    ID statement_condition() {
        if (!declaration_ahead()) return expression();
        auto declaration = variable(false);
        if (peek() == K::punc_semicolon)
            return make(L::condition_declaration, {declaration, take(K::punc_semicolon), expression()});
        return make(L::condition_declaration, {declaration});
    }
    ID controlled_body(bool after_else = false) {
        if (peek() != K::punc_lbrace &&
            !(after_else && is(peek(), {K::kw_if, K::kw_while})))
            fail({K::punc_lbrace}, after_else
                ? "else requires a compound statement, if statement, or while statement"
                : "controlled body requires a compound statement");
        return statement();
    }
    ID statement_body() {
        nesting guard(*this); context_scope where(*this, "statement");
        ID value; auto k = peek();
        switch (k) {
        case K::punc_lbrace: value = block(); break;
        case K::kw_class:
            value = ahead() == K::identifier && is(ahead(2), {K::punc_lbrace, K::punc_colon, K::punc_semicolon})
                ? class_declaration() : variable(); break;
        case K::kw_union: value = class_declaration(); break;
        case K::kw_enum: value = enumeration(); break;
        case K::kw_using: value = alias_declaration({}); break;
        case K::kw_return: case K::kw_yield: case K::kw_raise: case K::kw_discard: case K::kw_abandon: {
            context_scope transfer(*this, k == K::kw_return ? "return statement" : k == K::kw_yield ? "yield statement" : k == K::kw_raise ? "raise statement" : "discard statement");
            auto rule = k == K::kw_return?L::return_statement:k == K::kw_yield?L::yield_statement:k == K::kw_raise?L::raise_statement:L::discard_statement;
            auto kw = take(k);
            if ((k == K::kw_return || k == K::kw_yield) && peek() == K::punc_semicolon) value = make(rule, {kw, take(K::punc_semicolon)});
            else value = make(rule, {kw, expression(), take(K::punc_semicolon)});
            break;
        }
        case K::kw_break: case K::kw_continue: case K::kw_fallthrough: value = make(k == K::kw_continue?L::continue_statement:L::break_statement, {take(k), take(K::punc_semicolon)}); break;
        case K::kw_if: {
            auto kw = take(k), open = take(K::punc_lparen), cond = statement_condition(), close = take(K::punc_rparen), body = controlled_body();
            auto otherwise = peek() == K::kw_else?make(L::else_clause, {take(K::kw_else), controlled_body(true)}):make(L::else_clause, {});
            value = make(L::conditional_statement, {kw, open, cond, close, body, otherwise}); break;
        }
        case K::kw_while: value = make(L::while_statement, {take(k), take(K::punc_lparen), statement_condition(), take(K::punc_rparen), controlled_body()}); break;
        case K::kw_do: {
            auto kw = take(k), body = controlled_body();
            value = make(L::while_statement, {kw, body, take(K::kw_while), take(K::punc_lparen), expression(), take(K::punc_rparen), take(K::punc_semicolon)});
            break;
        }
        case K::kw_meta: {
            if (ahead() != K::kw_for) { value = expression_statement(); break; }
            value = make(L::meta_iteration, {take(k), take(K::kw_for), take(K::punc_lparen),
                take(K::kw_typename), take(K::identifier), take(K::punc_colon),
                take(K::identifier), take(K::punc_rparen), block()});
            break;
        }
        case K::kw_for: {
            auto kw = take(k), open = take(K::punc_lparen);
            auto attributes = attribute_prefix();
            const bool declares_variable = declaration_ahead();
            if (!attributes.empty() && !declares_variable) fail({}, "attribute requires a declaration");
            auto init = peek() == K::punc_semicolon ? make(L::for_initializer, {}) :
                declares_variable ? make(L::for_initializer, {declaration_type(), take(K::identifier), take(K::punc_equal), expression()}) : make(L::for_initializer, {expression()});
            attach_attributes(attributes, init);
            auto first = take(K::punc_semicolon);
            auto condition = peek() == K::punc_semicolon ? make(L::for_initializer, {}) : expression();
            auto second = take(K::punc_semicolon);
            auto increment = peek() == K::punc_rparen ? make(L::for_initializer, {}) : expression();
            value = make(L::for_statement, {kw, open, init, first, condition, second, increment, take(K::punc_rparen), controlled_body()}); break;
        }
        case K::kw_switch: {
            auto kw = take(k), open = take(K::punc_lparen), cond = expression(), close = take(K::punc_rparen), brace = take(K::punc_lbrace);
            std::vector<std::vector<ID>> items;
            while (!is(peek(), {K::punc_rbrace, K::end_of_file})) {
                if (peek() == K::kw_case) items.push_back({make(L::switch_label, {take(K::kw_case), peek() == K::character_literal?take(K::character_literal):expression(), take(K::punc_colon)})});
                else if (peek() == K::kw_default) items.push_back({make(L::switch_label, {take(K::kw_default), take(K::punc_colon)})});
                else items.push_back({statement()});
            }
            value = make(L::switch_statement, {kw, open, cond, close, brace, list(L::switch_statements, items), take(K::punc_rbrace)}); break;
        }
        case K::kw_shared:
            return make(L::statement, {take(k), variable()});
        case K::kw_thread_local: {
            auto association = take(k);
            if (peek() == K::kw_shared)
                return make(L::statement, {association, take(K::kw_shared), variable()});
            return make(L::statement, {association, variable()});
        }
        default: value = declaration_ahead()?variable():expression_statement(); break;
        }
        return make(L::statement, {value});
    }
    ID return_type(Rule rule = L::return_type) {
        std::vector<ID> p;
        if (peek() == K::punc_arrow) { p.push_back(take(K::punc_arrow)); if (peek() == K::kw_discard) p.push_back(take(K::kw_discard)); p.push_back(peek() == K::kw_var ? take(K::kw_var) : type()); p.push_back(result_tail()); }
        return make(rule, p);
    }
    ID failure_type() {
        auto marker = take(K::punc_exclamation);
        auto alternative = [&]() { return peek() == K::kw_var ? take(K::kw_var) : type(); };
        auto first = alternative();
        std::vector<std::vector<ID>> parts;
        while (peek() == K::punc_pipe) parts.push_back({take(K::punc_pipe), alternative()});
        return make(L::function_failure, {marker, first, list(L::failure_type_tail, parts)});
    }
    ID function(ID templ = {}, bool member = false, bool declaration_only = false) {
        context_scope where(*this, "function declaration");
        std::vector<ID> p; if (templ) p.push_back(templ);
        p.push_back(take(K::kw_fn)); Rule rule = L::function; bool call_operator = false;
        K operator_spelling = K::none;
        if (member && peek() == K::punc_tilde) { rule = L::destructor_function; p.push_back(take(K::punc_tilde)); p.push_back(take(K::identifier)); }
        else if (peek() == K::kw_operator) {
            rule = L::operator_function; p.push_back(take(K::kw_operator)); auto op = peek();
            if (builtin(op) || op == K::identifier || op == K::kw_mut || op == K::kw_const) {
                if (!member) fail({}, "conversion operators require a class receiver");
                p.push_back(type());
            } else {
                if (!is(op, {K::punc_lparen, K::punc_lbracket, K::punc_plus, K::punc_minus, K::punc_plusplus, K::punc_minusminus,
                             K::punc_star, K::punc_arrow, K::punc_slash, K::punc_percent,
                             K::punc_equalequal, K::punc_exclamationequal, K::punc_lchevron, K::punc_rchevron,
                             K::punc_lchevron_equal, K::punc_rchevron_equal, K::punc_equal,
                             K::punc_ampersand, K::punc_pipe, K::punc_caret, K::punc_tilde}))
                    fail({}, "unsupported operator overload");
                if (!member && !is(op, {K::punc_ampersand, K::punc_pipe, K::punc_caret, K::punc_tilde}))
                    fail({}, "this free operator overload is not implemented");
                operator_spelling = op;
                p.push_back(take(op));
                if (op == K::punc_lparen || op == K::punc_lbracket) { call_operator = op == K::punc_lparen; p.push_back(take(call_operator?K::punc_rparen:K::punc_rbracket)); }
            }
        } else {
            auto name = qualified(L::qualified_name, !member);
            if (!member && peek() == K::punc_coloncolon && ahead() == K::kw_operator) {
                rule = L::operator_function;
                p.push_back(make(L::qualified_conversion_operator,
                    {name, take(K::punc_coloncolon), take(K::kw_operator)}));
                p.push_back(type());
            } else p.push_back(templ && peek() == K::punc_lchevron ? template_name(name) : name);
        }
        p.push_back(take(K::punc_lparen));
        const auto operands = parameters(!member && rule == L::function);
        if (operator_spelling == K::punc_ampersand && result.tree.get(operands).child_count != 2) {
            fail({}, "operator & is only overloadable as a binary bitwise operator; unary address-of cannot be overloaded");
        }
        p.push_back(operands);
        p.push_back(take(K::punc_rparen));
        if (member && !declaration_only && peek() == K::punc_equal) {
            p.push_back(take(K::punc_equal));
            if (peek() == K::kw_default) fail({}, "use leading 'default fn' to default a constructor");
            p.push_back(take(K::kw_delete)); p.push_back(take(K::punc_semicolon)); return make(L::deleted_function, p);
        }
        if (declaration_only && peek() == K::punc_colon) fail({K::punc_semicolon});
        if (member && peek() == K::punc_exclamation) {
            auto saved = save();
            auto failures = failure_type();
            if (peek() == K::punc_colon) p.push_back(failures);
            else restore(saved);
        }
        if (member && peek() == K::punc_colon) {
            p.push_back(take(K::punc_colon));
            auto init = [&](){
                if (peek() == K::kw_this)
                    return std::vector<ID>{take(K::kw_this), take(K::punc_dot), take(K::identifier), take(K::punc_equal), expression(false)};
                std::vector<ID> base{type(), take(K::punc_lparen), take(K::punc_rparen)};
                if (peek() == K::punc_ellipsis) base.push_back(take(K::punc_ellipsis));
                return std::vector<ID>{make(L::class_base, base)};
            };
            auto first = init(); std::vector<std::vector<ID>> rest;
            while (peek() == K::punc_comma) { auto comma = take(K::punc_comma); auto item = init(); item.insert(item.begin(), comma); rest.push_back(std::move(item)); }
            first.push_back(list(L::constructor_initializer_tail, rest)); p.push_back(make(L::constructor_initializers, first)); rule = L::constructor_function;
        } else if (rule != L::destructor_function && !call_operator) {
            if (peek() == K::punc_exclamation) { p.push_back(failure_type()); if (rule == L::function) rule = L::fallible_function; }
            else {
                auto returned = return_type();
                if (peek() == K::punc_exclamation) {
                    const auto parts = result.tree.child_ids(returned);
                    std::vector<ID> children(parts.begin(), parts.end());
                    p.push_back(make(L::function_result_type, children)); p.push_back(failure_type());
                } else p.push_back(returned);
            }
        }
        p.push_back(declaration_only || ((templ || (!member && (rule == L::function || rule == L::fallible_function || rule == L::operator_function))) && peek() == K::punc_semicolon)
            ? take(K::punc_semicolon) : block());
        return make(rule, p);
    }
    ID phase_function(ID templ = {}) {
        auto phase = take(peek());
        return make(L::phase_function, {phase, function(templ)});
    }
    ID meta_inline_function(ID templ = {}, bool member = false) {
        auto meta = take(K::kw_meta), inl = take(K::kw_inline);
        auto declaration = function(templ, member);
        if (templ) return make(L::meta_inline_function, {templ, meta, inl, declaration});
        return make(L::meta_inline_function, {meta, inl, declaration});
    }
    ID deleted_declaration(bool member) {
        auto deletion = take(K::kw_delete);
        ID head;
        if (peek() == K::kw_template) head = template_head();
        else if (peek() == K::kw_requires) head = requires_clause();
        return make(L::deleted_function, {deletion, function(head, member, true)});
    }
    ID defaulted_declaration() {
        std::vector<ID> parts{take(K::kw_default)};
        if (peek() == K::kw_implicit) parts.push_back(take(K::kw_implicit));
        parts.push_back(function({}, true, true));
        return make(L::defaulted_function, parts);
    }
    ID condition(bool constraint, int level = 2) {
        nesting guard(*this);
        auto primary_rule = constraint?L::constraint_primary:L::guard_primary;
        if (level == 0) {
            if (peek() == K::punc_exclamation) return make(primary_rule, {take(K::punc_exclamation), condition(constraint, 0)});
            if (peek() == K::punc_lparen) return make(primary_rule, {take(K::punc_lparen), condition(constraint), take(K::punc_rparen)});
            auto name = qualified(constraint ? L::qualified_type_name : L::qualified_name);
            return make(primary_rule, {constraint && peek() == K::punc_lchevron ? template_name(name) : name});
        }
        auto rule = constraint?(level == 1?L::constraint_conjunction:L::constraint_disjunction):(level == 1?L::guard_conjunction:L::guard_disjunction);
        auto op = level == 1?K::punc_ampersandampersand:K::punc_pipepipe;
        auto left = condition(constraint, level-1);
        return peek() == op?make(rule, {left, take(op), condition(constraint, level)}):make(rule, {left});
    }
    ID concept_requirements() {
        std::vector<std::vector<ID>> items;
        while (!is(peek(), {K::punc_rbrace, K::end_of_file})) {
            if (peek() == K::kw_typename) {
                std::vector<ID> p{take(K::kw_typename), type(false)};
                if (peek() == K::punc_coloncolon) {
                    p.push_back(take(K::punc_coloncolon));
                    p.push_back(take(K::identifier));
                }
                p.push_back(take(K::punc_semicolon));
                items.push_back(std::move(p));
                continue;
            }
            if (peek() != K::kw_fn) {
                items.push_back({expression(), take(K::punc_semicolon)});
                continue;
            }
            std::vector<ID> p{take(K::kw_fn), qualified(L::qualified_name), take(K::punc_lparen), parameters(), take(K::punc_rparen), return_type()};
            if (peek() == K::punc_exclamation) {
                auto parts = result.tree.child_ids(p.back());
                std::vector<ID> children(parts.begin(), parts.end());
                p.back() = make(L::function_result_type, children); p.push_back(failure_type());
            }
            p.push_back(take(K::punc_semicolon)); items.push_back(std::move(p));
        }
        return list(L::concept_requirements, items);
    }
    ID requires_clause() {
        auto kw = take(K::kw_requires);
        if (peek() == K::kw_concept)
            return make(L::requires_clause, {kw, take(K::kw_concept), take(K::punc_lbrace), concept_requirements(), take(K::punc_rbrace)});
        return make(L::requires_clause, {kw, condition(true)});
    }
    ID alias_declaration(ID templ = {}) {
        context_scope alias(*this, "type alias");
        std::vector<ID> p;
        if (templ) p.push_back(templ);
        for (auto id : {take(K::kw_using), take(K::identifier), take(K::punc_equal), type(), result_tail(), take(K::punc_semicolon)})
            p.push_back(id);
        return make(L::type_alias, p);
    }
    ID template_head() {
        context_scope where(*this, "template parameter list"); nesting guard(*this);
        std::vector<ID> p{take(K::kw_template), take(K::punc_lchevron)};
        if (!at_close()) {
            std::vector<ID> args, commas;
            do {
                if (!args.empty()) commas.push_back(take(K::punc_comma));
                auto attributes = attribute_prefix();
                std::vector<ID> a;
                if (peek() == K::kw_typename) {
                    a.push_back(take(K::kw_typename)); if (peek() == K::punc_ellipsis) a.push_back(take(K::punc_ellipsis));
                    a.push_back(take(K::identifier)); if (peek() == K::punc_equal) { a.push_back(take(K::punc_equal)); a.push_back(type()); }
                } else if (peek() == K::identifier && is(ahead(), {K::punc_comma, K::punc_rchevron, K::punc_rchevron_rchevron})) a.push_back(take(K::identifier));
                else {
                    a = {type(), take(K::identifier)};
                    if (peek() == K::punc_equal) {
                        a.push_back(take(K::punc_equal));
                        struct default_guard { bool& setting; bool old; ~default_guard() { setting = old; } }
                            guard{in_template_default, in_template_default};
                        in_template_default = true;
                        a.push_back(expression(false));
                    }
                }
                auto target = make(L::template_parameter, a);
                attach_attributes(attributes, target);
                args.push_back(target);
            } while (peek() == K::punc_comma);
            auto tail = make(L::template_parameters, {args.back()});
            for (usize i = args.size()-1; i>0; --i) tail = make(L::template_parameters, {args[i-1], commas[i-1], tail});
            p.push_back(tail);
        }
        p.push_back(take(K::punc_rchevron));
        if (peek() == K::kw_requires) {
            if (p.size() == 3) fail({}, "requires clause needs template parameters");
            p.push_back(requires_clause());
        }
        return make(L::template_head, p);
    }
    ID dynamic_function(std::vector<ID> p = {}) {
        context_scope where(*this, "dynamic function declaration");
        p.push_back(take(K::kw_dynamic)); p.push_back(take(K::kw_fn)); p.push_back(take(K::identifier)); p.push_back(take(K::punc_lparen)); p.push_back(parameters()); p.push_back(take(K::punc_rparen));
        p.push_back(peek() == K::punc_arrow?make(L::dynamic_result, {take(K::punc_arrow), type()}):make(L::dynamic_result, {})); p.push_back(take(K::punc_semicolon));
        return make(L::dynamic_function, p);
    }
    ID class_field() {
        auto attributes = attribute_prefix();
        auto field = class_field_body();
        if (!attributes.empty()) {
            auto parts = result.tree.children(field);
            if (parts.front().value.terminal == K::kw_public ||
                parts.front().value.terminal == K::kw_private ||
                result.tree.get(parts.back().id).kind == L::expression_statement)
                fail({}, "attribute requires a class member declaration");
            auto target = parts.back().is_token() ? field : declaration_target(parts.back().id);
            attach_attributes(attributes, target);
        }
        return field;
    }
    ID class_field_body() {
        context_scope where(*this, "class field declaration");
        if (peek() == K::punc_semicolon) return make(L::class_field, {expression_statement()});
        if (peek() == K::kw_public || peek() == K::kw_private)
            return make(L::class_field, {take(peek()), take(K::punc_colon)});
        if (peek() == K::kw_thread_local) {
            auto association = take(K::kw_thread_local);
            auto shared = take(K::kw_shared);
            return make(L::class_field, {association, shared, variable()});
        }
        if (peek() == K::kw_shared) return make(L::class_field, {take(K::kw_shared), variable()});
        if (peek() == K::kw_delete) return make(L::class_field, {deleted_declaration(true)});
        if (peek() == K::kw_default) return make(L::class_field, {defaulted_declaration()});
        if (peek() == K::kw_implicit) return make(L::class_field, {take(K::kw_implicit), function({}, true)});
        if (peek() == K::kw_virtual || (peek() == K::identifier && ahead() == K::kw_fn &&
            tokens.identifier_table().find(tokens[cursor].text) == "override"))
            return make(L::class_field, {take(peek()), function({}, true)});
        ID templ;
        if (peek() == K::kw_template) {
            templ = template_head();
            if (!is(peek(), {K::kw_fn, K::kw_class, K::kw_using, K::kw_meta})) fail({K::kw_fn, K::kw_class, K::kw_using});
        } else if (peek() == K::kw_requires) {
            templ = requires_clause();
            if (!is(peek(), {K::kw_fn, K::kw_meta})) fail({K::kw_fn, K::kw_meta});
        }
        if (peek() == K::kw_meta && ahead() == K::kw_inline)
            return make(L::class_field, {meta_inline_function(templ, true)});
        if (peek() == K::kw_using) return make(L::class_field, {alias_declaration(templ)});
        if (peek() == K::kw_enum && !templ) return make(L::class_field, {enumeration()});
        if (peek() == K::kw_fn && (templ || ahead() != K::punc_lparen)) return make(L::class_field, {function(templ, true)});
        if (peek() == K::kw_union) return make(L::class_field, {class_declaration(templ)});
        if (peek() == K::kw_class && (templ || ahead(2) != K::punc_star)) return make(L::class_field, {class_declaration(templ)});
        auto t = declaration_type();
        auto name = peek() == K::kw_identifier ? identifier_splice() : take(K::identifier);
        if (peek() == K::punc_lbracket)
            return make(L::class_field, {t, name, take(K::punc_lbracket), expression(),
                take(K::punc_rbracket), pointer_tail(), take(K::punc_semicolon)});
        return make(L::class_field, {t, name, take(K::punc_semicolon)});
    }
    ID class_declaration(ID templ = {}) {
        nesting guard(*this);
        context_scope where(*this, "class declaration");
        std::vector<ID> parts; if (templ) parts.push_back(templ);
        parts.push_back(take(peek() == K::kw_union ? K::kw_union : K::kw_class));
        auto name = qualified(L::qualified_type_name); parts.push_back(templ && peek() == K::punc_lchevron?template_name(name):name);
        if (peek() == K::punc_semicolon) { parts.push_back(take(K::punc_semicolon)); return make(L::class_declaration, parts); }
        std::vector<ID> fields;
        if (peek() == K::punc_colon) {
            take(K::punc_colon);
            do {
                if (!fields.empty()) take(K::punc_comma);
                auto attributes = attribute_prefix();
                std::vector<ID> base;
                if (is(peek(), {K::kw_public, K::kw_protected, K::kw_private})) base.push_back(take(peek()));
                if (peek() == K::kw_virtual) fail({}, "virtual base layout is not implemented");
                base.push_back(type());
                auto target = make(L::class_base, base);
                attach_attributes(attributes, target);
                fields.push_back(target);
            } while (peek() == K::punc_comma);
        }
        parts.push_back(take(K::punc_lbrace));
        while (peek() != K::punc_rbrace) { if (peek() == K::end_of_file) fail({K::punc_rbrace}); fields.push_back(class_field()); }
        parts.push_back(make(L::class_fields, fields)); parts.push_back(take(K::punc_rbrace));
        return make(L::class_declaration, parts);
    }
    ID enumerators() {
        std::vector<ID> entries;
        while (peek() != K::punc_rbrace) {
            context_scope where(*this, "enumerator");
            auto attributes = attribute_prefix();
            auto name = take(K::identifier);
            auto target = peek() == K::punc_equal
                ? make(L::enumerator, {name, take(K::punc_equal), expression()})
                : make(L::enumerator, {name});
            attach_attributes(attributes, target);
            entries.push_back(target);
            if (peek() != K::punc_comma) break;
            take(K::punc_comma);
        }
        return make(L::enumerators, entries);
    }
    ID enumeration() {
        context_scope where(*this, "enumeration declaration");
        std::vector<ID> parts{take(K::kw_enum)};
        bool scoped = peek() == K::kw_class;
        if (scoped) parts.push_back(take(K::kw_class));
        parts.push_back(take(K::identifier));
        parts.push_back(take(K::punc_colon));
        parts.push_back(type());
        if (peek() == K::punc_semicolon) {
            parts.push_back(take(K::punc_semicolon));
            return make(L::scoped_enum, parts);
        }
        parts.push_back(take(K::punc_lbrace));
        parts.push_back(enumerators());
        parts.push_back(take(K::punc_rbrace));
        return make(L::scoped_enum, parts);
    }
    ID directive(bool exported, ID export_token) {
        context_scope where(*this, "source registration or import");
        bool include = peek() == K::kw_include;
        if (include && exported) fail({K::kw_import});
        std::vector<ID> parts;
        if (exported) parts.push_back(export_token);
        parts.push_back(take(peek()));
        if (peek() == K::string_literal) parts.push_back(take(K::string_literal));
        else {
            parts.push_back(take(K::punc_lchevron));
            parts.push_back(include ? take(K::identifier) : qualified(L::qualified_name));
            parts.push_back(take(K::punc_rchevron));
        }
        parts.push_back(take(K::punc_semicolon));
        return make(include ? L::source_registration : L::file_import, parts);
    }
    ID namespace_declaration() {
        return make(L::namespace_declaration, {take(K::kw_namespace),
            qualified(L::qualified_name), take(K::punc_lbrace), declarations(), take(K::punc_rbrace)});
    }
    ID declaration_block() {
        return make(L::declaration_block, {take(K::punc_lbrace), declarations(), take(K::punc_rbrace)});
    }
    ID external_declaration() {
        if (ahead() != K::string_literal || is(ahead(2), {K::kw_fn, K::kw_dynamic, K::kw_abstract}))
            return foreign_function();
        auto keyword = take(K::kw_extern);
        auto abi = take(K::string_literal);
        if (peek() == K::kw_export)
            fail({}, "export must precede extern");
        ID declaration;
        if (peek() == K::punc_lbrace) declaration = declaration_block();
        else if (peek() == K::kw_namespace) declaration = namespace_declaration();
        else declaration = variable();
        return make(L::extern_context, {keyword, abi, declaration});
    }
    ID declarations() {
        nesting guard(*this);
        std::vector<ID> items;
        while (peek() != K::punc_rbrace && peek() != K::end_of_file) {
            context_scope where(*this, "declaration");
            auto attributes = attribute_prefix();
            ID exported;
            if (peek() == K::kw_export) exported = take(K::kw_export);
            std::vector<ID> item;
            if (peek() == K::kw_include || peek() == K::kw_import) {
                item.push_back(directive(static_cast<bool>(exported), exported));
            } else {
                if (exported) item.push_back(exported);
                ID templ; if (peek() == K::kw_template) { templ = template_head(); if (!is(peek(), {K::kw_fn, K::kw_class, K::kw_using, K::kw_concept, K::kw_meta, K::kw_exec})) fail({K::kw_fn, K::kw_class, K::kw_using, K::kw_concept}); }
                switch (peek()) {
                case K::punc_lbrace:
                    if (!exported) fail({K::kw_fn, K::kw_class, K::kw_using});
                    item.push_back(declaration_block()); break;
                case K::punc_semicolon:
                    if (exported || templ) fail({K::kw_fn, K::kw_class, K::kw_using});
                    item.push_back(expression_statement()); break;
                case K::kw_delete: item.push_back(deleted_declaration(false)); break;
                case K::kw_exec: item.push_back(phase_function(templ)); break;
                case K::kw_meta:
                    if (ahead() == K::kw_fn) { item.push_back(phase_function(templ)); break; }
                    if (ahead() == K::kw_inline) {
                        if (ahead(2) != K::kw_fn) fail({K::kw_fn});
                        if (ahead(3) != K::identifier || ahead(4) != K::string_literal) {
                            item.push_back(meta_inline_function(templ)); break;
                        }
                        if (templ) fail({}, "literal meta functions cannot be templates");
                        auto meta = take(K::kw_meta), inl = take(K::kw_inline), fn = take(K::kw_fn);
                        if (tokens[cursor].offset + tokens[cursor].length != tokens[cursor+1].offset)
                            fail({}, "literal name requires adjacent identifier and empty string");
                        auto name = take(K::identifier), literal = take(K::string_literal);
                        item.push_back(make(L::meta_literal_declaration, {meta, inl, fn, name, literal,
                            take(K::punc_lparen), take(K::kw_char), take(K::punc_star), take(K::identifier),
                            take(K::punc_rparen), take(K::punc_arrow), take(K::kw_var), block()}));
                    } else {
                        if (templ) fail({}, "meta constants cannot have a template head");
                        item.push_back(qualified_constant());
                    }
                    break;
                case K::kw_virtual: item.push_back(make(L::virtual_function, {take(K::kw_virtual), function(templ)})); break;
                case K::kw_fn: item.push_back(function(templ)); break;
                case K::kw_implicit: {
                    auto modifier = take(K::kw_implicit);
                    item.push_back(make(L::implicit_function, {modifier, function(templ)}));
                    break;
                }
                case K::kw_dynamic: item.push_back(dynamic_function()); break;
                case K::kw_requires: {
                    // Preserve existing bare platform/entity guards. Parameterized
                    // predicates and inline concepts are ordinary constraints.
                    auto saved = save();
                    ID clause;
                    // A bare entity predicate is a declaration-selection guard.
                    try { auto kw = take(K::kw_requires); (void)kw; auto guard = condition(false); (void)guard;
                        if (!is(peek(), {K::kw_fn, K::kw_extern, K::kw_meta, K::kw_exec})) fail({K::kw_fn});
                        const bool phase_constraint = peek() == K::kw_exec || (peek() == K::kw_meta && ahead() == K::kw_fn);
                        restore(saved);
                        // Ordinary phase-qualified overloads retain their named
                        // requirements for semantic candidate selection instead
                        // of using the legacy declaration-selection guard.
                        if (phase_constraint) clause = requires_clause();
                    } catch (const parse_abort&) {
                        restore(saved);
                        try { clause = requires_clause(); } catch (const parse_abort&) { restore(saved); }
                    }
                    if (clause && !is(peek(), {K::kw_fn, K::kw_meta, K::kw_exec})) { clause = {}; restore(saved); }
                    const auto qualified_function = [&](ID head = {}) {
                        if (peek() == K::kw_exec || (peek() == K::kw_meta && ahead() == K::kw_fn)) return phase_function(head);
                        if (peek() == K::kw_meta) return meta_inline_function(head);
                        return function(head);
                    };
                    if (clause) item.push_back(qualified_function(clause));
                    else {
                        auto kw = take(K::kw_requires), guard = condition(false);
                        item.push_back(make(L::guarded_function, {kw, guard, peek() == K::kw_extern ? foreign_function() : qualified_function()}));
                    }
                    break;
                }
                case K::kw_concept: {
                    std::vector<ID> p; if (templ) p.push_back(templ); p.push_back(take(K::kw_concept)); p.push_back(take(K::identifier)); p.push_back(take(K::punc_lbrace));
                    if (templ) p.push_back(concept_requirements()); else {
                        std::vector<std::vector<ID>> req;
                        while (!is(peek(), {K::punc_rbrace, K::end_of_file})) {
                            // Non-template concepts use the same typename requirement syntax.
                            // Keep the legacy bare qualified entity form for existing platform guards.
                            if (peek() == K::kw_typename) take(K::kw_typename);
                            req.push_back({qualified(L::qualified_name), take(K::punc_semicolon)});
                        }
                        p.push_back(list(L::entity_requirements, req));
                    }
                    p.push_back(take(K::punc_rbrace)); item.push_back(make(L::named_concept, p)); break;
                }
                case K::kw_module: {
                    if (exported) fail({K::kw_fn, K::kw_class, K::kw_using});
                    std::vector<ID> module {take(K::kw_module)};
                    if (peek() == K::kw_namespace) module.push_back(take(K::kw_namespace));
                    module.push_back(take(K::identifier));
                    module.push_back(take(K::punc_lbrace));
                    module.push_back(declarations());
                    module.push_back(take(K::punc_rbrace));
                    item.push_back(make(L::module_declaration, module));
                    break;
                }
                case K::kw_abstract: {
                    auto qualifier = take(K::kw_abstract);
                    if (peek() == K::kw_class) {
                        item.push_back(make(L::abstract_class, {qualifier, class_declaration(templ)}));
                    } else if (peek() == K::kw_fn) {
                        struct Restore { bool& flag; bool prior; ~Restore() { flag=prior; } } restore{in_abstract_contract,in_abstract_contract};
                        in_abstract_contract=true;
                        item.push_back(make(L::abstract_helper,{qualifier,function(templ)}));
                    } else if (peek() == K::kw_memory) {
                        item.push_back(make(L::abstract_global, {qualifier, take(K::kw_memory),
                            take(K::identifier), take(K::punc_semicolon)}));
                    } else fail({K::kw_class, K::kw_memory, K::kw_fn}, "expected abstract class, proof helper or memory space");
                    break;
                }
                case K::kw_union: case K::kw_class: item.push_back(class_declaration(templ)); break;
                case K::kw_enum: item.push_back(enumeration()); break;
                case K::kw_using: {
                    item.push_back(alias_declaration(templ));
                    break;
                }
                case K::kw_extern:
                    if (ahead() == K::kw_abstract) {
                        auto linkage = take(K::kw_extern);
                        auto qualifier = take(K::kw_abstract);
                        item.push_back(make(L::abstract_global, {linkage, qualifier, take(K::kw_memory),
                            take(K::identifier), take(K::punc_semicolon)}));
                    } else item.push_back(external_declaration());
                    break;
                case K::kw_namespace: item.push_back(namespace_declaration()); break;
                case K::kw_thread_local: {
                    auto association = take(K::kw_thread_local);
                    item.push_back(make(L::statement, {association, variable()})); break;
                }
                default: item.push_back(variable()); break;
                }
            }
            if (!attributes.empty()) {
                auto target = declaration_target(item.back());
                if (!attribute_declaration_target(target))
                    fail({}, "attribute requires a declaration");
                attach_attributes(attributes, target);
            }
            items.push_back(make(L::declaration_entry, item));
        }
        return make(L::declarations, items);
    }
public:
    descent(const TokenBuffer& tokens) : tokens(tokens) {
        result.tree.token_count = tokens.size();
        result.statistics.tokens = tokens.size();
    }
    parse_result run() {
        try {
            auto body = declarations();
            if (peek() != K::end_of_file || (cursor != tokens.size() && cursor + 1 != tokens.size()))
                fail({K::end_of_file});
            result.roots.push_back(make(L::translation_unit, {body}));
        } catch (const parse_abort&) {
            if (!result.failure) result.failure = parse_failure{cursor, {}, half ? 1u : 0u, context, "syntax tree capacity exceeded"};
            result.roots.clear();
        }
        result.statistics.descent_files = 1;
        result.statistics.descent_nodes = result.tree.nodes.size();
        return std::move(result);
    }
};

parse_result parse_source(const TokenBuffer& tokens) {
    return descent(tokens).run();
}

} // namespace frontend
