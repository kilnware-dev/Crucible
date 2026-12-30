#pragma once

#include "intermediate/proof/state.hpp"
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/ArrayRef.h>

namespace intermediate::proof {
inline bool signed_integer_kind(K kind) {
    return kind==K::kw_i08 || kind==K::kw_i16 || kind==K::kw_i32 || kind==K::kw_i64 || kind==K::kw_i128 || kind==K::kw_ptrdiff;
}
inline unsigned integer_width(K kind,unsigned pointer_size) {
    switch (kind) {
    case K::kw_bool:return 1;
    case K::kw_i08:case K::kw_u08:case K::kw_char:return 8;
    case K::kw_i16:case K::kw_u16:case K::kw_wchar:return 16;
    case K::kw_i32:case K::kw_u32:case K::kw_dchar:return 32;
    case K::kw_i64:case K::kw_u64:return 64;
    case K::kw_i128:case K::kw_u128:return 128;
    case K::kw_usize:case K::kw_ptrdiff:return pointer_size*8;
    default:return 0;
    }
}
inline std::optional<llvm::APInt> exact_integer(const Value& value,Interval range,K kind,unsigned pointer_size) {
    const auto width=integer_width(kind,pointer_size);
    if (!width || value.type.pointer_depth) return {};
    if (value.integer_bits) return llvm::APInt(width,llvm::ArrayRef<u64>(value.integer_bits->data(),(width+63)/64));
    if (range.exact()) return llvm::APInt(width,static_cast<u64>(range.low),signed_integer_kind(kind));
    return {};
}
inline void set_exact_integer(Value& value,const llvm::APInt& bits,bool sign) {
    std::array<u64,2> representation{};
    const auto words=bits.getNumWords();
    for (unsigned index=0;index<words && index<representation.size();++index) representation[index]=bits.getRawData()[index];
    value.integer_bits=representation;
    if (sign && bits.isSignedIntN(64)) value.range=Interval::constant(bits.getSExtValue());
    else if (!sign && bits.getActiveBits()<64) value.range=Interval::constant(static_cast<i64>(bits.getZExtValue()));
}
// Signed mathematical endpoints, not target-width arithmetic. A 257-bit
// signed value can represent the complete product of two 128-bit unsigned
// operands as well as all sums, differences and division intermediates.
inline constexpr unsigned math_width=257;
inline constexpr unsigned stored_width=129;
struct MathRange {
    llvm::APInt low,high;
    bool exact() const {return low==high;}
};
inline llvm::APInt math_integer(i64 n) {
    return llvm::APInt(math_width,static_cast<u64>(n),true);
}
inline llvm::APInt math_min(const llvm::APInt& a,const llvm::APInt& b) {return a.slt(b)?a:b;}
inline llvm::APInt math_max(const llvm::APInt& a,const llvm::APInt& b) {return a.sgt(b)?a:b;}
inline MathRange integer_domain(K kind,unsigned width) {
    const bool sign=signed_integer_kind(kind);
    return {sign?llvm::APInt::getSignedMinValue(width).sext(math_width):math_integer(0),
        (sign?llvm::APInt::getSignedMaxValue(width):llvm::APInt::getMaxValue(width)).zext(math_width)};
}
inline bool wide_integer(K kind,unsigned pointer_size) {
    const auto width=integer_width(kind,pointer_size);
    return width>64 || (width==64 && !signed_integer_kind(kind));
}
inline MathRange mathematical_range(const State& state,const Value& value,K kind,unsigned pointer_size) {
    const auto width=integer_width(kind,pointer_size);
    auto result=integer_domain(kind,width);
    const auto narrow=state.interval(value);
    if (auto exact=exact_integer(value,narrow,kind,pointer_size)) {
        const auto n=signed_integer_kind(kind)?exact->sext(math_width):exact->zext(math_width);
        return {n,n};
    }
    const auto* facts=&value;
    if (value.symbol) if (auto it=state.symbols.find(value.symbol);it!=state.symbols.end()) facts=&it->second;
    if (facts->wide_range) {
        const auto read=[](const auto& words){return llvm::APInt(stored_width,llvm::ArrayRef<u64>(words.data(),words.size())).sext(math_width);};
        result.low=math_max(result.low,read(facts->wide_range->low));
        result.high=math_min(result.high,read(facts->wide_range->high));
    }
    if (narrow.low_known) result.low=math_max(result.low,math_integer(narrow.low));
    if (narrow.high_known) result.high=math_min(result.high,math_integer(narrow.high));
    return result;
}
inline Interval project_math(const MathRange& r) {
    Interval result;
    if (r.low.isSignedIntN(64)) {result.low=r.low.getSExtValue();result.low_known=true;}
    if (r.high.isSignedIntN(64)) {result.high=r.high.getSExtValue();result.high_known=true;}
    return result;
}
inline void set_math_range(Value& v,const MathRange& r) {
    auto range=std::make_shared<Value::WideBounds>();
    const auto write=[](auto& target,const llvm::APInt& value){
        const auto bits=value.trunc(stored_width);
        for (usize index=0;index<target.size();++index) target[index]=bits.getRawData()[index];
    };
    write(range->low,r.low);write(range->high,r.high);
    v.wide_range=std::move(range);
    v.range=project_math(r);
}
inline bool within_math(const MathRange& value,const MathRange& domain) {
    return value.low.sge(domain.low) && value.high.sle(domain.high);
}
} // namespace intermediate::proof
