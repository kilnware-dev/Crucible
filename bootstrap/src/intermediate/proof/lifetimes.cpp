#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"

namespace intermediate::proof {

bool Engine::covered(const State& state, const Region& region, const Address& address, i64 width) const {
    // A verified counted prefix is itself evidence of its backing range,
    // including an independently inferred caller obligation.
    if (typed_prefix_covers(state,region,address,width)) return true;
    if (address.offset_symbol && region.extent_symbol && address.offset.low_known && address.offset.low>=0 &&
        (width==0 || width==1) && state.proves_order(address.offset_symbol,region.extent_symbol,width==1)) return true;
    if (address.offset_symbol && region.extent_symbol && width>=0) {
        const auto offset=affine_interval(state,address.offset,address.offset_symbol);
        const auto extent=affine_symbol(state,region.extent_symbol);
        if (offset && extent) if (const auto end=affine_add(*offset,AffineBound{{},width}))
            if (affine_order(state,{},*offset) && affine_order(state,*end,*extent)) return true;
    }
    const auto end = add(address.offset.high,width);
    return address.offset.bounded() && address.offset.low >= 0 && end &&
        proven_extent_at_least(state,region,*end);
}

std::optional<Id> Engine::inferred_loop_read_bound(const State& state,const Region& region,const Address& address,i64 width) const {
    if (width!=1 || !address.offset_symbol || !address.offset.low_known || address.offset.low<0 ||
        region.kind!=RegionKind::Parameter || !region.parameter || region.parent || region.declared_bytes ||
        region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range || !region.readable)
        return {};
    for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) return {};
    for (auto bound:state.loop_read_bounds) {
        if (state.proves_order(address.offset_symbol,bound,true)) return bound;
        if (const auto found=state.intervals.find(bound);found!=state.intervals.end() &&
            address.offset.high_known && found->second.low_known && address.offset.high<found->second.low) return bound;
    }
    return {};
}

bool Engine::initialized_range(const State& state,const Region& region,const Address& address,i64 width) const {
    if (region.initialized_all) return true;
    for (const auto& range:region.initialized_ranges) {
        auto count=range.count;
        if (range.count_symbol) if (auto at=state.intervals.find(range.count_symbol);at!=state.intervals.end()) count=at->second;
        if (!address.offset.low_known || address.offset.low<range.offset) continue;
        if (range.offset==0 && width==1 && address.offset_symbol && range.count_symbol &&
            state.proves_order(address.offset_symbol,range.count_symbol,true)) return true;
        const auto end=count.low_known?add(range.offset,count.low):std::optional<i64>{};
        const auto accessed=address.offset.high_known?add(address.offset.high,width):std::optional<i64>{};
        if (end && accessed && *accessed<=*end) return true;
    }
    return false;
}

