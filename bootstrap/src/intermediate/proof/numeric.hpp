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
// A later branch can establish a stronger lower bound on an operand
// of an already computed byte extent. Relate the immutable symbols
// through certified mathematical arithmetic and comparison edges.
// The projection is conservative; exhaustion only loses precision.
inline bool proven_integer_at_least(const State& state,Id root,i64 required,bool contradiction_probe=false) {
    if (!root || required<0) return false;
    const auto root_value=state.symbols.find(root);
    if (root_value==state.symbols.end() || root_value->second.type.pointer_depth) return false;
    // Callers supply an integer symbol (acquisition and counted lifetime
    // extents are integral). Only identically typed comparison predecessors
    // and certified non-wrapping unsigned origins can strengthen a bound.
    // A contradiction probe derives a lower bound even against an old
    // incompatible upper bound; it is used only to prune impossible paths,
    // never to certify access to backing storage.
    usize budget=256;
    std::set<std::pair<Id,i64>> active;
    const auto proof=[&](auto&& self,Id symbol,i64 minimum,usize depth)->bool {
        if (!budget || depth>12 || !symbol) return false;
        --budget;
        const auto value=state.symbols.find(symbol);
        if (value==state.symbols.end() || value->second.type.pointer_depth) return false;
        const auto interval=state.interval(value->second);
        if (interval.low_known && interval.low>=minimum) return true;
        // Never reconstruct a bound contradicting a known machine value.
        if (!contradiction_probe && interval.high_known && interval.high<minimum) return false;
        if (!active.emplace(symbol,minimum).second) return false;
        const auto conclude=[&](bool result) {active.erase({symbol,minimum});return result;};
        if (const auto& origin=value->second.numeric_origin;origin && origin->no_wrap) {
            if (minimum<=0) return conclude(true); // certified unsigned operation
            const auto left=state.symbols.find(origin->left),right=state.symbols.find(origin->right);
            if (left!=state.symbols.end() && right!=state.symbols.end()) {
                const auto a=state.interval(left->second),b=state.interval(right->second);
                if (a.low_known && b.low_known && a.low>=0 && b.low>=0) {
                    if (origin->operation==K::punc_star) {
                        // x * y >= minimum when y's proved lower bound is
                        // positive and x >= ceil(minimum / y).
                        const auto enough=[&](Id operand,i64 factor) {
                            if (minimum<=0) return true;
                            return factor>0 && self(self,operand,minimum/factor+(minimum%factor!=0),depth+1);
                        };
                        if (enough(origin->left,b.low) || enough(origin->right,a.low)) return conclude(true);
                    } else if (origin->operation==K::punc_plus) {
                        if (self(self,origin->left,std::max<i64>(0,minimum-b.low),depth+1) ||
                            self(self,origin->right,std::max<i64>(0,minimum-a.low),depth+1)) return conclude(true);
                    }
                }
            }
        }
        // The graph uses mathematical order, not wrapping arithmetic.
        // For integer predecessors a < b implies b >= a + 1.
        const auto comparable=[&](Id predecessor) {
            const auto prior=state.symbols.find(predecessor);
            return prior!=state.symbols.end() && same_object_type(prior->second.type,value->second.type);
        };
        for (const auto& [lower,upper]:state.less_equal)
            if (upper==symbol && comparable(lower) && self(self,lower,minimum,depth+1)) return conclude(true);
        if (minimum>std::numeric_limits<i64>::min())
            for (const auto& [lower,upper]:state.strict_less)
                if (upper==symbol && comparable(lower) && self(self,lower,minimum-1,depth+1)) return conclude(true);
        return conclude(false);
    };
    return proof(proof,root,required,0);
}

inline bool proven_extent_at_least(const State& state,const Region& region,i64 required) {
    const auto extent=state.extent(region);
    if (required<0) return false;
    if (extent.low_known && extent.low>=required) return true;
    if ((extent.high_known && extent.high<required) || !region.extent_symbol) return false;
    return proven_integer_at_least(state,region.extent_symbol,required);
}

