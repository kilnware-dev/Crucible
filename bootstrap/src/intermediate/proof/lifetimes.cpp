#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"

namespace intermediate::proof {

bool Engine::covered(const State& state, const Region& region, const Address& address, i64 width) const {
    // A verified counted prefix is itself evidence of its backing range,
    // including an independently inferred caller obligation.
    if (typed_prefix_covers(state,region,address,width)) return true;
    if (address.offset_symbol && region.extent_symbol && address.offset.low_known && address.offset.low>=0 &&
        (width==0 || width==1) && state.proves_order(address.offset_symbol,region.extent_symbol,width==1)) return true;
    if (address.offset_symbol && width>=0) {
        const auto offset=affine_interval(state,address.offset,address.offset_symbol);
        const auto extent=region.extent_symbol?affine_symbol(state,region.extent_symbol):
            (region.extent.low_known?std::optional<AffineBound>{AffineBound{{},region.extent.low}}:std::nullopt);
        if (offset && extent) if (const auto end=affine_add(*offset,AffineBound{{},width}))
            if (affine_order(state,{},*offset) && affine_order(state,*end,*extent)) return true;
    }
    const auto end = add(address.offset.high,width);
    return address.offset.bounded() && address.offset.low >= 0 && end &&
        proven_extent_at_least(state,region,*end);
}

// Bound every actual byte designation of the widened iteration by an
// affine expression of stable incoming values. In particular, unsigned
// modular addition/multiplication never exceeds its nonnegative mathematical
// result, even if a no-wrap certificate is unavailable. This is an upper
// bound only, never an assertion that machine arithmetic did not wrap.
std::optional<AffineBound> Engine::inferred_loop_read_bound(const State& state,const Region& region,const Address& address,i64 width) const {
    if (width<=0 || state.loop_read_bounds.empty() || !address.offset_symbol || !address.offset.low_known || address.offset.low<0 ||
        region.kind!=RegionKind::Parameter || !region.parameter || region.parent || region.backing || region.declared_bytes ||
        region.has_objects() || region.retired_typed_prefix || region.initialization_forgotten || region.storage_ended ||
        region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range || !region.readable)
        return {};
    for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) return {};
    const auto offset=affine_interval(state,address.offset,address.offset_symbol);
    if (!offset) return {};
    usize budget=128;std::set<Id> active;
    const auto upper=[&](auto&& self,Id symbol,usize depth)->std::optional<AffineBound> {
        if (!budget || depth>12 || !symbol) return {};
        --budget;
        const auto found=state.symbols.find(symbol);
        if (found==state.symbols.end() || found->second.type.pointer_depth) return {};
        const auto kind=builtin(found->second.type);
        if (!integer_width(kind,program.target_layout.pointer_size)) return {};
        const auto range=state.interval(found->second);
        if (!range.low_known || range.low<0) return {};
        if (range.exact()) return AffineBound{{},range.low};
        // A stable value is itself a legitimate incoming bound. Strict
        // order against another stable count captures the arbitrary loop
        // induction variable, not a particular representative iteration.
        if (state.loop_read_bounds.contains(symbol)) return AffineBound{{{symbol,1}},0};
        for (auto bound:state.loop_read_bounds) {
            if (state.proves_order(symbol,bound,true)) return AffineBound{{{bound,1}},-1};
            if (state.proves_order(symbol,bound,false)) return AffineBound{{{bound,1}},0};
            if (const auto at=state.intervals.find(bound);at!=state.intervals.end() &&
                range.high_known && at->second.low_known && range.high<at->second.low)
                return AffineBound{{{bound,1}},-1};
        }
        if (!active.insert(symbol).second) return {};
        const auto finish=[&](std::optional<AffineBound> result){active.erase(symbol);return result;};
        const auto& origin=found->second.numeric_origin;
        if (!origin) return finish({});
        if (origin->operation==K::none && origin->no_wrap) return finish(self(self,origin->left,depth+1));
        // Nonnegative mathematical upper bounds are valid for unsigned
        // modular arithmetic. Do not use this for signed arithmetic or
        // subtraction, which need a separate proved monotonicity rule.
        if (signed_integer_kind(kind)) return finish({});
        const auto left=state.symbols.find(origin->left),right=state.symbols.find(origin->right);
        if (left==state.symbols.end() || right==state.symbols.end() || !same_object_type(left->second.type,found->second.type) ||
            !same_object_type(right->second.type,found->second.type)) return finish({});
        if (origin->operation==K::punc_plus) {
            const auto a=self(self,origin->left,depth+1),b=self(self,origin->right,depth+1);
            return finish(a && b?affine_add(*a,*b):std::optional<AffineBound>{});
        }
        if (origin->operation==K::punc_star) {
            for (auto [factor,term]:{std::pair{origin->left,origin->right},std::pair{origin->right,origin->left}}) {
                const auto n=state.interval(state.symbols.at(factor));
                if (!n.exact() || n.low<0) continue;
                const auto limit=self(self,term,depth+1);
                return finish(limit?affine_scale(*limit,n.low):std::optional<AffineBound>{});
            }
        }
        return finish({});
    };
    auto end=affine_add(AffineBound{{},offset->constant},AffineBound{{},width});
    if (!end) return {};
    for (const auto& [symbol,coefficient]:offset->terms) {
        if (coefficient<0) return {};
        const auto limit=upper(upper,symbol,0);
        const auto scaled=limit?affine_scale(*limit,coefficient):std::optional<AffineBound>{};
        if (!scaled) return {};
        end=affine_add(*end,*scaled);
        if (!end) return {};
    }
    return end;
}

