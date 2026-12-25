#pragma once

#include "frontend/lexer/lexer.hpp"

namespace frontend {

    class Lexer {
      public:
        explicit Lexer(std::string_view source, IdentifierTable& interner, std::vector<Token>* comments, usize start = 0) : source(source), position(start), interner(interner), comments(comments) {}
        Token next_token();

      private:
        std::string_view source;
        usize position;
        IdentifierTable& interner;
        std::vector<Token>* comments;
        void comment(usize start) {
            if (comments) comments->push_back(Token{.offset = start, .length = position - start});
        }
        char peek() const;
        char advance();
        bool is_at_end() const;
        void skip_whitespace();

        Token lex_identifier_or_keyword();
        Token lex_number_literal();
        Token lex_string_literal();
        Token lex_character_literal();
        Token lex_punctuator();

        static bool can_start_identifier(uchar c);
        static bool can_start_number(uchar c);
        static bool can_start_punctuator(uchar c);
        static bool is_ascii_alpha(uchar c);
        static bool is_ascii_digit(uchar c);
        static bool is_ascii_alphanumeric(uchar c);
        bool consume_escape_sequence();
        bool starts_string_literal() const;
        bool starts_character_literal() const;
    };

} // namespace frontend
