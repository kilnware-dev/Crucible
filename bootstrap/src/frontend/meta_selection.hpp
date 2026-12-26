#pragma once
#include "frontend/lexer/lexer.hpp"
#include "frontend/preprocessor.hpp"
#include <map>

namespace frontend {
// Bootstrap dependency selection: evaluate file-local, type-only concepts
// against the manifest environment before source registration. Preserve offsets
// for diagnostics and serialized source records.
inline std::string select_meta_dependencies(std::string source, IdentifierTable& identifiers,
                                            const GlobalDefines& environment, LexicalCache* cache = nullptr) {
    using K = Token::Kind;
    if (cache) cache->update(source);
    auto tokens = cache ? cache->copy_tokens(identifiers) : lex(source, identifiers);
    std::map<std::string, bool> concepts;
    auto kind = [&](usize i) { return i < tokens.size() ? tokens[i].kind : K::end_of_file; };
    auto text = [&](usize i) { return source.substr(tokens[i].offset, tokens[i].length); };
    auto mask = [&](usize a, usize b) {
        if (a == b)return;
        auto end = tokens[b - 1].offset + tokens[b - 1].length;
        for (auto p = tokens[a].offset; p<end; ++p)if (source[p] != '\r'&&source[p] != '\n')source[p] = ' ';
    };
    auto fail = []() { throw std::runtime_error("invalid bootstrap meta dependency selection"); };
    for (usize i = 0; i<tokens.size(); ++i) {
        if (kind(i) != K::kw_concept || kind(i + 1) != K::identifier || kind(i + 2) != K::punc_lbrace || kind(i + 3) != K::kw_typename)continue;
        auto name = text(i + 1); usize j = i + 3; bool satisfied = true;
        while (kind(j) == K::kw_typename) {
            ++j; if (kind(j) != K::identifier)fail(); auto type = text(j++);
            while (kind(j) == K::punc_coloncolon) { ++j; if (kind(j) != K::identifier)fail(); type += "::"+text(j++); }
            if (kind(j++) != K::punc_semicolon)fail();
            satisfied = satisfied && environment.contains(type);
        }
        if (kind(j) != K::punc_rbrace)fail();
        if (!concepts.emplace(name, satisfied).second)fail();
        i = j;
    }
    for (usize i = 0; i<tokens.size(); ++i) {
        if (kind(i) != K::kw_meta || kind(i + 1) != K::kw_if)continue;
        usize j = i + 1, start = i; bool selected = false;
        for (;;) {
            bool condition = true;
            if (kind(j) == K::kw_if) {
                ++j; if (kind(j++) != K::punc_lparen)fail();
                bool negate = kind(j) == K::punc_exclamation; if (negate)++j;
                if (kind(j) == K::kw_true || kind(j) == K::kw_false) {
                    condition = (kind(j++) == K::kw_true) != negate;
                } else {
                    if (kind(j) != K::identifier)fail(); auto found = concepts.find(text(j++));
                    if (found == concepts.end())fail(); condition = found->second != negate;
                }
                if (kind(j++) != K::punc_rparen)fail();
            }
            if (kind(j) != K::punc_lbrace)fail();
            auto open = j++; usize depth = 1;
            while (depth && kind(j) != K::end_of_file) { if (kind(j) == K::punc_lbrace)++depth; if (kind(j) == K::punc_rbrace)--depth; ++j; }
            if (depth)fail();
            if (condition && !selected) { mask(start, open + 1); mask(j - 1, j); selected = true; } else mask(start, j);
            if (kind(j) != K::kw_else)break;
            start = j++; if (kind(j) != K::kw_if && kind(j) != K::punc_lbrace)fail();
        }
        i = j - 1;
    }
    return source;
}
}
