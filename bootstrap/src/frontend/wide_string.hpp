#pragma once

#include "frontend/narrow_string.hpp"
#include <vector>

namespace frontend {
inline bool utf16_string_literal(std::string_view spelling) {
    return spelling.starts_with("L\"") || spelling.starts_with("LR\"");
}

// Non-L recognized prefixes retain the existing UTF-8 byte representation,
// but use the same validated escape grammar instead of dropping backslashes.
inline std::optional<std::string> decode_wide_string_bytes(std::string_view spelling) {
    if (string_literal_encoding(spelling)!=StringLiteralEncoding::wide) return std::nullopt;
    spelling.remove_prefix(1);
    return decode_narrow_string(spelling);
}

// The runtime wchar ABI is a 16-bit code unit. Decode exactly those units,
// not an intermediate byte string that would lose numeric surrogate units.
// Unicode scalar escapes reject surrogate code points, while explicit hex
// code-unit escapes may spell either half of a surrogate pair.
inline std::optional<std::vector<std::uint16_t>> decode_wide_string_units(std::string_view spelling) {
    if (!utf16_string_literal(spelling)) return std::nullopt;
    spelling.remove_prefix(1);
    std::vector<std::uint16_t> result;
    const auto append_scalar=[&](std::uint32_t scalar) {
        if (scalar<0x10000) result.push_back(static_cast<std::uint16_t>(scalar));
        else {
            scalar-=0x10000;
            result.push_back(static_cast<std::uint16_t>(0xd800 | (scalar>>10)));
            result.push_back(static_cast<std::uint16_t>(0xdc00 | (scalar&0x3ff)));
        }
    };
    const auto append_text=[&](std::string_view bytes) {
        for (std::size_t i=0;i<bytes.size();) {
            const auto first=static_cast<unsigned char>(bytes[i++]);
            std::uint32_t scalar{};unsigned continuation{},minimum{};
            if (first<0x80) scalar=first;
            else if (first>=0xc2 && first<=0xdf) {scalar=first&0x1f;continuation=1;minimum=0x80;}
            else if (first>=0xe0 && first<=0xef) {scalar=first&0x0f;continuation=2;minimum=0x800;}
            else if (first>=0xf0 && first<=0xf4) {scalar=first&0x07;continuation=3;minimum=0x10000;}
            else return false;
            if (bytes.size()-i<continuation) return false;
            for (unsigned n=0;n<continuation;++n) {
                const auto next=static_cast<unsigned char>(bytes[i++]);
                if ((next&0xc0)!=0x80) return false;
                scalar=(scalar<<6)|(next&0x3f);
            }
            if (scalar<minimum || !literal_detail::unicode_scalar(scalar)) return false;
            append_scalar(scalar);
        }
        return true;
    };
    if (!literal_detail::decode_body(spelling,0xffff,append_text,append_scalar,
            [&](unsigned unit){result.push_back(static_cast<std::uint16_t>(unit));})) return std::nullopt;
    return result;
}

} // namespace frontend
