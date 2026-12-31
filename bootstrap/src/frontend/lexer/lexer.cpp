#include "core/trie.hpp"
#include "frontend/lexer/detail.hpp"
#include "frontend/narrow_string.hpp"
#include <algorithm>
#include <iterator>

#include <string>
#include <string_view>
#include <unordered_map>

namespace frontend {

    const std::unordered_map<std::string_view, Token::Kind> keyword_lookup = {
        {"abandon", Token::Kind::kw_abandon},
        {"abstract", Token::Kind::kw_abstract},
        {"#memory", Token::Kind::kw_memory},
        {"alignas", Token::Kind::kw_alignas},
        {"#countof", Token::Kind::kw_countof},
        {"#alignof", Token::Kind::kw_alignof},
        {"auto", Token::Kind::kw_auto},
        {"bool", Token::Kind::kw_bool},
        {"break", Token::Kind::kw_break},
        {"case", Token::Kind::kw_case},
        {"catch", Token::Kind::kw_catch},
        {"char", Token::Kind::kw_char},
        {"class", Token::Kind::kw_class},
        {"const", Token::Kind::kw_const},
        {"concept", Token::Kind::kw_concept},
        {"continue", Token::Kind::kw_continue},
        {"decltype", Token::Kind::kw_decltype},
        {"default", Token::Kind::kw_default},
        {"delete", Token::Kind::kw_delete},
        {"discard", Token::Kind::kw_discard},
        {"do", Token::Kind::kw_do},
        {"dynamic", Token::Kind::kw_dynamic},
        {"else", Token::Kind::kw_else},
        {"enum", Token::Kind::kw_enum},
        {"export", Token::Kind::kw_export},
        {"extern", Token::Kind::kw_extern},
        {"f32", Token::Kind::kw_f32},
        {"f64", Token::Kind::kw_f64},
        {"false", Token::Kind::kw_false},
        {"fallthrough", Token::Kind::kw_fallthrough},
        {"float", Token::Kind::kw_float},
        {"fn", Token::Kind::kw_fn},
        {"for", Token::Kind::kw_for},
        {"friend", Token::Kind::kw_friend},
        {"goto", Token::Kind::kw_goto},
        {"i08", Token::Kind::kw_i08},
        {"i16", Token::Kind::kw_i16},
        {"i32", Token::Kind::kw_i32},
        {"i64", Token::Kind::kw_i64},
        {"i128", Token::Kind::kw_i128},
        {"if", Token::Kind::kw_if},
        {"implicit", Token::Kind::kw_implicit},
        {"initializer_list", Token::Kind::kw_initializer_list},
        {"include", Token::Kind::kw_include},
        {"import", Token::Kind::kw_import},
        {"mut", Token::Kind::kw_mut},
        {"meta", Token::Kind::kw_meta},
        {"exec", Token::Kind::kw_exec},
        {"module", Token::Kind::kw_module},
        {"namespace", Token::Kind::kw_namespace},
        {"new", Token::Kind::kw_new},
        {"noexcept", Token::Kind::kw_noexcept},
        {"nullptr", Token::Kind::kw_nullptr},
        {"operator", Token::Kind::kw_operator},
        {"private", Token::Kind::kw_private},
        {"protected", Token::Kind::kw_protected},
        {"public", Token::Kind::kw_public},
        {"ptrdiff", Token::Kind::kw_ptrdiff},
        {"requires", Token::Kind::kw_requires},
        {"return", Token::Kind::kw_return},
        {"raise", Token::Kind::kw_raise},
        {"yield", Token::Kind::kw_yield},
        {"#sizeof", Token::Kind::kw_sizeof},
        {"#identifier", Token::Kind::kw_identifier},
        {"inline", Token::Kind::kw_inline},
        {"#length", Token::Kind::kw_length},
        {"#slice", Token::Kind::kw_slice},
        {"#literal", Token::Kind::kw_literal},
        {"#caller_scope", Token::Kind::kw_caller_scope},
        {"#lookup", Token::Kind::kw_lookup},
        {"#call", Token::Kind::kw_call},
        {"#error", Token::Kind::kw_error},
        {"#ignore", Token::Kind::kw_ignore},
        {"shared", Token::Kind::kw_shared},
        {"switch", Token::Kind::kw_switch},
        {"template", Token::Kind::kw_template},
        {"this", Token::Kind::kw_this},
        {"thread_local", Token::Kind::kw_thread_local},
        {"throw", Token::Kind::kw_throw},
        {"true", Token::Kind::kw_true},
        {"try", Token::Kind::kw_try},
        {"typeid", Token::Kind::kw_typeid},
        {"typename", Token::Kind::kw_typename},
        {"u08", Token::Kind::kw_u08},
        {"u16", Token::Kind::kw_u16},
        {"u32", Token::Kind::kw_u32},
        {"u64", Token::Kind::kw_u64},
        {"u128", Token::Kind::kw_u128},
        {"usize", Token::Kind::kw_usize},
        {"union", Token::Kind::kw_union},
        {"virtual", Token::Kind::kw_virtual},
        {"using", Token::Kind::kw_using},
        {"void", Token::Kind::kw_void},
        {"volatile", Token::Kind::kw_volatile},
        {"var", Token::Kind::kw_var},
        {"wchar", Token::Kind::kw_wchar},
        {"dchar", Token::Kind::kw_dchar},
        {"while", Token::Kind::kw_while},
    };

