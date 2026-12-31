#include "intermediate/proof/engine.hpp"

namespace intermediate::proof {

bool Engine::covered(const State& state, const Region& region, const Address& address, i64 width) const {
    if (address.offset_symbol && width == 1 && region.extent_symbol && address.offset.low_known && address.offset.low>=0) {
        if (state.proves_order(address.offset_symbol,region.extent_symbol,true)) return true;
    }
    const auto end = add(address.offset.high,width);
    return address.offset.bounded() && address.offset.low >= 0 && end &&
        state.extent(region).low_known && *end <= state.extent(region).low;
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

void Engine::lifetime_transition(State& state, Frame& frame, const Function::LifetimeTransition& event) {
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
            const auto extent=state.extent(root);
            if (!last || !extent.low_known || *last>extent.low)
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
        if (!is_byte || !base) fail(event.span,"byte lifetime range requires its base address");
        auto count = lookup(frame,event.count);
        if (count.type.pointer_depth) {
            auto stored_type=count.type; stored_type.remove_pointers(); stored_type.reference_access=0;
            count=load(state,count,stored_type,event.span);
        }
        const auto length = state.interval(count);
        if (!length.low_known || length.low < 0) fail(event.span,"byte lifetime count must be nonnegative");
        if (event.begin) {
            if (region.discarded_range)
                fail(event.span,"byte-range reconstruction requires fresh lifetime provenance");
            if (region.alive == Liveness::Dead || region.foreign_consumed || region.nullness == Nullness::Null)
                fail(event.span,"cannot construct byte lifetimes through an ended or null address");
            if (region.declared_bytes || !region.objects.empty()) fail(event.span,"overlapping live byte lifetime ranges");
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
            if (!region.objects.empty()) fail(event.span,"destroy typed objects before discarding their byte storage");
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
            if (!region.objects.empty()) fail(event.span,"destroy typed objects before discarding their byte storage");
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
            if (!region.discarded_range || region.foreign_consumed || !region.objects.empty()) unsupported();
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
