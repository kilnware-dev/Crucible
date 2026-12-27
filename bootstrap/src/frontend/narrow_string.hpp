#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <cstdint>

namespace frontend {
enum class StringLiteralEncoding { narrow, wide, unrecognized };

// Keep admission and fallback decisions consistent across semantic lowering,
// template constant evaluation and defensive backend lowering.
inline StringLiteralEncoding string_literal_encoding(std::string_view spelling) {
    if (spelling.starts_with("\"") || spelling.starts_with("u8\"") ||
        spelling.starts_with("R\"") || spelling.starts_with("u8R\"")) return StringLiteralEncoding::narrow;
    if (spelling.starts_with("L\"") || spelling.starts_with("u\"") || spelling.starts_with("U\"") ||
        spelling.starts_with("LR\"") || spelling.starts_with("uR\"") || spelling.starts_with("UR\""))
        return StringLiteralEncoding::wide;
    return StringLiteralEncoding::unrecognized;
}

// Decode the complete narrow literal object (excluding its implicit trailing
// zero). In particular, embedded zero code units are not string terminators
// for template equivalence. Wide encodings are deliberately distinct.
inline std::optional<std::string> decode_narrow_string(std::string_view text) {
    if (string_literal_encoding(text) != StringLiteralEncoding::narrow) return std::nullopt;
    if (text.starts_with("u8")) text.remove_prefix(2);
    if (text.starts_with("R\"")) {
        const auto open = text.find('(', 2);
        if (open == std::string_view::npos) return std::nullopt;
        const auto close = ")" + std::string(text.substr(2, open - 2)) + "\"";
        if (!text.ends_with(close) || text.size() < open + 1 + close.size()) return std::nullopt;
        return std::string(text.substr(open + 1, text.size() - open - 1 - close.size()));
    }
    if (text.starts_with("\"\"\"")) {
        if (text.size() < 6 || !text.ends_with("\"\"\"")) return std::nullopt;
        text.remove_prefix(3); text.remove_suffix(3);
        if (text.starts_with("\\\r\n")) text.remove_prefix(3);
        else if (text.starts_with("\\\r") || text.starts_with("\\\n")) text.remove_prefix(2);
        return std::string(text);
    }
    if (text.size() < 2 || text.front() != '"' || text.back() != '"') return std::nullopt;
    text.remove_prefix(1); text.remove_suffix(1);
    const auto digit = [](char ch) -> unsigned {
        if (ch >= '0' && ch <= '9') return static_cast<unsigned>(ch - '0');
        if (ch >= 'a' && ch <= 'f') return static_cast<unsigned>(ch - 'a' + 10);
        if (ch >= 'A' && ch <= 'F') return static_cast<unsigned>(ch - 'A' + 10);
        return 16;
    };
    std::string result;
    const auto add_unicode = [&](std::uint32_t scalar) {
        if (scalar < 0x80) result.push_back(static_cast<char>(scalar));
        else if (scalar < 0x800) {
            result.push_back(static_cast<char>(0xc0 | (scalar >> 6)));
            result.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
        } else if (scalar < 0x10000) {
            result.push_back(static_cast<char>(0xe0 | (scalar >> 12)));
            result.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
        } else {
            result.push_back(static_cast<char>(0xf0 | (scalar >> 18)));
            result.push_back(static_cast<char>(0x80 | ((scalar >> 12) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
        }
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        char ch = text[i];
        if (ch != '\\') { result.push_back(ch); continue; }
        if (++i == text.size()) return std::nullopt;
        ch = text[i];
        switch (ch) {
        case '\\': case '\'': case '"': case '?': result.push_back(ch); continue;
        case 'a': result.push_back('\a'); continue;
        case 'b': result.push_back('\b'); continue;
        case 'f': result.push_back('\f'); continue;
        case 'n': result.push_back('\n'); continue;
        case 'r': result.push_back('\r'); continue;
        case 't': result.push_back('\t'); continue;
        case 'v': result.push_back('\v'); continue;
        default: break;
        }
        if (ch == 'u' || ch == 'U') {
            const unsigned count = ch == 'u' ? 4 : 8;
            if (text.size() - i - 1 < count) return std::nullopt;
            std::uint32_t scalar = 0;
            for (unsigned j = 0; j < count; ++j) {
                const auto n = digit(text[++i]);
                if (n >= 16) return std::nullopt;
                scalar = scalar * 16 + n;
            }
            if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return std::nullopt;
            add_unicode(scalar); continue;
        }
        if (ch == 'x') {
            unsigned value = 0, count = 0;
            while (i + 1 < text.size() && digit(text[i + 1]) < 16) {
                value = value * 16 + digit(text[++i]); ++count;
                if (value > 255) return std::nullopt;
            }
            if (!count) return std::nullopt;
            result.push_back(static_cast<char>(value)); continue;
        }
        if (ch >= '0' && ch <= '7') {
            unsigned value = digit(ch);
            for (unsigned j = 1; j < 3 && i + 1 < text.size() && digit(text[i + 1]) < 8; ++j)
                value = value * 8 + digit(text[++i]);
            if (value > 255) return std::nullopt;
            result.push_back(static_cast<char>(value)); continue;
        }
        return std::nullopt;
    }
    return result;
}
} // namespace frontend
