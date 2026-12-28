#pragma once
#include <set>
#include <string>
#include <string_view>
#include <stdexcept>
#include <vector>
#include <algorithm>

namespace frontend {
using GlobalDefines = std::set<std::string>;

// Tool-owned build marker in the existing type-only dependency environment.
// A manifest type cannot override the effective test profile.
inline constexpr char test_build_type[] = "std::build::Tests";
inline void select_test_build(GlobalDefines& defines, bool enabled) {
    defines.erase(test_build_type);
    if (enabled) defines.emplace(test_build_type);
}

inline bool valid_define(std::string_view s) {
    auto alpha = [](char c) { return (c >= 'a'&&c <= 'z') || (c >= 'A'&&c <= 'Z') || c == '_'; };
    return !s.empty() && alpha(s.front()) && std::all_of(s.begin() + 1, s.end(), [&](char c) { return alpha(c) || (c >= '0'&&c <= '9'); });
}
inline GlobalDefines native_defines() {
#ifdef _WIN32
    return {"WINDOWS"};
#elif defined(__linux__)
    return {"LINUX"};
#elif defined(__APPLE__)
    return {"MACOS"};
#else
    return {};
#endif
}
// Preserve byte offsets and line endings, including in serialized interfaces.
inline std::string preprocess(std::string_view source, const GlobalDefines& defines) {
    static_cast<void>(defines);
    std::string closing;
    std::size_t line = 1;
    auto fail = [&]() { throw std::runtime_error("preprocessor line " + std::to_string(line) + ": unsupported directive"); };
    auto trim = [](std::string_view v) { auto a = v.find_first_not_of(" \t"); if (a == v.npos)return std::string_view{}; return v.substr(a, v.find_last_not_of(" \t") - a + 1); };
    for (std::size_t pos = 0; pos<source.size(); ++line) {
        auto end = source.find_first_of("\r\n", pos); if (end == source.npos)end = source.size();
        auto text = source.substr(pos, end - pos); auto directive = trim(text);
        if (closing.empty() && directive.starts_with('#') &&
           !directive.starts_with("#[") &&
           !directive.starts_with("#sizeof(") && !directive.starts_with("#alignof(") && !directive.starts_with("#countof(") &&
           !(directive.starts_with("#identifier") && trim(directive.substr(11)).starts_with('(')) &&
           !(directive.starts_with("#ignore") && trim(directive.substr(7)).starts_with('(')) &&
           !directive.starts_with("#length(") && !directive.starts_with("#slice(") &&
           !directive.starts_with("#literal(") && !directive.starts_with("#caller_scope(") &&
           !directive.starts_with("#lookup(") && !directive.starts_with("#call(") &&
           !directive.starts_with("#error(")) {
            fail();
        } else {
            // Track multiline comments and literal tokens so their contents are not directives.
            for (std::size_t i = 0; i<text.size();) {
                auto tail = text.substr(i);
                if (!closing.empty()) {
                    auto at = text.find(closing, i); if (at == text.npos)break;
                    i = at + closing.size(); closing.clear(); continue;
                }
                if (tail.starts_with("//"))break;
                if (tail.starts_with("/*")) { closing = "*/"; i += 2; continue; }
                if (tail.starts_with("\"\"\"")) { closing = "\"\"\""; i += 3; continue; }
                if (tail.starts_with("R\"")) {
                    auto at = tail.find('('); if (at != tail.npos && at <= 18) { closing = ")"+std::string(tail.substr(2, at - 2)) + "\""; i += at + 1; continue; }
                }
                if (text[i] == '\"' || text[i] == '\'') {
                    auto quote = text[i++]; while (i<text.size()) { if (text[i] == '\\') { i = std::min(i + 2, text.size()); continue; }if (text[i++] == quote)break; }continue;
                }
                ++i;
            }
        }
        pos = end; if (pos<source.size() && source[pos] == '\r')++pos; if (pos<source.size() && source[pos] == '\n')++pos;
    }
    return std::string(source);
}
}
