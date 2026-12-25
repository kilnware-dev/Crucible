#include "frontend/lexer/detail.hpp"

#include <string>
#include <string_view>

namespace frontend {

    Token Lexer::lex_number_literal() {
        const usize start = position;
        bool invalid = false;

        auto is_digit_for_base = [](uchar character, unsigned base) {
            if (character >= '0' && character <= '9') {
                return static_cast<unsigned>(character - '0') < base;
            }
            if (character >= 'a' && character <= 'f') {
                return base > 10 && static_cast<unsigned>(character - 'a') + 10 < base;
            }
            if (character >= 'A' && character <= 'F') {
                return base > 10 && static_cast<unsigned>(character - 'A') + 10 < base;
            }
            return false;
        };

        auto consume_digits = [&](unsigned base) {
            bool consumed = false;
            while (!is_at_end() && is_digit_for_base(static_cast<uchar>(peek()), base)) {
                advance();
                consumed = true;
                if (!is_at_end() && peek() == '\'') {
                    if (position + 1 < source.size() && is_digit_for_base(static_cast<uchar>(source[position + 1]), base)) {
                        advance();
                        advance();
                    } else {
                        advance();
                        invalid = true;
                        break;
                    }
                }
            }
            return consumed;
        };

        auto consume_exponent = [&](char lower, char upper) {
            if (is_at_end() || (peek() != lower && peek() != upper)) {
                return false;
            }
            advance();
            if (!is_at_end() && (peek() == '+' || peek() == '-')) {
                advance();
            }
            if (!consume_digits(10)) {
                invalid = true;
            }
            return true;
        };

        bool is_floating = false;

        if (peek() == '.' && position + 1 < source.size() && is_ascii_digit(static_cast<uchar>(source[position + 1]))) {
            is_floating = true;
            advance();
            consume_digits(10);
            consume_exponent('e', 'E');
        } else if (peek() == '0' && position + 1 < source.size() && (source[position + 1] == 'x' || source[position + 1] == 'X')) {
            advance();
            advance();
            const bool before_point = consume_digits(16);
            bool has_point = false;
            bool after_point = false;
            if (!is_at_end() && peek() == '.') {
                has_point = true;
                advance();
                after_point = consume_digits(16);
            }
            if (!before_point && !after_point) {
                invalid = true;
            }
            if (consume_exponent('p', 'P')) {
                is_floating = true;
            } else if (has_point) {
                invalid = true;
            }
        } else if (peek() == '0' && position + 1 < source.size() && (source[position + 1] == 'b' || source[position + 1] == 'B')) {
            advance();
            advance();
            if (!consume_digits(2)) {
                invalid = true;
            }
            if (!is_at_end() && is_ascii_digit(static_cast<uchar>(peek()))) {
                invalid = true;
                advance();
            }
        } else if (peek() == '0' && position + 1 < source.size() && source[position + 1] == 'o') {
            advance(); advance();
            if (!consume_digits(8)) invalid = true;
            while (!is_at_end() && is_ascii_digit(static_cast<uchar>(peek()))) {
                invalid = true; advance();
            }
        } else {
            consume_digits(10);
            if (!is_at_end() && peek() == '.') {
                is_floating = true;
                advance();
                consume_digits(10);
            }
            if (consume_exponent('e', 'E')) is_floating = true;
        }

        const std::string_view spelling = source.substr(start, position - start);
        const IdentifierTable::Symbol symbol = interner.intern(spelling);
        if (invalid) {
            return Token::make_illegal(symbol);
        }
        return Token::make_number_literal(symbol);
    }