    constexpr Trie<Token::Kind> punctuator_lookup = {
        {"++", Token::Kind::punc_plusplus},
        {"--", Token::Kind::punc_minusminus},
        {"==", Token::Kind::punc_equalequal},
        {"!=", Token::Kind::punc_exclamationequal},
        {"<=", Token::Kind::punc_lchevron_equal},
        {">=", Token::Kind::punc_rchevron_equal},
        {"&&", Token::Kind::punc_ampersandampersand},
        {"||", Token::Kind::punc_pipepipe},
        {"+=", Token::Kind::punc_plusequal},
        {"-=", Token::Kind::punc_minusequal},
        {"*=", Token::Kind::punc_starequal},
        {"/=", Token::Kind::punc_slashequal},
        {"%=", Token::Kind::punc_percentequal},
        {"&=", Token::Kind::punc_ampersandequal},
        {"|=", Token::Kind::punc_pipeequal},
        {"^=", Token::Kind::punc_caretequal},
        {"<<", Token::Kind::punc_lchevron_lchevron},
        {">>", Token::Kind::punc_rchevron_rchevron},
        {"<<=", Token::Kind::punc_lchevron_lchevron_equal},
        {">>=", Token::Kind::punc_rchevron_rchevron_equal},
        {"<=>", Token::Kind::punc_spaceship},
        {"??", Token::Kind::punc_questionquestion},
        {".*", Token::Kind::punc_dotstar},
        {"@", Token::Kind::punc_at},
        {"$", Token::Kind::punc_dollar},
        {"->", Token::Kind::punc_arrow},
        {"->*", Token::Kind::punc_arrowstar},
        {"<-", Token::Kind::punc_left_arrow},
        {"::", Token::Kind::punc_coloncolon},
        {"...", Token::Kind::punc_ellipsis},
        {"#", Token::Kind::punc_hash},
        {"+", Token::Kind::punc_plus},
        {"-", Token::Kind::punc_minus},
        {"*", Token::Kind::punc_star},
        {"/", Token::Kind::punc_slash},
        {"%", Token::Kind::punc_percent},
        {"&", Token::Kind::punc_ampersand},
        {"|", Token::Kind::punc_pipe},
        {"^", Token::Kind::punc_caret},
        {"~", Token::Kind::punc_tilde},
        {"!", Token::Kind::punc_exclamation},
        {"<", Token::Kind::punc_lchevron},
        {">", Token::Kind::punc_rchevron},
        {"=", Token::Kind::punc_equal},
        {".", Token::Kind::punc_dot},
        {",", Token::Kind::punc_comma},
        {";", Token::Kind::punc_semicolon},
        {":", Token::Kind::punc_colon},
        {"?", Token::Kind::punc_question},
        {"[", Token::Kind::punc_lbracket},
        {"]", Token::Kind::punc_rbracket},
        {"{", Token::Kind::punc_lbrace},
        {"}", Token::Kind::punc_rbrace},
        {"(", Token::Kind::punc_lparen},
        {")", Token::Kind::punc_rparen},
    };


