#pragma once

#include "driver/daemon/lsp/server.hpp"
#include "frontend/lexer/lexer.hpp"
#include <map>
#include <cstdint>
#include <span>

namespace driver::daemon::lsp {
// Exact buffer identity for the VS classifier: UTF-8 FNV-1a, decimal string.
inline std::string semantic_fingerprint(std::string_view text) {
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char byte : text) { hash ^= byte; hash *= 1099511628211ull; }
    return std::to_string(hash);
}
inline Json semantic_legend() {
    return { {"tokenTypes", {"keyword", "type", "class", "function", "method", "variable",
                             "parameter", "property", "namespace", "enum", "enumMember", "typeParameter",
                             "string", "number", "comment", "operator", "controlKeyword"}},
             {"tokenModifiers", {"declaration"}} };
}

// The raw lexer is also usable while a user is typing an invalid translation unit.
// Overlay only exact source token spans from the compiler, never guessed symbol names.
inline Json semantic_tokens(std::string_view text, std::span<const core::SemanticHighlight> semantic, const std::optional<Json>& range = {}, frontend::LexicalCache* cache = nullptr) {
    using K = frontend::Token::Kind;
    using S = core::SemanticKind;
    frontend::LexicalCache local;
    if (!cache) cache = &local;
    cache->update(text);
    const auto& tokens = cache->tokens();
    const auto& comments = cache->comments();
    std::map<usize, core::SemanticHighlight> marks;
    for (const auto& token : tokens) {
        std::optional<S> kind;
        if ((token.kind >= K::kw_alignas && token.kind <= K::kw_delete) || token.kind == K::kw_identifier || token.kind == K::kw_initializer_list || token.kind == K::kw_exec || token.kind == K::kw_abstract || token.kind == K::kw_memory) {
            switch (token.kind) {
            case K::kw_void: case K::kw_bool: case K::kw_char: case K::kw_wchar: case K::kw_dchar:
            case K::kw_i08: case K::kw_i16: case K::kw_i32: case K::kw_i64: case K::kw_i128:
            case K::kw_u08: case K::kw_u16: case K::kw_u32: case K::kw_u64: case K::kw_u128:
            case K::kw_f32: case K::kw_f64: case K::kw_usize: case K::kw_ptrdiff:
                kind = S::keyword; break;
            case K::kw_break: case K::kw_case: case K::kw_catch: case K::kw_continue:
            case K::kw_default: case K::kw_do: case K::kw_else: case K::kw_for:
            case K::kw_goto: case K::kw_if: case K::kw_return: case K::kw_raise:
            case K::kw_yield: case K::kw_switch: case K::kw_throw: case K::kw_try:
            case K::kw_while: case K::kw_abandon:
                kind = S::control_keyword; break;
            default: kind = S::keyword; break;
            }
        } else if (token.kind == K::string_literal || token.kind == K::character_literal) kind = S::string;
        else if (token.kind == K::number_literal) kind = S::number;
        else if (token.kind >= K::punc_plus) kind = S::operator_token;
        else if (token.kind == K::identifier) {
            // An unresolved identifier is intentionally unclassified.
            continue;
        }
        if (kind) marks.emplace(token.offset, core::SemanticHighlight{token.offset, token.length, *kind});
    }
    // Explicit declaration introducers remain useful in partially typed files
    // whose translation unit cannot yet be parsed. Never guess arbitrary calls
    // or type references from their spelling.
    for (usize i = 0; i + 1 < tokens.size(); ++i) {
        S kind;
        switch (tokens[i].kind) {
        case K::kw_fn: kind = S::function; break;
        case K::kw_class: case K::kw_union: kind = S::class_name; break;
        case K::kw_enum: kind = S::enum_name; break;
        case K::kw_namespace: kind = S::namespace_name; break;
        default: continue;
        }
        usize name = i + 1;
        if (tokens[name].kind != K::identifier) continue;
        while (name + 2 < tokens.size() && tokens[name + 1].kind == K::punc_coloncolon &&
               tokens[name + 2].kind == K::identifier) {
            const auto& qualifier = tokens[name];
            marks.emplace(qualifier.offset, core::SemanticHighlight{qualifier.offset, qualifier.length, S::namespace_name});
            name += 2;
        }
        const auto& declaration = tokens[name];
        marks.emplace(declaration.offset, core::SemanticHighlight{declaration.offset, declaration.length, kind, true});
    }
    for (const auto& token : comments)
        marks.insert_or_assign(token.offset, core::SemanticHighlight{token.offset, token.length, S::comment});
    auto it = tokens.begin();
    for (const auto& mark : semantic) {
        while (it != tokens.end() && it->offset < mark.offset) ++it;
        if (it != tokens.end() && it->offset == mark.offset && it->length == mark.length && it->kind == K::identifier)
            marks.insert_or_assign(mark.offset, mark);
    }

    Json data = Json::array();
    const auto first = range ? byte_offset(text, range->at("start")) : 0;
    const auto last = range ? byte_offset(text, range->at("end")) : text.size();
    if (last < first) throw std::runtime_error("invalid semantic token range");
    usize line = 0, column = 0, prior_line = 0, prior_column = 0, cursor = 0;
    auto advance = [&](usize end) {
        while (cursor < end) {
            const unsigned char c = text[cursor++];
            if (c == '\n') { ++line; column = 0; }
            else if (c == '\r') {
                if (cursor == text.size() || text[cursor] != '\n') { ++line; column = 0; }
            } else if ((c & 0xc0) != 0x80) column += c >= 0xf0 ? 2 : 1;
        }
    };
    for (const auto& [offset, mark] : marks) {
        if (offset < cursor || offset >= text.size() || mark.length > text.size() - offset) continue;
        const auto token_end = offset + mark.length;
        if (token_end <= first || offset >= last) continue;
        advance(std::max(offset, first));
        const auto end = std::min(token_end, last);
        while (cursor < end) {
            const auto start_column = column;
            auto stop = text.find_first_of("\r\n", cursor);
            if (stop == text.npos || stop > end) stop = end;
            advance(stop);
            if (column > start_column) {
                data.push_back(line - prior_line);
                data.push_back(line == prior_line ? start_column - prior_column : start_column);
                data.push_back(column - start_column);
                data.push_back(static_cast<unsigned>(mark.kind));
                data.push_back(mark.declaration ? 1 : 0);
                prior_line = line; prior_column = start_column;
            }
            if (cursor < end) advance(cursor + 1);
        }
    }
    return { {"data", std::move(data)} };
}
}