bool Engine::initialized_range(const State& state,const Region& region,const Address& address,i64 width) const {
    if (region.initialized_all) return true;
    for (const auto& range:region.initialized_ranges) {
        auto count=range.count;
        if (range.count_symbol) if (auto at=state.intervals.find(range.count_symbol);at!=state.intervals.end()) count=at->second;
        const auto start=affine_interval(state,address.offset,address.offset_symbol);
        const auto length=affine_interval(state,count,range.count_symbol);
        if (start && length && affine_order(state,AffineBound{{},range.offset},*start)) {
            const auto need=affine_add(*start,AffineBound{{},width});
            const auto end=affine_add(*length,AffineBound{{},range.offset});
            if (need && end && affine_order(state,*need,*end)) return true;
        }
        if (!address.offset.low_known || address.offset.low<range.offset) continue;
        if (range.offset==0 && width==1 && address.offset_symbol && range.count_symbol &&
            state.proves_order(address.offset_symbol,range.count_symbol,true)) return true;
        const auto end=count.low_known?add(range.offset,count.low):std::optional<i64>{};
        const auto accessed=address.offset.high_known?add(address.offset.high,width):std::optional<i64>{};
        if (end && accessed && *accessed<=*end) return true;
        if (range.count_symbol && accessed) {
            const auto need=*accessed-range.offset;
            // A returned native size may have been losslessly converted to
            // another integer type. Follow proved mathematical lower bounds
            // rather than requiring identical SSA storage types.
            std::vector<Id> pending{range.count_symbol};std::set<Id> visited;
            while (!pending.empty() && visited.size()<256) {
                const auto symbol=pending.back();pending.pop_back();
                if (!visited.insert(symbol).second) continue;
                if (auto at=state.intervals.find(symbol);at!=state.intervals.end() && at->second.low_known && at->second.low>=need) return true;
                for (const auto& [lower,upper]:state.less_equal) if (upper==symbol) pending.push_back(lower);
                for (const auto& [lower,upper]:state.strict_less) if (upper==symbol) pending.push_back(lower);
            }
        }
    }
    return false;
}

std::optional<AffineBound> Engine::typed_prefix_index(const State& state,const Address& address,i64 stride) const {
    if (stride<=0) return {};
    auto bytes=affine_interval(state,address.offset,address.offset_symbol);
    if (!bytes || bytes->constant%stride) return {};
    bytes->constant/=stride;
    for (auto& [symbol,coefficient]:bytes->terms) {
        if (coefficient%stride) return {};
        coefficient/=stride;
    }
    return bytes;
}

bool Engine::typed_prefix_covers(const State& state,const Region& region,const Address& address,i64 width) const {
    if (!region.typed_prefix || width<0) return false;
    const auto stride=size(region.typed_prefix->type);
    if (!stride || *stride<=0) return false;
    const auto offset=affine_interval(state,address.offset,address.offset_symbol);
    const auto bytes=affine_scale(region.typed_prefix->count,*stride);
    if (offset && bytes) if (const auto end=affine_add(*offset,AffineBound{{},width}))
        if (affine_order(state,{},*offset) && affine_order(state,*end,*bytes)) return true;
    // A conservative interval fallback also covers nonsymbolic ranges.
    if (!address.offset.bounded() || address.offset.low<0) return false;
    const auto end=add(address.offset.high,width);
    return end && bytes && affine_order(state,AffineBound{{},*end},*bytes);
}

bool Engine::typed_prefix_initialized(const State& state,const Region& region,const Address& address,i64 width) const {
    if (!region.typed_prefix) return false;
    const auto stride=size(region.typed_prefix->type);
    const auto offset=affine_interval(state,address.offset,address.offset_symbol);
    const auto bytes=stride?affine_scale(region.typed_prefix->initialized,*stride):std::optional<AffineBound>{};
    if (offset && bytes) if (const auto end=affine_add(*offset,AffineBound{{},width}))
        if (affine_order(state,{},*offset) && affine_order(state,*end,*bytes)) return true;
    if (!address.offset.bounded() || address.offset.low<0) return false;
    const auto end=add(address.offset.high,width);
    return end && bytes && affine_order(state,AffineBound{{},*end},*bytes);
}

bool Engine::counted_extent_fits(const State& state,const Region& region,const AffineBound& count,i64 stride) const {
    if (stride<=0 || !affine_order(state,{},count)) return false;
    const auto bytes=affine_scale(count,stride);
    if (!bytes) return false;
    if (region.extent_symbol) {
        const auto extent=affine_symbol(state,region.extent_symbol);
        if (extent && affine_order(state,*bytes,*extent)) return true;
    }
    const auto extent=state.extent(region);
    if (extent.low_known && affine_order(state,*bytes,AffineBound{{},extent.low})) return true;
    if (!region.extent_symbol) return false;
    // A runtime allocation can use a larger element width than the
    // requested prefix. Keep the original non-wrapping product proof;
    // a non-affine factor is not silently treated as a constant.
    for (const auto& [id,product]:state.symbols) {
        if (!product.numeric_origin || !product.numeric_origin->no_wrap ||
            product.numeric_origin->operation!=K::punc_star ||
            !state.proves_order(id,region.extent_symbol,false)) continue;
        const auto enough=[&](Id elements,Id factor) {
            const auto found=state.intervals.find(factor);
            const auto bound=affine_symbol(state,elements);
            return found!=state.intervals.end() && found->second.low_known && found->second.low>=stride &&
                bound && affine_order(state,count,*bound);
        };
        if (enough(product.numeric_origin->left,product.numeric_origin->right) ||
            enough(product.numeric_origin->right,product.numeric_origin->left)) return true;
    }
    return false;
}

