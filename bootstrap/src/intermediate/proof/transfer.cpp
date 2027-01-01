#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"

#include <charconv>
#include <limits>
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APSInt.h>

namespace intermediate::proof {
namespace {
constexpr auto minimum = std::numeric_limits<i64>::min();
constexpr auto maximum = std::numeric_limits<i64>::max();
bool floating(K kind) {return kind==K::kw_f32 || kind==K::kw_f64;}
const llvm::fltSemantics& float_semantics(K kind) {
    return kind==K::kw_f32?llvm::APFloat::IEEEsingle():llvm::APFloat::IEEEdouble();
}
llvm::APFloat exact_float(K kind,u64 bits) {
    return llvm::APFloat(float_semantics(kind),llvm::APInt(kind==K::kw_f32?32:64,bits));
}

bool relation(K op) {
    return op == K::punc_equalequal || op == K::punc_exclamationequal ||
        op == K::punc_lchevron || op == K::punc_lchevron_equal ||
        op == K::punc_rchevron || op == K::punc_rchevron_equal;
}
K invert(K op) {
    switch (op) {
    case K::punc_equalequal: return K::punc_exclamationequal;
    case K::punc_exclamationequal: return K::punc_equalequal;
    case K::punc_lchevron: return K::punc_rchevron_equal;
    case K::punc_lchevron_equal: return K::punc_rchevron;
    case K::punc_rchevron: return K::punc_lchevron_equal;
    case K::punc_rchevron_equal: return K::punc_lchevron;
    default: return op;
    }
}
K reverse(K op) {
    switch (op) {
    case K::punc_lchevron: return K::punc_rchevron;
    case K::punc_lchevron_equal: return K::punc_rchevron_equal;
    case K::punc_rchevron: return K::punc_lchevron;
    case K::punc_rchevron_equal: return K::punc_lchevron_equal;
    default: return op;
    }
}
void record_integer_order(State& state,K op,Id a,Id b) {
    if (!a || !b) return;
    if (op==K::punc_lchevron) state.strict_less.emplace(a,b);
    if (op==K::punc_rchevron) state.strict_less.emplace(b,a);
    if (op==K::punc_lchevron_equal) state.less_equal.emplace(a,b);
    if (op==K::punc_rchevron_equal) state.less_equal.emplace(b,a);
    if (op==K::punc_equalequal) {
        state.less_equal.emplace(a,b);state.less_equal.emplace(b,a);
    }
    // Unsigned addition has wrapped iff its actual machine result is less
    // than either operand. A checked comparison certifies that expression.
    for (const auto id:{a,b}) {
        auto found=state.symbols.find(id);
        if (found==state.symbols.end() || !found->second.numeric_origin) continue;
        auto& origin=*found->second.numeric_origin;
        if (origin.operation!=K::punc_plus || origin.no_wrap ||
            !(state.proves_order(origin.left,id,false) || state.proves_order(origin.right,id,false))) continue;
        origin.no_wrap=true;
        state.less_equal.emplace(origin.left,id);state.less_equal.emplace(origin.right,id);
    }
}
AddressKind kind(const State& state, const Address& address) {
    if (address.kind == AddressKind::Region && !address.sum_member && !address.offset_symbol &&
        address.offset.exact() && address.offset.low==0) {
        const auto& region=state.regions.at(address.region);
        if (region.nullness==Nullness::Null) return AddressKind::Null;
        if (region.all_ones_address.value_or(false)) return AddressKind::Sentinel;
    }
    return address.kind;
}
}

struct UnaryComparison {
    Id input{};
    std::vector<Interval> true_inputs,false_inputs;
};
static std::optional<UnaryComparison> compare_unary_scalar_relations(const State& state,K operation,Id left,Id right) {
    const auto a=state.unary_scalar_relations.find(left),b=state.unary_scalar_relations.find(right);
    if (a==state.unary_scalar_relations.end() || b==state.unary_scalar_relations.end() || a->second.input!=b->second.input) return {};
    UnaryComparison result;result.input=a->second.input;
    for (const auto& x:state.feasible_scalar_cases(left)) for (const auto& y:state.feasible_scalar_cases(right)) {
        const Interval shared{std::max(x.input.low,y.input.low),std::min(x.input.high,y.input.high)};
        if (shared.low>shared.high) continue;
        bool truth;
        switch(operation) {
        case K::punc_equalequal:truth=x.result==y.result;break;
        case K::punc_exclamationequal:truth=x.result!=y.result;break;
        case K::punc_lchevron:truth=x.result<y.result;break;
        case K::punc_lchevron_equal:truth=x.result<=y.result;break;
        case K::punc_rchevron:truth=x.result>y.result;break;
        case K::punc_rchevron_equal:truth=x.result>=y.result;break;
        default:return {};
        }
        (truth?result.true_inputs:result.false_inputs).push_back(shared);
    }
    if (result.true_inputs.empty() && result.false_inputs.empty()) return {};
    return result;
}

std::optional<bool> Engine::compare(const State& state, K op, const Value& a, const Value& b) const {
    if (a.type.pointer_depth || b.type.pointer_depth) {
        if (op != K::punc_equalequal && op != K::punc_exclamationequal) return {};
        const auto x = kind(state,a.address), y = kind(state,b.address);
        std::optional<bool> equal;
        // Passing or copying one opaque pointer value preserves its actual
        // representation even when no memory provenance is known. Unknown
        // pointers cannot be offset, and integer-to-pointer conversion gets
        // a new symbolic value. This proves equality of the same copied
        // value only; it establishes no nonnullness, backing or lifetime.
        if (a.type==b.type && a.symbol && a.symbol==b.symbol &&
            x==AddressKind::Unknown && y==AddressKind::Unknown &&
            !a.address.region && !b.address.region &&
            !a.address.offset_symbol && !b.address.offset_symbol &&
            !a.address.sum_member && !b.address.sum_member &&
            a.address.offset.exact() && a.address.offset.low==0 &&
            b.address.offset.exact() && b.address.offset.low==0 &&
            !a.function && !b.function)
            return op==K::punc_equalequal;
        // Independently formed integer-to-pointer constants may denote the
        // same native token (for example Win32 MAKEINTRESOURCE ordinals).
        // Exact bits describe only the value's representation. Their use is
        // restricted to base-less opaque addresses: never grant backing,
        // construct an object, or infer equality against a region identity.
        const auto opaque_bits = [&](const Value& value, AddressKind representation) {
            const auto& address=value.address;
            return value.type.pointer_depth && !value.type.reference_access &&
                value.integer_bits && representation==AddressKind::Unknown &&
                address.kind==AddressKind::Unknown && !address.region &&
                !address.offset_symbol && !address.sum_member && !address.scalar_lifetime &&
                !address.prefix_origin && address.offset.exact() && address.offset.low==0 &&
                !value.function;
        };
        if (a.type==b.type && opaque_bits(a,x) && opaque_bits(b,y))
            return op==K::punc_equalequal ? a.integer_bits==b.integer_bits : a.integer_bits!=b.integer_bits;
        // A retained concrete code address cannot be null. Distinct function
        // identities need not have distinct physical addresses (native/linker
        // aliases), so only equality of the same identity is exact.
        if ((a.function && y==AddressKind::Null) || (b.function && x==AddressKind::Null))
            return op==K::punc_exclamationequal;
        if (a.function && b.function && a.function==b.function)
            return op==K::punc_equalequal;
        if ((x == AddressKind::Null && y == AddressKind::Null) ||
            (x == AddressKind::Sentinel && y == AddressKind::Sentinel)) equal = true;
        else if ((x == AddressKind::Null && y == AddressKind::Sentinel) ||
            (y == AddressKind::Null && x == AddressKind::Sentinel)) equal = false;
        else if (x == AddressKind::Region && y == AddressKind::Region) {
            const auto& left = state.regions.at(a.address.region);
            const auto& right = state.regions.at(b.address.region);
            const auto left_backing=left.backing?left.backing:a.address.region;
            const auto right_backing=right.backing?right.backing:b.address.region;
            if (a.address.region==b.address.region && !a.address.sum_member && !b.address.sum_member &&
                a.address.offset_symbol && b.address.offset_symbol && equal_symbols(state,a.address.offset_symbol,b.address.offset_symbol)) equal=true;
            else if (left_backing == right_backing && !a.address.sum_member && !b.address.sum_member &&
                !a.address.offset_symbol && !b.address.offset_symbol &&
                a.address.offset.exact() && b.address.offset.exact()) {
                if (left.quantified_index || right.quantified_index) {
                    if (a.address.region==b.address.region) equal=a.address.offset.low==b.address.offset.low;
                    // Otherwise the representatives may describe the same
                    // or different physical element; do not compare a
                    // placeholder backing offset.
                } else {
                    const auto x=add(left.backing_offset,a.address.offset.low),y=add(right.backing_offset,b.address.offset.low);
                    if (x && y) equal=*x==*y;
                }
            }
            else if (a.address.offset.exact() && a.address.offset.low == 0 &&
                b.address.offset.exact() && b.address.offset.low == 0 &&
                !a.address.offset_symbol && !b.address.offset_symbol &&
                state.abstract_distinct.contains(pair(a.address.region,b.address.region))) equal = false;
            // Distinct live allocations have disjoint storage; do not make
            // this claim for one-past addresses or recycled/dead regions.
            else if (left_backing != right_backing && !left.parent && !right.parent && !left.backing && !right.backing &&
                left.alive == Liveness::Live && right.alive == Liveness::Live &&
                left.kind != RegionKind::Parameter && right.kind != RegionKind::Parameter &&
                left.kind != RegionKind::External && right.kind != RegionKind::External &&
                // The backend may coalesce two literal regions. A live
                // allocation and a literal have distinct backing: neither
                // literal interning nor address reuse can overlap them.
                !(left.kind == RegionKind::Literal && right.kind == RegionKind::Literal) &&
                a.address.offset.bounded() && b.address.offset.bounded() &&
                a.address.offset.low >= 0 && b.address.offset.low >= 0 &&
                a.address.offset.high < state.extent(left).low && b.address.offset.high < state.extent(right).low)
                equal = false;
        } else if (x == AddressKind::Region && (y == AddressKind::Null || y == AddressKind::Sentinel)) {
            const auto& region = state.regions.at(a.address.region);
            if (region.nullness == Nullness::NonNull && y == AddressKind::Null && a.address.offset.exact() && a.address.offset.low == 0)
                equal = false;
            else if (y==AddressKind::Sentinel && region.all_ones_address==false && !a.address.offset_symbol &&
                !a.address.sum_member && a.address.offset.exact() && a.address.offset.low==0) equal=false;
            else if (y == AddressKind::Sentinel && region.kind != RegionKind::Parameter &&
                region.alive == Liveness::Live && a.address.offset.bounded() &&
                a.address.offset.low >= 0 && a.address.offset.high < state.extent(region).low)
                equal = false;
        } else if (y == AddressKind::Region && (x == AddressKind::Null || x == AddressKind::Sentinel))
            return compare(state, op, b, a);
        if (!equal) return {};
        return op == K::punc_equalequal ? *equal : !*equal;
    }
    const auto x = state.interval(a), y = state.interval(b);
    if ((op==K::punc_equalequal || op==K::punc_exclamationequal) && builtin(a.type)==K::kw_u32 && builtin(b.type)==K::kw_u32 &&
        a.symbol && b.symbol && state.native_thread_observations.contains(a.symbol) && state.native_thread_observations.contains(b.symbol)) {
        const auto first=state.native_thread_observations.at(a.symbol),second=state.native_thread_observations.at(b.symbol);
        if (first==second) return op==K::punc_equalequal;
        // The original program thread is alive throughout child creation
        // and callback execution. Sibling numeric IDs can be reused after
        // termination before their handle is joined, so don't claim those
        // are always distinct.
        if (!first || !second) return op==K::punc_exclamationequal;
    }

    if (a.symbol && a.symbol==b.symbol && integer_width(builtin(a.type),program.target_layout.pointer_size)) {
        if (op==K::punc_equalequal || op==K::punc_lchevron_equal || op==K::punc_rchevron_equal) return true;
        if (op==K::punc_exclamationequal || op==K::punc_lchevron || op==K::punc_rchevron) return false;
    }
    if (a.symbol && b.symbol && state.proves_order(a.symbol,b.symbol,false)) {
        if (op==K::punc_lchevron_equal) return true;
        if (op==K::punc_rchevron) return false;
    }
    if (a.symbol && b.symbol && state.proves_order(a.symbol,b.symbol,true)) {
        if (op == K::punc_lchevron || op == K::punc_lchevron_equal || op == K::punc_exclamationequal) return true;
        if (op == K::punc_rchevron || op == K::punc_rchevron_equal || op == K::punc_equalequal) return false;
    }
    if (a.symbol && b.symbol && state.proves_order(b.symbol,a.symbol,true)) {
        if (op == K::punc_rchevron || op == K::punc_rchevron_equal || op == K::punc_exclamationequal) return true;
        if (op == K::punc_lchevron || op == K::punc_lchevron_equal || op == K::punc_equalequal) return false;
    }
    if (a.symbol && b.symbol && state.proves_order(a.symbol,b.symbol,false) &&
        state.proves_order(b.symbol,a.symbol,false)) {
        if (op==K::punc_equalequal || op==K::punc_lchevron_equal || op==K::punc_rchevron_equal) return true;
        if (op==K::punc_exclamationequal || op==K::punc_lchevron || op==K::punc_rchevron) return false;
    }
    const auto ak=builtin(a.type),bk=builtin(b.type);
    const auto pointer_size=program.target_layout.pointer_size;
    // Recomputing the same non-wrapping expression must not introduce a
    // fresh branch: x+1 and x+1 have identical mathematical values.
    if (ak==bk && integer_width(ak,pointer_size) && a.symbol && b.symbol &&
        (a.numeric_origin || b.numeric_origin)) {
        const auto lhs=affine_symbol(state,a.symbol),rhs=affine_symbol(state,b.symbol);
        if (lhs && rhs) if (const auto difference=affine_add(*lhs,*rhs,-1);
            difference && difference->terms.empty()) {
            switch(op) {
            case K::punc_equalequal:return difference->constant==0;
            case K::punc_exclamationequal:return difference->constant!=0;
            case K::punc_lchevron:return difference->constant<0;
            case K::punc_lchevron_equal:return difference->constant<=0;
            case K::punc_rchevron:return difference->constant>0;
            case K::punc_rchevron_equal:return difference->constant>=0;
            default:break;
            }
        }
    }
    if (ak==bk && wide_integer(ak,pointer_size)) {
        const auto left=affine_refined_range(state,a,ak,pointer_size),right=affine_refined_range(state,b,bk,pointer_size);
        switch (op) {
        case K::punc_equalequal:case K::punc_exclamationequal:
            if ((a.symbol && a.symbol==b.symbol) || (left.exact() && right.exact() && left.low==right.low))
                return op==K::punc_equalequal;
            if (left.high.slt(right.low) || right.high.slt(left.low)) return op==K::punc_exclamationequal;
            break;
        case K::punc_lchevron:
            if (left.high.slt(right.low)) return true;
            if (left.low.sge(right.high)) return false;
            break;
        case K::punc_lchevron_equal:
            if (left.high.sle(right.low)) return true;
            if (left.low.sgt(right.high)) return false;
            break;
        case K::punc_rchevron:case K::punc_rchevron_equal:return compare(state,reverse(op),b,a);
        default:break;
        }
        if (a.symbol && b.symbol && (a.numeric_origin || b.numeric_origin)) {
            const auto lhs=affine_symbol(state,a.symbol),rhs=affine_symbol(state,b.symbol);
            if (lhs && rhs) {
                if (op==K::punc_lchevron) {
                    if (affine_order(state,*lhs,*rhs,true)) return true;
                    if (affine_order(state,*rhs,*lhs)) return false;
                } else if (op==K::punc_lchevron_equal) {
                    if (affine_order(state,*lhs,*rhs)) return true;
                    if (affine_order(state,*rhs,*lhs,true)) return false;
                } else if (op==K::punc_equalequal || op==K::punc_exclamationequal) {
                    if (affine_equal(state,*lhs,*rhs)) return op==K::punc_equalequal;
                    if (affine_order(state,*lhs,*rhs,true) || affine_order(state,*rhs,*lhs,true))
                        return op==K::punc_exclamationequal;
                }
            }
        }
        return {};
    }
    if (ak==bk && same_object_type(a.type,b.type) && integer_width(ak,pointer_size))
        if (auto actual=compare_unary_scalar_relations(state,op,a.symbol,b.symbol)) {
            if (actual->true_inputs.empty()) return false;
            if (actual->false_inputs.empty()) return true;
        }
    if (op == K::punc_equalequal || op == K::punc_exclamationequal) {
        std::optional<bool> eq;
        if (a.symbol && a.symbol == b.symbol) eq = true;
        else if (x.exact() && y.exact()) eq = x.low == y.low;
        else if ((x.high_known && y.low_known && x.high < y.low) ||
                 (y.high_known && x.low_known && y.high < x.low)) eq = false;
        else if (ak==bk && same_object_type(a.type,b.type) && integer_width(ak,pointer_size) &&
            ((y.exact() && state.excludes_disjunctive_value(a.symbol,y.low)) ||
             (x.exact() && state.excludes_disjunctive_value(b.symbol,x.low)))) eq=false;
        if (eq) return op == K::punc_equalequal ? *eq : !*eq;
    } else if (op == K::punc_lchevron) {
        if (x.high_known && y.low_known && x.high < y.low) return true;
        if (x.low_known && y.high_known && x.low >= y.high) return false;
    } else if (op == K::punc_lchevron_equal) {
        if (x.high_known && y.low_known && x.high <= y.low) return true;
        if (x.low_known && y.high_known && x.low > y.high) return false;
    } else if (op == K::punc_rchevron || op == K::punc_rchevron_equal)
        return compare(state, reverse(op), b, a);
    return {};
}

bool Engine::assume(State& state, const Value& condition, bool truth, SourceSpan span) {
    const auto known = state.interval(condition);
    if (known.exact()) return (known.low != 0) == truth;
    if (condition.symbol) state.set_interval(condition.symbol,Interval::constant(truth));
    if (!condition.condition) {
        state.assumptions.push_back("condition at byte " + std::to_string(span.offset) + (truth ? " is true" : " is false"));
        return true;
    }
    auto op = condition.condition->operation;
    if (!truth) op = invert(op);
    auto a = state.symbols.at(condition.condition->left);
    auto b = state.symbols.at(condition.condition->right);
    if (auto actual = compare(state, op, a, b)) {
        if (*actual && !a.type.pointer_depth && !b.type.pointer_depth && same_object_type(a.type,b.type) &&
            integer_width(builtin(a.type),program.target_layout.pointer_size))
            record_integer_order(state,op,a.symbol,b.symbol);
        return *actual;
    }
    // A refinement can contradict an earlier order constraint even when
    // both comparisons were individually feasible. Such a branch has no
    // execution (e.g. count <= capacity, capacity < 16, count > 16).
    // Only check established same-type integer edges touching a refined
    // operand; never prune on an unknown interval or an assumed relation.
    const auto order_feasible=[&] {
        const auto contradiction=[&](const auto& edges,bool strict) {
            for (const auto& [lower,upper]:edges) {
                if (lower!=a.symbol && lower!=b.symbol && upper!=a.symbol && upper!=b.symbol) continue;
                const auto first=state.symbols.find(lower),second=state.symbols.find(upper);
                if (first==state.symbols.end() || second==state.symbols.end() ||
                    !same_object_type(first->second.type,second->second.type) || first->second.type.pointer_depth ||
                    !integer_width(builtin(first->second.type),program.target_layout.pointer_size)) continue;
                const auto low=state.interval(first->second),high=state.interval(second->second);
                if (low.low_known && high.high_known && (strict?low.low>=high.high:low.low>high.high)) return true;
            }
            return false;
        };
        if (contradiction(state.less_equal,false) || contradiction(state.strict_less,true)) return false;
        // Immutable arithmetic results may have been bounded by an earlier
        // branch of an allocator, then one of their operands is refined.
        // Check the refined symbols and their derived arithmetic values;
        // if a certified lower bound exceeds the current upper bound, the
        // branch is impossible rather than a too-small live allocation.
        std::set<Id> affected;
        if (a.symbol) affected.insert(a.symbol);
        if (b.symbol) affected.insert(b.symbol);
        for (const auto& [id,value]:state.symbols)
            if (value.numeric_origin && value.numeric_origin->no_wrap &&
                (affected.contains(value.numeric_origin->left) || affected.contains(value.numeric_origin->right)))
                affected.insert(id);
        for (const auto id:affected) {
            const auto found=state.symbols.find(id);
            if (found==state.symbols.end() || found->second.type.pointer_depth ||
                !integer_width(builtin(found->second.type),program.target_layout.pointer_size)) continue;
            const auto range=state.interval(found->second);
            if (range.high_known && range.high>=0 && range.high<std::numeric_limits<i64>::max() &&
                proven_integer_at_least(state,id,range.high+1,true)) return false;
        }
        return true;
    };
    if (!a.type.pointer_depth && !b.type.pointer_depth && same_object_type(a.type,b.type) &&
        integer_width(builtin(a.type),program.target_layout.pointer_size))
        if (auto actual=compare_unary_scalar_relations(state,op,a.symbol,b.symbol)) {
            if (actual->true_inputs.empty() || !state.refine_disjunction(actual->input,std::move(actual->true_inputs))) return false;
            record_integer_order(state,op,a.symbol,b.symbol);
            state.assumptions.push_back("checked unary scalar relation refined by comparison");
            return order_feasible();
        }
    if (a.type.pointer_depth || b.type.pointer_depth) {
        const auto opaque_base = [&](const Value& value) {
            const auto& address = value.address;
            if (value.type.pointer_depth != 1 || address.kind != AddressKind::Region ||
                address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low != 0)
                return false;
            const auto& region = state.regions.at(address.region);
            return region.kind == RegionKind::External &&
                std::any_of(program.abstract_fields.begin(),program.abstract_fields.end(),
                    [&](const auto& field){return field.owner == value.type.class_type;});
        };
        if (op == K::punc_exclamationequal && a.type.class_type == b.type.class_type &&
            opaque_base(a) && opaque_base(b) && a.address.region != b.address.region) {
            state.abstract_distinct.insert(pair(a.address.region,b.address.region));
            return true;
        }
        if (kind(state,a.address)==AddressKind::Sentinel) std::swap(a,b);
        if (kind(state,b.address)==AddressKind::Sentinel && a.address.kind==AddressKind::Region &&
            !a.address.offset_symbol && !a.address.sum_member && a.address.offset.exact() && a.address.offset.low==0 &&
            (op==K::punc_equalequal || op==K::punc_exclamationequal)) {
            auto& region=state.regions.at(a.address.region);
            const bool sentinel=op==K::punc_equalequal;
            if ((region.all_ones_address && *region.all_ones_address!=sentinel) || (sentinel && region.nullness==Nullness::Null)) return false;
            region.all_ones_address=sentinel;
            if (sentinel) region.nullness=Nullness::NonNull;
            state.assumptions.push_back(describe_region(state,a.address.region)+(sentinel?" has the all-ones native address representation":" excludes the all-ones native address representation"));
            return true;
        }
        if (kind(state,b.address) != AddressKind::Null) std::swap(a,b);
        if (kind(state,b.address) == AddressKind::Null && a.address.kind == AddressKind::Region &&
            a.address.offset.exact() && a.address.offset.low == 0 &&
            (op == K::punc_equalequal || op == K::punc_exclamationequal)) {
            auto& region = state.regions.at(a.address.region);
            region.nullness = op == K::punc_equalequal ? Nullness::Null : Nullness::NonNull;
            state.assumptions.push_back(describe_region(state,a.address.region) +
                (region.nullness == Nullness::Null ? " is null" : " is non-null"));
            return true;
        }
    } else {
        if (same_object_type(a.type,b.type) && integer_width(builtin(a.type),program.target_layout.pointer_size))
            record_integer_order(state,op,a.symbol,b.symbol);
        const auto ak=builtin(a.type),bk=builtin(b.type);
        const auto pointer_size=program.target_layout.pointer_size;
        if (ak==bk && wide_integer(ak,pointer_size)) {
            auto x=mathematical_range(state,a,ak,pointer_size),y=mathematical_range(state,b,bk,pointer_size);
            if (!y.exact() && x.exact()) {std::swap(a,b);std::swap(x,y);op=reverse(op);}
            if (a.symbol && y.exact()) {
                const auto n=y.low,one=math_integer(1);
                const auto upper=[&](const auto& v){x.high=math_min(x.high,v);};
                const auto lower=[&](const auto& v){x.low=math_max(x.low,v);};
                switch (op) {
                case K::punc_equalequal:upper(n);lower(n);break;
                case K::punc_exclamationequal:
                    if (x.low==n) lower(n+one);
                    if (x.high==n) upper(n-one);
                    break;
                case K::punc_lchevron:upper(n-one);break;
                case K::punc_lchevron_equal:upper(n);break;
                case K::punc_rchevron:lower(n+one);break;
                case K::punc_rchevron_equal:lower(n);break;
                default:break;
                }
                if (x.low.sgt(x.high)) return false;
                set_math_range(state.symbols.at(a.symbol),x);
                state.set_interval(a.symbol,project_math(x));
                state.assumptions.push_back("wide integer #"+std::to_string(a.symbol)+" refined by comparison");
                return order_feasible();
            }
            // Both bounds can be symbolic. An order comparison still
            // narrows the endpoints of both mathematical ranges.
            if (a.symbol && b.symbol && !x.exact() && !y.exact()) {
                if (op==K::punc_rchevron || op==K::punc_rchevron_equal) {std::swap(a,b);std::swap(x,y);op=reverse(op);}
                bool refined=false;
                if (op==K::punc_lchevron || op==K::punc_lchevron_equal) {
                    const auto delta=math_integer(op==K::punc_lchevron?1:0);
                    x.high=math_min(x.high,y.high-delta);
                    y.low=math_max(y.low,x.low+delta);
                    refined=true;
                } else if (op==K::punc_equalequal) {
                    x.low=y.low=math_max(x.low,y.low);
                    x.high=y.high=math_min(x.high,y.high);
                    refined=true;
                }
                if (refined) {
                    if (x.low.sgt(x.high) || y.low.sgt(y.high)) return false;
                    set_math_range(state.symbols.at(a.symbol),x);state.set_interval(a.symbol,project_math(x));
                    set_math_range(state.symbols.at(b.symbol),y);state.set_interval(b.symbol,project_math(y));
                }
            }
            state.assumptions.push_back("wide comparison at byte "+std::to_string(span.offset)+(truth?" is true":" is false"));
            return order_feasible();
        }
        auto x = state.interval(a), y = state.interval(b);
        if (!y.exact() && x.exact()) { std::swap(a,b); std::swap(x,y); op = reverse(op); }
        if (a.symbol && y.exact()) {
            const auto value = y.low;
            if (op==K::punc_exclamationequal && ak==bk && same_object_type(a.type,b.type) &&
                (state.integer_disjunctions.contains(a.symbol) || state.scalar_relation_mentions(a.symbol))) {
                if (!state.exclude_disjunctive_value(a.symbol,value)) return false;
                state.assumptions.push_back("value #"+std::to_string(a.symbol)+" excludes "+std::to_string(value));
                return order_feasible();
            }
            auto upper = [&](i64 v) { x.high = x.high_known ? std::min(x.high,v) : v; x.high_known = true; };
            auto lower = [&](i64 v) { x.low = x.low_known ? std::max(x.low,v) : v; x.low_known = true; };
            switch (op) {
            case K::punc_equalequal: upper(value); lower(value); break;
            case K::punc_exclamationequal:
                if (x.low_known && value==x.low && value!=maximum) lower(value+1);
                if (x.high_known && value==x.high && value!=minimum) upper(value-1);
                break;
            case K::punc_lchevron: if (value == minimum) return false; upper(value-1); break;
            case K::punc_lchevron_equal: upper(value); break;
            case K::punc_rchevron: if (value == maximum) break; lower(value+1); break;
            case K::punc_rchevron_equal: lower(value); break;
            default: break; // an exclusion need not be representable by one interval
            }
            if (x.bounded() && x.low > x.high) return false;
            if (!state.narrow_interval(a.symbol,x)) return false;
            state.assumptions.push_back("value #" + std::to_string(a.symbol) + " refined to " + describe(state,a));
            return order_feasible();
        }
        if (a.symbol && b.symbol && !x.exact() && !y.exact()) {
            if (op==K::punc_rchevron || op==K::punc_rchevron_equal) {std::swap(a,b);std::swap(x,y);op=reverse(op);}
            const auto upper=[](Interval& target,i64 value) {target.high=target.high_known?std::min(target.high,value):value;target.high_known=true;};
            const auto lower=[](Interval& target,i64 value) {target.low=target.low_known?std::max(target.low,value):value;target.low_known=true;};
            bool refined=false;
            if (op==K::punc_lchevron || op==K::punc_lchevron_equal) {
                const bool strict=op==K::punc_lchevron;
                if (y.high_known) {if (strict && y.high==minimum) return false;upper(x,y.high-(strict?1:0));}
                if (x.low_known) {if (strict && x.low==maximum) return false;lower(y,x.low+(strict?1:0));}
                refined=true;
            } else if (op==K::punc_equalequal) {
                if (x.low_known) lower(y,x.low);
                if (y.low_known) lower(x,y.low);
                if (x.high_known) upper(y,x.high);
                if (y.high_known) upper(x,y.high);
                refined=true;
            }
            if (refined) {
                if ((x.bounded() && x.low>x.high) || (y.bounded() && y.low>y.high)) return false;
                if (!state.narrow_interval(a.symbol,x) || !state.narrow_interval(b.symbol,y)) return false;
            }
        }
    }
    state.assumptions.push_back("comparison at byte " + std::to_string(span.offset) +
        (truth ? " is true" : " is false"));
    return a.type.pointer_depth || b.type.pointer_depth || order_feasible();
}

Value Engine::binary(State& state, const I& ins, const Value& a, const Value& b) {
    Value value;
    value.type = ins.type;
    value.range = numeric_type_range(ins.type);
    if (relation(ins.operation)) value.abstract_origin = a.abstract_origin.file ? a.abstract_origin : b.abstract_origin;
    const auto ak=builtin(a.type),bk=builtin(b.type);
    const auto pointer_size=program.target_layout.pointer_size;
    using ExpressionKey=std::array<u64,6>;
    const auto expression_key=[&](K operation)->std::optional<ExpressionKey> {
        if (!state.running_program || state.infer_requirements || state.integer_expression_correlation_disabled ||
            scalar_partition_probe_depth || retry_trace || independent_object_inference_probe_depth ||
            ak!=bk || a.type.pointer_depth || b.type.pointer_depth || a.type.reference_access || b.type.reference_access ||
            !same_object_type(a.type,b.type) || !integer_width(ak,pointer_size) || integer_width(ak,pointer_size)>64 ||
            (operation!=K::punc_plus && operation!=K::punc_minus && operation!=K::punc_equalequal && operation!=K::punc_exclamationequal)) return {};
        if ((operation==K::punc_plus || operation==K::punc_minus) && !same_object_type(a.type,ins.type)) return {};
        const auto operand=[&](const Value& v)->std::optional<std::array<u64,2>> {
            // Fixed literal bits can be freshly materialized on each evaluation.
            // Other values must retain their exact immutable identity, not merely
            // have coincidentally equal current intervals.
            if (v.integer_bits || !v.symbol) {
                if (auto bits=exact_integer(v,state.interval(v),ak,pointer_size))
                    return std::array<u64,2>{0,bits->getZExtValue()};
                return {};
            }
            const auto prior=state.symbols.find(v.symbol);
            if (prior==state.symbols.end() || !same_object_type(prior->second.type,v.type) || prior->second.type.pointer_depth) return {};
            return std::array<u64,2>{1,v.symbol};
        };
        auto x=operand(a),y=operand(b);
        if (!x || !y) return {};
        if (operation!=K::punc_minus && *y<*x) std::swap(x,y);
        return ExpressionKey{static_cast<u64>(ak),static_cast<u64>(operation),(*x)[0],(*x)[1],(*y)[0],(*y)[1]};
    };
    const auto key=expression_key(ins.operation);
    const auto correlated=[&](const std::optional<ExpressionKey>& phrase)->std::optional<Value> {
        if (!phrase) return {};
        const auto known=state.integer_expression_values.find(*phrase);
        if (known==state.integer_expression_values.end()) return {};
        const auto value=state.symbols.find(known->second);
        if (value==state.symbols.end() || !same_object_type(value->second.type,ins.type)) return {};
        return value->second;
    };
    const auto remember_expression=[&](Value v,bool checked) {
        if (checked && key) if (auto existing=correlated(key)) return *existing;
        auto remembered=state.remember(std::move(v));
        if (checked && key && state.integer_expression_values.size()<256)
            state.integer_expression_values.emplace(*key,remembered.symbol);
        return remembered;
    };
    bool checked_arithmetic=false;
    const bool unsigned_origin=ak==bk && ak==builtin(ins.type) && a.symbol && b.symbol &&
        !a.type.pointer_depth && !b.type.pointer_depth && integer_width(ak,pointer_size) && !signed_integer_kind(ak);
    if (unsigned_origin && (ins.operation==K::punc_plus || ins.operation==K::punc_minus ||
        ins.operation==K::punc_star || ins.operation==K::punc_percent || ins.operation==K::punc_ampersand))
        value.numeric_origin=Value::NumericOrigin{ins.operation,a.symbol,b.symbol,false};
    const auto remember_numeric=[&](Value v) {
        auto remembered=remember_expression(std::move(v),checked_arithmetic);
        if (remembered.numeric_origin && remembered.numeric_origin->no_wrap) {
            // Non-wrapping unsigned arithmetic gives mathematical order
            // facts even if operand intervals become sharper later.
            const auto operation=remembered.numeric_origin->operation;
            if (operation==K::punc_percent) state.strict_less.emplace(remembered.symbol,b.symbol);
            else if (operation==K::punc_plus) {
                const auto left=state.interval(a),right=state.interval(b);
                (right.low_known && right.low>0 ? state.strict_less : state.less_equal).emplace(a.symbol,remembered.symbol);
                (left.low_known && left.low>0 ? state.strict_less : state.less_equal).emplace(b.symbol,remembered.symbol);
            } else if (operation==K::punc_minus) {
                const auto right=state.interval(b);
                (right.low_known && right.low>0 ? state.strict_less : state.less_equal).emplace(remembered.symbol,a.symbol);
            }
        }
        return remembered;
    };
    // A caller may already have established the bit-test which a foreign
    // contract repeats. Recomputing x & (x - 1) must retain that fact,
    // rather than introduce a new unconstrained result.
    if (unsigned_origin && ins.operation==K::punc_ampersand) {
        // A masked test of the same immutable scalar with the same exact
        // mask has the same result. Preserve branch facts when a native model
        // tests an observed mode and its ordinary caller repeats the test.
        const auto exact_a=exact_integer(a,state.interval(a),ak,pointer_size);
        const auto exact_b=exact_integer(b,state.interval(b),bk,pointer_size);
        if (bool(exact_a)!=bool(exact_b)) {
            const auto& input=exact_a?b:a;
            const auto& mask=exact_a?*exact_a:*exact_b;
            const auto matching_mask=[&](Id symbol) {
                const auto* operand=symbol_value(state,symbol);
                if (!operand || !same_object_type(operand->type,input.type) || operand->type.pointer_depth) return false;
                const auto bits=exact_integer(*operand,state.interval(*operand),ak,pointer_size);
                return bits && *bits==mask;
            };
            for (const auto& [symbol,candidate]:state.symbols) {
                if (!candidate.numeric_origin || candidate.type!=ins.type) continue;
                const auto& origin=*candidate.numeric_origin;
                if (origin.operation!=K::punc_ampersand) continue;
                if ((origin.left==input.symbol && matching_mask(origin.right)) ||
                    (origin.right==input.symbol && matching_mask(origin.left))) return candidate;
            }
        }
        const auto cleared_low_bit=[&](const Value& number,const Value& decrement) {
            if (!decrement.numeric_origin) return false;
            const auto& origin=*decrement.numeric_origin;
            if (origin.operation!=K::punc_minus || origin.left!=number.symbol) return false;
            const auto* one=symbol_value(state,origin.right);
            return one && same_object_type(one->type,number.type) &&
                math_constant(state,*one,ak,pointer_size,math_integer(1)) &&
                positive_power_of_two(state,number,ak,pointer_size);
        };
        if (cleared_low_bit(a,b) || cleared_low_bit(b,a)) {
            value.range=Interval::constant(0);
            return remember_numeric(std::move(value));
        }
    }
    if (unsigned_origin && ins.operation==K::punc_percent &&
        aligned_extent(state,a,b,ak,pointer_size)) {
        value.range=Interval::constant(0);
        value.numeric_origin->no_wrap=true;
        return remember_numeric(std::move(value));
    }
    if (floating(ak) || floating(bk)) {
        if (ak!=bk || !floating(ak)) fail(ins.span,"floating proof requires matching operand formats");
        if (relation(ins.operation)) {
            // Unknown floats cannot be compared by symbolic identity (NaN
            // is not equal to itself). Do not apply integer refinements.
            if (a.float_bits && b.float_bits) {
                const auto cmp=exact_float(ak,*a.float_bits).compare(exact_float(bk,*b.float_bits));
                const bool unordered=cmp==llvm::APFloat::cmpUnordered;
                switch (ins.operation) {
                case K::punc_equalequal: value.range=Interval::constant(cmp==llvm::APFloat::cmpEqual); break;
                case K::punc_exclamationequal: value.range=Interval::constant(cmp!=llvm::APFloat::cmpEqual); break;
                case K::punc_lchevron: value.range=Interval::constant(cmp==llvm::APFloat::cmpLessThan); break;
                case K::punc_lchevron_equal: value.range=Interval::constant(!unordered && cmp!=llvm::APFloat::cmpGreaterThan); break;
                case K::punc_rchevron: value.range=Interval::constant(cmp==llvm::APFloat::cmpGreaterThan); break;
                case K::punc_rchevron_equal: value.range=Interval::constant(!unordered && cmp!=llvm::APFloat::cmpLessThan); break;
                default:break;
                }
            }
        } else {
            if (ins.operation!=K::punc_plus && ins.operation!=K::punc_minus && ins.operation!=K::punc_star && ins.operation!=K::punc_slash)
                fail(ins.span,"unsupported floating operation");
            // IEEE arithmetic is defined for all operand bit patterns,
            // including infinity, NaN and division by zero.
            if (a.float_bits && b.float_bits) {
                auto x=exact_float(ak,*a.float_bits);const auto y=exact_float(bk,*b.float_bits);
                constexpr auto round=llvm::APFloat::rmNearestTiesToEven;
                switch (ins.operation) {
                case K::punc_plus:x.add(y,round);break;
                case K::punc_minus:x.subtract(y,round);break;
                case K::punc_star:x.multiply(y,round);break;
                case K::punc_slash:x.divide(y,round);break;
                default:break;
                }
                value.float_bits=x.bitcastToAPInt().getZExtValue();
            }
        }
        return state.remember(value);
    }
    const auto ai=exact_integer(a,state.interval(a),ak,program.target_layout.pointer_size);
    const auto bi=exact_integer(b,state.interval(b),bk,program.target_layout.pointer_size);
    // Integer identities retain the originating symbol and all its
    // branch refinements. Replacing x with a fresh interval for x + 0
    // loses relational bounds (e.g. an induction index < its limit).
    if (!a.type.pointer_depth && !b.type.pointer_depth &&
        ak==bk && ak==builtin(ins.type) && integer_width(ak,pointer_size) &&
        same_object_type(a.type,b.type) && same_object_type(a.type,ins.type)) {
        const auto preserve=[&](Value operand) {operand.type=ins.type;return operand;};
        if (ins.operation==K::punc_plus && ai && ai->isZero()) return preserve(b);
        if ((ins.operation==K::punc_plus || ins.operation==K::punc_minus) && bi && bi->isZero()) return preserve(a);
        if (ins.operation==K::punc_star && ai && ai->isOne()) return preserve(b);
        if (ins.operation==K::punc_star && bi && bi->isOne()) return preserve(a);
    }
    if (ai && bi) {
        const auto sign=signed_integer_kind(ak);const auto& x=*ai;const auto& y=*bi;
        const auto same=x.getBitWidth()==y.getBitWidth() && ak==bk;
        if (relation(ins.operation) && same) {
            const bool less=sign?x.slt(y):x.ult(y),greater=sign?x.sgt(y):x.ugt(y);
            switch(ins.operation) {
            case K::punc_equalequal:value.range=Interval::constant(x==y);break;
            case K::punc_exclamationequal:value.range=Interval::constant(x!=y);break;
            case K::punc_lchevron:value.range=Interval::constant(less);break;
            case K::punc_lchevron_equal:value.range=Interval::constant(!greater);break;
            case K::punc_rchevron:value.range=Interval::constant(greater);break;
            case K::punc_rchevron_equal:value.range=Interval::constant(!less);break;
            default:break;
            }
            if (value.range.exact()) record_integer_order(state,value.range.low?ins.operation:invert(ins.operation),a.symbol,b.symbol);
            return state.remember(value);
        }
        llvm::APInt bits=x;bool overflow=false,handled=true;
        if (ins.operation==K::punc_lchevron_lchevron || ins.operation==K::punc_rchevron_rchevron) {
            const auto width=x.getBitWidth();
            if ((signed_integer_kind(bk) && y.isNegative()) || y.getLimitedValue(width)>=width)
                fail(ins.span,"shift count is not proved to be within the operand width");
            const auto amount=static_cast<unsigned>(y.getLimitedValue(width));
            bits=ins.operation==K::punc_lchevron_lchevron?x.shl(amount):(sign?x.ashr(amount):x.lshr(amount));
        } else if (same) switch (ins.operation) {
            case K::punc_plus:bits=sign?x.sadd_ov(y,overflow):x+y;break;
            case K::punc_minus:bits=sign?x.ssub_ov(y,overflow):x-y;break;
            case K::punc_star:bits=sign?x.smul_ov(y,overflow):x*y;break;
            case K::punc_slash:case K::punc_percent:
                if (y.isZero()) fail(ins.span,"division requires a proven nonzero divisor");
                if (sign && x.isMinSignedValue() && y.isAllOnes()) fail(ins.span,"signed division requires a representable quotient");
                bits=ins.operation==K::punc_slash?(sign?x.sdiv(y):x.udiv(y)):(sign?x.srem(y):x.urem(y));break;
            case K::punc_ampersand:bits=x&y;break;
            case K::punc_pipe:bits=x|y;break;
            case K::punc_caret:bits=x^y;break;
            default:handled=false;break;
        } else handled=false;
        if (handled) {
            if (overflow) fail(ins.span,"signed arithmetic requires proof that its result is representable");
            if (value.numeric_origin) {
                bool unsigned_overflow=false;
                if (ins.operation==K::punc_plus) { (void)x.uadd_ov(y,unsigned_overflow); }
                else if (ins.operation==K::punc_minus) unsigned_overflow=x.ult(y);
                else if (ins.operation==K::punc_star) { (void)x.umul_ov(y,unsigned_overflow); }
                value.numeric_origin->no_wrap=!unsigned_overflow;
            }
            checked_arithmetic=(ins.operation==K::punc_plus || ins.operation==K::punc_minus) &&
                (sign || (value.numeric_origin && value.numeric_origin->no_wrap));
            set_exact_integer(value,bits,signed_integer_kind(builtin(ins.type)));
            return remember_numeric(std::move(value));
        }
    }
    if (relation(ins.operation)) {
        // Rechecking a predicate over the same immutable operands retains
        // its true OR false branch, including holes not representable by an
        // interval (e.g. x != 2). The opposite predicate has the opposite bit.
        if (auto existing=correlated(key)) return *existing;
        if (key && (ins.operation==K::punc_equalequal || ins.operation==K::punc_exclamationequal))
            if (auto opposite=correlated(expression_key(invert(ins.operation)))) {
                const auto known=state.interval(*opposite);
                if (known.exact()) {
                    value.range=Interval::constant(!known.low);
                    return remember_expression(std::move(value),true);
                }
            }
        if (auto known = compare(state, ins.operation, a, b)) {
            value.range = Interval::constant(*known);
            // A proved comparison is still useful as an immutable order
            // witness, even if its exact boolean never forks a path.
            if (!a.type.pointer_depth && !b.type.pointer_depth && ak==bk && integer_width(ak,pointer_size))
                record_integer_order(state,*known?ins.operation:invert(ins.operation),a.symbol,b.symbol);
        } else if (a.symbol && b.symbol)
            value.condition = Value::Condition{ins.operation,a.symbol,b.symbol};
        return remember_expression(std::move(value),true);
    }
    if (ins.operation==K::punc_caret && builtin(ins.type)==K::kw_bool) {
        auto x=state.interval(a), y=state.interval(b);
        if (x.exact() && y.exact()) value.range=Interval::constant((x.low!=0)!=(y.low!=0));
        else if (y.exact() && a.condition) {
            value.condition=a.condition;
            if (y.low) value.condition->operation=invert(value.condition->operation);
        } else if (x.exact() && b.condition) {
            value.condition=b.condition;
            if (x.low) value.condition->operation=invert(value.condition->operation);
        }
        return state.remember(value);
    }
    // A numeric result is refined only when representable in the declared
    // type. Division/shift have additional undefined-behavior obligations.
    if (a.type.pointer_depth || b.type.pointer_depth) {
        if (ins.operation != K::punc_minus || !a.type.pointer_depth || !b.type.pointer_depth ||
            !same_object_type(a.type,b.type) || builtin(ins.type)!=K::kw_ptrdiff)
            fail(ins.span,"pointer arithmetic other than a modeled offset is not proved");
        if (a.address.kind==AddressKind::Null && b.address.kind==AddressKind::Null) {
            value.range=Interval::constant(0);
            return state.remember(value);
        }
        if (a.address.kind!=AddressKind::Region || b.address.kind!=AddressKind::Region ||
            a.address.region!=b.address.region || a.address.sum_member || b.address.sum_member ||
            a.address.offset_symbol || b.address.offset_symbol ||
            !a.address.offset.exact() || !b.address.offset.exact())
            fail(ins.span,"pointer difference requires proved common object provenance and element offsets");
        const auto& region=state.regions.at(a.address.region);
        auto element=ins.operand_type; element.remove_pointers(); element.reference_access=0;
        auto width=size(element);
        auto object=region.object_type;
        const auto* cls=program.find(object.class_type);
        if (!object.pointer_depth && cls && cls->array_element.class_type) object=cls->array_element;
        const bool typed=(region.kind==RegionKind::Stack || region.kind==RegionKind::Global) && same_object_type(object,element);
        const bool bytes=region.declared_bytes && builtin(element)==K::kw_u08;
        const auto extent=state.extent(region);
        const auto x=a.address.offset.low, y=b.address.offset.low;
        if (region.alive!=Liveness::Live || region.discarded_range || region.nullness!=Nullness::NonNull ||
            (!typed && !bytes) || !width || *width<=0 || !extent.low_known ||
            x<0 || y<0 || x>extent.low || y>extent.low || x%*width || y%*width)
            fail(ins.span,"pointer difference requires live elements of the same array or object");
        // Both nonnegative byte offsets fit i64, so subtraction can be
        // represented before scaling by the actual element width.
        const auto difference=(x-y) / *width;
        if (!value.range.bounded() || difference<value.range.low || difference>value.range.high)
            fail(ins.span,"pointer difference is not representable in ptrdiff");
        value.range=Interval::constant(difference);
        return state.remember(value);
    }
    const auto x = state.interval(a), y = state.interval(b);
    const auto kind = builtin(ins.operand_type);
    const bool signed_integer = kind==K::kw_i08 || kind==K::kw_i16 || kind==K::kw_i32 ||
        kind==K::kw_i64 || kind==K::kw_i128 || kind==K::kw_ptrdiff;
    const auto obligation = [&](std::string message) {
        if (!state.infer_requirements) fail(ins.span,std::move(message));
        state.require(std::move(message) + " at byte " + std::to_string(ins.span.offset),ins.span);
    };
    if (ak==bk && (wide_integer(ak,pointer_size) || ak==K::kw_usize || ak==K::kw_u32) && builtin(ins.type)==ak) {
        const auto width=integer_width(ak,pointer_size);
        const auto domain=integer_domain(ak,width);
        const bool bound_arithmetic=!signed_integer && (ins.operation==K::punc_plus || ins.operation==K::punc_star || ins.operation==K::punc_minus);
        const auto x=bound_arithmetic?affine_refined_range(state,a,ak,pointer_size):mathematical_range(state,a,ak,pointer_size);
        const auto y=bound_arithmetic?affine_refined_range(state,b,bk,pointer_size):mathematical_range(state,b,bk,pointer_size);
        const auto zero=math_integer(0),one=math_integer(1),minus_one=math_integer(-1);
        const auto includes=[](const MathRange& r,const llvm::APInt& n){return r.low.sle(n) && r.high.sge(n);};
        const auto extrema=[](const auto& a,const auto& b,const auto& c,const auto& d)->MathRange {
            return {math_min(math_min(a,b),math_min(c,d)),math_max(math_max(a,b),math_max(c,d))};
        };
        std::optional<MathRange> result;
        switch (ins.operation) {
        case K::punc_plus:result=MathRange{x.low+y.low,x.high+y.high};break;
        case K::punc_minus:result=MathRange{x.low-y.high,x.high-y.low};break;
        case K::punc_star:result=extrema(x.low*y.low,x.low*y.high,x.high*y.low,x.high*y.high);break;
        case K::punc_slash:case K::punc_percent:
            if (includes(y,zero)) obligation("division requires a proven nonzero divisor");
            else if (signed_integer && includes(x,domain.low) && includes(y,minus_one))
                obligation("signed division requires a representable quotient");
            else if (ins.operation==K::punc_slash)
                result=extrema(x.low.sdiv(y.low),x.low.sdiv(y.high),x.high.sdiv(y.low),x.high.sdiv(y.high));
            else {
                const auto magnitude=math_max(y.low.abs(),y.high.abs())-one;
                result=MathRange{x.low.isNegative()?math_max(x.low,-magnitude):zero,
                    x.high.isStrictlyPositive()?math_min(x.high,magnitude):zero};
            }
            break;
        default:break;
        }
        if (result) {
            if (!signed_integer && ins.operation==K::punc_minus && a.symbol && b.symbol) {
                if (state.proves_order(b.symbol,a.symbol,true)) result->low=math_max(result->low,one);
                else if (state.proves_order(b.symbol,a.symbol,false)) result->low=math_max(result->low,zero);
            }
            if (!signed_integer && ins.operation==K::punc_plus && guarded_unsigned_sum(state,a,b,ak,pointer_size,domain))
                result->high=math_min(result->high,domain.high);
            if (within_math(*result,domain)) {
                checked_arithmetic=ins.operation==K::punc_plus || ins.operation==K::punc_minus;
                if (value.numeric_origin) value.numeric_origin->no_wrap=true;
                set_math_range(value,*result);
            } else if (signed_integer) obligation("signed arithmetic requires proof that its result is representable");
            return remember_numeric(std::move(value));
        }
        if (ins.operation==K::punc_slash || ins.operation==K::punc_percent)
            return state.remember(value); // failed obligation; never assume a quotient
    }
    auto candidate = Interval{};
    if (ins.operation == K::punc_plus && x.bounded() && y.bounded()) {
        auto lo = add(x.low,y.low), hi = add(x.high,y.high);
        if (lo && hi) candidate = {*lo,*hi};
    } else if (ins.operation == K::punc_minus && x.bounded() && y.bounded() && y.low != minimum && y.high != minimum) {
        auto lo = add(x.low,-y.high), hi = add(x.high,-y.low);
        if (lo && hi) candidate = {*lo,*hi};
    } else if (ins.operation == K::punc_star && x.bounded() && y.bounded() && x.low >= 0 && y.low >= 0) {
        auto lo = multiply_nonnegative(x.low,y.low), hi = multiply_nonnegative(x.high,y.high);
        if (lo && hi) candidate = {*lo,*hi};
    } else if (ins.operation == K::punc_slash || ins.operation == K::punc_percent) {
        const bool nonzero = (y.low_known && y.low>0) || (y.high_known && y.high<0);
        if (!nonzero) obligation("division requires a proven nonzero divisor");
        const auto limits = numeric_type_range(ins.operand_type);
        const bool overflow = signed_integer && (!limits.low_known ||
            ((!x.low_known || x.low<=limits.low) && (!x.high_known || x.high>=limits.low) &&
             (!y.low_known || y.low<=-1) && (!y.high_known || y.high>=-1)));
        if (overflow) obligation("signed division requires a representable quotient");
        if (nonzero && !overflow && x.exact() && y.exact() && !(x.low == minimum && y.low == -1))
            candidate = Interval::constant(ins.operation == K::punc_slash ? x.low / y.low : x.low % y.low);
    } else if (ins.operation == K::punc_lchevron_lchevron || ins.operation == K::punc_rchevron_rchevron) {
        auto bytes = size(ins.operand_type);
        if (!bytes || !y.bounded() || y.low < 0 || y.high >= *bytes * 8)
            fail(ins.span, "shift count is not proved to be within the operand width");
    }
    const auto result_range = value.range;
    const bool representable=candidate.bounded() &&
        (!result_range.low_known || candidate.low>=result_range.low) &&
        (!result_range.high_known || candidate.high<=result_range.high);
    if (signed_integer && (ins.operation==K::punc_plus || ins.operation==K::punc_minus || ins.operation==K::punc_star) &&
        (!result_range.bounded() || !representable))
        obligation("signed arithmetic requires proof that its result is representable");
    if (representable) {
        checked_arithmetic=ins.operation==K::punc_plus || ins.operation==K::punc_minus;
        value.range=candidate;
        if (value.numeric_origin) value.numeric_origin->no_wrap=true;
    }
    return remember_numeric(std::move(value));
}

Value Engine::convert(State& state, const I& ins, const Value& source) {
    const auto target_kind=builtin(ins.type),source_kind=builtin(source.type);
    // All pointer-to-integral bit representations, including truncated
    // fragments, lose address identity. A bool truth result is not address
    // bits. Revoke the additional witness before any numeric conversion.
    if (source.type.pointer_depth && !ins.type.pointer_depth && target_kind!=K::kw_bool &&
        integer_width(target_kind,program.target_layout.pointer_size))
        expose_native_arguments(state,{source},0,true);
    const auto remember_integer_conversion=[&](Value converted) {
        auto result=state.remember(std::move(converted));
        const auto pointer_size=program.target_layout.pointer_size;
        const auto target_width=integer_width(target_kind,pointer_size);
        if (source.symbol && result.symbol && !source.type.pointer_depth && !result.type.pointer_depth &&
            target_kind!=K::kw_bool && integer_width(source_kind,pointer_size) && target_width &&
            within_math(mathematical_range(state,source,source_kind,pointer_size),integer_domain(target_kind,target_width))) {
            // Value-preserving integer conversions keep mathematical
            // identity, without granting the old resource-generation token
            // or changing the native return's actual bit representation.
            state.less_equal.emplace(source.symbol,result.symbol);state.less_equal.emplace(result.symbol,source.symbol);
            if (const auto atom=state.native_window_class_encodings.find(source.symbol);
                atom!=state.native_window_class_encodings.end() && state.native_window_classes.contains(atom->second))
                state.native_window_class_encodings.emplace(result.symbol,atom->second);
        }
        // Only a live observed atom, preserved through its nonlossy integer
        // casts, can become the encoded WCHAR* Win32 atom argument. This is
        // not an address or a general integer-to-pointer memory capability.
        if (result.type.pointer_depth==1 && !result.type.mutable_pointee() && !result.type.reference_access &&
            builtin(Type{result.type.class_type})==K::kw_wchar && !source.type.pointer_depth && source.symbol &&
            result.address.kind==AddressKind::Unknown) {
            const auto atom=state.native_window_class_encodings.find(source.symbol);
            const auto known=state.interval(source);
            if (atom!=state.native_window_class_encodings.end() && state.native_window_classes.contains(atom->second) &&
                known.bounded() && known.low>0 && known.high<=65535)
                state.native_window_class_encodings.emplace(result.symbol,atom->second);
        }
        return result;
    };
    if (floating(target_kind) || floating(source_kind)) {
        Value out;out.type=ins.type;out.range=numeric_type_range(ins.type);
        if (floating(target_kind)) {
            if (floating(source_kind) && source.float_bits) {
                auto number=exact_float(source_kind,*source.float_bits);bool loses=false;
                number.convert(float_semantics(target_kind),llvm::APFloat::rmNearestTiesToEven,&loses);
                out.float_bits=number.bitcastToAPInt().getZExtValue();
            } else if (!floating(source_kind) && !source.type.pointer_depth) {
                if (auto integer=exact_integer(source,state.interval(source),source_kind,program.target_layout.pointer_size)) {
                    llvm::APFloat number(float_semantics(target_kind));
                    number.convertFromAPInt(*integer,signed_integer_kind(source_kind),llvm::APFloat::rmNearestTiesToEven);
                    out.float_bits=number.bitcastToAPInt().getZExtValue();
                }
            } else if (source.type.pointer_depth) fail(ins.span,"pointer to floating conversion is not modeled");
        } else {
            if (ins.type.pointer_depth || !size(ins.type)) fail(ins.span,"floating conversion requires a scalar integer result");
            if (!source.float_bits) {
                if (!state.infer_requirements) fail(ins.span,"floating to integer conversion requires proof of a finite representable truncated value");
                state.require("floating to integer conversion requires a finite representable truncated value",ins.span);
            } else {
                auto number=exact_float(source_kind,*source.float_bits);
                const auto width=target_kind==K::kw_bool?1:static_cast<unsigned>(*size(ins.type)*8);
                const auto signed_result=signed_integer_kind(target_kind);
                llvm::APSInt converted(width,!signed_result);bool exact=false;
                const auto status=number.convertToInteger(converted,llvm::APFloat::rmTowardZero,&exact);
                if (status&llvm::APFloat::opInvalidOp) fail(ins.span,"floating to integer conversion is not finite and representable");
                set_exact_integer(out,converted,signed_result);
            }
        }
        return state.remember(out);
    }
    if (!ins.type.pointer_depth && !source.type.pointer_depth) {
        const auto width=integer_width(target_kind,program.target_layout.pointer_size);
        if (width) if (auto number=exact_integer(source,state.interval(source),source_kind,program.target_layout.pointer_size)) {
            Value out;out.type=ins.type;out.range=numeric_type_range(ins.type);
            auto bits=target_kind==K::kw_bool?llvm::APInt(1,!number->isZero()):
                (signed_integer_kind(source_kind)?number->sextOrTrunc(width):number->zextOrTrunc(width));
            set_exact_integer(out,bits,signed_integer_kind(target_kind));
            return remember_integer_conversion(std::move(out));
        }
    }
    if (ins.type.pointer_depth && source.type.pointer_depth) {
        auto out = source;
        out.type = ins.type;
        auto designated=ins.type;designated.remove_pointers();designated.reference_access=0;
        if (!ins.type.reference_access && kind(state,source.address)==AddressKind::Sentinel) return out;
        check_scalar_lifetime(state,out,ins.span);
        if (ins.type.reference_access) out=bind_scalar_lifetime(state,std::move(out),designated);
        out=resolve_designation(state,out,designated); // casts never revive old object provenance
        if (!Failure::InputWitness::same_designation(source.type,out.type) ||
            source.address.kind!=out.address.kind || source.address.region!=out.address.region ||
            source.address.offset!=out.address.offset || source.address.offset_symbol!=out.address.offset_symbol ||
            source.address.sum_member!=out.address.sum_member || source.address.scalar_lifetime!=out.address.scalar_lifetime) {
            // This legal conversion materializes a distinct designation.
            // Its proof symbol may be retained, but its diagnostic origin
            // must not match the old input through a local reinterpretation
            // or a newly resolved lifetime. Give the new value its own
            // diagnostic-only identity: if subsequently passed to a call,
            // that actual caller can establish (or fail) its own predicate.
            out.diagnostic_pointer_origin=state.fresh();
            out.diagnostic_pointer_origin_blocked=false;
        }
        return out;
    }
    Value out;
    out.type = ins.type;
    out.range = numeric_type_range(ins.type);
    const auto range = state.interval(source);
    if (ins.type.pointer_depth) {
        // Integer casts can denote a native address bit pattern, but cannot
        // create memory. LLVM inttoptr zero-extends narrower integer values.
        if (const auto bits=exact_integer(source,range,source_kind,program.target_layout.pointer_size)) {
            const auto native=bits->zextOrTrunc(program.target_layout.pointer_size*8);
            if (native.isZero()) out.address.kind=AddressKind::Null;
            else if (native.isAllOnes()) out.address.kind=AddressKind::Sentinel;
            else if (native.getBitWidth()<=128) {
                // Keep the exact native representation on a provenance-less
                // pointer. Do not populate a scalar interval: these are bits
                // for opaque pointer equality, not a numeric or memory bound.
                std::array<u64,2> representation{};
                for (unsigned index=0;index<native.getNumWords();++index)
                    representation[index]=native.getRawData()[index];
                out.integer_bits=representation;
            }
        }
    } else if (source.type.pointer_depth && target_kind==K::kw_usize) {
        const auto width=program.target_layout.pointer_size*8;
        const auto representation=kind(state,source.address);
        if (representation==AddressKind::Null || representation==AddressKind::Sentinel)
            set_exact_integer(out,representation==AddressKind::Null?llvm::APInt(width,0):llvm::APInt::getAllOnes(width),false);
        else if (source.address.kind==AddressKind::Region && !source.address.offset_symbol && !source.address.sum_member &&
            source.address.offset.exact() && source.address.offset.low==0) {
            const auto& region=state.regions.at(source.address.region);
            auto bounds=integer_domain(target_kind,width);
            if (region.nullness==Nullness::NonNull) bounds.low=math_integer(1);
            if (region.all_ones_address==false) bounds.high-=math_integer(1);
            if (wide_integer(target_kind,program.target_layout.pointer_size)) set_math_range(out,bounds);
            else out.range=project_math(bounds);
        }
    } else if (!source.type.pointer_depth && integer_width(source_kind,program.target_layout.pointer_size) &&
        integer_width(target_kind,program.target_layout.pointer_size) &&
        (wide_integer(source_kind,program.target_layout.pointer_size) || wide_integer(target_kind,program.target_layout.pointer_size))) {
        auto input=mathematical_range(state,source,source_kind,program.target_layout.pointer_size);
        const auto domain=integer_domain(target_kind,integer_width(target_kind,program.target_layout.pointer_size));
        // A checked upper bound on a nonwrapping unsigned sum constrains
        // its ordered predecessors too. Recover only existing proven
        // order bounds when the cast's lower endpoint already fits; do
        // not preserve expression identity across a potentially lossy cast.
        if (target_kind!=K::kw_bool && !within_math(input,domain) && input.low.sge(domain.low))
            input=ordered_upper_range(state,source,source_kind,program.target_layout.pointer_size);
        if (target_kind==K::kw_bool) {
            if (input.low.isStrictlyPositive() || input.high.isNegative()) out.range=Interval::constant(1);
        } else if (within_math(input,domain)) {
            if (wide_integer(target_kind,program.target_layout.pointer_size)) set_math_range(out,input);
            else out.range=project_math(input);
            if (source.symbol) out.numeric_origin=Value::NumericOrigin{K::none,source.symbol,0,true};
        }
    } else if (!source.type.pointer_depth && range.bounded() &&
        (!out.range.low_known || range.low >= out.range.low) &&
        (!out.range.high_known || range.high <= out.range.high)) {
        out.range=range;
        if (source.symbol && target_kind!=K::kw_bool && integer_width(source_kind,program.target_layout.pointer_size) &&
            integer_width(target_kind,program.target_layout.pointer_size))
            out.numeric_origin=Value::NumericOrigin{K::none,source.symbol,0,true};
    }
    return remember_integer_conversion(std::move(out));
}

Value Engine::offset(State& state, const I& ins, const Value& pointer, const Value& index) {
    check_scalar_lifetime(state,pointer,ins.span);
    if (pointer.address.kind==AddressKind::Region && state.regions.at(pointer.address.region).native_module_lease)
        fail(ins.span,"native module lease cannot be used for pointer arithmetic");
    if (kind(state,pointer.address)==AddressKind::Sentinel)
        fail(ins.span,"indexing an all-ones native address sentinel has no backing storage");
    if (pointer.address.kind == AddressKind::Null ||
        (pointer.address.kind == AddressKind::Region && state.regions.at(pointer.address.region).nullness == Nullness::Null))
        fail_input_predicate(state,pointer,ins.span,"indexing a null pointer has no live constructed object on this path",
            "pointer != nullptr and designates a live object or array",
            "Check for nullptr before calling; pass live storage covering the required index.");
    if (pointer.address.kind == AddressKind::Region && (state.regions.at(pointer.address.region).alive == Liveness::Dead ||
        state.regions.at(pointer.address.region).discarded_range))
        fail(ins.span,"pointer offset derives from an invalid region: its object lifetime has ended");
    const auto range = state.interval(index);
    const auto remember_derived=[&](Value value) {
        const auto& from=pointer.address;const auto& to=value.address;
        const bool transparent=range.exact() && range.low==0 && Failure::InputWitness::same_designation(pointer.type,value.type) &&
            from.kind==to.kind && from.region==to.region && from.offset==to.offset && from.offset_symbol==to.offset_symbol &&
            from.sum_member==to.sum_member && from.scalar_lifetime==to.scalar_lifetime;
        if (!transparent) {
            value.diagnostic_pointer_origin={};
            value.diagnostic_pointer_origin_blocked=true;
        }
        return state.remember(std::move(value));
    };
    if (ins.operation==K::punc_minus) {
        // Retain the actual array backing, including its genuine one-past
        // designation. No subtraction can manufacture a region or lifetime.
        const auto width=size(ins.operand_type);
        const auto pointer_bytes=program.target_layout.pointer_size;
        if (!width || *width<=0 || !scalar(ins.operand_type) || !range.bounded() || range.low<0 ||
            (pointer_bytes!=4 && pointer_bytes!=8) || pointer.address.kind!=AddressKind::Region ||
            pointer.address.sum_member || !pointer.address.offset.exact() || pointer.address.offset.low<0)
            fail(ins.span,"pointer retreat requires a live array and a bounded nonnegative index");
        const auto& region=state.regions.at(pointer.address.region);
        const auto* cls=program.find(region.object_type.class_type);
        const bool fixed_array=(region.kind==RegionKind::Stack || region.kind==RegionKind::Global) && cls &&
            cls->array_element.class_type && same_object_type(cls->array_element,ins.operand_type);
        const bool typed_array=region.kind==RegionKind::Resource && region.typed_prefix &&
            !region.retired_typed_prefix && region.retired_prefixes.empty() && same_object_type(region.typed_prefix->type,ins.operand_type);
        if ((!fixed_array && !typed_array) || region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
            region.discarded_range || region.storage_ended || region.native_exposed || region.foreign_consumed ||
            region.backing || region.placement_object || region.quantified_index || region.native_module_lease ||
            !covered(state,region,pointer.address,0) || (typed_array && !typed_prefix_covers(state,region,pointer.address,0)) ||
            pointer.address.offset.low%*width)
            fail(ins.span,"pointer retreat requires live original homogeneous array provenance");
        // The general forward path checks child access after this point;
        // retreat must perform the same exclusion before using a backing.
        for (auto parent=region.parent;parent;parent=state.regions.at(parent).parent) {
            const auto& outer=state.regions.at(parent);
            if (outer.alive!=Liveness::Live || outer.storage_ended || outer.discarded_range)
                fail(ins.span,"pointer retreat requires an enclosing live array owner");
        }
        thread_access(state,pointer.address.region,false,ins.span);
        const i64 maximum_displacement=pointer_bytes==4?static_cast<i64>(std::numeric_limits<i32>::max()):maximum;
        const auto lo=multiply_nonnegative(range.low,*width),hi=multiply_nonnegative(range.high,*width);
        const auto start=pointer.address.offset.low;
        if (!lo || !hi || *hi>maximum_displacement || start>maximum_displacement || *hi>start)
            fail_input_predicate(state,pointer,ins.span,"pointer retreat is before the array start or its byte displacement is not representable",
                "the nonnegative input index must retreat within the live original array extent and fit the target pointer displacement",
                "Check the index against the number of array elements preceding the pointer.",&index);
        Address destination=pointer.address;
        destination.offset={start-*hi,start-*lo};destination.offset_symbol=0;
        if (!range.exact()) {
            const auto count=index.symbol?affine_symbol(state,index.symbol):std::optional<AffineBound>{};
            const auto delta=count?affine_scale(*count,-*width):std::optional<AffineBound>{};
            const auto bound=delta?affine_add(AffineBound{{},start},*delta):std::optional<AffineBound>{};
            if (!bound) fail(ins.span,"varying pointer retreat requires its mathematical index identity");
            destination.offset_symbol=state.remember_offset(*bound);
        }
        if (!covered(state,region,destination,0) || (typed_array && !typed_prefix_covers(state,region,destination,0)))
            fail(ins.span,"pointer retreat is outside the live array provenance");
        destination.scalar_lifetime=0;destination.scalar_origin=0;destination.prefix_origin.reset();
        auto value=pointer;value.type=ins.type;value.address=destination;
        return remember_derived(bind_scalar_lifetime(state,std::move(value),ins.operand_type));
    }
    if (pointer.address.kind==AddressKind::Region) {
        // A heap context may already have been reclaimed by the running
        // child. Even deriving an interior address requires its lifetime.
        if (state.has_children()) {
            auto root=pointer.address.region;
            while (state.regions.at(root).backing || state.regions.at(root).parent) {
                const auto& item=state.regions.at(root);root=item.backing?item.backing:item.parent;
            }
            for (const auto& child:state.children)
                if (child->graph_roots.contains(root)) thread_access(state,pointer.address.region,false,ins.span);
        }
        const auto& object=state.regions.at(pointer.address.region);
        if (object.quantified_index) {
            if (!state.quantified_read_ok || !range.exact() || range.low!=0 || !same_object_type(object.object_type,ins.operand_type))
                fail(ins.span,"offsetting an arbitrary typed input element requires a new range proof");
            auto value=pointer;value.type=ins.type;return remember_derived(std::move(value));
        }
        // A pointer to an independently placed class retains the identity of
        // that live object as well as its verified backing allocation. Offset
        // from the live element's actual backing position, then bind a new
        // exact designation to its own overlay. Do not recover backing from
        // an ended object, a field, or an incompatible cast.
        if (object.placement_object && object.backing && !object.parent &&
            record(ins.operand_type) && same_object_type(object.object_type,ins.operand_type) &&
            !pointer.address.sum_member && !pointer.address.offset_symbol &&
            pointer.address.offset.exact() && pointer.address.offset.low==0) {
            const auto root=state.regions.find(object.backing);
            if (object.alive!=Liveness::Live || root==state.regions.end() ||
                root->second.alive!=Liveness::Live || root->second.nullness!=Nullness::NonNull)
                fail(ins.span,"pointer offset requires live placement backing");
            const auto owner=root->second.object_regions.find(object.backing_offset);
            if (owner==root->second.object_regions.end() || owner->second!=pointer.address.region)
                fail(ins.span,"pointer offset uses an invalidated placement identity");
            if (range.exact() && range.low==0) {
                auto value=pointer;value.type=ins.type;
                return remember_derived(std::move(value));
            }
            auto base=pointer;
            base.address={AddressKind::Region,object.backing,{object.backing_offset,object.backing_offset}};
            base.diagnostic_pointer_origin={};base.diagnostic_pointer_origin_blocked=true;
            return offset(state,ins,base,index);
        }
        // An inferred element of a typed input array is not a new backing
        // allocation. Derive subsequent offsets from its original data
        // pointer, retaining the shared allocation identity.
        if (object.kind==RegionKind::Parameter && object.backing && object.parent==object.backing &&
            record(ins.operand_type) && same_object_type(object.object_type,ins.operand_type) &&
            !pointer.address.sum_member && !pointer.address.offset_symbol &&
            pointer.address.offset.exact() && pointer.address.offset.low==0) {
            if (!state.infer_requirements || state.regions.at(object.backing).alive==Liveness::Dead)
                fail(ins.span,"typed input array offset requires live original backing");
            auto base=pointer;
            base.address={AddressKind::Region,object.backing,{object.backing_offset,object.backing_offset}};
            base.diagnostic_pointer_origin={};base.diagnostic_pointer_origin_blocked=true;
            return offset(state,ins,base,index);
        }
        const auto array=object.object_type;
        if (structured_array(array)) {
            const auto* cls=program.find(array.class_type);
            if (!same_object_type(cls->array_element,ins.operand_type) || !range.exact() || range.low<0)
                fail(ins.span,"structured array index is not proved to designate a single correctly typed element");
            auto value=array_element_address(state,pointer,array,static_cast<usize>(range.low),ins.span);
            value.type=ins.type;
            return value;
        }
    }
    if (pointer.address.kind==AddressKind::Region && !pointer.address.sum_member &&
        !pointer.address.offset_symbol && pointer.address.offset.exact() && pointer.address.offset.low==0) {
        const auto& source=state.regions.at(pointer.address.region);
        if (source.parent) {
            const auto& parent=state.regions.at(source.parent);
            const auto* cls=program.find(parent.object_type.class_type);
            if (structured_array(parent.object_type) && cls && same_object_type(cls->array_element,ins.operand_type)) {
                if (parent.alive!=Liveness::Live || !range.exact() || range.low<0)
                    fail(ins.span,"structured array offset requires a live array and a single nonnegative index");
                const auto found=std::find_if(parent.fields.begin(),parent.fields.end(),[&](const auto& field) {
                    return field.second==pointer.address.region;
                });
                if (found==parent.fields.end() || found->first>=cls->array_count ||
                    static_cast<u64>(range.low)>=cls->array_count-found->first)
                    fail(ins.span,"structured array offset is outside the proven array");
                const auto target=parent.fields.find(found->first+static_cast<usize>(range.low));
                if (target==parent.fields.end() || state.regions.at(target->second).alive!=Liveness::Live)
                    fail(ins.span,"structured array offset requires an established live element");
                Value value=pointer;
                value.type=ins.type;
                value.address={AddressKind::Region,target->second,{0,0}};
                return remember_derived(std::move(value));
            }
        }
    }
    auto width = size(ins.operand_type);
    // During a read-only induction over a symbolic input array, bind an
    // arbitrary element only after proving its index is strictly bounded
    // by a stable incoming count. This records a quantified caller
    // requirement; it does not create physical allocation or construction.
    const auto typed_start=width && *width>0 && range.bounded() && range.low>=0 ?
        multiply_nonnegative(range.high,*width):std::optional<i64>{};
    if (state.quantified_read_ok && !state.loop_read_bounds.empty() && typed_start && add(*typed_start,*width) &&
        record(ins.operand_type) && index.symbol &&
        pointer.address.kind==AddressKind::Region && pointer.address.offset.exact() && pointer.address.offset.low==0 &&
        !pointer.address.offset_symbol && !pointer.address.sum_member) {
        auto& root=state.regions.at(pointer.address.region);
        if (root.kind==RegionKind::Parameter && root.parameter && !root.parent && !root.backing && !root.declared_bytes &&
            root.readable && same_object_type(root.object_type,ins.operand_type) && root.possible_releases.empty()) {
            for (auto bound:state.loop_read_bounds) {
                const auto found=state.intervals.find(bound);
                if (!state.proves_order(index.symbol,bound,true) &&
                    !(found!=state.intervals.end() && found->second.low_known && range.high<found->second.low)) continue;
                state.require(describe_region(state,pointer.address.region)+
                    " requires live readable typed input elements [0, symbol #"+std::to_string(bound)+")",ins.span);
                root.alive=Liveness::Live;root.nullness=Nullness::NonNull;
                Id element{};
                for (const auto& [id,region]:state.regions)
                    if (region.backing==pointer.address.region && region.quantified_index==index.symbol) {
                        if (region.alive!=Liveness::Live || !same_object_type(region.object_type,ins.operand_type))
                            fail(ins.span,"arbitrary typed input element no longer has its proved lifetime");
                        element=id;break;
                    }
                if (!element) {
                    element=state.fresh();Region representative;
                    representative.kind=RegionKind::Parameter;representative.parameter=root.parameter;
                    representative.parameter_path=root.parameter_path+"[symbol #"+std::to_string(index.symbol)+"]";
                    representative.parent=pointer.address.region;representative.backing=pointer.address.region;
                    representative.quantified_index=index.symbol;representative.quantified_read_origin=true;
                    representative.object_type=ins.operand_type;representative.extent=Interval::constant(*width);
                    representative.alignment=native_alignment(ins.operand_type);
                    representative.parameter_typed_lifetime=true;representative.alive=Liveness::Live;
                    representative.nullness=Nullness::NonNull;representative.read_only=true;
                    state.regions.emplace(element,std::move(representative));
                }
                auto value=pointer;value.type=ins.type;value.address={AddressKind::Region,element,{0,0}};
                return remember_derived(std::move(value));
            }
        }
    }
    // Pointer arithmetic on a borrowed terminated representation can use
    // its actual observed strlen witness even when no finite integer bound
    // is available. Keep the existing provenance and exact zero identity.
    if (width && *width==1 && pointer.address.kind==AddressKind::Region && !pointer.address.sum_member &&
        !pointer.address.offset_symbol && pointer.address.offset.exact() && pointer.address.offset.low>=0) {
        const auto& region=state.regions.at(pointer.address.region);
        const auto index_kind=builtin(index.type);
        const bool nonnegative=(range.low_known && range.low>=0) ||
            (integer_width(index_kind,program.target_layout.pointer_size) && !signed_integer_kind(index_kind));
        if (region.terminated_string && region.alive==Liveness::Live && nonnegative) {
            const auto start=pointer.address.offset.low;
            if (auto end=cstring_relative_terminator(state,region,start,index)) {
                auto value=pointer;value.type=ins.type;
                value.address.offset=state.interval(state.symbols.at(*end));value.address.offset_symbol=*end;
                return remember_derived(std::move(value));
            }
            const auto& fact=*region.terminated_string;
            Id relative_length=start==0?fact.length:0;
            if (auto at=fact.suffixes.find(start);at!=fact.suffixes.end()) relative_length=at->second.length;
            if (index.symbol && relative_length && state.proves_order(index.symbol,relative_length,false)) {
                auto value=pointer;value.type=ins.type;
                if (!start) {
                    value.address.offset=range;value.address.offset_symbol=index.symbol;
                } else {
                    Value absolute;absolute.type=state.symbols.at(fact.length).type;
                    const auto n=mathematical_range(state,state.symbols.at(fact.length),K::kw_usize,program.target_layout.pointer_size);
                    const auto i=mathematical_range(state,index,builtin(index.type),program.target_layout.pointer_size);
                    const auto offset=math_integer(start);
                    const auto hi=math_min(n.high,i.high+offset);
                    if ((i.low+offset).sgt(hi)) fail(ins.span,"string offset contradicts the proved terminator relation");
                    set_math_range(absolute,{i.low+offset,hi});absolute=state.remember(std::move(absolute));
                    state.less_equal.emplace(absolute.symbol,fact.length);
                    if (state.proves_order(index.symbol,relative_length,true)) state.strict_less.emplace(absolute.symbol,fact.length);
                    value.address.offset=state.interval(absolute);value.address.offset_symbol=absolute.symbol;
                }
                return remember_derived(std::move(value));
            }
        }
    }
    // Preserve a symbolic byte index rather than requiring enumeration of
    // runtime values. The recorded strict comparison proves its bound.
    const auto symbolic_index=index.symbol?affine_value(state,index):std::optional<AffineBound>{};
    const bool index_nonnegative=(range.low_known && range.low>=0) ||
        (symbolic_index && affine_order(state,{},*symbolic_index));
    // In a read-only widened iteration, an incoming scalar array can
    // establish its whole quantified range from stable affine bounds even
    // when the representative byte multiplication has no finite i64
    // projection. Actual closed calls still check concrete typed backing.
    const bool native_argv_index=pointer.address.kind==AddressKind::Region && state.regions.contains(pointer.address.region) &&
        state.regions.at(pointer.address.region).native_entry_argv_count && state.regions.at(pointer.address.region).typed_prefix &&
        same_object_type(state.regions.at(pointer.address.region).typed_prefix->type,ins.operand_type);
    if (width && *width>0 && scalar(ins.operand_type) && !ins.operand_type.pointer_depth &&
        symbolic_index && index_nonnegative && pointer.address.kind==AddressKind::Region &&
        !pointer.address.sum_member && !state.loop_read_bounds.empty()) {
        const auto& region=state.regions.at(pointer.address.region);
        if (region.kind==RegionKind::Parameter && region.parameter) {
            const auto base=affine_interval(state,pointer.address.offset,pointer.address.offset_symbol);
            const auto delta=affine_scale(*symbolic_index,*width);
            const auto bytes=base && delta?affine_add(*base,*delta):std::optional<AffineBound>{};
            if (bytes && affine_order(state,{},*bytes)) {
                Address indexed=pointer.address;indexed.offset={};indexed.offset.low=0;indexed.offset.low_known=true;
                indexed.offset_symbol=state.remember_offset(*bytes);
                if (inferred_loop_read_bound(state,region,indexed,*width)) {
                    auto value=pointer;value.type=ins.type;value.address=indexed;
                    return remember_derived(std::move(value));
                }
            }
        }
    }
    // Preserve scaled or composed byte offsets as explicit mathematical
    // bounds. No synthetic machine multiply/add is assumed to fit a type.
    // This path is restricted to homogeneous scalar allocation backing;
    // ordinary class/array designations retain their existing rules.
    if (width && *width>0 && scalar(ins.operand_type) && (!ins.operand_type.pointer_depth || native_argv_index) &&
        symbolic_index && index_nonnegative && pointer.address.kind==AddressKind::Region &&
        !pointer.address.sum_member && ((!range.exact() && *width>1) || pointer.address.offset_symbol ||
            (pointer.address.offset.exact() && pointer.address.offset.low!=0 && !range.exact()))) {
        const auto& region=state.regions.at(pointer.address.region);
        const bool incoming=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements &&
            !region.parent && !region.backing && !region.declared_bytes && !region.retired_typed_prefix;
        // Actual homogeneous stack/global arrays and code-unit literals
        // carry the same mathematical scaled-index alignment evidence as
        // an independently constructed contiguous typed prefix.
        const auto* cls=program.find(region.object_type.class_type);
        const bool homogeneous=region.objects.empty() && region.ended_objects.empty() &&
            region.object_regions.empty() && region.fields.empty() && !region.declared_bytes &&
            ((region.kind==RegionKind::Literal && same_object_type(region.object_type,ins.operand_type)) ||
             ((region.kind==RegionKind::Stack || region.kind==RegionKind::Global) && cls && cls->array_element.class_type &&
              same_object_type(cls->array_element,ins.operand_type)));
        const bool supported=(region.typed_prefix || incoming || homogeneous ||
            (region.kind==RegionKind::Resource && region.extent_symbol && region.scalar_lifetimes.empty()));
        if (supported) {
            const auto base=affine_interval(state,pointer.address.offset,pointer.address.offset_symbol);
            const auto delta=affine_scale(*symbolic_index,*width);
            const auto bound=base && delta?affine_add(*base,*delta):std::optional<AffineBound>{};
            if (bound && affine_order(state,{},*bound)) {
                Address destination=pointer.address;
                Interval offset;offset.low=0;offset.low_known=true;
                if (pointer.address.offset.low_known && range.low_known) if (auto moved=multiply_nonnegative(range.low,*width))
                    if (auto total=add(pointer.address.offset.low,*moved)) offset.low=*total;
                if (pointer.address.offset.high_known && range.high_known) if (auto moved=multiply_nonnegative(range.high,*width))
                    if (auto total=add(pointer.address.offset.high,*moved)) {offset.high=*total;offset.high_known=true;}
                destination.offset=offset;destination.offset_symbol=state.remember_offset(*bound);
                if (incoming && !region.typed_prefix) {
                    state.require(describe_region(state,pointer.address.region)+" requires live storage at mathematical byte offset #"+
                        std::to_string(destination.offset_symbol),ins.span);
                } else if (region.alive!=Liveness::Live || !covered(state,region,destination,0))
                    fail_input_predicate(state,pointer,ins.span,"pointer offset is outside the proven region",
                        "the input index and pointer offset must stay within the live allocation extent",
                        "Check the index and count against the supplied live allocation before calling.",&index);
                // The old designation has already been checked. A newly
                // derived live element bears its own generation witness.
                destination.scalar_lifetime=0;destination.scalar_origin=0;destination.prefix_origin.reset();
                auto value=pointer;value.type=ins.type;value.address=destination;
                return remember_derived(bind_scalar_lifetime(state,std::move(value),ins.operand_type));
            }
        }
    }
    if (width && *width == 1 && index.symbol && (!range.exact() || !state.loop_read_bounds.empty()) && index_nonnegative &&
        pointer.address.kind == AddressKind::Region && pointer.address.offset.exact() &&
        pointer.address.offset.low == 0 && !pointer.address.offset_symbol && !pointer.address.sum_member) {
        const auto& region = state.regions.at(pointer.address.region);
        if (!range.exact() && region.kind == RegionKind::Parameter && !region.declared_bytes && !region.typed_prefix &&
            !region.retired_typed_prefix && state.infer_requirements && region.parameter) {
            state.require(describe_region(state,pointer.address.region) + " requires live storage at symbolic byte offset #" + std::to_string(index.symbol),ins.span);
            auto value=pointer; value.type=ins.type; value.address.offset=range; value.address.offset_symbol=index.symbol;
            return remember_derived(std::move(value));
        }
        Address indexed=pointer.address;indexed.offset=range;indexed.offset_symbol=index.symbol;
        if (inferred_loop_read_bound(state,region,indexed,1)) {
            auto value=pointer;value.type=ins.type;value.address=indexed;
            return remember_derived(std::move(value));
        }
        // Preserve the actual width-one symbolic index of a known
        // immutable narrow literal, just as a checked counted byte buffer
        // preserves its index. The former interval-only fallback discarded
        // the relationship needed to prove an actual short-write suffix:
        // index + remaining <= the original initialized literal extent.
        // This is a designation of the same existing byte storage.
        const bool narrow_literal=region.kind==RegionKind::Literal && region.read_only && region.readable &&
            region.initialized_all && region.nullness==Nullness::NonNull && range.bounded() &&
            !region.parent && !region.backing && !region.storage_ended && !region.discarded_range &&
            !region.foreign_consumed && !region.initialization_forgotten && !region.has_objects() &&
            !region.declared_bytes && !region.placement_object && !region.occupant &&
            region.fields.empty() && region.object_regions.empty() && region.ended_objects.empty() &&
            region.scalar_lifetimes.empty() && !region.retired_typed_prefix && region.retired_prefixes.empty() &&
            region.possible_releases.empty() && !pointer.address.scalar_lifetime && !pointer.address.prefix_origin &&
            !ins.operand_type.pointer_depth && !ins.operand_type.reference_access &&
            builtin(ins.operand_type)==K::kw_char && same_object_type(region.object_type,ins.operand_type);
        if (!range.exact() && (region.declared_bytes || region.extent_symbol || region.typed_prefix || narrow_literal) &&
            (region.scalar_lifetimes.empty() || region.typed_prefix) &&
            region.alive == Liveness::Live && covered(state,region,indexed,0)) {
            auto value = pointer; value.type = ins.type; value.address.offset = range;
            value.address.offset_symbol = index.symbol;
            if (value.address.scalar_lifetime && region.typed_prefix) {
                value.address.scalar_lifetime=0;value.address.scalar_origin=0;value.address.prefix_origin.reset();
            }
            return remember_derived(bind_scalar_lifetime(state,std::move(value),ins.operand_type));
        }
    }
    if (!width || !range.bounded() || range.low < 0 || pointer.address.sum_member ||
        pointer.address.kind != AddressKind::Region || !pointer.address.offset.bounded())
        fail(ins.span, "pointer offset requires a region and a proven nonnegative numeric range");
    auto lo = multiply_nonnegative(range.low,*width), hi = multiply_nonnegative(range.high,*width);
    if (!lo || !hi) fail(ins.span, "pointer offset may overflow");
    auto low = add(pointer.address.offset.low,*lo), high = add(pointer.address.offset.high,*hi);
    if (!low || !high) fail(ins.span, "pointer offset may overflow");
    auto& region = state.regions.at(pointer.address.region);
    if (region.alive == Liveness::Dead || region.discarded_range || region.nullness == Nullness::Null)
        fail(ins.span, "pointer offset derives from an invalid region");
    auto destination=pointer.address;destination.offset={*low,*high};destination.offset_symbol=0;
    if (region.kind != RegionKind::Parameter && !covered(state,region,destination,0))
        fail_input_predicate(state,pointer,ins.span,"pointer offset is outside the proven region",
            "the input index and pointer offset must stay within the live allocation extent",
            "Check the index and count against the supplied live allocation before calling.",&index);
    if (region.kind == RegionKind::Parameter) {
        if (!state.infer_requirements) fail(ins.span,"caller has not established pointer offset provenance");
        state.require(describe_region(state,pointer.address.region) +
            " requires a live region extending through offset " + std::to_string(*high),ins.span);
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
    }
    if (region.class_tail && *low==*high && same_object_type(region.class_tail->type,ins.operand_type) &&
        class_tail_contains(state,region,*low))
        return materialize_class_tail(state,pointer.address.region,*low,ins.type,ins.span);
    // Distinguish an exact nonzero element of a symbolic typed input
    // from the first object. It is an incoming lifetime/read obligation,
    // not proof of constructed storage. The concrete call still replays
    // this operation against an actual array or placement identity.
    if (region.kind==RegionKind::Parameter && state.infer_requirements && region.parameter &&
        !region.parent && !region.backing && !region.declared_bytes && record(ins.operand_type) &&
        same_object_type(region.object_type,ins.operand_type) && *width>0 && *low==*high && *low>0 && *low%*width==0) {
        Id element{};
        if (auto found=region.object_regions.find(*low);found!=region.object_regions.end()) {
            element=found->second;
            const auto& existing=state.regions.at(element);
            if (existing.kind!=RegionKind::Parameter || existing.backing!=pointer.address.region ||
                existing.parent!=pointer.address.region || existing.backing_offset!=*low ||
                !same_object_type(existing.object_type,ins.operand_type) || existing.alive==Liveness::Dead)
                fail(ins.span,"typed input element has no established lifetime identity");
        } else {
            element=state.fresh();
            Region input;
            input.kind=RegionKind::Parameter;input.parameter=region.parameter;
            input.parameter_path=region.parameter_path+"["+std::to_string(*low / *width)+"]";
            input.parent=pointer.address.region;input.backing=pointer.address.region;input.backing_offset=*low;
            input.object_type=ins.operand_type;input.extent=Interval::constant(*width);
            input.alignment=native_alignment(ins.operand_type);
            // This initial slice supports observation, not writes or
            // transferring ownership of an inferred array element.
            input.read_only=true;input.readable=region.readable;
            state.regions.emplace(element,std::move(input));
            region.object_regions.emplace(*low,element);
        }
        auto value=pointer;value.type=ins.type;value.address={AddressKind::Region,element,{0,0}};
        return remember_derived(std::move(value));
    }
    auto value = pointer;
    value.type = ins.type;
    value.address.offset = {*low,*high};
    if (*low!=*high && !region.scalar_lifetimes.empty() && !region.typed_prefix)
        fail(ins.span,"a varying index requires a proved set of scalar object lifetime generations");
    if (region.declared_bytes && *width == 1 && index.symbol && !range.exact() &&
        pointer.address.offset.exact() && pointer.address.offset.low == 0 && !pointer.address.offset_symbol)
        value.address.offset_symbol = index.symbol;
    else value.address.offset_symbol = 0;
    if (value.address.scalar_lifetime && region.typed_prefix) {
        value.address.scalar_lifetime=0;value.address.scalar_origin=0;value.address.prefix_origin.reset();
    } else if (value.address.scalar_lifetime) {
        const auto& object=region.objects.at(value.address.scalar_origin);
        const auto object_end=add(value.address.scalar_origin,size(object).value_or(0));
        const auto accessed=add(*high,*width);
        if (!object_end || !accessed || *low<value.address.scalar_origin || *accessed>*object_end) {
            // Derivation must first prove the old generation live. It can
            // then designate a different extant object, or raw vacant storage.
            value.address.scalar_lifetime=0;value.address.scalar_origin=0;
        }
    }
    value=bind_scalar_lifetime(state,std::move(value),ins.operand_type);
    // Preserve the actual generation of a live record reached by arithmetic;
    // an alias may not silently rebind after destruction or reconstruction.
    return remember_derived(resolve_designation(state,value,ins.operand_type));
}
} // namespace intermediate::proof