std::optional<AffineBound> Engine::typed_prefix_index(const State& state,const Address& address,i64 stride) const {
    if (stride<=0) return {};
    if (stride==1) return affine_interval(state,address.offset,address.offset_symbol);
    if (!address.offset_symbol && address.offset.exact() && address.offset.low%stride==0)
        return AffineBound{{},address.offset.low/stride};
    return {};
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

void Engine::typed_prefix_transition(State& state,const Value& pointer,const Value& count,Type type,bool begin,SourceSpan span) {
    const auto& address=pointer.address;
    auto& region=state.regions.at(address.region);
    const auto length=state.interval(count);
    const auto stride=size(type), alignment=native_alignment(type);
    const auto start=stride?typed_prefix_index(state,address,*stride):std::optional<AffineBound>{};
    const auto amount=affine_value(state,count);
    const auto finish=start && amount?affine_add(*start,*amount):std::optional<AffineBound>{};
    if (!length.low_known || length.low<0 || !stride || *stride<=0 || !alignment || *alignment<=0 ||
        !start || !finish || !affine_order(state,{},*start) ||
        type.pointer_depth || !pointer.type.mutable_pointee() ||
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
                if (other_id!=address.region && other.kind==RegionKind::Parameter && other.has_objects() &&
                    !state.disjoint.contains(pair(other_id,address.region))) {
                    state.require("distinct independent typed prefix backing: "+describe_region(state,address.region)+" and "+
                        describe_region(state,other_id),span);state.disjoint.insert(pair(other_id,address.region));
                }
            region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
            if (!region.alignment || *region.alignment<*alignment) region.alignment=*alignment;
        } else {
            if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
                !counted_extent_fits(state,region,*finish,*stride))
                fail(span,"typed prefix placement exceeds its proved backing byte range");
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
                    for (auto retired=region.ended_objects.begin();retired!=region.ended_objects.end();) {
                        const auto end=add(retired->first,size(retired->second).value_or(0));
                        if (!end) fail(span,"retired scalar layout is not established");
                        if (retired->first<offset+*stride && *end>offset) {
                            if (retired->first<offset || *end>offset+*stride)
                                fail(span,"counted scalar placement partially overlaps a retired object");
                            retired=region.ended_objects.erase(retired);
                        } else ++retired;
                    }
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
    if (!event.count && (region.typed_prefix || region.retired_typed_prefix)) {
        if (!scalar(event.type) || event.type.pointer_depth || builtin(event.type)==K::kw_u08)
            fail(event.span,"individual placement requires splitting the counted scalar prefix");
        Value one;one.range=Interval::constant(1);
        typed_prefix_transition(state,pointer,one,event.type,event.begin,event.span);
        if (event.begin) {
            pointer.address.scalar_lifetime=0;pointer.address.prefix_origin.reset();
            assign(frame,event.address,state.remember(bind_scalar_lifetime(state,pointer,event.type)));
        }
        return;
    }
    if (event.begin && region.kind==RegionKind::External && region.requires_explicit_backing)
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
                for (const auto& [index,member]:enclosing.fields) if (member==occupant) {slot=index;break;}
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
    const bool is_byte = builtin(event.type) == K::kw_u08 && !event.type.pointer_depth;
    const auto base = pointer.address.offset.exact() && pointer.address.offset.low == 0 && !pointer.address.offset_symbol;
    const auto end_range = [&] {
        region.declared_bytes = false;
        region.discarded_range = true;
        region.initialized_all = false; region.initialized_ranges.clear();
        region.cells.clear(); region.symbolic_cells.clear();
        if (region.kind != RegionKind::Resource) region.alive = Liveness::Dead;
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
            if (region.kind == RegionKind::External) {
                // The language's placement precondition (actual accessible,
                // aligned storage) is a semantic UB boundary, not inferred
                // from the foreign function's signature or runtime address.
                region.alive = Liveness::Live;
                region.nullness = Nullness::NonNull;
                region.extent = length; region.extent_symbol = count.symbol;
            } else if (region.kind == RegionKind::Parameter && state.infer_requirements) {
                state.require(describe_region(state,id) + " placement requires accessible backing by language semantics",event.span);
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
        if (region.kind == RegionKind::External && !region.declared_bytes && is_byte && base) {
            region.alive = Liveness::Live; region.nullness = Nullness::NonNull;
            region.extent = Interval::constant(1); region.extent_symbol = 0;
            whole_byte_range=true;
            if (!region.owner_frame) region.owner_frame=frame.id;
        } else if (region.alive != Liveness::Live || region.read_only || !covered(state,region,pointer.address,*width))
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
        for (auto retired=region.ended_objects.begin();retired!=region.ended_objects.end();) {
            const auto end=add(retired->first,size(retired->second).value_or(0));
            if (!end) fail(event.span,"retired object has no checked layout");
            if (retired->first < *last && *end > offset) {
                if (retired->first<offset || *end>*last)
                    fail(event.span,"placement partially overlaps a retired object range");
                // All aliases bearing the old immutable generation remain
                // invalid, even if a fresh object has the same byte address.
                retired=region.ended_objects.erase(retired);
            } else ++retired;
        }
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

std::vector<Outcome> Engine::opaque_call(const Function& fn, State state, const std::vector<Value>& args, Id caller_frame, SourceSpan span) {
    const auto unsupported = [&] { fail(span,"foreign call has no trusted state-transition contract: " +
        std::string(identifiers.find(fn.name))); };
    // Opaque native address production conveys no access, extent, ownership,
    // initialization, freshness or non-null guarantee. The placement
    // operation's semantic precondition is the only byte-lifetime boundary.
    if (fn.c_variadic || (!fn.native_extern && fn.function_abi != "\"C\"" && fn.function_abi != "\"system\"")) unsupported();
    for (const auto& [id,region]:state.regions)
        if (region.kind==RegionKind::Resource && region.alive==Liveness::Live && !region.discarded_range)
            fail(span,"opaque foreign call cannot prove preservation of an existing owned resource");
    // A native call cannot end an already established Cinnabar object
    // lifetime: doing so violates the accessible-storage semantic boundary.
    // It may change bytes. Preserve initialization only for byte objects
    // (every bit pattern represents a byte), not values or typed provenance.
    const auto forget_external_values=[&] {
        const auto physical=[&](Id id) {
            while (state.regions.at(id).backing || state.regions.at(id).parent) {
                const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
            }
            return id;
        };
        for (auto& [id,region]:state.regions) if (state.regions.at(physical(id)).kind==RegionKind::External && region.alive==Liveness::Live) {
            for (auto it=region.cells.begin();it!=region.cells.end();) {
                if (!byte_type(it->second.type)) { it=region.cells.erase(it); continue; }
                Value value; value.type=it->second.type; value.range=numeric_type_range(value.type);
                it->second.value=state.remember(value); ++it;
            }
            for (auto it=region.symbolic_cells.begin();it!=region.symbolic_cells.end();) {
                if (!byte_type(it->second.type)) { it=region.symbolic_cells.erase(it); continue; }
                Value value; value.type=it->second.type; value.range=numeric_type_range(value.type);
                it->second.value=state.remember(value); ++it;
            }
        }
    };
    if (fn.return_type.pointer_depth) {
        for (const auto& arg:args)
            if (arg.type.pointer_depth && arg.address.kind != AddressKind::Null) unsupported();
        // A foreign call cannot silently discharge a Cinnabar destruction
        // obligation. Other bytes may have changed, so forget value evidence
        // while retaining the logical lifetime and its debt. Releasing
        // occupied backing without ending the objects is semantic UB.
        forget_external_values();
        const auto id=state.fresh(); Region region; region.kind=RegionKind::External; region.owner_frame=caller_frame;
        state.regions.emplace(id,std::move(region));
        Value result; result.type=fn.return_type; result.address={AddressKind::Region,id,{0,0}};
        state.effects.push_back("opaque foreign address (no byte permissions)");
        result=state.remember(result);
        return single_outcome({std::move(state),std::move(result)});
    }
    if (builtin(fn.return_type)==K::kw_void) {
        bool handoff=false;
        for (const auto& arg:args) if (arg.type.pointer_depth) {
            if (arg.address.kind!=AddressKind::Region || !arg.address.offset.exact() || arg.address.offset.low!=0 || arg.address.offset_symbol)
                unsupported();
            auto& region=state.regions.at(arg.address.region);
            if (!region.discarded_range || region.foreign_consumed || region.has_objects()) unsupported();
            region.foreign_consumed=true; handoff=true;
        }
        if (!handoff) unsupported();
        forget_external_values();
        state.effects.push_back("opaque foreign handoff of ended byte lifetime range");
        return single_outcome({std::move(state),{}});
    }
    unsupported();
    return {};
}

} // namespace intermediate::proof
