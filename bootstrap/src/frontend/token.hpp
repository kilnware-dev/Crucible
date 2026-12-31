#pragma once

#include "core/identifier_table.hpp"

#include <utility>
#include <vector>

namespace frontend {

    class Token {
      public:
        enum class Kind {
            none,
            illegal,
            identifier,
            number_literal,
            string_literal,
            character_literal,
            end_of_file,

            kw_alignas,      // "alignas"
            kw_countof,
            kw_alignof,      // "alignof"
            kw_abandon,      // "abandon"
            kw_auto,         // "auto"
            kw_bool,         // "bool"
            kw_break,        // "break"
            kw_case,         // "case"
            kw_catch,        // "catch"
            kw_char,         // "char"
            kw_class,        // "class"
            kw_const,        // "const"
            kw_concept,      // "concept"
            kw_continue,     // "continue"
            kw_decltype,     // "decltype"
            kw_default,      // "default"
            kw_discard,      // "discard"
            kw_do,           // "do"
            kw_dynamic,      // "dynamic"
            kw_else,         // "else"
            kw_enum,         // "enum"
            kw_export,       // "export"
            kw_extern,       // "extern"
            kw_f32,          // "f32"
            kw_f64,          // "f64"
            kw_fallthrough,
            kw_false,        // "false"
            kw_float,        // "float"
            kw_fn,           // "fn"
            kw_for,          // "for"
            kw_friend,       // "friend"
            kw_goto,         // "goto"
            kw_i08,          // "i08"
            kw_i16,          // "i16"
            kw_i32,          // "i32"
            kw_i64,          // "i64"
            kw_i128,         // "i128"
            kw_if,           // "if"
            kw_implicit,     // "implicit"
            kw_include,      // "include"
            kw_import,       // "import"
            kw_mut,          // "mut"
            kw_meta,
            kw_module,       // "module"
            kw_namespace,    // "namespace"
            kw_new,          // "new"
            kw_ptrdiff,      // "ptrdiff"
            kw_noexcept,     // "noexcept"
            kw_nullptr,      // "nullptr"
            kw_operator,     // "operator"
            kw_private,      // "private"
            kw_protected,    // "protected"
            kw_public,       // "public"
            kw_return,       // "return"
            kw_raise,        // "raise"
            kw_yield,        // "yield"
            kw_requires,     // "requires"
            kw_ignore,       // "#ignore"
            kw_sizeof,       // "sizeof"
            kw_shared,       // "shared"
            kw_switch,       // "switch"
            kw_template,     // "template"
            kw_this,         // "this"
            kw_thread_local, // "thread_local"
            kw_throw,        // "throw"
            kw_true,         // "true"
            kw_try,          // "try"
            kw_typeid,       // "typeid"
            kw_typename,     // "typename"
            kw_union,        // "union"
            kw_virtual,      // "virtual"
            kw_u08,          // "u08"
            kw_u16,          // "u16"
            kw_u32,          // "u32"
            kw_u64,          // "u64"
            kw_u128,         // "u128"
            kw_usize,        // "usize"
            kw_using,        // "using"
            kw_void,         // "void"
            kw_volatile,     // "volatile"
            kw_var,          // "var"
            kw_wchar,        // "wchar"
            kw_dchar,       // "dchar"
            kw_while,        // "while"
            kw_delete,       // "delete"

            punc_plus,        // "+"
            punc_minus,       // "-"
            punc_star,        // "*"
            punc_slash,       // "/"
            punc_percent,     // "%"
            punc_ampersand,   // "&"
            punc_pipe,        // "|"
            punc_caret,       // "^"
            punc_tilde,       // "~"
            punc_exclamation, // "!"
            punc_lchevron,    // "<"
            punc_rchevron,    // ">"
            punc_equal,       // "="
            punc_dot,         // "."
            punc_dotstar,     // ".*"
            punc_comma,       // ","
            punc_semicolon,   // ";"
            punc_colon,       // ":"
            punc_question,    // "?"
            punc_lbracket,    // "["
            punc_rbracket,    // "]"
            punc_lbrace,      // "{"
            punc_rbrace,      // "}"
            punc_lparen,      // "("
            punc_rparen,      // ")"

