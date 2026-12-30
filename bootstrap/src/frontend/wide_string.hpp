#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace frontend {
// This is the existing wide-string byte decoding used by native lowering.
// Keep the proof's storage layout tied to the same decoding operation.
inline std::string decode_wide_string_bytes(std::string_view spelling) {
    const std::size_t opening_quote = spelling.find('"');
    if (opening_quote == std::string_view::npos || spelling.size() <= opening_quote + 1 || spelling.back() != '"') {
        return {};
    }

    std::string decoded;
    decoded.reserve(spelling.size() - opening_quote - 2);

    for (std::size_t index = opening_quote + 1; index + 1 < spelling.size(); ++index) {
        const char character = spelling[index];
        if (character != '\\') {
            decoded.push_back(character);
            continue;
        }

        if (++index + 1 >= spelling.size()) {
            return {};
        }

        switch (spelling[index]) {
        case '\'': decoded.push_back('\''); break;
        case '"': decoded.push_back('"'); break;
        case '?': decoded.push_back('?'); break;
        case '\\': decoded.push_back('\\'); break;
        case 'a': decoded.push_back('\a'); break;
        case 'b': decoded.push_back('\b'); break;
        case 'f': decoded.push_back('\f'); break;
        case 'n': decoded.push_back('\n'); break;
        case 'r': decoded.push_back('\r'); break;
        case 't': decoded.push_back('\t'); break;
        case 'v': decoded.push_back('\v'); break;
        default: decoded.push_back(spelling[index]); break;
        }
    }

    return decoded;
}

} // namespace frontend