// A retired scalar tombstone forbids access only to the vacant bytes
// that have not yet been reconstructed. A fresh placement may cover a
// strict subrange: keep the residual bytes as one-byte tombstones, never
// as live objects. Aliases retain their original scalar generation, which
// was already erased by the actual lifetime end and cannot be revived.
void Engine::reuse_retired_scalar_bytes(Region& region,i64 start,i64 finish,SourceSpan span) {
    std::vector<std::pair<i64,Type>> residual;
    std::optional<Type> byte_type;
    for (auto retired=region.ended_objects.begin();retired!=region.ended_objects.end();) {
        const auto width=size(retired->second);
        const auto end=width?add(retired->first,*width):std::optional<i64>{};
        if (!width || *width<=0 || !end) fail(span,"retired object has no checked layout");
        if (retired->first>=finish || *end<=start) {++retired;continue;}
        if (retired->first<start || *end>finish) {
            // Only native bounded scalar layouts are split here. A retired
            // complete class lifetime requires its own range proof.
            if (!scalar(retired->second) || retired->second.reference_access || *width>16)
                fail(span,"placement partially overlaps a retired nonscalar object range");
            if (!byte_type) for (const auto& cls:program.classes)
                if (cls.builtin_type==K::kw_u08 && !cls.scoped_enum && !cls.unscoped_enum &&
                    !cls.array_element.class_type) {byte_type=Type{cls.id,0};break;}
            if (!byte_type || size(*byte_type)!=1)
                fail(span,"retired scalar fragment has no checked one-byte layout");
            for (i64 offset=retired->first;offset<std::min(start,*end);++offset)
                residual.emplace_back(offset,*byte_type);
            for (i64 offset=std::max(finish,retired->first);offset<*end;++offset)
                residual.emplace_back(offset,*byte_type);
        }
        retired=region.ended_objects.erase(retired);
    }
    for (const auto& [offset,fragment]:residual)
        region.ended_objects.insert_or_assign(offset,fragment);
}

