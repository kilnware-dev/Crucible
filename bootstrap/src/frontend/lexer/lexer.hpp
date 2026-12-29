#pragma once

#include "frontend/token.hpp"

#include <string_view>
#include <optional>

namespace frontend {
    TokenBuffer lex(std::string_view source, IdentifierTable& interner, std::vector<Token>* comments = nullptr);
    // Validate the resulting spelling against the raw lexer, not splice expansion.
    std::optional<IdentifierTable::Symbol> identifier_token(std::string_view text, IdentifierTable& interner);
    // Raw editor tokens; no preprocessor or parser state is reused.
    class LexicalCache {
    public:
        void update(std::string_view source);
        bool matches(std::string_view source) const { return !previous_tokens.empty()&&source==previous; }
        const std::vector<Token>& tokens() const { return previous_tokens; }
        const std::vector<Token>& comments() const { return previous_comments; }
        usize relexed_tokens() const { return scanned; }
        usize retained_bytes() const {
            return previous.capacity() + identifiers.retained_bytes() +
                (previous_tokens.capacity() + previous_comments.capacity()) * sizeof(Token);
        }
        TokenBuffer copy_tokens(IdentifierTable& destination) const;
    private:
        std::string previous;
        static constexpr usize spelling_block_size = 4096;
        IdentifierTable identifiers{spelling_block_size};
        std::vector<Token> previous_tokens, previous_comments;
        usize scanned{};
    };
} // namespace frontend