    char Lexer::peek() const { return is_at_end() ? '\0' : source[position]; }

    char Lexer::advance() {
        if (is_at_end()) {
            return '\0';
        }
        return source[position++];
    }

    bool Lexer::is_at_end() const { return position >= source.size(); }

    void Lexer::skip_whitespace() {
        while (!is_at_end()) {
            const uchar character = static_cast<uchar>(peek());
            if (character != ' ' && character != '\t' && character != '\n' && character != '\r' && character != '\v' && character != '\f') {
                return;
            }
            advance();
        }
    }

    Token Lexer::lex_identifier_or_keyword() {
        const usize start = position;
        advance();
        while (!is_at_end()) {
            const uchar character = static_cast<uchar>(peek());
            if (!is_ascii_alphanumeric(character) && character != '_') {
                break;
            }
            advance();
        }

        const std::string_view spelling = source.substr(start, position - start);
        const std::unordered_map<std::string_view, Token::Kind>::const_iterator keyword = keyword_lookup.find(spelling);
        return keyword == keyword_lookup.end() ? Token::make_identifier(interner.intern(spelling))
                                               : Token::make_keyword(keyword->second);
    }

    Token Lexer::lex_punctuator() {
        const Trie<Token::Kind>::Match match = punctuator_lookup.lookup_longest(source.substr(position));
        if (!match.matched) {
            const uchar illegal_character = static_cast<uchar>(advance());
            const char character_text = static_cast<char>(illegal_character);
            return Token::make_illegal(interner.intern(std::string_view(&character_text, 1)));
        }

        position += match.length;
        return Token::make_punctuator(match.value);
    }