void Engine::typed_prefix_transition(State& state,const Value& pointer,const Value& count,Type type,bool begin,SourceSpan span,bool counted) {
    const auto& address=pointer.address;
    auto& region=state.regions.at(address.region);
    const auto length=state.interval(count);
    const auto stride=size(type), alignment=native_alignment(type);
    const auto start=stride?typed_prefix_index(state,address,*stride):std::optional<AffineBound>{};
    const auto amount=affine_value(state,count);
    const auto finish=start && amount?affine_add(*start,*amount):std::optional<AffineBound>{};
    if (!stride || *stride<=0 || !alignment || *alignment<=0 ||
        !start || !amount || !finish || !affine_order(state,{},*amount) || !affine_order(state,{},*start) ||
        type.pointer_depth || (counted && !pointer.type.mutable_pointee()) ||
        region.parent || region.backing || region.read_only || region.discarded_range ||
        region.foreign_consumed || region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.declared_bytes)
        fail(span,"typed prefix lifetime requires live writable allocation backing and nonnegative aligned range");
    const bool incoming=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements &&
        (!region.object_type.class_type || same_object_type(region.object_type,type));
    if (!incoming && region.kind!=RegionKind::Resource)
        fail(span,"typed prefix lifetime requires proved independently owned allocation backing");
    if (length.exact() && length.low==0) return;
    if (region.typed_prefix && affine_equal(state,region.typed_prefix->count,{})) region.typed_prefix.reset();
    const auto label=(length.exact()?std::to_string(length.low):"symbol #"+std::to_string(count.symbol))+
        " scalar elements";
    for (const auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
        if (!incoming) fail(span,"typed prefix may designate an invalidated allocation lifetime");
        state.require("distinct allocation identities: "+describe_region(state,address.region)+" and "+
            describe_region(state,killed),span);state.disjoint.insert(pair(address.region,killed));
    }
    // A caller-supplied scalar storage region may carry an independently
    // maintained live prefix. A suffix operation supplies its exact required
    // extent as an obligation, not an assumption about a containing record.
    if (incoming && !region.has_objects() && !region.retired_typed_prefix && region.ended_objects.empty() &&
        !affine_equal(state,*start,{})) {
        const auto required=begin?*start:*finish;
        state.require(describe_region(state,address.region)+" requires complete live contiguous scalar lifetimes preceding the suffix operation",span);
        for (const auto& [other_id,other]:state.regions)
            if (other_id!=address.region && other.kind==RegionKind::Parameter && (other.has_objects() || other.parent ||
                    record(other.object_type)) &&
                !state.disjoint.contains(pair(other_id,address.region))) {
                state.require("distinct independent typed prefix backing: "+describe_region(state,address.region)+" and "+
                    describe_region(state,other_id),span);state.disjoint.insert(pair(other_id,address.region));
            }
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
        region.typed_prefix=Region::TypedPrefix{type,required,{},state.fresh()};
    }
    if (begin) {
        if (region.typed_prefix && (!same_object_type(region.typed_prefix->type,type) ||
            !affine_equal(state,*start,region.typed_prefix->count)))
            fail(span,"typed prefix placement overlaps an existing live typed object or leaves a gap");
        // Convert a complete existing exact scalar prefix into a counted
        // prefix only when every slot is independently established. Keep
        // exact generation witnesses for already formed aliases.
        if (!region.typed_prefix && !region.objects.empty()) {
            i64 elements=0,initialized=0;
            for (const auto& [offset,object]:region.objects) {
                if (offset!=elements**stride || !same_object_type(object,type) ||
                    region.object_regions.contains(offset) || !region.scalar_lifetimes.contains(offset))
                    fail(span,"typed prefix placement overlaps an existing live typed object or leaves a gap");
                if (initialized==elements && region.cells.contains(offset)) ++initialized;
                ++elements;
            }
            if (!affine_equal(state,*start,AffineBound{{},elements}))
                fail(span,"typed prefix placement overlaps an existing live typed object or leaves a gap");
            region.typed_prefix=Region::TypedPrefix{type,AffineBound{{},elements},AffineBound{{},initialized},state.fresh()};
        }
        if (!region.typed_prefix && !affine_equal(state,*start,{}))
            fail(span,"typed prefix placement requires contiguous live elements from the allocation base");
        if (incoming) {
            state.require(describe_region(state,address.region)+" requires live writable aligned vacant backing through the end of "+label,span);
            for (const auto& [other_id,other]:state.regions)
                if (other_id!=address.region && other.kind==RegionKind::Parameter && (other.has_objects() || other.parent ||
                    record(other.object_type)) &&
                    !state.disjoint.contains(pair(other_id,address.region))) {
                    state.require("distinct independent typed prefix backing: "+describe_region(state,address.region)+" and "+
                        describe_region(state,other_id),span);state.disjoint.insert(pair(other_id,address.region));
                }
            region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
            if (!region.alignment || *region.alignment<*alignment) region.alignment=*alignment;
        } else {
            if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull)
                fail(span,"typed prefix placement requires live non-null independently owned backing");
            if (!counted_extent_fits(state,region,*finish,*stride)) {
                const auto bytes=affine_scale(*finish,*stride);
                const auto backing=affine_symbol(state,region.extent_symbol);
                if (!bytes || !backing || !infer_affine_at_most(state,*bytes,*backing,count.type,span))
                    fail(span,"typed prefix placement exceeds its proved backing byte range");
            }
            const auto known=proved_alignment(state,region);
            if (!known || *known<*alignment) fail(span,"typed prefix placement lacks proved backing alignment");
        }
        if (region.typed_prefix) {
            region.typed_prefix->count=*finish;
            region.typed_prefix->generation=state.fresh();
        } else {
            region.initialized_all=false;region.initialized_ranges.clear();region.cells.clear();region.symbolic_cells.clear();
            const bool rebuilding=region.retired_typed_prefix;
            // Small exact counts keep independent per-element lifetimes.
            if (!incoming && !rebuilding && count.integer_bits && length.exact() && length.low<=64) {
                const auto total=multiply_nonnegative(length.low,*stride);
                if (!total) fail(span,"typed prefix extent overflows");
                for (i64 index=0;index<length.low;++index) {
                    const auto offset=index**stride;
                    reuse_retired_scalar_bytes(region,offset,offset+*stride,span);
                    region.objects.emplace(offset,type);
                    region.scalar_lifetimes.emplace(offset,state.fresh());
                }
            } else region.typed_prefix=Region::TypedPrefix{type,*finish,{},state.fresh()};
        }
        region.retired_typed_prefix=false;
        state.effects.push_back("construct live uninitialized contiguous scalar prefix suffix");
        return;
    }
    if (region.typed_prefix) {
        auto& prefix=*region.typed_prefix;
        if (!same_object_type(prefix.type,type) || !affine_equal(state,*finish,prefix.count))
            fail(span,"discard must consume the complete live typed prefix or a proved suffix");
        region.retired_prefixes.push_back({*start,prefix.count,state.fresh()});
        // Exact aliases formed before promotion retain their original
        // witnesses only when their original element provably survives.
        for (auto at=region.objects.begin();at!=region.objects.end();) {
            if (affine_order(state,AffineBound{{},at->first / *stride},*start,true)) {++at;continue;}
            region.scalar_lifetimes.erase(at->first);
            region.ended_objects.insert_or_assign(at->first,at->second);
            at=region.objects.erase(at);
        }
        if (affine_order(state,*start,prefix.initialized)) prefix.initialized=*start;
        else if (!affine_order(state,prefix.initialized,*start)) prefix.initialized={};
        prefix.count=*start;prefix.generation=state.fresh();
        if (affine_equal(state,*start,{})) {region.typed_prefix.reset();region.retired_typed_prefix=true;}
        // Preserve only explicitly tracked values whose location survives.
        for (auto it=region.cells.begin();it!=region.cells.end();)
            if (affine_order(state,AffineBound{{},it->first / *stride},*start,true)) ++it;
            else it=region.cells.erase(it);
    } else if (length.exact() && length.low<=4096 && start->terms.empty() && !region.objects.empty()) {
        for (i64 i=0;i<length.low;++i) {
            budget(span);
            auto element=add(start->constant,i);
            const auto offset=element?multiply_nonnegative(*element,*stride):std::optional<i64>{};
            if (!offset) fail(span,"typed prefix discard extent overflows");
            const auto object=region.objects.find(*offset);
            if (object==region.objects.end() || region.object_regions.contains(*offset) || !same_object_type(object->second,type))
                fail(span,"typed prefix discard requires every matching live independent scalar object");
        }
        for (i64 i=0;i<length.low;++i) {
            const auto offset=(start->constant+i)**stride;
            region.ended_objects.insert_or_assign(offset,type);region.objects.erase(offset);region.scalar_lifetimes.erase(offset);
            region.cells.erase(offset);
        }
    } else if (incoming && !region.has_objects() && !region.retired_typed_prefix && region.ended_objects.empty() && affine_equal(state,*start,{})) {
        state.require(describe_region(state,address.region)+" requires the complete live independent scalar prefix of "+label+" and release authority",span);
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;region.retired_typed_prefix=true;
    } else fail(span,"discard requires a matching live typed prefix");
    region.initialized_all=false;region.initialized_ranges.clear();region.symbolic_cells.clear();
    if (region.retired_typed_prefix) region.cells.clear();
    if (incoming) for (auto& [other_id,other]:state.regions)
        if (other_id!=address.region && other.kind==RegionKind::Parameter && !state.disjoint.contains(pair(other_id,address.region))) {
            other.possible_releases.insert(address.region);other.cells.clear();other.symbolic_cells.clear();
        }
    state.effects.push_back("end counted scalar prefix suffix lifetimes");
}

