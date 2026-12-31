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
// A later bound on a known upper operand also constrains every
// predecessor in the directed order graph. Preserve mathematical wide
// endpoints, especially usize::max-1 and other bounds above i64::max.
inline MathRange ordered_upper_range(const State& state,const Value& value,K kind,unsigned pointer_size) {
    auto range=mathematical_range(state,value,kind,pointer_size);
    if (!value.symbol || range.exact()) return range;
    std::vector<std::pair<Id,bool>> pending{{value.symbol,false}};
    std::set<std::pair<Id,bool>> visited;
    for (usize index=0;index<pending.size() && visited.size()<1024;++index) {
        const auto [id,strict]=pending[index];
        if (!visited.emplace(id,strict).second) continue;
        const auto found=state.symbols.find(id);
        if (found==state.symbols.end() || !same_object_type(found->second.type,value.type)) continue;
        const auto bound=mathematical_range(state,found->second,kind,pointer_size).high-math_integer(strict?1:0);
        // Existing infeasible paths are handled by branch refinement;
        // never turn an inconsistent relation into a fictitious interval.
        if (bound.sge(range.low)) range.high=math_min(range.high,bound);
        const auto extend=[&](const auto& edges,bool edge_strict) {
            for (auto it=edges.lower_bound({id,Id{0}});it!=edges.end() && it->first==id;++it)
                if (pending.size()<2048) pending.emplace_back(it->second,strict||edge_strict);
        };
        extend(state.less_equal,false);extend(state.strict_less,true);
    }
    return range;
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
            if (origin->operation==K::none && self(self,origin->left,minimum,depth+1)) return conclude(true);
            if (origin->operation!=K::none && minimum<=0) return conclude(true); // certified unsigned operation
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

// Affine expressions are used by typed occupancy ranges. Bound arithmetic
// is mathematical; it is deliberately separate from machine Value creation.
inline std::optional<i64> affine_product(i64 left,i64 right) {
    const auto product=llvm::APInt(128,static_cast<u64>(left),true)*llvm::APInt(128,static_cast<u64>(right),true);
    if (!product.isSignedIntN(64)) return {};
    return product.getSExtValue();
}
inline std::optional<AffineBound> affine_scale(AffineBound value,i64 factor) {
    auto constant=affine_product(value.constant,factor);
    if (!constant) return {};
    value.constant=*constant;
    for (auto it=value.terms.begin();it!=value.terms.end();) {
        auto coefficient=affine_product(it->second,factor);
        if (!coefficient) return {};
        if (!*coefficient) it=value.terms.erase(it);
        else {it->second=*coefficient;++it;}
    }
    return value;
}
inline std::optional<AffineBound> affine_add(AffineBound left,const AffineBound& right,i64 factor=1) {
    const auto scaled=affine_scale(right,factor);
    if (!scaled) return {};
    const auto constant=add(left.constant,scaled->constant);
    if (!constant) return {};
    left.constant=*constant;
    for (const auto& [symbol,coefficient]:scaled->terms) {
        const auto combined=add(left.terms[symbol],coefficient);
        if (!combined) return {};
        if (*combined) left.terms[symbol]=*combined;else left.terms.erase(symbol);
    }
    if (left.terms.size()>32) return {};
    return left;
}
// Affine expressions depend on the exact branch state and the remaining
// recursion depth. Reuse them only within one immutable order query.
using AffineSymbolMemo=std::map<std::pair<Id,usize>,std::optional<AffineBound>>;
inline std::optional<AffineBound> affine_symbol(const State& state,Id symbol,usize depth=0,AffineSymbolMemo* memo=nullptr) {
    if (memo) if (const auto found=memo->find({symbol,depth});found!=memo->end()) return found->second;
    const auto resolve=[&]()->std::optional<AffineBound> {
        if (!symbol) return {};
        const auto found=state.symbols.find(symbol);
        if (found==state.symbols.end() || found->second.type.pointer_depth) return {};
        // Preserve expression identity across subsequent branch refinements:
        // a test `length == 0` must refine a prefix recorded earlier as
        // `length = previous - 1`, not replace the expression by a constant.
        const auto& origin=found->second.numeric_origin;
        if (depth<12 && origin && origin->no_wrap) {
            if (origin->operation==K::none) if (auto cast=affine_symbol(state,origin->left,depth+1,memo)) return cast;
            const auto left=affine_symbol(state,origin->left,depth+1,memo),right=affine_symbol(state,origin->right,depth+1,memo);
            if (left && right) {
                if (origin->operation==K::punc_plus || origin->operation==K::punc_minus) {
                    if (auto result=affine_add(*left,*right,origin->operation==K::punc_plus?1:-1)) return result;
                } else if (origin->operation==K::punc_star) {
                    if (left->terms.empty()) if (auto result=affine_scale(*right,left->constant)) return result;
                    if (right->terms.empty()) if (auto result=affine_scale(*left,right->constant)) return result;
                }
            }
        }
        const auto interval=state.interval(found->second);
        if (interval.exact()) return AffineBound{{},interval.low};
        // A mathematical constant above i64::max cannot be represented in
        // the narrow interval or affine constant field. Canonicalize identical
        // exact wide values without truncation (e.g. repeated usize::max).
        if (found->second.integer_bits || (found->second.wide_range &&
            found->second.wide_range->low==found->second.wide_range->high)) {
            for (auto it=state.symbols.begin();it!=found;++it) {
                if (!same_object_type(it->second.type,found->second.type)) continue;
                const bool exact_bits=found->second.integer_bits && it->second.integer_bits==found->second.integer_bits;
                const bool exact_math=found->second.wide_range && it->second.wide_range &&
                    found->second.wide_range->low==found->second.wide_range->high &&
                    it->second.wide_range->low==it->second.wide_range->high &&
                    found->second.wide_range->low==it->second.wide_range->low;
                if (exact_bits || exact_math) return AffineBound{{{it->first,1}},0};
            }
        }
        return AffineBound{{{symbol,1}},0};
    };
    auto result=resolve();
    // Bound scratch memory. A cache miss or saturation still runs the
    // identical evaluator with the original depth and arithmetic limits.
    if (memo && memo->size()<8192) memo->emplace(std::pair{symbol,depth},result);
    return result;
}
inline std::optional<AffineBound> affine_value(const State& state,const Value& value) {
    if (value.symbol) if (auto bound=affine_symbol(state,value.symbol)) return bound;
    const auto interval=state.interval(value);
    if (interval.exact()) return AffineBound{{},interval.low};
    return {};
}
inline std::optional<AffineBound> affine_interval(const State& state,Interval interval,Id symbol) {
    if (symbol) {
        if (const auto found=state.pointer_offsets.find(symbol);found!=state.pointer_offsets.end()) return found->second;
        if (auto bound=affine_symbol(state,symbol)) return bound;
    }
    if (interval.exact()) return AffineBound{{},interval.low};
    return {};
}
inline AffineBound affine_normalize(const State& state,const AffineBound& bound,AffineSymbolMemo* memo=nullptr) {
    AffineBound result{{},bound.constant};
    for (const auto& [id,coefficient]:bound.terms) {
        const auto term=affine_symbol(state,id,0,memo);
        const auto combined=term?affine_add(result,*term,coefficient):std::optional<AffineBound>{};
        if (!combined) return bound; // the original expression remains exact
        result=*combined;
    }
    return result;
}
inline std::optional<llvm::APInt> affine_endpoint(const State& state,Id symbol,bool upper) {
    std::optional<llvm::APInt> endpoint;
    if (const auto found=state.intervals.find(symbol);found!=state.intervals.end() &&
        (upper?found->second.high_known:found->second.low_known))
        endpoint=math_integer(upper?found->second.high:found->second.low);
    if (const auto value=state.symbols.find(symbol);value!=state.symbols.end()) {
        if (value->second.wide_range) {
            const auto& words=upper?value->second.wide_range->high:value->second.wide_range->low;
            const auto wide=llvm::APInt(stored_width,llvm::ArrayRef<u64>(words.data(),words.size())).sext(math_width);
            endpoint=endpoint?std::optional<llvm::APInt>{upper?math_min(*endpoint,wide):math_max(*endpoint,wide)}:wide;
        } else if (value->second.integer_bits && value->second.range.low_known && value->second.range.low>=0) {
            // Exact integer bits with a nonnegative mathematical domain.
            const auto& words=*value->second.integer_bits;
            endpoint=llvm::APInt(128,llvm::ArrayRef<u64>(words.data(),words.size())).zext(math_width);
        }
    }
    return endpoint;
}
inline MathRange affine_refined_range(const State& state,const Value& value,K kind,unsigned pointer_size) {
    auto range=ordered_upper_range(state,value,kind,pointer_size);
    const auto bound=affine_value(state,value);
    if (!bound || range.exact()) return range;
    const auto refine=[&](bool upper)->std::optional<llvm::APInt> {
        auto result=math_integer(bound->constant);
        for (const auto& [id,coefficient]:bound->terms) {
            const auto endpoint=affine_endpoint(state,id,coefficient>0?upper:!upper);
            if (!endpoint) return {};
            result+=math_integer(coefficient) * *endpoint;
        }
        return result;
    };
    if (const auto lower=refine(false);lower && lower->sle(range.high)) range.low=math_max(range.low,*lower);
    if (const auto upper=refine(true);upper && upper->sge(range.low)) range.high=math_min(range.high,*upper);
    return range;
}
inline bool affine_order(const State& state,const AffineBound& raw_left,const AffineBound& raw_right,bool strict=false) {
    AffineSymbolMemo memo;
    auto* cached=state.symbols.size()>=128?&memo:nullptr;
    const auto left=affine_normalize(state,raw_left,cached),right=affine_normalize(state,raw_right,cached);
    const auto difference=affine_add(right,left,-1);
    if (!difference) return false;
    if (difference->terms.empty()) return difference->constant >= (strict?1:0);
    // An order fact can relate the result of a non-wrapping expression
    // directly to another symbol. Recover that inequality after affine
    // normalization (e.g. index < length+1), including a positive scale.
    const auto direct=[&](const auto& edges,bool edge_strict) {
        usize examined=0;
        for (const auto& [lower,upper]:edges) {
            if (++examined>4096) break;
            const auto lo=affine_symbol(state,lower,0,cached),hi=affine_symbol(state,upper,0,cached);
            if (!lo || !hi) continue;
            const auto bound=affine_add(*hi,*lo,-1);
            if (!bound || bound->terms.empty() || bound->terms.size()!=difference->terms.size()) continue;
            const auto first=bound->terms.begin();
            const auto target=difference->terms.find(first->first);
            if (target==difference->terms.end() || first->second==0 ||
                (target->second==std::numeric_limits<i64>::min() && first->second==-1) ||
                target->second%first->second) continue;
            const auto factor=target->second/first->second;
            if (factor<=0) continue;
            const auto scaled=affine_scale(*bound,factor);
            if (!scaled || scaled->terms!=difference->terms) continue;
            const auto minimum=math_integer(difference->constant)-math_integer(scaled->constant)+
                math_integer(edge_strict?factor:0);
            if (minimum.sge(math_integer(strict?1:0))) return true;
        }
        return false;
    };
    // The pair/endpoint proof below is independent from the direct-edge
    // proof. Try it first, without changing the original difference; this
    // avoids scanning every unrelated inequality when existing intervals
    // and pairwise order already establish the result.
    auto remaining=difference->terms;
    // Pair terms whose mathematical order is established. This handles
    // relationships such as (length+1) <= (capacity+1) without enumerating
    // either operand, and preserves no-wrap source identities.
    llvm::APInt lower=math_integer(difference->constant);
    for (auto positive=remaining.begin();positive!=remaining.end();++positive) {
        if (positive->second<=0) continue;
        for (auto negative=remaining.begin();negative!=remaining.end() && positive->second>0;++negative) {
            if (negative->second>=0 || negative->second==std::numeric_limits<i64>::min() ||
                !state.proves_order(negative->first,positive->first,false)) continue;
            const auto quantity=std::min(positive->second,-negative->second);
            if (state.proves_order(negative->first,positive->first,true)) lower+=math_integer(quantity);
            positive->second-=quantity;negative->second+=quantity;
        }
    }
    bool bounded=true;
    for (const auto& [symbol,coefficient]:remaining) {
        if (!coefficient) continue;
        const auto endpoint=affine_endpoint(state,symbol,coefficient<0);
        if (!endpoint) {bounded=false;break;}
        lower+=math_integer(coefficient) * *endpoint;
    }
    if (bounded && lower.sge(math_integer(strict?1:0))) return true;
    if (direct(state.strict_less,true) || direct(state.less_equal,false)) return true;

    // Normalization exposes arithmetic structure, but an actual computed
    // expression also retains its own tighter branch range and transitive
    // order facts. Recover these facts without assuming independence of
    // its normalized terms. The fallback is bounded and may lose precision,
    // never manufacture a relation.
    std::vector<std::pair<Id,llvm::APInt>> left_ids,right_ids;
    std::optional<llvm::APInt> upper=left.terms.empty()?std::optional<llvm::APInt>{math_integer(left.constant)}:std::nullopt;
    std::optional<llvm::APInt> minimum=right.terms.empty()?std::optional<llvm::APInt>{math_integer(right.constant)}:std::nullopt;
    usize examined=0;
    for (auto it=state.symbols.rbegin();it!=state.symbols.rend() && examined++<2048;++it) {
        if (it->second.type.pointer_depth) continue;
        const auto candidate=affine_symbol(state,it->first,0,cached);
        if (!candidate) continue;
        // A measured expression may differ only by a mathematical
        // constant, e.g. a prefix bound is (required+1) while the actual
        // machine value `required` was subsequently refined by a branch.
        if (!left.terms.empty() && candidate->terms==left.terms) {
            const auto displacement=math_integer(left.constant)-math_integer(candidate->constant);
            if (left_ids.size()<64) left_ids.emplace_back(it->first,displacement);
            if (auto endpoint=affine_endpoint(state,it->first,true)) {
                const auto shifted=*endpoint+displacement;
                upper=upper?math_min(*upper,shifted):shifted;
            }
        }
        if (!right.terms.empty() && candidate->terms==right.terms) {
            const auto displacement=math_integer(right.constant)-math_integer(candidate->constant);
            if (right_ids.size()<64) right_ids.emplace_back(it->first,displacement);
            if (auto endpoint=affine_endpoint(state,it->first,false)) {
                const auto shifted=*endpoint+displacement;
                minimum=minimum?math_max(*minimum,shifted):shifted;
            }
        }
    }
    if (upper && minimum && (strict?upper->slt(*minimum):upper->sle(*minimum))) return true;
    for (const auto& [lhs,left_delta]:left_ids) for(const auto& [rhs,right_delta]:right_ids) {
        if (left_delta.sgt(right_delta)) continue;
        if (state.proves_order(lhs,rhs,strict && left_delta==right_delta)) return true;
    }
    return false;
}
inline bool affine_equal(const State& state,const AffineBound& left,const AffineBound& right) {
    return affine_order(state,left,right) && affine_order(state,right,left);
}

// A failed bound can become an inferred caller requirement only when its
// terms have immutable input origins, and both sides are actual numerical
// values already computed by the function. Closed execution never infers.
inline bool infer_affine_at_most(State& state,const AffineBound& raw_left,const AffineBound& raw_right,Type type,SourceSpan span) {
    const auto left=affine_normalize(state,raw_left),right=affine_normalize(state,raw_right);
    if (!state.infer_requirements || affine_order(state,right,left,true)) return false;
    bool input=false;
    const auto derived=[&](auto&& self,Id symbol,usize depth)->bool {
        if (depth>16) return false;
        if (state.parameter_symbols.contains(symbol) || state.parameter_member_symbols.contains(symbol)) {input=true;return true;}
        const auto found=state.symbols.find(symbol);
        if (found==state.symbols.end() || found->second.type.pointer_depth) return false;
        if (state.interval(found->second).exact() || found->second.integer_bits ||
            (found->second.wide_range && found->second.wide_range->low==found->second.wide_range->high)) return true;
        const auto& origin=found->second.numeric_origin;
        return origin && self(self,origin->left,depth+1) &&
            (origin->operation==K::none || self(self,origin->right,depth+1));
    };
    for (const auto* bound:{&left,&right}) for (const auto& [symbol,coefficient]:bound->terms)
        if (!derived(derived,symbol,0)) return false;
    if (!input) return false;
    const auto actual=[&](const AffineBound& bound)->Id {
        for (const auto& [id,value]:state.symbols) if (same_object_type(value.type,type)) {
            const auto candidate=affine_symbol(state,id);
            if (candidate && *candidate==bound) return id;
        }
        if (bound.terms.empty() && bound.constant>=0) {
            Value constant;constant.type=type;constant.range=Interval::constant(bound.constant);
            return state.remember(std::move(constant)).symbol;
        }
        return 0;
    };
    const auto lower=actual(left),upper=actual(right);
    if (!lower || !upper) return false;
    state.require("caller must prove mathematical byte extent order #"+std::to_string(lower)+
        " <= #"+std::to_string(upper),span);
    state.less_equal.emplace(lower,upper);
    return affine_order(state,left,right);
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
