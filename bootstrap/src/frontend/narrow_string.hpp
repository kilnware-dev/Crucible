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

namespace literal_detail {
inline unsigned hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return static_cast<unsigned>(ch - '0');
    if (ch >= 'a' && ch <= 'f') return static_cast<unsigned>(ch - 'a' + 10);
    if (ch >= 'A' && ch <= 'F') return static_cast<unsigned>(ch - 'A' + 10);
    return 16;
}
inline bool unicode_scalar(std::uint32_t scalar) {
    return scalar <= 0x10ffff && !(scalar >= 0xd800 && scalar <= 0xdfff);
}
inline void append_utf8(std::string& result, std::uint32_t scalar) {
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
}

// Parse one normalized quoted/raw/multiline literal. Keep Unicode scalar
// escapes distinct from numeric code-unit escapes: a narrow literal emits
// bytes, a Windows-family wide literal emits exact UTF-16 code units.
// append_text receives contiguous source bytes, including raw literal text.
template<typename Text,typename Scalar,typename Unit>
inline bool decode_body(std::string_view text,unsigned max_unit,Text append_text,Scalar append_scalar,Unit append_unit) {
    if (text.starts_with("R\"")) {
        const auto open = text.find('(', 2);
        if (open == std::string_view::npos) return false;
        const auto close = ")" + std::string(text.substr(2, open - 2)) + "\"";
        if (!text.ends_with(close) || text.size() < open + 1 + close.size()) return false;
        return append_text(text.substr(open + 1, text.size() - open - 1 - close.size()));
    }
    if (text.starts_with("\"\"\"")) {
        if (text.size() < 6 || !text.ends_with("\"\"\"")) return false;
        text.remove_prefix(3); text.remove_suffix(3);
        if (text.starts_with("\\\r\n")) text.remove_prefix(3);
        else if (text.starts_with("\\\r") || text.starts_with("\\\n")) text.remove_prefix(2);
        return append_text(text);
    }
    if (text.size() < 2 || text.front() != '"' || text.back() != '"') return false;
    text.remove_prefix(1); text.remove_suffix(1);
    for (std::size_t i = 0; i < text.size(); ++i) {
        char ch = text[i];
        if (ch != '\\') {
            const auto next=text.find('\\',i);
            const auto end=next==std::string_view::npos?text.size():next;
            if (!append_text(text.substr(i,end-i))) return false;
            i=end-1;
            continue;
        }
        if (++i == text.size()) return false;
        ch = text[i];
        switch (ch) {
        case '\\': case '\'': case '"': case '?': append_unit(static_cast<unsigned char>(ch)); continue;
        case 'a': append_unit('\a'); continue;
        case 'b': append_unit('\b'); continue;
        case 'f': append_unit('\f'); continue;
        case 'n': append_unit('\n'); continue;
        case 'r': append_unit('\r'); continue;
        case 't': append_unit('\t'); continue;
        case 'v': append_unit('\v'); continue;
        default: break;
        }
        if (ch == 'u' || ch == 'U') {
            const unsigned count = ch == 'u' ? 4 : 8;
            if (text.size() - i - 1 < count) return false;
            std::uint32_t scalar = 0;
            for (unsigned j = 0; j < count; ++j) {
                const auto n = hex_digit(text[++i]);
                if (n >= 16) return false;
                scalar = scalar * 16 + n;
            }
            if (!unicode_scalar(scalar)) return false;
            append_scalar(scalar); continue;
        }
        if (ch == 'x') {
            unsigned value = 0, count = 0;
            while (i + 1 < text.size() && hex_digit(text[i + 1]) < 16) {
                const auto digit=hex_digit(text[++i]);
                if (value > (max_unit-digit)/16) return false;
                value=value*16+digit;++count;
            }
            if (!count) return false;
            append_unit(value); continue;
        }
        if (ch >= '0' && ch <= '7') {
            unsigned value = hex_digit(ch);
            for (unsigned j = 1; j < 3 && i + 1 < text.size() && hex_digit(text[i + 1]) < 8; ++j)
                value = value * 8 + hex_digit(text[++i]);
            if (value > max_unit) return false;
            append_unit(value); continue;
        }
        return false;
    }
    return true;
}
} // namespace literal_detail

// Decode the complete narrow literal object (excluding its implicit trailing
// zero). In particular, embedded zero code units are not string terminators
// for template equivalence. Wide encodings are deliberately distinct.
inline std::optional<std::string> decode_narrow_string(std::string_view text) {
    if (string_literal_encoding(text) != StringLiteralEncoding::narrow) return std::nullopt;
    if (text.starts_with("u8")) text.remove_prefix(2);
    std::string result;
    const bool valid=literal_detail::decode_body(text,255,
        [&](std::string_view bytes){result.append(bytes);return true;},
        [&](std::uint32_t scalar){literal_detail::append_utf8(result,scalar);},
        [&](unsigned unit){result.push_back(static_cast<char>(unit));});
    if (!valid) return std::nullopt;
    return result;
}

} // namespace frontend