void Engine::lifetime_transition(State& state, Frame& frame, const Function::LifetimeTransition& event) {
    if (receiver_trace) fail(event.span,"receiver induction cannot change an element or backing lifetime");
    std::optional<Value> range_count;
    if (event.count) {
        auto count=lookup(frame,event.count);
        if (count.type.pointer_depth) {
            auto stored_type=count.type;stored_type.remove_pointers();stored_type.reference_access=0;
            count=load(state,count,stored_type,event.span);
        }
        range_count=count;
        const auto length=state.interval(count);
        if (length.exact() && length.low==0) return; // the loop has no body execution
    }
    auto pointer = lookup(frame,event.address);
    if (event.count && pointer.type.pointer_depth == 2) {
        auto stored_type=pointer.type; stored_type.remove_pointers(); stored_type.reference_access=0;
        pointer=load(state,pointer,stored_type,event.span);
    }
    check_scalar_lifetime(state,pointer,event.span);
    if (pointer.address.kind != AddressKind::Region || pointer.address.sum_member)
        fail(event.span,"placement lifetime needs a trackable address identity");
    const auto id = pointer.address.region;
    if (state.inferred_array_subobject(id))
        fail(event.span,"changing the lifetime of an inferred typed input element requires verified backing storage");
    thread_access(state,id,true,event.span,true);
    auto& region = state.regions.at(id);
    if (region.class_tail || (region.backing && state.regions.at(region.backing).class_tail))
        fail(event.span,"placement overlapping a summarized class range needs a checked range transition");
    if (!event.count && (region.typed_prefix || region.retired_typed_prefix)) {
        if (!scalar(event.type) || event.type.pointer_depth || builtin(event.type)==K::kw_u08)
            fail(event.span,"individual placement requires splitting the counted scalar prefix");
        Value one;one.range=Interval::constant(1);
        typed_prefix_transition(state,pointer,one,event.type,event.begin,event.span,false);
        if (event.begin) {
            pointer.address.scalar_lifetime=0;pointer.address.prefix_origin.reset();
            assign(frame,event.address,state.remember(bind_scalar_lifetime(state,pointer,event.type)));
        }
        return;
    }
    // A placement starts a language object lifetime, not external backing.
    if (event.begin && region.kind==RegionKind::External)
        fail(event.span,"placement requires explicitly established backing storage for a modeled native result");
    const auto* event_class=program.find(event.type.class_type);
    const bool tagged_sum=event_class && !event.type.pointer_depth && !event.type.reference_access &&
        event_class->result_type && !event_class->failure_transport;
    if (event.begin && !event.count && (record(event.type) || tagged_sum)) {
        const auto backing=region.backing?region.backing:id;
        auto& root=state.regions.at(backing);
        const auto* backing_class=program.find(root.object_type.class_type);
        const bool stack_bytes=root.kind==RegionKind::Stack && backing_class && backing_class->array_element.class_type &&
            builtin(backing_class->array_element)==K::kw_u08;
        if (root.declared_bytes || root.kind==RegionKind::Resource || stack_bytes) {
            // Semantic sum storage has no byte-overlay proof yet. It can
            // nevertheless reconstruct its exact vacated typed member slot.
            if (tagged_sum) fail(event.span,"tagged-union placement needs its own vacated typed storage");
            const auto width=size(event.type),alignment=native_alignment(event.type);
            auto offset=add(region.backing_offset,pointer.address.offset.low);
            if (!width || !alignment || !offset || *offset<0 || !pointer.address.offset.exact() || pointer.address.offset_symbol ||
                root.alive!=Liveness::Live || root.nullness!=Nullness::NonNull || root.discarded_range || root.foreign_consumed || root.read_only)
                fail(event.span,"class placement requires live writable backing of its native layout");
            auto last=add(*offset,*width);
            if (!last || !proven_extent_at_least(state,root,*last))
                fail(event.span,"class placement exceeds its proved backing byte range");
            if (const auto known=proved_alignment(state,root);known && (*known<*alignment || *offset%*alignment!=0))
                fail(event.span,"class placement lacks proved backing alignment");
            // External physical backing alignment remains the language's
            // explicit placement precondition, not an invented guarantee.
            for (const auto& [start,type]:root.objects) {
                auto end=add(start,size(type).value_or(0));
                if (!end || (start<*last && *end>*offset)) fail(event.span,"class placement overlaps a live typed object");
            }
            for (auto it=root.cells.begin();it!=root.cells.end();) {
                const auto end=add(it->first,size(it->second.type).value_or(0));
                if (!end || (it->first<*last && *end>*offset)) it=root.cells.erase(it);else ++it;
            }
            root.initialized_all=false;root.initialized_ranges.clear();root.symbolic_cells.clear();
            const auto fresh=state.fresh();
            Region object;object.kind=RegionKind::Stack;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
            // The obligation belongs to the owner of the surviving backing.
            // Constructing through a caller's storage is a real outward state
            // transition, not an allocation local to the helper's call frame.
            object.owner_frame=root.owner_frame;object.backing=backing;object.backing_offset=*offset;object.placement_object=true;
            object.object_type=event.type;object.extent=Interval::constant(*width);object.alignment=alignment;
            state.regions.emplace(fresh,std::move(object));
            root.objects.emplace(*offset,event.type);root.object_regions.emplace(*offset,fresh);
            pointer.address={AddressKind::Region,fresh,{0,0}};
            assign(frame,event.address,state.remember(std::move(pointer)));
            state.effects.push_back("construct class lifetime over proved byte range");
            return;
        }
        // A replacement may occupy either a complete local's backing or the
        // vacant member slot of a still-live enclosing object. Member
        // reconstruction restores its enclosing destruction responsibility.
        const auto parent=root.parent;
        std::optional<usize> slot;
        if (parent) {
            const auto& enclosing=state.regions.at(parent);
            if (enclosing.alive==Liveness::Live && !enclosing.read_only) {
                const auto occupant=root.occupant?root.occupant:backing;
                for (const auto& [index,member]:enclosing.fields) if (member==occupant) {
            if (slot) fail(event.span,"scalar member placement requires one unique current storage slot");
            slot=index;
        }
            }
        }
        const bool available=parent?slot.has_value():(root.kind==RegionKind::Stack && root.storage_frame==frame.id);
        if (pointer.address.offset_symbol || !pointer.address.offset.exact() || pointer.address.offset.low!=0 ||
            !available || root.failure_storage || root.storage_ended || root.alive!=Liveness::Dead || root.read_only ||
            (root.occupant && state.regions.at(root.occupant).alive==Liveness::Live) || !same_object_type(root.object_type,event.type))
            fail(event.span,"class placement requires proved vacant complete-object storage or member slot of the matching layout");
        const auto fresh=state.fresh();
        Region object;object.kind=root.kind;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
        object.owner_frame=parent?state.regions.at(parent).owner_frame:frame.id;object.backing=backing;object.parent=parent;
        object.placement_object=!parent;object.object_type=event.type;
        object.extent=Interval::constant(size(event.type).value_or(0));object.alignment=native_alignment(event.type);
        state.regions.emplace(fresh,std::move(object));
        root.occupant=fresh;
        if (parent) state.regions.at(parent).fields.insert_or_assign(*slot,fresh);
        pointer.address={AddressKind::Region,fresh,{0,0}};
        assign(frame,event.address,state.remember(std::move(pointer)));
        state.effects.push_back("construct fresh object lifetime in existing storage");
        return;
    }
    const auto width = size(event.type);
    if (!width || !scalar(event.type)) fail(event.span,"placement lifetime needs a supported scalar type");
    // The retired value and the storage slot have distinct identities.
    // Ordinary scalar members do not use the raw allocation object map;
    // reconstruct only their exact vacated slot in a still-live parent.
    // Replacing the parent's current member region creates a fresh lifetime,
    // while aliases to every previous occupant remain permanently dead.
    if (event.begin && !event.count && region.parent) {
        const auto backing=region.backing?region.backing:id;
        auto& root=state.regions.at(backing);
        const auto parent=root.parent;
        if (!parent || region.parent!=parent || region.alive!=Liveness::Dead ||
            !pointer.address.offset.exact() || pointer.address.offset.low!=0 || pointer.address.offset_symbol ||
            region.object_type!=event.type || root.object_type!=event.type ||
            root.alive!=Liveness::Dead || root.storage_ended || root.discarded_range || root.foreign_consumed ||
            root.read_only || root.failure_storage || root.has_objects() || root.declared_bytes ||
            root.typed_prefix || root.retired_typed_prefix || region.storage_ended || region.foreign_consumed ||
            region.read_only || !root.extent.exact() || root.extent.low!=*width ||
            !root.alignment || root.alignment!=native_alignment(event.type))
            fail(event.span,"scalar member placement requires its exact vacant writable storage slot");
        const auto& enclosing=state.regions.at(parent);
        const auto* cls=program.find(enclosing.object_type.class_type);
        const auto occupant=root.occupant?root.occupant:backing;
        const auto& previous=state.regions.at(occupant);
        std::optional<usize> slot;
        for (const auto& [index,member]:enclosing.fields) if (member==occupant) {
            if (slot) fail(event.span,"scalar member placement requires one unique current storage slot");
            slot=index;
        }
        if (!slot || !cls || !record(enclosing.object_type) || cls->result_type || cls->untagged_union ||
            *slot>=cls->fields.size() || cls->fields[*slot].type!=event.type ||
            previous.parent!=parent || previous.object_type!=event.type || previous.alive!=Liveness::Dead ||
            previous.storage_ended || previous.foreign_consumed || previous.read_only ||
            state.pending_relinquish.contains(occupant))
            fail(event.span,"scalar member placement requires its exact vacant writable storage slot");
        // Every enclosing object/backing must still be live; a dead ancestor
        // cannot be revived by using an old field address.
        for (auto ancestor=parent;ancestor;) {
            const auto& owner=state.regions.at(ancestor);
            if (owner.alive!=Liveness::Live || owner.nullness!=Nullness::NonNull || owner.storage_ended ||
                owner.discarded_range || owner.foreign_consumed || owner.read_only || owner.kind==RegionKind::Parameter ||
                owner.kind==RegionKind::External)
                fail(event.span,"scalar member placement requires live writable enclosing storage");
            if (owner.parent) {
                const auto& containing=state.regions.at(owner.parent);
                const auto* containing_class=program.find(containing.object_type.class_type);
                std::optional<usize> current_slot;
                for (const auto& [index,member]:containing.fields) if (member==ancestor) {
                    if (current_slot) fail(event.span,"scalar member placement requires one unique current enclosing slot");
                    current_slot=index;
                }
                if (!current_slot || !containing_class || !record(containing.object_type) ||
                    containing_class->result_type || containing_class->untagged_union ||
                    *current_slot>=containing_class->fields.size() || containing_class->fields[*current_slot].type!=owner.object_type)
                    fail(event.span,"scalar member placement requires its current enclosing subobject identity");
            } else if (owner.backing) {
                const auto& physical=state.regions.at(owner.backing);
                if (physical.kind==RegionKind::Resource || physical.object_regions.contains(owner.backing_offset)) {
                    const auto object=physical.object_regions.find(owner.backing_offset);
                    const auto layout=physical.objects.find(owner.backing_offset);
                    const auto owner_width=size(owner.object_type),owner_alignment=native_alignment(owner.object_type);
                    const auto finish=owner_width?add(owner.backing_offset,*owner_width):std::optional<i64>{};
                    const auto alignment=proved_alignment(state,physical);
                    if (physical.alive!=Liveness::Live || physical.nullness!=Nullness::NonNull || physical.storage_ended ||
                        physical.foreign_consumed || physical.discarded_range || physical.read_only ||
                        object==physical.object_regions.end() || object->second!=ancestor ||
                        layout==physical.objects.end() || layout->second!=owner.object_type ||
                        !owner_width || !owner_alignment || *owner_alignment<=0 || owner.backing_offset<0 || !finish ||
                        !proven_extent_at_least(state,physical,*finish) || !alignment || *alignment<*owner_alignment ||
                        owner.backing_offset%*owner_alignment!=0)
                        fail(event.span,"scalar member placement requires live writable allocation backing");
                } else if (physical.storage_ended || physical.foreign_consumed || physical.read_only ||
                    physical.occupant!=ancestor || physical.object_type!=owner.object_type)
                    fail(event.span,"scalar member placement requires live writable enclosing storage");
            }
            ancestor=owner.parent;
        }
        const auto fresh=state.fresh();
        Region object;object.kind=root.kind;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
        object.owner_frame=enclosing.owner_frame;object.backing=backing;object.parent=parent;
        object.object_type=event.type;object.extent=Interval::constant(*width);object.alignment=native_alignment(event.type);
        state.regions.emplace(fresh,std::move(object));
        root.occupant=fresh;
        state.regions.at(parent).fields.insert_or_assign(*slot,fresh);
        pointer.address={AddressKind::Region,fresh,{0,0}};
        assign(frame,event.address,state.remember(std::move(pointer)));
        state.effects.push_back("construct fresh scalar member lifetime in its existing storage slot");
        return;
    }
    const bool is_byte = builtin(event.type) == K::kw_u08 && !event.type.pointer_depth;
    const auto base = pointer.address.offset.exact() && pointer.address.offset.low == 0 && !pointer.address.offset_symbol;
    const auto end_range = [&] {
        region.declared_bytes = false;
        region.discarded_range = true;
        region.initialized_all = false; region.initialized_ranges.clear();
        region.cells.clear(); region.symbolic_cells.clear();
        if (region.kind != RegionKind::Resource && region.kind != RegionKind::Parameter) region.alive = Liveness::Dead;
        state.effects.push_back("end byte lifetimes of " + describe_region(state,id));
    };
    if (event.count) {
        if (!is_byte) {typed_prefix_transition(state,pointer,*range_count,event.type,event.begin,event.span);return;}
        if (!base) fail(event.span,"byte lifetime range requires its base address");
        const auto& count=*range_count;
        const auto length = state.interval(count);
        if (!length.low_known || length.low < 0) fail(event.span,"byte lifetime count must be nonnegative");
        if (event.begin) {
            if (region.discarded_range)
                fail(event.span,"byte-range reconstruction requires fresh lifetime provenance");
            if (region.alive == Liveness::Dead || region.foreign_consumed || region.nullness == Nullness::Null)
                fail(event.span,"cannot construct byte lifetimes through an ended or null address");
            if (region.declared_bytes || region.has_objects()) fail(event.span,"overlapping live byte lifetime ranges");
            if (region.kind == RegionKind::Parameter && state.infer_requirements) {
                state.require(describe_region(state,id) + " placement requires live writable backing of argument size",event.span);
                region.alive = Liveness::Live; region.nullness = Nullness::NonNull;
                region.extent = length; region.extent_symbol = count.symbol;
            } else {
                const bool same = region.extent_symbol && region.extent_symbol == count.symbol;
                if (region.alive != Liveness::Live || region.read_only ||
                    (!same && (!length.high_known || length.high > state.extent(region).low)))
                    fail(event.span,"byte lifetime range exceeds the existing backing region");
                // A prefix declaration must not grant the remainder of an
                // independently known allocation as typed bytes.
                if (!same && !(length.exact() && state.extent(region).exact() && length.low == state.extent(region).low))
                    fail(event.span,"partial byte lifetime declarations are not yet modeled");
            }
            region.declared_bytes = true; region.discarded_range = false;
            region.construction_origin=event.span;
            if (region.kind==RegionKind::External && !region.owner_frame) region.owner_frame=frame.id;
            region.initialized_all = false; region.initialized_ranges.clear(); region.cells.clear(); region.symbolic_cells.clear();
            state.effects.push_back("construct uninitialized u08 range of " + describe_region(state,id) +
                " with symbolic extent #" + std::to_string(count.symbol));
        } else {
            if (region.kind == RegionKind::Parameter && state.infer_requirements && !region.declared_bytes) {
                if (region.alive == Liveness::Dead || region.nullness == Nullness::Null)
                    fail(event.span,"cannot discard ended byte lifetimes");
                state.require(describe_region(state,id) + " requires the complete live byte lifetime range of argument size",event.span);
                region.alive=Liveness::Live; region.nullness=Nullness::NonNull;
                region.extent = length; region.extent_symbol = count.symbol;
            } else {
                const auto existing = state.extent(region);
                const bool same = region.extent_symbol && region.extent_symbol == count.symbol;
                if (region.alive != Liveness::Live || !region.declared_bytes ||
                    (!same && !(length.exact() && existing.exact() && length.low == existing.low)))
                    fail(event.span,"discard must consume the complete declared byte range");
            }
            if (region.has_objects()) fail(event.span,"destroy typed objects before discarding their byte storage");
            end_range();
        }
        return;
    }
    if (!pointer.address.offset.exact() || pointer.address.offset_symbol)
        fail(event.span,"scalar placement requires one established symbolic object location (range form supports runtime extent)");
    const auto offset = pointer.address.offset.low;
    if (region.alive == Liveness::Dead || region.nullness == Nullness::Null)
        fail(event.span,"cannot change lifetime of an ended or null address");
    if (event.begin) {
        if (region.discarded_range) fail(event.span,"reconstruction requires fresh lifetime provenance");
        if (is_byte && region.declared_bytes) fail(event.span,"placement overlaps an existing live byte lifetime");
        bool whole_byte_range=false;
        if (region.alive != Liveness::Live || region.read_only || !covered(state,region,pointer.address,*width))
            fail(event.span,"placement lacks the required typed backing range");
        if (const auto backing=proved_alignment(state,region),required=native_alignment(event.type);
            backing && required && (*backing<*required || offset%*required!=0))
            fail(event.span,"scalar placement lacks proved backing alignment");
        // Byte storage can carry an overlapping typed object. Two live
        // incompatible typed objects cannot occupy the same interval.
        const auto last = add(offset,*width);
        if (!last) fail(event.span,"placement range overflows");
        for (const auto& [start,type]:region.objects) {
            auto end = add(start,size(type).value_or(0));
            if (!end || (start < *last && *end > offset))
                fail(event.span,"placement overlaps an existing live typed object");
        }
        reuse_retired_scalar_bytes(region,offset,*last,event.span);
        // A single explicitly constructed u08 is a real lifetime too.
        // A one-byte backing uses the same range model as counted placement;
        // a partial placement records just its exact object, not the rest of
        // the allocation.
        if (is_byte && base && region.kind==RegionKind::Resource && state.extent(region).exact() && state.extent(region).low==1)
            whole_byte_range=true;
        if (whole_byte_range) {
            region.declared_bytes=true;region.construction_origin=event.span;
        } else {
            region.objects.emplace(offset,event.type);
            const auto generation=state.fresh();
            region.scalar_lifetimes.insert_or_assign(offset,generation);
            pointer.address.scalar_origin=offset;
            pointer.address.scalar_lifetime=generation;
            assign(frame,event.address,state.remember(pointer));
        }
        region.initialized_all = false; region.initialized_ranges.clear();
        for (auto at=region.cells.begin();at!=region.cells.end();) {
            auto end=add(at->first,size(at->second.type).value_or(0));
            if (!end || (at->first < *last && *end > offset)) at=region.cells.erase(at); else ++at;
        }
        region.symbolic_cells.clear();
        state.effects.push_back("begin uninitialized object lifetime of " + describe_region(state,id));
    } else {
        if (is_byte && base && region.declared_bytes && state.extent(region).exact() && state.extent(region).low==1) {
            if (region.has_objects()) fail(event.span,"destroy typed objects before discarding their byte storage");
            end_range(); return;
        }
        auto at=region.objects.find(offset);
        if (at==region.objects.end() || !same_object_type(at->second,event.type))
            fail(event.span,"discard requires the matching live typed object");
        region.ended_objects.insert_or_assign(offset,at->second);
        region.scalar_lifetimes.erase(offset);
        region.objects.erase(at); region.cells.erase(offset); region.symbolic_cells.clear(); region.initialized_ranges.clear();
        state.effects.push_back("end typed object lifetime of " + describe_region(state,id));
    }
}

} // namespace intermediate::proof
