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
} // namespace intermediate::proof