    Token Lexer::lex_string_literal() {
        const usize start = position;
        const std::string_view rest = source.substr(position);
        bool raw = false;
        usize raw_prefix_length = 0;
        if (rest.starts_with("u8R\"")) {
            raw = true;
            raw_prefix_length = 4;
        } else if (rest.starts_with("uR\"") || rest.starts_with("UR\"") || rest.starts_with("LR\"")) {
            raw = true;
            raw_prefix_length = 3;
        } else if (rest.starts_with("R\"")) {
            raw = true;
            raw_prefix_length = 2;
        }

        if (raw) {
            position += raw_prefix_length;
            const usize delimiter_start = position;
            bool invalid = false;
            while (!is_at_end() && peek() != '(') {
                const uchar character = static_cast<uchar>(peek());
                if (character <= 0x20 || character == 0x7f || character == '(' || character == ')' || character == '\\' ||
                    position - delimiter_start == 16) {
                    invalid = true;
                }
                advance();
            }
            if (is_at_end()) {
                invalid = true;
            } else {
                const std::string delimiter = std::string(source.substr(delimiter_start, position - delimiter_start));
                advance();
                const std::string closing = std::string(")") + delimiter + "\"";
                const usize closing_position = source.find(closing, position);
                if (closing_position == std::string_view::npos) {
                    position = source.size();
                    invalid = true;
                } else {
                    position = closing_position + closing.size();
                }
            }
            const IdentifierTable::Symbol symbol = interner.intern(source.substr(start, position - start));
            if (invalid) {
                return Token::make_illegal(symbol);
            }
            return Token::make_string_literal(symbol);
        }

        if (rest.starts_with("\"\"\"")) {
            position += 3;
            if (!is_at_end() && peek() == '\\' && position + 1 < source.size() && (source[position + 1] == '\n' || source[position + 1] == '\r')) {
                advance();
                const char first_line_terminator = advance();
                if (first_line_terminator == '\r' && !is_at_end() && peek() == '\n') {
                    advance();
                }
            }
            const usize closing_position = source.find("\"\"\"", position);
            if (closing_position == std::string_view::npos) {
                position = source.size();
                return Token::make_illegal(interner.intern(source.substr(start, position - start)));
            }
            position = closing_position + 3;
            return Token::make_string_literal(interner.intern(source.substr(start, position - start)));
        }

        usize prefix_length = 0;
        if (rest.starts_with("u8\"")) {
            prefix_length = 2;
        } else if (rest.starts_with("u\"") || rest.starts_with("U\"") || rest.starts_with("L\"")) {
            prefix_length = 1;
        }
        position += prefix_length + 1;
        bool invalid = false;
        bool terminated = false;
        while (!is_at_end()) {
            if (peek() == '\\') {
                if (!consume_escape_sequence()) {
                    invalid = true;
                }
                continue;
            }
            const char character = advance();
            if (character == '"') {
                terminated = true;
                break;
            }
            if (character == '\n' || character == '\r') {
                invalid = true;
            }
        }

        const IdentifierTable::Symbol symbol = interner.intern(source.substr(start, position - start));
        if (invalid || !terminated) {
            return Token::make_illegal(symbol);
        }
        return Token::make_string_literal(symbol);
    }

    Token Lexer::lex_character_literal() {
        const usize start = position;
        const std::string_view rest = source.substr(position);
        usize prefix_length = 0;
        if (rest.starts_with("u8'")) {
            prefix_length = 2;
        } else if (rest.starts_with("u'") || rest.starts_with("U'") || rest.starts_with("L'")) {
            prefix_length = 1;
        }
        position += prefix_length + 1;
        usize character_count = 0;
        bool invalid = false;
        bool terminated = false;
        while (!is_at_end()) {
            if (peek() == '\\') {
                if (!consume_escape_sequence()) {
                    invalid = true;
                }
                ++character_count;
                continue;
            }
            const char character = advance();
            if (character == '\'') {
                terminated = true;
                break;
            }
            if (character == '\n' || character == '\r') {
                invalid = true;
                break;
            }
            ++character_count;
        }

        const IdentifierTable::Symbol symbol = interner.intern(source.substr(start, position - start));
        if (invalid || !terminated || character_count != 1) {
            return Token::make_illegal(symbol);
        }
        return Token::make_character_literal(symbol);
    }

    bool Lexer::consume_escape_sequence() {
        if (is_at_end() || advance() != '\\' || is_at_end()) {
            return false;
        }

        const char escaped = advance();
        if (escaped == '\'' || escaped == '"' || escaped == '?' || escaped == '\\' || escaped == 'a' || escaped == 'b' || escaped == 'f' ||
            escaped == 'n' || escaped == 'r' || escaped == 't' || escaped == 'v') {
            return true;
        }

        if (escaped >= '0' && escaped <= '7') {
            for (usize digit_count = 1; digit_count < 3 && !is_at_end() && peek() >= '0' && peek() <= '7'; ++digit_count) {
                advance();
            }
            return true;
        }

        if (escaped == 'x') {
            if (is_at_end() ||
                (!is_ascii_digit(static_cast<uchar>(peek())) && !(peek() >= 'a' && peek() <= 'f') && !(peek() >= 'A' && peek() <= 'F'))) {
                return false;
            }
            while (!is_at_end()) {
                const uchar character = static_cast<uchar>(peek());
                if (!is_ascii_digit(character) && !(character >= 'a' && character <= 'f') && !(character >= 'A' && character <= 'F')) {
                    break;
                }
                advance();
            }
            return true;
        }

        usize required_digits = 0;
        if (escaped == 'u') {
            required_digits = 4;
        } else if (escaped == 'U') {
            required_digits = 8;
        } else {
            return false;
        }

        u32 code_point = 0;
        for (usize index = 0; index < required_digits; ++index) {
            if (is_at_end()) {
                return false;
            }
            const uchar character = static_cast<uchar>(advance());
            u32 digit = 0;
            if (character >= '0' && character <= '9') {
                digit = static_cast<u32>(character - '0');
            } else if (character >= 'a' && character <= 'f') {
                digit = static_cast<u32>(character - 'a') + 10;
            } else if (character >= 'A' && character <= 'F') {
                digit = static_cast<u32>(character - 'A') + 10;
            } else {
                return false;
            }
            code_point = code_point * 16 + digit;
        }

        return code_point <= 0x10ffff && !(code_point >= 0xd800 && code_point <= 0xdfff);
    }

} // namespace frontend