            punc_plusplus,                // "++"
            punc_minusminus,              // "--"
            punc_equalequal,              // "=="
            punc_exclamationequal,        // "!="
            punc_lchevron_equal,          // "<="
            punc_rchevron_equal,          // ">="
            punc_ampersandampersand,      // "&&"
            punc_pipepipe,                // "||"
            punc_plusequal,               // "+="
            punc_minusequal,              // "-="
            punc_starequal,               // "*="
            punc_slashequal,              // "/="
            punc_percentequal,            // "%="
            punc_ampersandequal,          // "&="
            punc_pipeequal,               // "|="
            punc_caretequal,              // "^="
            punc_lchevron_lchevron,       // "<<"
            punc_rchevron_rchevron,       // ">>"
            punc_lchevron_lchevron_equal, // "<<="
            punc_rchevron_rchevron_equal, // ">>="
            punc_spaceship,               // "<=>"
            punc_questionquestion,        // "??"
            punc_at,                      // "@"
            punc_dollar,                  // "$"
            punc_arrow,                   // "->"
            punc_arrowstar,               // "->*"
            punc_left_arrow,              // "<-"
            punc_coloncolon,              // "::"
            punc_ellipsis,                // "..."

            // Append new tokens to preserve builtin IDs serialized in CBI files.
            kw_identifier,                // "#identifier"
            kw_initializer_list,          // "initializer_list"
            punc_hash,                    // "#"
            kw_inline,
            kw_length,
            kw_slice,
            kw_literal,
            kw_caller_scope,
            kw_lookup,
            kw_call,
            kw_error,
            kw_exec,                     // "exec"
            kw_abstract,                 // "abstract"
            kw_memory,                   // "#memory"
        };

        using Symbol = IdentifierTable::Symbol;

        static Token make_identifier(Symbol text) { return Token{.text = text, .kind = Kind::identifier}; }

        static Token make_number_literal(Symbol text) { return Token{.text = text, .kind = Kind::number_literal}; }

        static Token make_string_literal(Symbol text) { return Token{.text = text, .kind = Kind::string_literal}; }

        static Token make_character_literal(Symbol text) {
            Token token = Token();
            token.text = text;
            token.kind = Kind::character_literal;
            return token;
        }

        static Token make_keyword(Kind kind) { return Token{.kind = kind}; }

        static Token make_punctuator(Kind kind) { return Token{.kind = kind}; }

        static Token make_illegal(Symbol text) { return Token{.text = text, .kind = Kind::illegal}; }

        static Token make_end_of_file() { return Token{.kind = Kind::end_of_file}; }

        IdentifierTable::Symbol text;
        Kind kind = Kind::none;
        usize offset{};
        usize length{};
    };

    class TokenBuffer {
      public:
        using iterator = std::vector<Token>::iterator;
        using const_iterator = std::vector<Token>::const_iterator;

        // Borrows the compilation's interner; this buffer never owns symbol storage.
        explicit TokenBuffer(IdentifierTable& interner) : interner(interner) {}

        IdentifierTable& identifier_table() noexcept { return interner; }

        const IdentifierTable& identifier_table() const noexcept { return interner; }

        Token::Symbol intern(std::string_view text) const { return interner.intern(text); }

        void push_back(Token token) { tokens.push_back(std::move(token)); }

        iterator begin() noexcept { return tokens.begin(); }
        iterator end() noexcept { return tokens.end(); }
        const_iterator begin() const noexcept { return tokens.begin(); }
        const_iterator end() const noexcept { return tokens.end(); }

        const Token& operator[](usize index) const { return tokens.at(index); }

        TokenBuffer slice(usize begin_index, usize end_index) const {
            if (begin_index > end_index || end_index > tokens.size()) {
                throw std::out_of_range("Invalid token-buffer range");
            }
            TokenBuffer result(interner);
            result.tokens.insert(result.tokens.end(), tokens.begin() + begin_index, tokens.begin() + end_index);
            return result;
        }

        usize size() const noexcept { return tokens.size(); }
        bool empty() const noexcept { return tokens.empty(); }

      private:
        IdentifierTable& interner;
        std::vector<Token> tokens;
    };

} // namespace frontend
