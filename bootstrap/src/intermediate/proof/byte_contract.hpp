#pragma once
#include "frontend/token.hpp"
#include <optional>
#include <vector>

namespace intermediate::proof {
// An inferred, verified ordinary wrapper around a generic foreign byte
// operation. Indexes refer to the native function signature, not IR IDs.
struct ByteContractType {
    frontend::Token::Kind builtin{};
    bool pointer{}, writable{};
    bool operator==(const ByteContractType&) const = default;
};
struct ByteEffect {
    enum class Kind : u08 { Copy, Fill, Compare };
    Kind kind{};
    usize first{}, second{}, count{};
    bool overlap{};
    std::optional<i64> fill_literal;
    bool operator==(const ByteEffect&) const = default;
};
struct ByteContract {
    std::vector<ByteContractType> parameters;
    frontend::Token::Kind result{};
    ByteEffect effect;
    bool skip_zero{};
    std::optional<i64> zero_result;
};
inline bool valid_byte_contract(const ByteContract& c) {
    using K=frontend::Token::Kind;
    const auto count=c.effect.count,first=c.effect.first,second=c.effect.second;
    if (c.parameters.size()>16 || count>=c.parameters.size() || first>=c.parameters.size() || first==count) return false;
    const auto is_pointer=[&](usize index){return index<c.parameters.size() && c.parameters[index].pointer && c.parameters[index].builtin==K::kw_void;};
    const auto integral=[](K kind){return kind==K::kw_bool || kind==K::kw_i08 || kind==K::kw_i16 || kind==K::kw_i32 || kind==K::kw_i64 ||
        kind==K::kw_u08 || kind==K::kw_u16 || kind==K::kw_u32 || kind==K::kw_u64 || kind==K::kw_usize;};
    for (const auto& p:c.parameters) if (p.pointer?p.builtin!=K::kw_void:(!integral(p.builtin)||p.writable)) return false;
    if (c.parameters[count].pointer || (c.parameters[count].builtin!=K::kw_usize && c.parameters[count].builtin!=K::kw_u64 && c.parameters[count].builtin!=K::kw_u32) || !is_pointer(first)) return false;
    switch(c.effect.kind) {
    case ByteEffect::Kind::Copy:
        if (!is_pointer(second) || first==second || second==count || !c.parameters[first].writable || c.effect.fill_literal) return false;
        break;
    case ByteEffect::Kind::Fill:
        if (!c.parameters[first].writable || c.effect.overlap || (c.effect.fill_literal && (*c.effect.fill_literal<0 || *c.effect.fill_literal>255))) return false;
        if (!c.effect.fill_literal && second!=c.parameters.size()) return false; // unknown fill value, not a pointer/argument claim
        break;
    case ByteEffect::Kind::Compare:
        if (!is_pointer(second) || first==second || second==count || c.effect.fill_literal || c.effect.overlap) return false;
        break;
    default:return false;
    }
    if (c.result!=K::kw_void && c.result!=K::kw_i32 && c.result!=K::kw_bool) return false;
    if (!c.skip_zero && c.zero_result) return false;
    if (c.skip_zero && c.result!=K::kw_void && !c.zero_result) return false;
    if (c.result==K::kw_void && c.zero_result) return false;
    if (c.zero_result && (c.result==K::kw_bool?(*c.zero_result<0 || *c.zero_result>1):
        (*c.zero_result<-2147483648LL || *c.zero_result>2147483647LL))) return false;
    return true;
}
} // namespace intermediate::proof
