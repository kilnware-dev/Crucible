#pragma once
#include <string>
#include <algorithm>

namespace core {
// Source radix prefixes are explicit; a leading zero is not octal.
inline unsigned normalize_integer_digits(std::string& digits) {
    std::erase(digits, '\'');
    const auto start = !digits.empty() && (digits.front() == '-' || digits.front() == '+') ? 1u : 0u;
    if (digits.size() > start + 1 && digits[start] == '0') {
        unsigned radix = 10;
        switch (digits[start + 1]) {
        case 'x': case 'X': radix = 16; break;
        case 'b': case 'B': radix = 2; break;
        case 'o': case 'O': radix = 8; break;
        }
        if (radix != 10) digits.erase(start, 2);
        return radix;
    }
    return 10;
}
}