    bool Lexer::is_ascii_alpha(uchar c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

    bool Lexer::is_ascii_digit(uchar c) { return c >= '0' && c <= '9'; }

    bool Lexer::is_ascii_alphanumeric(uchar c) { return is_ascii_alpha(c) || is_ascii_digit(c); }

    bool Lexer::can_start_identifier(uchar c) { return is_ascii_alpha(c) || c == '_'; }

    bool Lexer::can_start_number(uchar c) { return is_ascii_digit(c); }

    bool Lexer::can_start_punctuator(uchar c) { return punctuator_lookup.starts_with(c); }

    bool Lexer::starts_string_literal() const {
        const std::string_view rest = source.substr(position);
        return rest.starts_with("\"") || rest.starts_with("u8\"") || rest.starts_with("u\"") || rest.starts_with("U\"") || rest.starts_with("L\"") ||
               rest.starts_with("R\"") || rest.starts_with("u8R\"") || rest.starts_with("uR\"") || rest.starts_with("UR\"") ||
               rest.starts_with("LR\"");
    }

    bool Lexer::starts_character_literal() const {
        const std::string_view rest = source.substr(position);
        return rest.starts_with("'") || rest.starts_with("u8'") || rest.starts_with("u'") || rest.starts_with("U'") || rest.starts_with("L'");
    }

    Token Lexer::next_token() {
        while (true) {
            skip_whitespace();
            if (is_at_end()) {
                break;
            }
            if (source.substr(position).starts_with("//")) {
                const auto start = position;
                while (!is_at_end() && peek() != '\n' && peek() != '\r') {
                    advance();
                }
                comment(start);
                continue;
            }
            if (source.substr(position).starts_with("/*")) {
                const usize comment_start = position;
                const usize closing_position = source.find("*/", position + 2);
                if (closing_position == std::string_view::npos) {
                    position = source.size();
                    comment(comment_start);
                    Token token = Token::make_illegal(interner.intern(source.substr(comment_start)));
                    token.offset = comment_start;
                    token.length = position - comment_start;
                    return token;
                }
                position = closing_position + 2;
                comment(comment_start);
                continue;
            }
            break;
        }
        const usize start = position;
        if (is_at_end()) {
            Token token = Token::make_end_of_file();
            token.offset = start;
            return token;
        }
        const uchar current = static_cast<uchar>(peek());

        Token token = Token::make_end_of_file();
        if (starts_string_literal()) {
            token = lex_string_literal();
        } else if (starts_character_literal()) {
            token = lex_character_literal();
        } else if (can_start_number(current) ||
                   (current == '.' && position + 1 < source.size() && is_ascii_digit(static_cast<uchar>(source[position + 1])))) {
            token = lex_number_literal();
        } else if (current == '#' && position + 1 < source.size() &&
                   can_start_identifier(static_cast<uchar>(source[position + 1]))) {
            token = lex_identifier_or_keyword();
            if (token.kind != Token::Kind::kw_sizeof && token.kind != Token::Kind::kw_alignof && token.kind != Token::Kind::kw_countof &&
                token.kind != Token::Kind::kw_ignore && token.kind != Token::Kind::kw_identifier &&
                token.kind != Token::Kind::kw_memory &&
                !(token.kind >= Token::Kind::kw_length && token.kind <= Token::Kind::kw_error))
                token = Token::make_illegal(interner.intern(source.substr(start, position - start)));
        } else if (can_start_identifier(current)) {
            token = lex_identifier_or_keyword();
        } else if (can_start_punctuator(current)) {
            token = lex_punctuator();
        } else {
            const uchar illegal_character = static_cast<uchar>(advance());
            const char character_text = static_cast<char>(illegal_character);
            token = Token::make_illegal(interner.intern(std::string_view(&character_text, 1)));
        }

        token.offset = start;
        token.length = position - start;
        return token;
    }

    std::optional<IdentifierTable::Symbol> identifier_token(std::string_view text, IdentifierTable& interner) {
        Lexer lexer(text, interner, nullptr);
        auto token = lexer.next_token();
        if (token.kind != Token::Kind::identifier || token.offset != 0 || token.length != text.size() ||
            lexer.next_token().kind != Token::Kind::end_of_file) return std::nullopt;
        return token.text;
    }

    // Literal splices are context independent. Expand them before source
    // registration/parsing, keeping the complete source range on the resulting
    // identifier. Dependent expressions remain explicit parser nodes.
    static TokenBuffer expand_literal_identifiers(const TokenBuffer& raw, IdentifierTable& interner) {
        TokenBuffer result(interner);
        using K = Token::Kind;
        for (usize i = 0; i < raw.size(); ++i) {
            if (i + 3 < raw.size() && raw[i].kind == K::kw_identifier &&
                raw[i + 1].kind == K::punc_lparen && raw[i + 2].kind == K::string_literal &&
                raw[i + 3].kind == K::punc_rparen) {
                const auto decoded = decode_narrow_string(interner.find(raw[i + 2].text));
                const auto name = decoded ? identifier_token(*decoded, interner) : std::nullopt;
                // Invalid literal splices stay unexpanded, so supported
                // semantic positions can issue a precise diagnostic.
                if (name) {
                    auto token = Token::make_identifier(*name);
                    token.offset = raw[i].offset;
                    token.length = raw[i + 3].offset + raw[i + 3].length - token.offset;
                    result.push_back(token);
                    i += 3;
                    continue;
                }
            }
            result.push_back(raw[i]);
        }
        return result;
    }

    TokenBuffer lex(std::string_view source, IdentifierTable& interner, std::vector<Token>* comments) {
        TokenBuffer tokens(interner);
        Lexer lexer(source, tokens.identifier_table(), comments);

        bool has_splice = false;
        while (true) {
            Token token = lexer.next_token();
            has_splice |= token.kind == Token::Kind::kw_identifier;
            const bool reached_end = token.kind == Token::Kind::end_of_file;
            tokens.push_back(std::move(token));
            if (reached_end) {
                if (has_splice) return expand_literal_identifiers(tokens, interner);
                return tokens;
            }
        }
    }
    TokenBuffer LexicalCache::copy_tokens(IdentifierTable& destination) const {
        TokenBuffer result(destination);
        bool has_splice = false;
        for (auto token : previous_tokens) {
            has_splice |= token.kind == Token::Kind::kw_identifier;
            if (token.text) token.text = destination.intern(identifiers.find(token.text));
            result.push_back(token);
        }
        if (has_splice) return expand_literal_identifiers(result, destination);
        return result;
    }

    void LexicalCache::update(std::string_view source) {
        scanned = 0;
        if (!previous_tokens.empty() && source == previous) return;
        usize prefix = 0, suffix = 0;
        while (prefix < source.size() && prefix < previous.size() && source[prefix] == previous[prefix]) ++prefix;
        while (suffix < source.size() - prefix && suffix < previous.size() - prefix &&
               source[source.size() - 1 - suffix] == previous[previous.size() - 1 - suffix]) ++suffix;

        // Restart before the affected token/comment and one contiguous lexical
        // run. This accounts for token fusion (including raw literal prefixes).
        usize restart = 0;
        std::vector<Token> boundaries;
        boundaries.reserve(previous_tokens.size() + previous_comments.size());
        std::merge(previous_tokens.begin(), previous_tokens.end(), previous_comments.begin(), previous_comments.end(),
            std::back_inserter(boundaries), [](const Token& a, const Token& b) { return a.offset < b.offset; });
        auto at = std::lower_bound(boundaries.begin(), boundaries.end(), prefix,
            [](const Token& t, usize pos) { return t.offset < pos; });
        if (at != boundaries.begin()) {
            --at;
            restart = at->offset;
            while (at != boundaries.begin()) {
                auto before = std::prev(at);
                if (before->offset + before->length < restart) break;
                at = before; restart = at->offset;
            }
        }
        // Avoid retaining unbounded spellings across an editing session.
        if (identifiers.storage_bytes() > 32 * 1024 * 1024) {
            identifiers = IdentifierTable {spelling_block_size};
            previous_tokens.clear(); previous_comments.clear();
            restart = 0; suffix = 0;
        }
        std::vector<Token> next, comments;
        for (auto t : previous_tokens) if (t.offset < restart && t.offset + t.length <= restart) next.push_back(t);
        for (auto t : previous_comments) if (t.offset < restart && t.offset + t.length <= restart) comments.push_back(t);
        Lexer lexer(source, identifiers, &comments, restart);
        const usize old_suffix = previous.size() - suffix, new_suffix = source.size() - suffix;
        while (true) {
            auto token = lexer.next_token();
            ++scanned;
            next.push_back(token);
            if (token.kind == Token::Kind::end_of_file) break;
            if (suffix && token.offset >= new_suffix) {
                const usize old_offset = old_suffix + (token.offset - new_suffix);
                auto old = std::lower_bound(previous_tokens.begin(), previous_tokens.end(), old_offset,
                    [](const Token& t, usize pos) { return t.offset < pos; });
                if (old != previous_tokens.end() && old->offset == old_offset && old->kind == token.kind &&
                    old->length == token.length && old->text == token.text) {
                    for (auto it = std::next(old); it != previous_tokens.end(); ++it) {
                        auto reused = *it; reused.offset = new_suffix + (reused.offset - old_suffix);
                        next.push_back(reused);
                    }
                    for (auto reused : previous_comments) if (reused.offset >= old->offset + old->length) {
                        reused.offset = new_suffix + (reused.offset - old_suffix); comments.push_back(reused);
                    }
                    break;
                }
            }
        }
        previous.assign(source);
        previous_tokens = std::move(next); previous_comments = std::move(comments);
    }
} // namespace frontend