inline const Value* symbol_value(const State& state,Id id) {
    auto at=state.symbols.find(id);
    return at==state.symbols.end()?nullptr:&at->second;
}
inline bool math_constant(const State& state,const Value& value,K kind,unsigned pointer_size,const llvm::APInt& expected) {
    const auto r=mathematical_range(state,value,kind,pointer_size);
    return r.exact() && r.low==expected;
}
// A guarded unsigned addition x + y is representable when the path
// established x <= max - y (or y <= max - x).
inline bool guarded_unsigned_sum(const State& state,const Value& x,const Value& y,K kind,unsigned pointer_size,const MathRange& domain) {
    if (!x.symbol || !y.symbol) return false;
    const auto prove=[&](const auto& comparisons,Id addend,Id other) {
        for (const auto& [left,right]:comparisons) if (left==addend) {
            const auto* limit=symbol_value(state,right);
            if (!limit || !same_object_type(limit->type,x.type) || !limit->numeric_origin) continue;
            const auto& origin=*limit->numeric_origin;
            if (origin.operation!=K::punc_minus || !origin.no_wrap || origin.right!=other) continue;
            const auto* maximum=symbol_value(state,origin.left);
            if (maximum && same_object_type(maximum->type,x.type) && math_constant(state,*maximum,kind,pointer_size,domain.high)) return true;
        }
        return false;
    };
    return prove(state.less_equal,x.symbol,y.symbol) || prove(state.strict_less,x.symbol,y.symbol) ||
        prove(state.less_equal,y.symbol,x.symbol) || prove(state.strict_less,y.symbol,x.symbol);
}
inline bool positive_power_of_two(const State& state,const Value& value,K kind,unsigned pointer_size) {
    const auto r=mathematical_range(state,value,kind,pointer_size);
    if (!r.low.isStrictlyPositive()) return false;
    if (r.exact()) return r.low.isPowerOf2();
    if (!value.symbol) return false;
    for (const auto& [id,mask]:state.symbols) {
        if (!same_object_type(mask.type,value.type) || !mask.numeric_origin ||
            mask.numeric_origin->operation!=K::punc_ampersand ||
            !math_constant(state,mask,kind,pointer_size,math_integer(0))) continue;
        const auto& op=*mask.numeric_origin;
        const auto other=op.left==value.symbol?op.right:op.right==value.symbol?op.left:Id{};
        const auto* decrement=symbol_value(state,other);
        if (!decrement || !same_object_type(decrement->type,value.type) || !decrement->numeric_origin) continue;
        const auto& minus=*decrement->numeric_origin;
        const auto* one=symbol_value(state,minus.right);
        if (minus.operation==K::punc_minus && minus.left==value.symbol && one &&
            same_object_type(one->type,value.type) && math_constant(state,*one,kind,pointer_size,math_integer(1))) return true;
    }
    return false;
}
// The requested extent may be an exact multiple, a proved zero remainder,
// or an overflow-checked round-up n + (alignment - n % alignment).
inline bool aligned_extent(const State& state,const Value& extent,const Value& alignment,K kind,unsigned pointer_size) {
    if (!same_object_type(extent.type,alignment.type)) return false;
    const auto x=mathematical_range(state,extent,kind,pointer_size),y=mathematical_range(state,alignment,kind,pointer_size);
    if (!y.low.isStrictlyPositive()) return false;
    if (x.exact() && x.low.isZero()) return true;
    if (x.exact() && y.exact()) return x.low.urem(y.low).isZero();
    if (!extent.symbol || !alignment.symbol) return false;
    if (extent.symbol==alignment.symbol) return true;
    for (const auto& [id,remainder]:state.symbols) {
        if (!same_object_type(remainder.type,extent.type) || !remainder.numeric_origin) continue;
        const auto& op=*remainder.numeric_origin;
        if (op.operation==K::punc_percent && op.no_wrap && op.left==extent.symbol && op.right==alignment.symbol &&
            math_constant(state,remainder,kind,pointer_size,math_integer(0))) return true;
    }
    if (!extent.numeric_origin || extent.numeric_origin->operation!=K::punc_plus || !extent.numeric_origin->no_wrap) return false;
    const auto round_up=[&](Id original,Id padding_id) {
        const auto* padding=symbol_value(state,padding_id);
        if (!padding || !same_object_type(padding->type,extent.type) || !padding->numeric_origin) return false;
        const auto& sub=*padding->numeric_origin;
        if (sub.operation!=K::punc_minus || !sub.no_wrap || sub.left!=alignment.symbol) return false;
        const auto* remainder=symbol_value(state,sub.right);
        if (!remainder || !same_object_type(remainder->type,extent.type) || !remainder->numeric_origin) return false;
        const auto& mod=*remainder->numeric_origin;
        return mod.operation==K::punc_percent && mod.no_wrap && mod.left==original && mod.right==alignment.symbol;
    };
    return round_up(extent.numeric_origin->left,extent.numeric_origin->right) ||
        round_up(extent.numeric_origin->right,extent.numeric_origin->left);
}
inline i64 lower_power_of_two_alignment(Interval interval) {
    i64 alignment=1;
    const auto low=interval.low_known?interval.low:1;
    while (alignment<low && alignment<=std::numeric_limits<i64>::max()/2) alignment*=2;
    return alignment;
}
} // namespace intermediate::proof
