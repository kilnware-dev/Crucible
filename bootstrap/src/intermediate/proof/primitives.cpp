#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"
#include "intermediate/proof/numeric.hpp"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include "core/intrinsic.hpp"

namespace intermediate::proof {

// These transfers are selected only by the validated proof-only call path.
// A read is an obligation, not a way to turn raw storage into live bytes.
void Engine::require_read_bytes(State& state,const Value& pointer,const Value& amount,SourceSpan span) {
    const auto count=state.interval(amount);
    if ((!count.low_known || count.low<0) && builtin(amount.type)!=K::kw_usize)
        fail(span,"native byte count is not proved nonnegative");
    if (count.exact() && count.low==0) return;
    check_scalar_lifetime(state,pointer,span);
    const auto& address=pointer.address;
    const auto* trace_value=std::getenv("CRUCIBLE_NATIVE_READ_TRACE");
    const bool trace=trace_value && *trace_value;
    if (trace) std::fprintf(stderr,
        "NATIVE_READ_TRACE kind=%u region=%llu offset=[%lld,%lld] bounded=%d shift=%llu count=[%lld,%lld] bounded=%d symbol=%llu\n",
        static_cast<unsigned>(address.kind),static_cast<unsigned long long>(address.region),
        static_cast<long long>(address.offset.low),static_cast<long long>(address.offset.high),address.offset.bounded(),
        static_cast<unsigned long long>(address.offset_symbol),static_cast<long long>(count.low),static_cast<long long>(count.high),
        count.bounded(),static_cast<unsigned long long>(amount.symbol));
    if (address.kind!=AddressKind::Region || address.sum_member)
        fail(span,"native read requires proved byte-range provenance");
    thread_access(state,address.region,false,span);
    auto& region=state.regions.at(address.region);
    // A subobject's bytes cannot outlive its enclosing object or backing.
    std::set<Id> visited;
    const auto enclosing=[&](auto&& self,Id id)->void {
        if (!id || !visited.insert(id).second) return;
        const auto& owner=state.regions.at(id);
        if (owner.alive!=Liveness::Live || owner.discarded_range || owner.storage_ended || !owner.readable)
            fail(span,"native read requires a live readable enclosing lifetime");
        thread_access(state,id,false,span);
        self(self,owner.parent);self(self,owner.backing);
    };
    enclosing(enclosing,region.parent);enclosing(enclosing,region.backing);
    if (region.retired_typed_prefix || region.class_tail || state.quantified_read_input(address.region))
        fail(span,"native read requires a supported live representation range");
    if (region.typed_prefix) {
        const auto& prefix=*region.typed_prefix;
        const auto width=size(prefix.type), native_width=native_size(prefix.type);
        const auto start=affine_interval(state,address.offset,address.offset_symbol);
        const auto bytes=affine_value(state,amount);
        const auto finish=start && bytes?affine_add(*start,*bytes):std::optional<AffineBound>{};
        const auto initialized=width?affine_scale(prefix.initialized,*width):std::optional<AffineBound>{};
        if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || !region.readable ||
            !region.possible_releases.empty() || !width || *width<=0 || native_width!=width || prefix.type.pointer_depth ||
            !integer_width(builtin(prefix.type),program.target_layout.pointer_size) || builtin(prefix.type)==K::kw_bool ||
            !start || !bytes || !finish || !initialized || !affine_order(state,{},*start) ||
            !affine_order(state,{},*bytes) || !affine_order(state,*finish,*initialized))
            fail(span,"native read exceeds the initialized live typed prefix");
        return;
    }
    // A fully initialized narrow string literal has immutable, exact
    // byte storage. A varying suffix is a representation read, not a
    // new object or initialization claim. Establish the entire actual
    // affine half-open range, preserving the original literal identity.
    if ((address.offset_symbol || !address.offset.exact()) && region.kind==RegionKind::Literal &&
        region.alive==Liveness::Live && region.nullness==Nullness::NonNull && region.readable && region.read_only &&
        region.initialized_all && !region.storage_ended && !region.discarded_range && !region.foreign_consumed &&
        !region.initialization_forgotten && !region.parent && !region.backing && !region.placement_object &&
        !region.occupant && !region.declared_bytes && !region.has_objects() && region.fields.empty() &&
        region.object_regions.empty() && region.ended_objects.empty() && region.scalar_lifetimes.empty() &&
        region.retired_prefixes.empty() && region.possible_releases.empty() && !address.scalar_lifetime &&
        !address.prefix_origin && !region.object_type.pointer_depth && !region.object_type.reference_access &&
        builtin(region.object_type)==K::kw_char && native_size(region.object_type)==std::optional<i64>{1}) {
        const auto start=affine_interval(state,address.offset,address.offset_symbol);
        const auto bytes=affine_value(state,amount);
        const auto finish=start && bytes?affine_add(*start,*bytes):std::optional<AffineBound>{};
        const auto extent=state.extent(region);
        if (start && bytes && finish && extent.exact() && extent.low>=0 &&
            affine_order(state,{},*start) && affine_order(state,{},*bytes) &&
            affine_order(state,*finish,AffineBound{{},extent.low})) return;
        if (trace) std::fprintf(stderr,"NATIVE_READ_TRACE literal affine bounds rejected extent=%lld start=%d bytes=%d finish=%d\n",
            static_cast<long long>(extent.low),bool(start),bool(bytes),bool(finish));
    }
    if (address.offset_symbol || !address.offset.exact() || address.offset.low<0)
        fail(span,"native read requires proved byte-range provenance");
    if (region.kind==RegionKind::Parameter && state.infer_requirements && region.parameter && !region.initialization_forgotten) {
        if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range || region.storage_ended || region.foreign_consumed || !region.readable)
            fail(span,"native read designates invalidated storage");
        for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
            state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,address.region),span);
            state.disjoint.insert(pair(address.region,killed));
        }
        state.require(describe_region(state,address.region)+" requires readable initialized byte representation from offset "+
            std::to_string(address.offset.low)+" for "+(count.exact()?std::to_string(count.low):"symbol #"+std::to_string(amount.symbol))+" bytes",span);
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
        return;
    }
    if (region.terminated_string) {
        const auto n=state.interval(state.symbols.at(region.terminated_string->length));
        const auto end=count.high_known?add(address.offset.low,count.high):std::optional<i64>{};
        bool through_terminator=cstring_relative_terminator(state,region,address.offset.low,amount).has_value();
        Id relative_length=address.offset.low==0?region.terminated_string->length:0;
        if (auto at=region.terminated_string->suffixes.find(address.offset.low);at!=region.terminated_string->suffixes.end()) relative_length=at->second.length;
        if (relative_length && amount.symbol && state.proves_order(amount.symbol,relative_length,false)) through_terminator=true;
        if (amount.numeric_origin && amount.numeric_origin->operation==K::punc_plus && amount.numeric_origin->no_wrap) {
            const auto origin=*amount.numeric_origin;
            for (auto [one,length]:{std::pair{origin.left,origin.right},std::pair{origin.right,origin.left}}) {
                const auto v=state.interval(state.symbols.at(one));
                if (!v.exact() || v.low!=1) continue;
                Value relative=state.symbols.at(length);
                if (cstring_relative_terminator(state,region,address.offset.low,relative)) through_terminator=true;
            }
        }
        if (region.alive!=Liveness::Live || (!through_terminator && (!end || *end<=0 || !n.low_known || *end-1>n.low)))
            fail(span,"native read exceeds the borrowed string representation");
        return;
    }
    const auto extent=state.extent(region);
    if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.discarded_range || region.storage_ended || region.foreign_consumed || !region.readable)
        fail(span,"native read requires live readable storage");
    const auto end=count.high_known?add(address.offset.low,count.high):std::optional<i64>{};
    const bool relational=address.offset.low==0 && amount.symbol && region.extent_symbol &&
        state.proves_order(amount.symbol,region.extent_symbol,false);
    if (!relational && (!end || !extent.low_known || *end>extent.low))
        fail(span,"native read byte count exceeds the proved storage range");
    Type byte=region.object_type;
    // Native scalar representations have no aggregate padding. Read a
    // bounded prefix of an existing complete initialized integer object,
    // using the typed load rather than granting byte lifetimes by casting.
    const auto scalar_width=native_size(byte),semantic_width=size(byte);
    if (!byte.pointer_depth && !byte.reference_access && !byte_type(byte) && integer_width(builtin(byte),program.target_layout.pointer_size) &&
        scalar_width && semantic_width==scalar_width && region.objects.empty() && region.object_regions.empty() && region.fields.empty() &&
        region.ended_objects.empty() && (region.kind==RegionKind::Stack || region.kind==RegionKind::Global || region.borrowed_value) && end && *end<=*scalar_width) {
        auto base=pointer;base.address.offset={0,0};
        (void)load(state,base,byte,span);
        return;
    }
    if (const auto* cls=program.find(byte.class_type);cls && cls->array_element.class_type) byte=cls->array_element;
    // Do not infer initialized padding or read overlapping independent object lifetimes.
    if (!region.objects.empty() || !region.object_regions.empty() || !region.fields.empty() || !region.ended_objects.empty() ||
        !(region.declared_bytes || region.kind==RegionKind::Resource || byte_type(byte)))
        fail(span,"native read requires a supported byte representation");
    if (region.initialized_all) return;
    for (const auto& range:region.initialized_ranges)
        if (range.offset==address.offset.low && amount.symbol && range.count_symbol &&
            state.proves_order(amount.symbol,range.count_symbol,false)) return;
    if (count.high_known && initialized_range(state,region,address,count.high)) return;
    if (!count.high_known || count.high>4096) fail(span,"cannot prove native read range initialized");
    if (!byte_type(byte)) for (const auto& cls:program.classes) if (cls.builtin_type==K::kw_u08) {byte={cls.id};break;}
    for (i64 index=0;index<count.high;++index) {
        budget(span);auto at=pointer;at.address.offset=Interval::constant(address.offset.low+index);
        (void)load(state,at,byte,span);
    }
}

// A native output only changes the value facts of a pre-existing, writable
// object. This initial slice deliberately fails closed on abstract parameter
// roots rather than synthesizing an incoming initialization after failure.
void Engine::observe_native_output(State& state,const Value& destination,std::optional<bool> initialized,SourceSpan span) {
    auto type=destination.type;type.remove_pointers();
    const auto supported=[&](auto&& self,Type t)->bool {
        if (t.pointer_depth || t.reference_access) return false;
        if (scalar(t)) return size(t).has_value();
        const auto* cls=program.find(t.class_type);
        return cls && record(t) && !cls->result_type && !cls->array_element.class_type &&
            std::all_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field){return self(self,field.type);});
    };
    if (!supported(supported,type)) fail(span,"native output requires a complete scalar record without pointer lifetimes");
    access(state,destination,type,true,span);
    auto resolved=resolve_designation(state,destination,type);
    if (resolved.address.kind!=AddressKind::Region || resolved.address.sum_member || resolved.address.offset_symbol ||
        !resolved.address.offset.exact()) fail(span,"native output requires an exact typed designation");
    auto root=resolved.address.region;
    while (state.regions.at(root).parent || state.regions.at(root).backing) {
        const auto& item=state.regions.at(root);root=item.parent?item.parent:item.backing;
    }
    if (state.regions.at(root).kind!=RegionKind::Stack || resolved.address.region!=root ||
        resolved.address.offset.low!=0 || !same_object_type(state.regions.at(root).object_type,type))
        fail(span,"native output currently requires a concrete live stack object; abstract aliases are not modeled");
    if (!initialized.has_value()) return; // validate backing without changing initialization facts
    const auto update=[&](auto&& self,const Value& target,Type t)->void {
        if (!scalar(t)) {
            const auto* cls=program.find(t.class_type);
            for (usize index=0;index<cls->fields.size();++index) {
                budget(span);self(self,field_address(state,target,t,index,span),cls->fields[index].type);
            }
            return;
        }
        const auto at=resolve_designation(state,target,t);
        access(state,at,t,true,span);
        auto& region=state.regions.at(at.address.region);
        // Clear all possibly overlapping byte and numeric facts. The live
        // typed designation and its lifetime identities remain unchanged.
        region.cells.clear();region.symbolic_cells.clear();region.initialized_all=false;
        region.initialized_ranges.clear();region.literal_first_nul.reset();
        if (*initialized) {
            Value value;value.type=t;value.range=numeric_type_range(t);value=state.remember(std::move(value));
            store(state,at,value,t,span);
        }
    };
    update(update,resolved,type);
    state.effects.push_back(*initialized?"observe initialization of existing native output":"forget unspecified native output initialization");
}

void Engine::expire_native_borrows(State& state,Id preserve_frame,Id preserve_region,SourceSpan span) {
    if (!native_borrows_available) return;
    for (auto it=state.borrowed_native_regions.begin();it!=state.borrowed_native_regions.end();) {
        const auto id=*it;auto& region=state.regions.at(id);
        if (region.terminated_string && region.alive==Liveness::Live &&
            (id==preserve_region || (preserve_frame && region.terminated_string->preserve_frame==preserve_frame))) {++it;continue;}
        // This is a conservative borrowed lifetime boundary, not a free or
        // ownership transfer. A later fresh address cannot revive the alias.
        region.terminated_string.reset();region.borrowed_value=false;region.alive=Liveness::Dead;region.invalidating_call=span;
        region.initialized_all=false;region.initialized_ranges.clear();region.cells.clear();region.symbolic_cells.clear();
        it=state.borrowed_native_regions.erase(it);
    }
}

// Collection must not depend on the optional native-borrow domain. Both
// actual argument exposure and loss of pointer bits enter this function.
// This extra witness grants no native permission. Its only effect is to keep
// any possibly retained state from disappearing during closed-call projection.
void Engine::note_projection_exposure(const State& state,const std::vector<Value>& args) {
    if (!state.running_program || state.infer_requirements || state.independent_library_globals || projection_ambiguous_observer) return;
    static const bool disabled=std::getenv("CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION")!=nullptr;
    if (disabled) return;
    std::set<Id> visited;
    std::vector<Id> regions;
    std::vector<const Value*> values;
    for (const auto& value:args) values.push_back(&value);
    const auto add=[&](Id id) {if (id && visited.insert(id).second) regions.push_back(id);};
    const auto drain_values=[&] {
        while (!values.empty()) {
            const auto* value=values.back();values.pop_back();
            if (value->function || (value->type.pointer_depth && value->address.kind==AddressKind::Unknown))
                projection_ambiguous_observer=true;
            if (value->address.kind==AddressKind::Region) add(value->address.region);
            if (value->payload) values.push_back(value->payload.get());
            if (value->record_elements) for (const auto& [slot,member]:*value->record_elements) values.push_back(&member);
            if (value->array_elements) for (const auto& [slot,member]:*value->array_elements) values.push_back(&member);
        }
    };
    drain_values();
    for (usize index=0;index<regions.size() && !projection_ambiguous_observer;++index) {
        const auto id=regions[index];
        const auto found=state.regions.find(id);
        if (found==state.regions.end()) {projection_ambiguous_observer=true;break;}
        const auto& region=found->second;
        projection_exposed_regions.insert(id);
        if (!region.read_only) projection_mutable_exposures.insert(id);
        if (region.kind==RegionKind::Parameter || region.kind==RegionKind::External) {
            // An unknown physical alias can denote storage outside this graph.
            // Do not infer a disjoint or nonretaining witness from its type.
            projection_ambiguous_observer=true;break;
        }
        add(region.parent);add(region.backing);add(region.occupant);
        for (const auto& [slot,field]:region.fields) add(field);
        for (const auto& [offset,object]:region.object_regions) add(object);
        for (const auto& [offset,cell]:region.cells) values.push_back(&cell.value);
        for (const auto& [offset,cell]:region.symbolic_cells) values.push_back(&cell.value);
        if (region.class_tail) values.push_back(&region.class_tail->prototype);
        if (region.native_opaque) {
            for (auto retained:region.native_opaque->retained_storage) add(retained);
            for (auto retained:region.native_opaque->retained_handles) add(retained);
        }
        drain_values();
    }
}

void Engine::expose_native_arguments(State& state,const std::vector<Value>& args,Id source_global_publication,
    bool block_publication_only) {
    note_projection_exposure(state,args);
    const bool window_owner_trace=std::getenv("CRUCIBLE_WINDOW_OWNER_TRACE")!=nullptr;
    if (window_owner_trace) {
        const auto* caller=call_stack.empty()?nullptr:program.find(call_stack.back());
        const auto name=caller?identifiers.find(caller->name):std::string_view{};
        for (const auto& arg:args) if (arg.address.kind==AddressKind::Region)
            std::fprintf(stderr,"WINDOW_OWNER_TRACE exposure caller=%.*s region=%llu publication=%llu bits=%d observer=%d\n",
                static_cast<int>(name.size()),name.data(),static_cast<unsigned long long>(arg.address.region),
                static_cast<unsigned long long>(source_global_publication),block_publication_only,state.native_unknown_global_observer);
    }
    // Abort isolation needs a separate monotone observer record even if
    // borrowed-native-value tracking was not instantiated. Its conservative
    // bit does not manufacture ordinary borrow/publication exposure facts.
    if (native_abort_isolation_available && !source_global_publication && !state.native_abort_observer) {
        const auto observes=[&](auto&& self,const Value& value)->bool {
            if (value.type.pointer_depth) {
                if (value.function || value.address.kind==AddressKind::Unknown) return true;
                if (value.address.kind==AddressKind::Region) {
                    const auto& region=state.regions.at(value.address.region);
                    const auto bytes=state.extent(region);
                    // An opaque native handle cannot designate accessible
                    // Cinnabar storage. Wait observations of a known child
                    // handle therefore do not create an observer.
                    const bool handle=region.kind==RegionKind::Resource && region.family=="native_handle" &&
                        region.read_only && !region.readable && bytes.exact() && bytes.low==0 &&
                        !region.parent && !region.backing && !region.placement_object && region.fields.empty() &&
                        region.cells.empty() && region.symbolic_cells.empty() &&
                        !value.address.offset_symbol && !value.address.sum_member &&
                        value.address.offset.exact() && value.address.offset.low==0;
                    if (!handle && (block_publication_only || region.kind!=RegionKind::Literal || !region.read_only ||
                        region.parent || region.backing || !region.fields.empty() || !region.object_regions.empty()))
                        return true;
                }
            }
            if (value.payload && self(self,*value.payload)) return true;
            if (value.record_elements) for (const auto& [slot,field]:*value.record_elements)
                if (self(self,field)) return true;
            if (value.array_elements) for (const auto& [slot,element]:*value.array_elements)
                if (self(self,element)) return true;
            return false;
        };
        state.native_abort_observer=std::any_of(args.begin(),args.end(),[&](const auto& value) {
            return observes(observes,value);
        });
    }
    // A compact array value is just a complete typed cell, but
    // exposure is a separate invalidation boundary from ordinary writes.
    const auto compact_array_shape=[&](const Region& reached) {
        const auto* cls=program.find(reached.object_type.class_type);
        return reached.kind==RegionKind::Stack && !reached.parent && !reached.backing &&
            !reached.object_type.pointer_depth && cls && cls->array_element.class_type &&
            !cls->array_element.pointer_depth && !cls->array_element.reference_access &&
            integer_width(builtin(cls->array_element),program.target_layout.pointer_size);
    };
    // A native-held mutable nonarray slot/aggregate may later receive a
    // pointer or encoded address to an otherwise unescaped array. A noarg
    // observer can then reach it without another exposure traversal.
    // Conservatively deny future compact facts process-wide on such paths.
    const auto compact_observer=[&](const Region& reached) {
        return reached.kind==RegionKind::Parameter || reached.kind==RegionKind::External ||
            (!reached.read_only && !compact_array_shape(reached));
    };
    const auto block_compact=[&](Region& reached) {
        // Startup strings may alias one another even when separate loads
        // generated fresh abstract regions. Any actual exposure (including
        // lost pointer bits) invalidates the original vector receipt and
        // thereby all previously loaded and future string witnesses. This
        // sticky relation is independent of optional native-borrow flags.
        if (reached.native_entry_argv_count) reached.native_entry_argv_invalidated=true;
        if (reached.native_entry_string_source) {
            reached.native_entry_argv_invalidated=true;
            const auto vector=state.regions.find(reached.native_entry_string_source);
            if (vector!=state.regions.end()) vector->second.native_entry_argv_invalidated=true;
        }
        if (compact_array_shape(reached)) reached.compact_array_blocked=true;
        if (const auto marker=reached.cells.find(0);marker!=reached.cells.end() &&
            marker->second.value.integral_array_run) reached.cells.erase(marker);
    };
    // Do this even when the optional native-borrow domain is unavailable.
    // Preserve no exact compact values reachable through an actual
    // pointer/callback observation, including lost pointer bits.
    if (!native_borrows_available) {
        std::set<Id> seen;
        bool unknown=false;
        std::function<void(const Value&)> value;
        const auto region=[&](auto&& self,Id id)->void {
            if (!id || !seen.insert(id).second || !state.regions.contains(id)) return;
            auto& reached=state.regions.at(id);
            // Actual exposure is sticky even without the optional native-
            // borrow domain. A retained mutable slot can subsequently expose
            // a new lexical address, regardless of its storage kind.
            reached.native_global_publication_blocked=true;
            unknown|=compact_observer(reached);
            self(self,reached.parent);self(self,reached.backing);
            for (const auto& [slot,field]:reached.fields) self(self,field);
            for (const auto& [offset,object]:reached.object_regions) self(self,object);
            for (const auto& [offset,cell]:reached.cells)
                if (!cell.value.integral_array_run) value(cell.value);
            for (const auto& [offset,cell]:reached.symbolic_cells) value(cell.value);
            block_compact(reached);
        };
        value=[&](const Value& actual) {
            if (actual.type.pointer_depth && (actual.address.kind==AddressKind::Unknown || actual.function))
                unknown=true;
            if (actual.address.kind==AddressKind::Region) region(region,actual.address.region);
            if (actual.payload) value(*actual.payload);
            if (actual.record_elements) for (const auto& [slot,member]:*actual.record_elements) value(member);
            if (actual.array_elements) for (const auto& [slot,member]:*actual.array_elements) value(member);
        };
        for (const auto& actual:args) value(actual);
        if (unknown) {
            state.compact_array_unknown_observer=true;
            for (auto& [id,reached]:state.regions) block_compact(reached);
        }
        return;
    }
    std::set<Id> visited,ambiguous;
    bool unknown_address=false,callback=false,compact_ambiguous=false;
    std::function<void(const Value&)> expose_value;
    const auto expose_region=[&](auto&& self,Id id)->void {
        if (!id || !visited.insert(id).second) return;
        auto& region=state.regions.at(id);
        compact_ambiguous|=compact_observer(region);
        if (!source_global_publication) {
            region.native_global_publication=0;
            region.native_global_publication_blocked=true;
            if (region.kind==RegionKind::Parameter || region.kind==RegionKind::External) ambiguous.insert(id);
        } else if (!region.native_exposed && !region.native_global_publication_blocked) {
            region.native_global_publication=source_global_publication;
        } else if (region.native_global_publication!=source_global_publication) {
            region.native_global_publication=0;
            region.native_global_publication_blocked=true;
        }
        // Losing pointer identity in a scalar conversion blocks this extra
        // witness but does not assert an actual old-style native exposure.
        if (!block_publication_only) region.native_exposed=true;
        self(self,region.parent);self(self,region.backing);
        for (const auto& [slot,field]:region.fields) self(self,field);
        for (const auto& [offset,object]:region.object_regions) self(self,object);
        for (const auto& [offset,cell]:region.cells)
            if (!cell.value.integral_array_run) expose_value(cell.value);
        for (const auto& [offset,cell]:region.symbolic_cells) expose_value(cell.value);
        block_compact(region);
    };
    expose_value=[&](const Value& value) {
        if (!source_global_publication && value.type.pointer_depth) {
            const auto* cls=program.find(value.type.class_type);
            callback |= static_cast<bool>(value.function) || (cls && static_cast<bool>(cls->function_signature));
            unknown_address |= (value.address.kind==AddressKind::Unknown && !value.function);
        }
        if (value.address.kind==AddressKind::Region) expose_region(expose_region,value.address.region);
        if (value.payload) expose_value(*value.payload);
        if (value.record_elements) for (const auto& [slot,field]:*value.record_elements) expose_value(field);
        if (value.array_elements) for (const auto& [slot,element]:*value.array_elements) expose_value(element);
    };
    for (const auto& arg:args) expose_value(arg);
    if (unknown_address || callback || compact_ambiguous || !ambiguous.empty()) {
        state.compact_array_unknown_observer=true;
        for (auto& [id,region]:state.regions) block_compact(region);
    }
    if (!source_global_publication && (unknown_address || callback || !ambiguous.empty())) {
        // Unresolved native address/callable observations can persist
        // beyond the immediate call; new global identities must not inherit
        // a publication-only proof after such an observer.
        state.native_unknown_global_observer |= callback || unknown_address || !ambiguous.empty();
        std::set<Id> roots;
        for (const auto& [slot,id]:state.global_slots)
            if (internal_source_global(state,id)) roots.insert(id);
        // The reachability walk above handles exact known identities. An
        // unresolved pointer could instead alias a published object or its
        // containing global; only explicit disjointness rules that out.
        for (auto& [id,region]:state.regions) {
            const auto root=region.native_global_publication;
            if (!root && !roots.contains(id)) continue;
            if (unknown_address || callback || std::any_of(ambiguous.begin(),ambiguous.end(),[&](Id alias) {
                    return alias==id || !state.disjoint.contains(pair(alias,id)) ||
                        (root && (alias==root || !state.disjoint.contains(pair(alias,root))));
                })) {
                region.native_global_publication=0;
                region.native_global_publication_blocked=true;
            }
        }
    }
}

void Engine::invalidate_native_borrow_aliases(State& state,Id written,SourceSpan span) {
    if (!native_borrows_available || state.borrowed_native_regions.empty()) return;
    auto root=written;
    while (state.regions.at(root).parent || state.regions.at(root).backing) {
        const auto& region=state.regions.at(root);root=region.parent?region.parent:region.backing;
    }
    const auto& object=state.regions.at(root);
    // Unexposed automatic storage cannot be reached by native callers.
    // Other existing storage may alias the newly observed opaque address;
    // never infer disjointness merely from different region IDs.
    if (object.kind==RegionKind::Stack && !object.native_exposed) return;
    for (auto it=state.borrowed_native_regions.begin();it!=state.borrowed_native_regions.end();) {
        const auto id=*it;auto& region=state.regions.at(id);
        if (id==root || state.disjoint.contains(pair(root,id))) {++it;continue;}
        region.terminated_string.reset();region.borrowed_value=false;region.alive=Liveness::Dead;region.invalidating_call=span;
        region.initialized_all=false;region.initialized_ranges.clear();region.cells.clear();region.symbolic_cells.clear();
        it=state.borrowed_native_regions.erase(it);
    }
}

void Engine::observe_cstring(State& state,const Value& pointer,const std::vector<Value>& args,SourceSpan span) {
    auto& region=state.regions.at(pointer.address.region);
    if (region.kind!=RegionKind::External || region.alive!=Liveness::Unknown || region.nullness!=Nullness::NonNull ||
        !region.requires_explicit_backing || region.terminated_string || region.declared_bytes)
        fail(span,"string guarantee requires a fresh non-null borrowed native address");
    Value length;bool first=true;
    if (args.size()==3) {
        length=args[1];const auto exact=state.interval(args[2]);
        if (!exact.exact() || (exact.low!=0 && exact.low!=1)) fail(span,"first terminator guarantee must be known");
        first=exact.low!=0;
    } else {
        // An existential witness is internal, not an invented runtime result.
        for (const auto& cls:program.classes) if (cls.builtin_type==K::kw_usize) {length.type={cls.id};break;}
        if (!length.type.class_type) fail(span,"string length proof type is unavailable");
        // The initialized representation includes its zero byte, so N+1
        // must be representable by the target size type without wrapping.
        auto domain=integer_domain(K::kw_usize,program.target_layout.pointer_size*8);
        domain.high=domain.high-math_integer(1);
        set_math_range(length,domain);length=state.remember(std::move(length));
    }
    const auto domain=integer_domain(K::kw_usize,program.target_layout.pointer_size*8);
    const auto actual=mathematical_range(state,length,K::kw_usize,program.target_layout.pointer_size);
    if (actual.high.sge(domain.high)) fail(span,"string terminator plus its zero byte may exceed the size type");
    const auto extent=state.interval(length);
    if (!length.symbol || !extent.low_known || extent.low<0 || extent.low==std::numeric_limits<i64>::max())
        fail(span,"string guarantee requires a representable nonnegative terminator offset");
    region.terminated_string=Region::TerminatedString{length.symbol,first};
    state.borrowed_native_regions.insert(pointer.address.region);
    region.alive=Liveness::Live;region.read_only=true;region.readable=true;region.alignment=1;
    region.object_type=pointer.type;region.object_type.remove_pointers();
    // Through the existential zero byte, not the entire native allocation.
    region.extent={extent.low+1,std::numeric_limits<i64>::max(),true,false};
    state.effects.push_back("observe borrowed initialized null-terminated character representation");
}

void Engine::observe_borrowed_value(State& state,const Value& pointer,SourceSpan span) {
    auto& region=state.regions.at(pointer.address.region);
    auto type=pointer.type;type.remove_pointers();
    const auto width=native_size(type),alignment=native_alignment(type);
    if (region.kind!=RegionKind::External || region.alive!=Liveness::Unknown || region.nullness==Nullness::Null ||
        !region.requires_explicit_backing || region.terminated_string || region.borrowed_value || region.declared_bytes ||
        type.pointer_depth || type.reference_access || !integer_width(builtin(type),program.target_layout.pointer_size) ||
        !width || *width<=0 || size(type)!=width || !alignment)
        fail(span,"borrowed scalar guarantee requires a fresh native address and complete integer type");
    // The native API explicitly guarantees a non-null address of an
    // initialized object. It is not a new successful result or owned storage.
    region.alive=Liveness::Live;region.nullness=Nullness::NonNull;region.read_only=true;region.readable=true;
    region.object_type=type;region.extent=Interval::constant(*width);region.alignment=*alignment;region.borrowed_value=true;
    Value value;value.type=type;value.range=numeric_type_range(type);value=state.remember(std::move(value));
    region.cells.emplace(0,Cell{type,value});state.borrowed_native_regions.insert(pointer.address.region);
    state.effects.push_back("observe borrowed initialized native scalar value");
}

bool Engine::equal_symbols(const State& state,Id a,Id b) {
    if (!a || !b) return false;
    if (state.proves_order(a,b,false) && state.proves_order(b,a,false)) return true;
    const auto x=state.interval(state.symbols.at(a)),y=state.interval(state.symbols.at(b));
    return x.exact() && y.exact() && x.low==y.low;
}

std::optional<Id> Engine::cstring_relative_terminator(const State& state,const Region& region,i64 start,const Value& index) const {
    if (!region.terminated_string) return {};
    const auto& fact=*region.terminated_string;
    if (start==0 && equal_symbols(state,index.symbol,fact.length)) return fact.length;
    if (auto found=fact.suffixes.find(start);found!=fact.suffixes.end() && equal_symbols(state,index.symbol,found->second.length))
        return found->second.terminator;
    // Recognize an explicit base[offset + strlen(base+offset)] without
    // rewriting the observed native result or assuming modular arithmetic.
    if (start==0 && index.numeric_origin && index.numeric_origin->operation==K::punc_plus && index.numeric_origin->no_wrap) {
        const auto origin=*index.numeric_origin;
        for (auto [off,length]:{std::pair{origin.left,origin.right},std::pair{origin.right,origin.left}}) {
            const auto o=state.interval(state.symbols.at(off));
            if (!o.exact() || o.low<0) continue;
            if (auto at=fact.suffixes.find(o.low);at!=fact.suffixes.end() && equal_symbols(state,length,at->second.length)) return at->second.terminator;
        }
    }
    return {};
}

void Engine::observe_cstring_length(State& state,const Value& text,const Value& observed,SourceSpan span) {
    if (builtin(observed.type)!=K::kw_usize || observed.type.pointer_depth || !observed.symbol)
        fail(span,"string length guarantee requires a native size result");
    const auto validated=read_string(state,text,span);
    const auto width=program.target_layout.pointer_size;
    auto bound=mathematical_range(state,observed,K::kw_usize,width);
    const auto domain=integer_domain(K::kw_usize,width*8);
    bound.high=math_min(bound.high,domain.high-math_integer(1));
    if (validated.low_known) bound.low=math_max(bound.low,math_integer(validated.low));
    if (validated.high_known) bound.high=math_min(bound.high,math_integer(validated.high));
    const auto& address=text.address;
    auto& region=state.regions.at(address.region);
    auto* fact=region.terminated_string?&*region.terminated_string:nullptr;
    const bool exact_source=!address.offset_symbol && address.offset.exact();
    if (fact && exact_source) {
        const auto n=mathematical_range(state,state.symbols.at(fact->length),K::kw_usize,width);
        const auto start=math_integer(address.offset.low);
        bound.high=math_min(bound.high,n.high-start);
        if (fact->first) bound.low=math_max(bound.low,n.low-start);
        if (auto prior=fact->suffixes.find(address.offset.low);prior!=fact->suffixes.end()) {
            const auto old=mathematical_range(state,state.symbols.at(prior->second.length),K::kw_usize,width);
            bound.low=math_max(bound.low,old.low);bound.high=math_min(bound.high,old.high);
            state.less_equal.emplace(prior->second.length,observed.symbol);
            state.less_equal.emplace(observed.symbol,prior->second.length);
        }
    }
    if (bound.low.sgt(bound.high)) fail(span,"native string length contradicts the proved readable representation");
    set_math_range(state.symbols.at(observed.symbol),bound);state.intervals[observed.symbol]=project_math(bound);
    if (fact && exact_source) {
        Id terminator=fact->length;
        if (fact->first && address.offset.low==0) {
            state.less_equal.emplace(fact->length,observed.symbol);state.less_equal.emplace(observed.symbol,fact->length);
            // Every previously returned length remains equal by the proof
            // relation. Keep the actual result as the primary witness so
            // its later branch refinements directly refine backing extent.
            fact->length=observed.symbol;terminator=observed.symbol;
        } else if (!fact->first) {
            // A mere known zero at N is not necessarily the first. The
            // real native result identifies a first zero of this suffix,
            // which may be earlier than N. Do not equate it with N.
            terminator=observed.symbol;
            if (address.offset.low) {
                Value absolute;absolute.type=observed.type;
                const auto start=math_integer(address.offset.low);
                set_math_range(absolute,{bound.low+start,bound.high+start});
                terminator=state.remember(std::move(absolute)).symbol;
            }
            state.less_equal.emplace(terminator,fact->length);
        }
        fact->suffixes.insert_or_assign(address.offset.low,Region::TerminatedString::Suffix{observed.symbol,terminator});
    }
    state.effects.push_back("relate actual native string length to the proved first terminator");
}

void Engine::require_writable_bytes(State& state,const Value& pointer,const Value& amount,SourceSpan span) {
    const auto count=state.interval(amount);
    if (count.exact() && count.low==0) return;
    if (builtin(amount.type)!=K::kw_usize && builtin(amount.type)!=K::kw_u32) fail(span,"native writable byte extent requires a nonnegative size");
    check_scalar_lifetime(state,pointer,span);
    const auto& address=pointer.address;
    if (address.kind!=AddressKind::Region || address.sum_member)
        fail(span,"native output requires proved writable byte-range provenance");
    thread_access(state,address.region,true,span);
    auto& region=state.regions.at(address.region);
    if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range || region.storage_ended ||
        region.foreign_consumed || region.read_only || region.borrowed_value || region.terminated_string)
        fail(span,"native output requires live writable byte storage");
    if (region.retired_typed_prefix || region.class_tail || state.quantified_read_input(address.region))
        fail(span,"native output requires a supported live representation range");
    if (region.typed_prefix) {
        const auto& prefix=*region.typed_prefix;
        const auto start=affine_interval(state,address.offset,address.offset_symbol);
        const auto bytes=affine_value(state,amount);
        const auto finish=start && bytes?affine_add(*start,*bytes):std::optional<AffineBound>{};
        if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || !region.possible_releases.empty() ||
            !byte_type(prefix.type) || size(prefix.type)!=1 || !start || !bytes || !finish ||
            !affine_order(state,{},*start) || !affine_order(state,{},*bytes) || !affine_order(state,*finish,prefix.count))
            fail(span,"native writable byte count exceeds proved live typed prefix");
        return;
    }
    if (address.offset_symbol || !address.offset.exact() || address.offset.low<0)
        fail(span,"native output requires proved writable byte-range provenance");
    if (region.kind==RegionKind::Parameter && state.infer_requirements && region.parameter && !region.parent && !region.backing) {
        for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
            state.require("distinct allocation identities: "+describe_region(state,address.region)+" and "+describe_region(state,killed),span);
            state.disjoint.insert(pair(address.region,killed));
        }
        state.require(describe_region(state,address.region)+" requires live writable byte lifetimes without incompatible overlapping objects",span);
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
        return;
    }
    if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.parent || region.backing)
        fail(span,"native output requires an independently established live writable byte region");
    auto element=region.object_type;
    if (const auto* cls=program.find(element.class_type);cls && cls->array_element.class_type) element=cls->array_element;
    if (!(region.declared_bytes || byte_type(element)) || !region.objects.empty() || !region.object_regions.empty() ||
        !region.fields.empty() || !region.ended_objects.empty())
        fail(span,"native output requires live byte objects without overlapping incompatible typed lifetimes");
    const auto extent=state.extent(region),end=count; // projected upper bound where available
    const auto finish=end.high_known?add(address.offset.low,end.high):std::optional<i64>{};
    const bool relational=address.offset.low==0 && amount.symbol && region.extent_symbol && state.proves_order(amount.symbol,region.extent_symbol,false);
    if (!relational && (!finish || !extent.low_known || *finish>extent.low))
        fail(span,"native writable byte count exceeds proved storage range");
}

void Engine::observe_byte_output(State& state,const Value& pointer,const Value& requested,const Value& actual,SourceSpan span) {
    auto transferred=state.interval(actual);
    const auto count=state.interval(requested);
    const bool failed=transferred.high_known && transferred.high<0;
    const bool success=transferred.low_known && transferred.low>=0;
    if (!failed && !success) fail(span,"native byte output effect requires a proved success or failure status branch");
    if (success) {
        // A successful native byte transfer returns its actual count; the
        // specified API guarantees this count does not exceed the request.
        if (count.high_known) {transferred.high=transferred.high_known?std::min(transferred.high,count.high):count.high;transferred.high_known=true;}
        if (transferred.bounded() && transferred.low>transferred.high)
            fail(span,"native transfer result contradicts the proved requested byte count");
        state.intervals[actual.symbol]=transferred;
        if (requested.symbol) state.less_equal.emplace(actual.symbol,requested.symbol);
    }
    if ((count.exact() && count.low==0) || (success && transferred.exact() && transferred.low==0)) return;
    if (pointer.address.kind!=AddressKind::Region)
        fail(span,"native output effect has no checked original byte storage");
    const auto id=pointer.address.region;
    auto& region=state.regions.at(id);
    // Unknown writes forget previous value facts. Only the successful
    // returned prefix is newly initialized; byte/object lifetimes do not end.
    region.cells.clear();region.symbolic_cells.clear();region.literal_first_nul.reset();
    region.initialization_forgotten=true;
    if (region.typed_prefix) {
        auto& prefix=*region.typed_prefix;
        if (failed) prefix.initialized={};
        else {
            const auto start=affine_interval(state,pointer.address.offset,pointer.address.offset_symbol);
            const auto transferred_count=affine_value(state,actual);
            const auto end=start && transferred_count?affine_add(*start,*transferred_count):std::optional<AffineBound>{};
            if (start && end && affine_order(state,*start,prefix.initialized) && affine_order(state,*end,prefix.count)) {
                // No initialization hole. Preserve the old extent where known;
                // otherwise the returned prefix alone is sufficient.
                if (!affine_order(state,*end,prefix.initialized)) prefix.initialized=*end;
            }
        }
        region.initialized_all=false;region.initialized_ranges.clear();
    } else if (failed) {
        region.initialized_all=false;region.initialized_ranges.clear();
    } else {
        if (region.initialized_ranges.size()>=256) region.initialized_ranges.erase(region.initialized_ranges.begin());
        region.initialized_ranges.push_back({pointer.address.offset.low,transferred,actual.symbol});
        const auto extent=state.extent(region);
        if (pointer.address.offset.low==0 && ((actual.symbol && region.extent_symbol && equal_symbols(state,actual.symbol,region.extent_symbol)) ||
            (transferred.low_known && extent.high_known && transferred.low>=extent.high))) region.initialized_all=true;
    }
    if (region.kind==RegionKind::Parameter) for (auto& [other_id,other]:state.regions)
        if (id!=other_id && other.kind==RegionKind::Parameter && !state.disjoint.contains(pair(id,other_id))) {
            other.cells.clear();other.symbolic_cells.clear();other.initialized_ranges.clear();other.initialized_all=false;
            other.initialization_forgotten=true;other.literal_first_nul.reset();
            if (other.typed_prefix) other.typed_prefix->initialized={};
        }
    state.effects.push_back(failed?"forget unspecified failed native byte output":"initialize actual observed native output prefix");
}

void Engine::require_output_count(State& state,const Value& pointer,SourceSpan span) {
    auto type=pointer.type;type.remove_pointers();type.reference_access=0;
    if (builtin(type)!=K::kw_u32) fail(span,"native transfer count requires a u32 output object");
    access(state,pointer,type,true,span);
    const auto resolved=resolve_designation(state,pointer,type);
    if (resolved.address.kind!=AddressKind::Region || resolved.address.sum_member || resolved.address.offset_symbol ||
        !resolved.address.offset.exact() || resolved.address.offset.low!=0)
        fail(span,"native transfer count requires an exact complete output object");
    const auto& region=state.regions.at(resolved.address.region);
    // Match the existing observed-output transfer: a concrete complete
    // writable stack scalar, not an arbitrary aliased pointer designation.
    if (region.kind!=RegionKind::Stack || region.parent || region.backing || !same_object_type(region.object_type,type))
        fail(span,"native transfer count requires a concrete live stack scalar");
}

void Engine::observe_transfer_count(State& state,const Value& buffer,const Value& requested,const Value& pointer,
    bool writes_buffer,SourceSpan span) {
    require_output_count(state,pointer,span);
    const auto request=state.interval(requested);
    if (!request.exact() || request.low!=0) {
        if (buffer.address.kind!=AddressKind::Region || pointer.address.kind!=AddressKind::Region)
            fail(span,"native transfer count requires designated buffer and output backing");
        const auto physical=[&](Id id) {
            while (state.regions.at(id).parent || state.regions.at(id).backing) {
                const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
            } return id;
        };
        const auto source=physical(buffer.address.region),output=physical(pointer.address.region);
        const auto& left=state.regions.at(source);const auto& right=state.regions.at(output);
        const auto concrete=[](const Region& r){return r.kind==RegionKind::Stack || r.kind==RegionKind::Resource || r.kind==RegionKind::Literal;};
        if (source==output || (!state.disjoint.contains(pair(source,output)) && !(concrete(left)&&concrete(right)))) {
            if (source==output || !state.infer_requirements || (left.kind!=RegionKind::Parameter && right.kind!=RegionKind::Parameter))
                fail(span,"native transfer count must not overlap the transferred byte buffer");
            state.require("native transfer count requires disjoint buffer and count storage",span);
            state.disjoint.insert(pair(source,output));
        }
    }
    // This is the post-observation value in the original checked native
    // output slot. It is not a second native return or a guessed count.
    observe_native_output(state,pointer,true,span);
    auto type=pointer.type;type.remove_pointers();type.reference_access=0;
    const auto actual=load(state,pointer,type,span);
    if (!actual.symbol || builtin(actual.type)!=K::kw_u32) fail(span,"native transfer count has no observed scalar identity");
    auto range=state.interval(actual);
    if (request.high_known) {range.high=range.high_known?std::min(range.high,request.high):request.high;range.high_known=true;}
    if (range.bounded() && range.low>range.high) fail(span,"native transfer count contradicts requested capacity");
    state.intervals[actual.symbol]=range;
    if (requested.symbol) state.less_equal.emplace(actual.symbol,requested.symbol);
    if (writes_buffer) observe_byte_output(state,buffer,requested,actual,span);
    state.effects.push_back("observe output count in checked original native argument and bound it by the request");
}

void Engine::require_module_loader_isolation(const State& state,SourceSpan span) {
    // A loader may run foreign initialization/finalization code or resolve
    // a forwarded export. This trusted boundary does not assert purity.
    // Accept only when no live checked state can be reached by such code.
    if (state.has_children() || state.child_first_id || !state.mutexes.empty() ||
        !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
        !state.pending_relinquish.empty() || state.independent_library_globals ||
        !state.global_cleanup.empty() || !state.native_window_classes.empty() || !state.abstract_fields.empty() ||
        !state.abstract_distinct.empty() || !state.borrowed_native_regions.empty() ||
        std::any_of(state.native_scalar_resources.begin(),state.native_scalar_resources.end(),
            [](const auto& entry){return entry.second.live;}) ||
        std::any_of(state.symbols.begin(),state.symbols.end(),[](const auto& entry){return bool(entry.second.function);}) ||
        std::any_of(program.functions.begin(),program.functions.end(),[](const auto& fn){
            return !fn.external && fn.exported && (fn.native_extern || !fn.function_abi.empty());
        }))
        fail(span,"native module loader requires isolated execution with no outstanding external interference capability");
    for (const auto& [id,region]:state.regions) {
        if (region.alive==Liveness::Dead) continue;
        // A module lease itself is an opaque reference count, and immutable
        // literal text is not writable Cinnabar state. No other escaped
        // identity may retain a live proof through a loader transition.
        if (region.native_module_lease && !region.readable && !region.has_objects() &&
            !region.declared_bytes && (region.kind==RegionKind::Resource ||
            (region.kind==RegionKind::Parameter && state.infer_requirements))) continue;
        if (region.kind==RegionKind::Literal && region.read_only) continue;
        if (region.native_exposed || region.kind==RegionKind::Global || region.native_opaque ||
            (region.kind==RegionKind::External && region.alive==Liveness::Live) ||
            (region.kind==RegionKind::Resource && region.alive==Liveness::Live && region.family=="native_handle"))
            fail(span,"native module loader cannot preserve escaped, borrowed or global Cinnabar state or other native handles");
    }
}

void Engine::require_module_loader_arguments(const State& state,const Frame& frame,
    const std::vector<Value>& args,SourceSpan span) {
    // The initial loader slice admits only exact owned lease tokens and
    // checked terminated read-only strings. No scalar argument is accepted:
    // arbitrary integer bits may carry a pointer or a resource identity.
    // In contrast to arbitrary foreign calls, strings are read, not retained.
    bool lease=false, text=false;
    for (const auto& argument:args) {
        if (argument.type.pointer_depth!=1 || argument.type.reference_access || argument.function)
            fail(span,"native module loader has an unsupported externally reachable argument");
        const auto& address=argument.address;
        if (address.kind==AddressKind::Region) {
            const auto& region=state.regions.at(address.region);
            if (region.native_module_lease) {
                // A pointer cast can retain the original value symbol. It
                // must not turn a module lease into a second text argument.
                if (lease || region.object_type!=argument.type || address.sum_member || address.offset_symbol ||
                    !address.offset.exact() || address.offset.low!=0 || !argument.symbol ||
                    !frame.abstract_resource_requirements.contains(argument.symbol))
                    fail(span,"native module loader requires the exact original checked lease role");
                lease=true;continue;
            }
        }
        if (!text && !argument.type.mutable_pointee() && argument.symbol &&
            std::any_of(frame.abstract_terminated_reads.begin(),frame.abstract_terminated_reads.end(),
                [&](const auto& read){return read.first.type==argument.type && read.first.symbol==argument.symbol;})) {
            text=true;continue;
        }
        fail(span,"native module loader pointer must be a checked lease or nonretained terminated input");
    }
}

std::vector<Outcome> Engine::abstract_module_call(const Function& helper,State state,Frame& frame,
    const std::vector<Value>& args,SourceSpan span) {
    using IN=core::Intrinsic;
    const auto operation=core::find_intrinsic(identifiers.find(helper.name));
    if (operation==IN::AbstractRequireModuleIsolation) {
        if (!args.empty() || frame.abstract_observation || frame.abstract_module_isolated)
            fail(span,"module loader isolation must be established once before the native observation");
        require_module_loader_isolation(state,span);
        if (state.infer_requirements)
            state.require("native module loader requires isolated execution and no escaped mutable Cinnabar state",span);
        frame.abstract_module_isolated=true;
        return single_outcome({std::move(state),{}});
    }
    if (!frame.abstract_module_isolated || frame.abstract_module_transition ||
        args.size()!=(operation==IN::AbstractObserveModuleRelease?2:1))
        fail(span,"module lease transition requires its prior native loader isolation claim");
    const auto& handle=args[0];
    const auto& address=handle.address;
    if (handle.type.pointer_depth!=1 || handle.type.reference_access || !handle.symbol ||
        address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
        !address.offset.exact() || address.offset.low!=0)
        fail(span,"module lease requires an exact opaque identity");
    auto& region=state.regions.at(address.region);
    const auto original=[&] {
        return std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),
            [&](const auto& input){return input.type==handle.type && input.symbol==handle.symbol;});
    };
    const auto pristine=[&] {
        return !region.parent && !region.backing && !region.storage_ended && !region.placement_object &&
            !region.parameter_typed_lifetime && !region.has_objects() && !region.declared_bytes &&
            !region.foreign_consumed && !region.discarded_range && !region.initialization_forgotten &&
            !region.quantified_read_origin && !region.terminated_string && !region.borrowed_value &&
            !region.native_synchronous && !region.native_inheritable && !region.extent_symbol &&
            region.fields.empty() && region.cells.empty() && region.symbolic_cells.empty() &&
            region.scalar_lifetimes.empty() && region.object_regions.empty() && region.possible_releases.empty() &&
            region.initialized_ranges.empty() && !region.initialized_all;
    };
    const auto establish=[&] {
        // A load acquires one logical reference-count lease, not an
        // allocation or a claim that two successful loads have distinct bits.
        region.native_module_lease=true;region.family="native_module_lease";
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
        region.all_ones_address=false;region.object_type=handle.type;
        region.read_only=true;region.readable=false;region.extent=Interval::constant(0);
    };
    if (operation==IN::AbstractAcquireModuleLease) {
        if (!frame.abstract_observation || frame.abstract_observation->type!=handle.type ||
            frame.abstract_observation->symbol!=handle.symbol ||
            frame.abstract_observation->address.region!=address.region ||
            region.kind!=RegionKind::External || region.owner_frame!=frame.id ||
            region.alive!=Liveness::Unknown || region.nullness!=Nullness::NonNull ||
            region.all_ones_address.value_or(false) || !region.requires_explicit_backing ||
            region.native_module_lease || !pristine())
            fail(span,"module acquisition requires the actual fresh successful native result");
        region.kind=RegionKind::Resource;
        establish();
        frame.abstract_module_transition=true;
        state.effects.push_back("acquire one actual native module reference-count lease without backing");
        return single_outcome({std::move(state),{}});
    }
    if (!original()) fail(span,"module lease operation must designate the original native argument");
    if (operation==IN::AbstractRequireModuleLease) {
        if (frame.abstract_observation) fail(span,"module lease ownership must precede its observation");
        if (region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements &&
            region.family.empty() && region.alive==Liveness::Unknown && region.nullness!=Nullness::Null &&
            !region.all_ones_address.value_or(false) && !region.native_exposed && pristine()) {
            state.require(describe_region(state,address.region)+" requires one live owned native module lease",span);
            establish(); // remains Parameter; the concrete caller must supply the actual lease
        }
        const bool real=region.kind==RegionKind::Resource;
        const bool inferred=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements;
        if ((!real && !inferred) || !region.native_module_lease || region.family!="native_module_lease" ||
            region.object_type!=handle.type || region.alive!=Liveness::Live ||
            region.nullness!=Nullness::NonNull || !pristine())
            fail(span,"native module operation requires a live owned module lease");
        frame.abstract_resource_requirements.insert(handle.symbol);
        return single_outcome({std::move(state),{}});
    }
    if (operation!=IN::AbstractObserveModuleRelease || !frame.abstract_observation ||
        !frame.abstract_resource_requirements.contains(handle.symbol) ||
        !region.native_module_lease || region.family!="native_module_lease" ||
        region.object_type!=handle.type || region.alive!=Liveness::Live ||
        region.nullness!=Nullness::NonNull || !pristine())
        fail(span,"module release requires its pre-observation live owned lease");
    const auto& status=args[1];
    const auto kind=builtin(status.type);
    if (status.type!=frame.abstract_observation->type || status.symbol!=frame.abstract_observation->symbol ||
        !status.symbol || status.type.pointer_depth || status.type.reference_access ||
        (kind!=K::kw_i32 && kind!=K::kw_u32))
        fail(span,"module release requires the actual observed 32-bit native success status");
    // Correlate the actual result with the consumed lease on every path.
    // Nonzero is success, including negative signed BOOL values. A failed
    // status does not retire the lease or allow its caller to forget it.
    const auto observed=state.interval(status);
    const auto abi=numeric_type_range(status.type);
    const auto lower=observed.low_known?std::max(observed.low,abi.low):abi.low;
    const auto upper=observed.high_known?std::min(observed.high,abi.high):abi.high;
    if (lower>upper) fail(span,"module release status contradicts its native representation");
    std::vector<Outcome> results;
    const auto branch=[&](i64 lo,i64 hi,bool success) {
        lo=std::max(lo,lower);hi=std::min(hi,upper);
        if (lo>hi) return;
        auto next=state;
        next.intervals[status.symbol]={lo,hi};
        if (success) {
            invalidate(next,address.region,span);
            next.effects.push_back("consume one module lease on actual nonzero native release status");
        } else next.effects.push_back("retain module lease on actual failed native release");
        results.push_back({std::move(next),{}});
    };
    branch(abi.low,-1,true);
    branch(0,0,false);
    branch(1,abi.high,true);
    frame.abstract_module_transition=true;
    return results;
}

void Engine::native_opaque_use(State& state,Frame& frame,const Value& handle,const Value* extra,core::Intrinsic operation,SourceSpan span) {
    using IN=core::Intrinsic;
    const auto& address=handle.address;
    if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low!=0)
        fail(span,"native opaque handle requires an exact observed identity");
    auto& region=state.regions.at(address.region);
    if (operation==IN::AbstractRequireHandleUse) {
        if (frame.abstract_observation || !extra || std::none_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original){
            return original.type==handle.type && original.symbol==handle.symbol;
        })) fail(span,"opaque handle use must designate an original native argument before observation");
        const auto allow=state.interval(*extra);
        if (!allow.exact() || (allow.low!=0 && allow.low!=1)) fail(span,"opaque borrowed handle permission must be established");
        // A prior checked non-consuming native operation (e.g. wait)
        // may expose an already constrained input without ending it.
        // Strengthen its original incoming capability on a later use
        // (e.g. wait's owned-or-borrowed -> close's owned requirement),
        // but never introduce a first resource assumption after exposure.
        const bool established_input=region.family=="native_handle" &&
            region.alive==Liveness::Live && region.nullness==Nullness::NonNull &&
            !state.has_children() && !region.parent && !region.backing && !region.placement_object && !region.storage_ended &&
            !region.parameter_typed_lifetime && !region.has_objects() && !region.declared_bytes &&
            !region.initialization_forgotten && !region.foreign_consumed && !region.discarded_range &&
            !region.quantified_read_origin && region.possible_releases.empty();
        const bool inferred=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements &&
            region.alive!=Liveness::Dead && region.nullness!=Nullness::Null && !region.all_ones_address.value_or(false) &&
            (region.family.empty() || region.family=="native_handle") && (!region.native_exposed || established_input);
        if (inferred) {
            state.require(describe_region(state,address.region)+" requires live "+(allow.low?"owned or borrowed":"owned")+" native handle identity",span);
            region.alive=Liveness::Live;region.nullness=Nullness::NonNull;region.family="native_handle";
            // Preserve the actual pre-observation requirement on this
            // lexical native call. A symbolic input is not a concrete
            // acquired/observed handle, and this witness does not create one.
            if (handle.symbol) frame.abstract_resource_requirements.insert(handle.symbol);
        }
        const bool owned=region.kind==RegionKind::Resource && region.family=="native_handle";
        const bool borrowed=region.kind==RegionKind::External && region.family=="native_borrowed_handle";
        if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.all_ones_address.value_or(false) ||
            !(owned || (allow.low && borrowed) || inferred))
            fail(span,"native operation requires a live owned or explicitly borrowed opaque handle identity");
        return;
    }
    if (!frame.abstract_observation || frame.abstract_observation->type!=handle.type ||
        frame.abstract_observation->address.kind!=AddressKind::Region || frame.abstract_observation->address.region!=address.region ||
        region.kind!=RegionKind::External || region.alive!=Liveness::Unknown || !region.requires_explicit_backing)
        fail(span,"native handle guarantee requires the actual fresh observed return identity");
    if (operation==IN::AbstractObservePointerRepresentation) {
        if (!extra) fail(span,"native pointer representation is missing");
        const auto bits=exact_integer(*extra,state.interval(*extra),builtin(extra->type),program.target_layout.pointer_size);
        if (!bits || (!bits->isZero() && !bits->isAllOnes())) fail(span,"native pointer representation currently supports exact null or all-ones bits");
        const bool all_ones=bits->isAllOnes();
        if ((region.all_ones_address && *region.all_ones_address!=all_ones) ||
            (region.nullness!=Nullness::Unknown && (region.nullness==Nullness::Null)==all_ones))
            fail(span,"native pointer representation contradicts its observed path");
        region.all_ones_address=all_ones;region.nullness=all_ones?Nullness::NonNull:Nullness::Null;
        // This provider role is not the generic all-ones representation.
        // Only the actual GetCurrentProcess observation can designate a
        // current-process pseudohandle in the scoped snapshot contract.
        if (all_ones && !call_stack.empty()) if (const auto* native=program.find(call_stack.back()); native && exact_scoped_window_query(*native)) {
            auto name=identifiers.find(native->name);
            if (const auto sep=name.rfind("::"); sep!=std::string_view::npos) name.remove_prefix(sep+2);
            if (name=="GetCurrentProcess") region.family="native_current_process_pseudohandle";
        }
        state.effects.push_back("observe exact native pointer bit representation without backing or ownership");
        return;
    }
    if (region.nullness!=Nullness::NonNull || region.all_ones_address.value_or(false))
        fail(span,"borrowed native handle guarantee requires a successful observed non-sentinel identity");
    // An OS-owned opaque identity is not a storage range and cannot be
    // released by the caller. Only its explicit native use contract applies.
    region.alive=Liveness::Live;region.family="native_borrowed_handle";region.owner_frame=0;
    region.read_only=true;region.readable=false;region.extent=Interval::constant(0);region.object_type=handle.type;
    // These are exact native observation roles, not interchangeable opaque
    // pointer handles. No user integer/pointer cast can manufacture them.
    if (!call_stack.empty()) if (const auto* native=program.find(call_stack.back());
        native && native->external && native->abstract_contract && native->function_abi=="\"system\"") {
        auto name=identifiers.find(native->name);
        if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
        const auto exact=[&](std::string_view expected) {
            return name==expected && (native->native_symbol.empty() || native->native_symbol==expected);
        };
        if (exact("GetModuleHandleW") && frame.abstract_native_arguments.size()==1 &&
            state.observed_address_kind(frame.abstract_native_arguments[0].address)==AddressKind::Null)
            region.native_process_instance=true;
        if (exact("LoadCursorW") && frame.abstract_native_arguments.size()==2 &&
            state.observed_address_kind(frame.abstract_native_arguments[0].address)==AddressKind::Null) {
            const auto& ordinal=frame.abstract_native_arguments[1];
            if (ordinal.address.kind==AddressKind::Unknown && ordinal.integer_bits &&
                *ordinal.integer_bits==std::array<u64,2>{32512,0}) region.native_system_arrow=true;
        }
    }
    state.effects.push_back("observe borrowed opaque native handle identity without ownership");
}

void Engine::native_handle_output(State& state,Frame& frame,const Value& destination,std::optional<bool> success,bool inheritable,SourceSpan span) {
    auto type=destination.type;type.remove_pointers();type.reference_access=0;
    const auto supported=[&](auto&& self,Type t)->bool {
        if (t.reference_access) return false;
        if (t.pointer_depth) return t.pointer_depth==1;
        if (scalar(t)) return size(t).has_value() && integer_width(builtin(t),program.target_layout.pointer_size) && builtin(t)!=K::kw_bool;
        const auto* cls=program.find(t.class_type);
        return cls && record(t) && !cls->result_type && !cls->array_element.class_type &&
            std::all_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field){return self(self,field.type);});
    };
    if (!supported(supported,type)) fail(span,"native owned handle output requires a complete scalar record or opaque pointer slot");
    access(state,destination,type,true,span);
    const auto resolved=resolve_designation(state,destination,type);
    if (resolved.address.kind!=AddressKind::Region || resolved.address.sum_member || resolved.address.offset_symbol ||
        !resolved.address.offset.exact() || resolved.address.offset.low!=0)
        fail(span,"native owned handle output requires an exact complete object");
    const auto& root=state.regions.at(resolved.address.region);
    if (root.kind!=RegionKind::Stack || root.parent || root.backing || !same_object_type(root.object_type,type))
        fail(span,"native owned handle output currently requires a complete live stack object");
    const auto walk=[&](auto&& self,const Value& target,Type t)->void {
        if (!scalar(t)) {
            const auto* cls=program.find(t.class_type);
            for (usize index=0;index<cls->fields.size();++index) {
                budget(span);self(self,field_address(state,target,t,index,span),cls->fields[index].type);
            }
            return;
        }
        const auto at=resolve_designation(state,target,t);access(state,at,t,true,span);
        auto& region=state.regions.at(at.address.region);
        if (!at.address.offset.exact() || at.address.offset_symbol || at.address.sum_member)
            fail(span,"native handle output must designate exact complete scalar fields");
        if (t.pointer_depth) {
            const auto old=region.cells.find(at.address.offset.low);
            if (old!=region.cells.end()) {
                const auto& value=old->second.value;
                if (value.address.kind==AddressKind::Region) {
                    const auto& previous=state.regions.at(value.address.region);
                    if (previous.kind==RegionKind::Resource && previous.alive==Liveness::Live)
                        fail(span,"native owned handle output would overwrite a live resource obligation");
                } else if (value.address.kind==AddressKind::Unknown)
                    fail(span,"native owned handle output would overwrite an unresolved pointer identity");
            } else if (region.initialized_all)
                fail(span,"native owned handle output would overwrite unspecified initialized pointer representation");
        }
        if (!success) return; // validate complete writable fields before native observation
        region.cells.erase(at.address.offset.low);region.symbolic_cells.clear();region.initialized_all=false;
        region.initialized_ranges.clear();region.literal_first_nul.reset();region.initialization_forgotten=true;
        if (!*success) return; // failure output is unspecified, never fabricated null
        Value actual;actual.type=t;actual.range=numeric_type_range(t);
        if (t.pointer_depth) {
            Region handle;handle.kind=RegionKind::Resource;handle.alive=Liveness::Live;handle.nullness=Nullness::NonNull;
            handle.all_ones_address=false;handle.owner_frame=frame.id;handle.family="native_handle";
            handle.native_inheritable=inheritable;
            handle.object_type=t;handle.read_only=true;handle.readable=false;handle.extent=Interval::constant(0);
            const auto identity=state.fresh();state.regions.emplace(identity,std::move(handle));
            actual.address={AddressKind::Region,identity,{0,0}};
        }
        store(state,at,state.remember(std::move(actual)),t,span);
    };
    walk(walk,resolved,type);
    if (success) state.effects.push_back(*success?"observe actual native output handles and transfer ownership to the checked output object":
        "forget unspecified failed native handle output representation");
}

// A narrow Win32 class-registration boundary. It retains an exact function
// identity, never an arbitrary native address or an assumed callable body.
// This does not grant permission to dispatch the callback: that requires
// a separate concrete window/owner context and replay of the actual body.
std::vector<Outcome> Engine::native_window_class_operation(State state,Frame& frame,const Function& native,
    core::Intrinsic operation,const std::vector<Value>& args,SourceSpan span) {
    using IN=core::Intrinsic;
    auto name=identifiers.find(native.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    const bool registering=operation==IN::AbstractRequireWindowClassRegistration || operation==IN::AbstractObserveWindowClassRegistration;
    const bool queue_seed=operation==IN::AbstractRequireIsolatedWindowQueueSeed || operation==IN::AbstractObserveIsolatedWindowQueueSeed;
    const bool creating=operation==IN::AbstractRequireWindowCreation || operation==IN::AbstractObserveWindowCreation;
    const auto expected=queue_seed?std::string_view("PeekMessageW"):registering?std::string_view("RegisterClassW"):creating?std::string_view("CreateWindowExW"):std::string_view("UnregisterClassW");
    if (!native.external || !native.abstract_contract || native.c_variadic || native.dynamic_import || native.function_abi!="\"system\"" ||
        name!=expected || (!native.native_symbol.empty() && native.native_symbol!=expected) ||
        program.target_triple.find("windows")==std::string::npos ||
        !state.running_program || state.infer_requirements || state.independent_library_globals || state.has_children() || state.child_first_id ||
        scalar_partition_probe_depth || retry_trace || independent_object_inference_probe_depth)
        fail(span,"window-class capability requires its exact exclusive native registration boundary in a concrete program");
    const auto original=[&](usize index,const Value& value) {
        return index<frame.abstract_native_arguments.size() && value.symbol &&
            value.symbol==frame.abstract_native_arguments[index].symbol && value.type==frame.abstract_native_arguments[index].type;
    };
    if (queue_seed) {
        const bool reading=operation==IN::AbstractObserveIsolatedWindowQueueSeed;
        const auto scalar_abi=[&](Type type,K kind) {
            return !type.pointer_depth && !type.reference_access && builtin(type)==kind;
        };
        if (native.dynamic_import || native.parameters.size()!=5 || !scalar_abi(native.return_type,K::kw_i32) ||
            native.parameters[0].type.pointer_depth!=1 || !native.parameters[0].type.mutable_pointee() ||
            native.parameters[0].type.reference_access || native.parameters[1].type.pointer_depth!=1 ||
            native.parameters[1].type.mutable_pointee() || native.parameters[1].type.reference_access ||
            !scalar_abi(native.parameters[2].type,K::kw_u32) || !scalar_abi(native.parameters[3].type,K::kw_u32) ||
            !scalar_abi(native.parameters[4].type,K::kw_u32))
            fail(span,"isolated queue seed requires exact native PeekMessageW ABI and 32-bit filters/remove/result");
        const auto* hwnd_type=program.find(native.parameters[1].type.class_type);
        if (!hwnd_type || !hwnd_type->incomplete)
            fail(span,"isolated queue seed requires the native opaque HWND argument type");
        auto hwnd_name=identifiers.find(hwnd_type->name);
        if (const auto sep=hwnd_name.rfind("::");sep!=std::string_view::npos) hwnd_name.remove_prefix(sep+2);
        if (hwnd_name!="HWND_t") fail(span,"isolated queue seed requires the exact native HWND role");
        if (!state.native_window_classes.empty() || frame.abstract_native_arguments.size()!=5 ||
            args.size()!=(reading?2:1) || !original(0,args[0]) ||
            state.observed_address_kind(frame.abstract_native_arguments[1].address)!=AddressKind::Null)
            fail(span,"isolated native queue seed requires its exact original MSG, null HWND and no retained callback");
        for (usize index=2;index<5;++index) {
            const auto value=state.interval(frame.abstract_native_arguments[index]);
            if (!value.exact() || value.low!=0) fail(span,"isolated native queue seed requires zero filters and PM_NOREMOVE");
        }
        if (!reading) {
            // PeekMessage may run foreign hooks. A closed source program can
            // use this seed only before a Cinnabar callback or writable
            // storage has escaped and no other thread/resource can do so.
            // Private source-owned initialized globals remain internal; they
            // are not assumed that way solely from a missing window handle.
            if (frame.abstract_observation || frame.abstract_isolated_queue_seed_checked || state.native_unknown_global_observer || state.compact_array_unknown_observer ||
                !state.mutexes.empty() || !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
                !state.pending_relinquish.empty() || !state.global_cleanup.empty() || !state.abstract_fields.empty() ||
                !state.abstract_distinct.empty() || !state.borrowed_native_regions.empty() ||
                std::any_of(state.native_scalar_resources.begin(),state.native_scalar_resources.end(),[](const auto& entry){return entry.second.live;}) ||
                std::any_of(state.symbols.begin(),state.symbols.end(),[](const auto& entry){return bool(entry.second.function);}) ||
                std::any_of(program.functions.begin(),program.functions.end(),[](const auto& fn) {
                    return !fn.external && fn.exported && (fn.native_extern || !fn.function_abi.empty());
                }))
                fail(span,"native queue seed requires closed source with no possible escaped Cinnabar callback or native interference domain");
            for (const auto& [slot,id]:state.global_slots) if (slot<program.named_storage.size()) {
                const auto& named=program.named_storage[slot];
                if ((named.external || !named.native_symbol.empty() || !named.import_library.empty()) &&
                    !internal_source_global(state,id)) {
                    // Verified native immutable byte objects are seeded by Engine::run as
                    // read-only Literal regions, not mutable global storage. A foreign
                    // hook reading those bytes cannot reach a Cinnabar-owned mutable
                    // graph. Never infer this solely from the declared array type.
                    const auto found=state.regions.find(id);
                    const auto type=slot<program.globals.size()?program.globals[slot]:Type{};
                    const auto* cls=program.find(type.class_type);
                    const bool immutable_bytes=verified_native_storage && verified_native_storage->contains(slot) &&
                        named.external && !named.native_symbol.empty() &&
                        found!=state.regions.end() && found->second.kind==RegionKind::Literal &&
                        found->second.alive==Liveness::Live && found->second.read_only &&
                        found->second.initialized_all && found->second.object_type==type &&
                        !found->second.parent && !found->second.backing && !type.pointer_depth &&
                        !type.reference_access && cls && cls->array_element.class_type &&
                        builtin(cls->array_element)==K::kw_u08 && !cls->array_element.pointer_depth &&
                        found->second.extent.exact() && found->second.extent.low>0 &&
                        static_cast<u64>(found->second.extent.low)==cls->array_count;
                    if (!immutable_bytes)
                        fail(span,"native queue seed cannot assume externally named storage is inaccessible to foreign code: "+std::string(identifiers.find(named.name)));
                }
            }
            for (const auto& [id,region]:state.regions) if (region.alive!=Liveness::Dead) {
                if (region.native_global_publication_blocked || (region.native_exposed && !region.read_only) || region.native_opaque || region.native_module_lease ||
                    region.borrowed_value || region.terminated_string)
                    fail(span,"native queue seed requires no previously exposed mutable Cinnabar storage or retained native graph");
            }
        } else if (!frame.abstract_isolated_queue_seed_checked || frame.abstract_isolated_queue_seed_observed ||
            !frame.abstract_observation || args[1].symbol!=frame.abstract_observation->symbol || args[1].type!=frame.abstract_observation->type)
            fail(span,"isolated native queue seed requires its pre-observation checked output and actual native response");
        auto type=args[0].type;type.remove_pointers();type.reference_access=0;
        const auto* cls=program.find(type.class_type);const auto pointer_size=program.target_layout.pointer_size;
        const std::string_view fields[]={"hwnd","message","wParam","lParam","time","pt","lPrivate"};
        const u64 offsets64[]={0,8,16,24,32,36,44}, offsets32[]={0,4,8,12,16,20,28};
        if (!cls || !record(type) || cls->fields.size()!=7 || (pointer_size!=4 && pointer_size!=8) ||
            native_size(type)!=(pointer_size==8?48:32) || native_alignment(type)!=static_cast<i64>(pointer_size) ||
            cls->id.index()>=layouts.size() || !layouts[cls->id.index()] || layouts[cls->id.index()]->field_offsets.size()!=7)
            fail(span,"isolated native queue seed requires the exact complete MSG ABI layout");
        for (usize i=0;i<7;++i) {
            const auto& field=cls->fields[i];
            if (identifiers.find(field.name)!=fields[i] || field.base || field.type.reference_access ||
                layouts[cls->id.index()]->field_offsets[i]!=(pointer_size==8?offsets64[i]:offsets32[i]))
                fail(span,"isolated native queue seed requires exact MSG member identities");
            if (i==0) {
                const auto* handle=program.find(field.type.class_type);
                if (field.type!=native.parameters[1].type || !handle || !handle->incomplete)
                    fail(span,"MSG HWND output must be an opaque native handle representation");
            } else if (i==5) {
                const auto* point=program.find(field.type.class_type);
                if (!point || !record(field.type) || point->fields.size()!=2 || native_size(field.type)!=8 ||
                    builtin(point->fields[0].type)!=K::kw_i32 || builtin(point->fields[1].type)!=K::kw_i32 ||
                    point->fields[0].type.pointer_depth || point->fields[1].type.pointer_depth ||
                    point->fields[0].type.reference_access || point->fields[1].type.reference_access ||
                    identifiers.find(point->fields[0].name)!="x" || identifiers.find(point->fields[1].name)!="y" ||
                    native_alignment(field.type)!=4 || point->id.index()>=layouts.size() || !layouts[point->id.index()] ||
                    layouts[point->id.index()]->field_offsets.size()!=2 || layouts[point->id.index()]->field_offsets[0]!=0 ||
                    layouts[point->id.index()]->field_offsets[1]!=4)
                    fail(span,"MSG coordinates require the exact native POINT scalar layout");
            } else {
                const auto expected_kind=i==2?K::kw_usize:i==3?K::kw_ptrdiff:K::kw_u32;
                if (field.type.pointer_depth || builtin(field.type)!=expected_kind)
                    fail(span,"isolated native queue seed requires exact MSG scalar representations");
            }
        }
        access(state,args[0],type,true,span);
        const auto storage=resolve_designation(state,args[0],type);
        if (storage.address.kind!=AddressKind::Region || storage.address.offset_symbol || storage.address.sum_member ||
            !storage.address.offset.exact() || storage.address.offset.low!=0)
            fail(span,"isolated native queue seed requires exact writable complete MSG storage");
        const auto& root=state.regions.at(storage.address.region);
        if (root.kind!=RegionKind::Stack || root.parent || root.backing || !same_object_type(root.object_type,type))
            fail(span,"isolated native queue seed requires an actual live local MSG object");
        const auto walk=[&](auto&& self,const Value& target,Type member)->void {
            if (!scalar(member)) {
                const auto* definition=program.find(member.class_type);
                for (usize i=0;i<definition->fields.size();++i)
                    self(self,field_address(state,target,member,i,span),definition->fields[i].type);
                if (reading) {
                    auto& aggregate=state.regions.at(target.address.region);
                    aggregate.cells.clear();aggregate.symbolic_cells.clear();aggregate.initialized_all=false;
                    aggregate.initialized_ranges.clear();aggregate.literal_first_nul.reset();
                }
                return;
            }
            access(state,target,member,true,span);
            if (reading) {
                // The caller discards MSG. Native output may contain
                // arbitrary handle bits: forget every value and init fact,
                // but preserve existing live writable typed field identities.
                auto& region=state.regions.at(target.address.region);
                region.cells.clear();region.symbolic_cells.clear();region.initialized_all=false;
                region.initialized_ranges.clear();region.literal_first_nul.reset();
            }
        };
        walk(walk,storage,type);
        if (reading) {
            frame.abstract_isolated_queue_seed_observed=true;
            state.effects.push_back("observe isolated pre-registration queue seed with discarded MSG representation");
        } else frame.abstract_isolated_queue_seed_checked=true;
        return single_outcome({std::move(state),{}});
    }
    if (operation==IN::AbstractRequireWindowClassRegistration) {
        if (frame.abstract_observation || frame.abstract_window_registration || args.size()!=1 ||
            frame.abstract_native_arguments.size()!=1 || !original(0,args[0]) || !state.native_window_classes.empty())
            fail(span,"window-class registration needs its original input before native observation");
        const auto input=args[0];auto type=input.type;type.remove_pointers();type.reference_access=0;
        const auto* cls=program.find(type.class_type);
        const auto pointer_size=program.target_layout.pointer_size;
        const auto native_width=native_size(type);
        const std::string_view fields[]={"style","lpfnWndProc","cbClsExtra","cbWndExtra","hInstance","hIcon","hCursor","hbrBackground","lpszMenuName","lpszClassName"};
        if (!cls || !record(type) || cls->fields.size()!=10 || !native_width ||
            (pointer_size!=4 && pointer_size!=8) || *native_width!=(pointer_size==8?72:40) ||
            native_alignment(type)!=static_cast<i64>(pointer_size) || cls->id.index()>=layouts.size() ||
            !layouts[cls->id.index()] || layouts[cls->id.index()]->field_offsets.size()!=10)
            fail(span,"window-class registration requires the complete native WNDCLASSW layout");
        const u64 offsets64[]={0,8,16,20,24,32,40,48,56,64}, offsets32[]={0,4,8,12,16,20,24,28,32,36};
        const auto opaque_type=[&](Type pointer,std::string_view expected) {
            if (pointer.pointer_depth!=1 || pointer.reference_access || pointer.mutable_pointee()) return false;
            const auto* definition=program.find(pointer.class_type);
            if (!definition || !definition->incomplete) return false;
            auto name=identifiers.find(definition->name);
            if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
            return name==expected;
        };
        std::vector<Value> members;
        for (usize i=0;i<10;++i) {
            const auto& field=cls->fields[i];
            if (identifiers.find(field.name)!=fields[i] || field.base || field.type.reference_access || !scalar(field.type) ||
                layouts[cls->id.index()]->field_offsets[i]!=(pointer_size==8?offsets64[i]:offsets32[i]) ||
                (i==0 && builtin(field.type)!=K::kw_u32) || ((i==2 || i==3) && builtin(field.type)!=K::kw_i32) ||
                ((i==0 || i==2 || i==3)?(field.type.pointer_depth || size(field.type)!=4):field.type.pointer_depth!=1))
                fail(span,"window-class registration requires the exact native WNDCLASSW field roles");
            members.push_back(load(state,field_address(state,input,type,i,span),field.type,span));
        }
        const auto& callback=members[1];const auto* signature=program.find(callback.type.class_type);
        const auto* entry=program.find(callback.function);
        if (!callback.function || !signature || !signature->function_signature || signature->function_abi!="\"system\"" ||
            signature->signature_types.size()!=5 || !entry || entry->external || entry->blocks.empty() ||
            entry->function_abi!=signature->function_abi || entry->return_type!=signature->signature_types[0] ||
            entry->parameters.size()!=4)
            fail(span,"window-class registration requires an exact retained native-ABI callback function address");
        for (usize i=0;i<4;++i) if (entry->parameters[i].type!=signature->signature_types[i+1])
            fail(span,"window-class callback address does not match the actual native signature");
        if (entry->return_type.pointer_depth || entry->return_type.reference_access || builtin(entry->return_type)!=K::kw_ptrdiff ||
            callback.type.mutable_pointee() || std::any_of(entry->parameters.begin(),entry->parameters.end(),[](const auto& p){return p.type.reference_access!=0;}) ||
            !opaque_type(entry->parameters[0].type,"HWND_t") ||
            entry->parameters[0].type.pointer_depth!=1 || entry->parameters[1].type.pointer_depth ||
            builtin(entry->parameters[1].type)!=K::kw_u32 || entry->parameters[2].type.pointer_depth ||
            builtin(entry->parameters[2].type)!=K::kw_usize || entry->parameters[3].type.pointer_depth ||
            builtin(entry->parameters[3].type)!=K::kw_ptrdiff)
            fail(span,"only the exact Win32 WNDPROC signature is modeled");
        const auto& instance=members[4];auto class_name=members[9].type;class_name.remove_pointers();
        const auto exact_borrowed=[&](const Value& value,bool instance_role) {
            if (value.address.kind!=AddressKind::Region || value.address.offset_symbol || value.address.sum_member ||
                !value.address.offset.exact() || value.address.offset.low!=0) return false;
            const auto& region=state.regions.at(value.address.region);
            return region.kind==RegionKind::External && region.alive==Liveness::Live && region.nullness==Nullness::NonNull &&
                region.family=="native_borrowed_handle" && region.object_type==value.type &&
                (instance_role?region.native_process_instance:region.native_system_arrow);
        };
        if (!opaque_type(members[4].type,"HINSTANCE_t") || !opaque_type(members[5].type,"HICON_t") ||
            !opaque_type(members[6].type,"HICON_t") || !opaque_type(members[7].type,"HBRUSH_t") ||
            !exact_borrowed(instance,true) || state.observed_address_kind(members[5].address)!=AddressKind::Null ||
            state.observed_address_kind(members[7].address)!=AddressKind::Null ||
            (state.observed_address_kind(members[6].address)!=AddressKind::Null && !exact_borrowed(members[6],false)) ||
            !state.interval(members[0]).exact() || state.interval(members[0]).low!=0)
            fail(span,"window-class registration permits only the process instance, optional observed system arrow, null icon/brush and default style");
        if (!instance.symbol || instance.address.kind!=AddressKind::Region ||
            !instance.address.offset.exact() || instance.address.offset.low!=0 || instance.address.offset_symbol ||
            state.regions.at(instance.address.region).nullness!=Nullness::NonNull ||
            !state.interval(members[2]).exact() || state.interval(members[2]).low!=0 ||
            !state.interval(members[3]).exact() || state.interval(members[3]).low!=0 ||
            state.observed_address_kind(members[8].address)!=AddressKind::Null || builtin(Type{members[8].type.class_type})!=K::kw_wchar ||
            members[8].type.mutable_pointee() || builtin(class_name)!=K::kw_wchar || members[9].type.mutable_pointee())
            fail(span,"window-class registration requires the original instance, zero extra storage and no retained menu pointer");
        (void)require_terminated_elements(state,members[9],false,span);
        frame.abstract_window_registration=State::NativeWindowClass{callback.function,instance.symbol,instance.type};
        return single_outcome({std::move(state),{}});
    }
    if (operation==IN::AbstractRequireWindowCreation) {
        const auto integral=[&](Type type,K kind) {
            return !type.pointer_depth && !type.reference_access && builtin(type)==kind;
        };
        const auto pointer=[&](Type type,K kind,bool writable) {
            return type.pointer_depth==1 && !type.reference_access && type.mutable_pointee()==writable &&
                builtin(Type{type.class_type})==kind;
        };
        const auto opaque=[&](Type type,std::string_view expected) {
            if (type.pointer_depth!=1 || type.reference_access || type.mutable_pointee()) return false;
            const auto* cls=program.find(type.class_type);
            if (!cls || !cls->incomplete) return false;
            auto name=identifiers.find(cls->name);
            if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
            return name==expected;
        };
        if (native.parameters.size()!=12 || !opaque(native.return_type,"HWND_t") ||
            !integral(native.parameters[0].type,K::kw_u32) || !pointer(native.parameters[1].type,K::kw_wchar,false) ||
            !pointer(native.parameters[2].type,K::kw_wchar,false) || !integral(native.parameters[3].type,K::kw_u32) ||
            !integral(native.parameters[4].type,K::kw_i32) || !integral(native.parameters[5].type,K::kw_i32) ||
            !integral(native.parameters[6].type,K::kw_i32) || !integral(native.parameters[7].type,K::kw_i32) ||
            !opaque(native.parameters[8].type,"HWND_t") || !opaque(native.parameters[9].type,"HMENU_t") ||
            !opaque(native.parameters[10].type,"HINSTANCE_t") || !pointer(native.parameters[11].type,K::kw_void,true))
            fail(span,"native creation requires exact CreateWindowExW ABI and opaque handle roles");
        if (frame.abstract_observation || frame.abstract_window_class_token || args.size()!=4 ||
            frame.abstract_native_arguments.size()!=12 || !original(1,args[0]) || !original(2,args[1]) ||
            !original(10,args[2]) || !original(11,args[3]) || !state.native_window_callback_loans.empty())
            fail(span,"native creation requires its original exact class, title, instance and retained owner context");
        const auto token=state.native_window_class_encodings.find(args[0].symbol);
        if (token==state.native_window_class_encodings.end() || args[0].address.kind!=AddressKind::Unknown)
            fail(span,"native creation requires the exact retained class atom, not a dereferenceable class name");
        const auto registration=state.native_window_classes.find(token->second);
        if (registration==state.native_window_classes.end() || registration->second.instance_symbol!=args[2].symbol ||
            registration->second.instance_type!=args[2].type || state.observed_address_kind(frame.abstract_native_arguments[8].address)!=AddressKind::Null ||
            state.observed_address_kind(frame.abstract_native_arguments[9].address)!=AddressKind::Null)
            fail(span,"native creation requires the registered process instance and supported top-level no-menu window");
        const auto ex_style=state.interval(frame.abstract_native_arguments[0]);
        const auto style=state.interval(frame.abstract_native_arguments[3]);
        if (!ex_style.exact() || ex_style.low!=0 || !style.exact() || style.low!=0x00cf0000)
            fail(span,"native creation requires the supported exact top-level window style");
        (void)require_terminated_elements(state,args[1],false,span);
        const auto& context=args[3];
        if (context.address.kind!=AddressKind::Region || context.address.sum_member || context.address.offset_symbol ||
            !context.address.offset.exact() || context.address.offset.low!=0 || !context.type.mutable_pointee())
            fail(span,"native creation requires an existing complete retained typed owner, not native address bits");
        const auto& designated=state.regions.at(context.address.region);
        const auto backing=designated.placement_object?designated.backing:context.address.region;
        if (!backing) fail(span,"native creation context has no independent allocation backing");
        const auto& allocation=state.regions.at(backing);
        const auto found=allocation.object_regions.find(0);
        if (std::getenv("CRUCIBLE_WINDOW_OWNER_TRACE")) {
            std::fprintf(stderr,"WINDOW_OWNER_TRACE creation backing=%llu kind=%d alive=%d nullness=%d discarded=%d ended=%d exposed=%d blocked=%d publication=%llu count=%zu found=%d observer=%d\n",
                static_cast<unsigned long long>(backing),static_cast<int>(allocation.kind),static_cast<int>(allocation.alive),static_cast<int>(allocation.nullness),
                allocation.discarded_range,allocation.storage_ended,allocation.native_exposed,allocation.native_global_publication_blocked,
                static_cast<unsigned long long>(allocation.native_global_publication),allocation.object_regions.size(),found!=allocation.object_regions.end(),state.native_unknown_global_observer);
            for (const auto& [slot,id]:state.global_slots) {
                if (slot>=program.named_storage.size()) continue;
                const auto& region=state.regions.at(id);
                for (const auto& [offset,cell]:region.cells) if (cell.value.address.kind==AddressKind::Region &&
                    (cell.value.address.region==backing || (found!=allocation.object_regions.end() && cell.value.address.region==found->second)))
                    std::fprintf(stderr,"WINDOW_OWNER_TRACE exact global alias slot=%zu id=%llu tls=%d exposed=%d blocked=%d\n",slot,static_cast<unsigned long long>(id),
                        program.thread_local_slots.contains(slot),region.native_exposed,region.native_global_publication_blocked);
            }
        }
        if (allocation.kind!=RegionKind::Resource || allocation.alive!=Liveness::Live || allocation.nullness!=Nullness::NonNull ||
            allocation.discarded_range || allocation.storage_ended || allocation.native_exposed || allocation.native_global_publication_blocked || allocation.object_regions.size()!=1 || found==allocation.object_regions.end())
            fail(span,"native creation context must retain one actual live independent placed object");
        const auto object=found->second;const auto& owner=state.regions.at(object);
        if (!owner.placement_object || owner.backing!=backing || owner.backing_offset!=0 || owner.parent ||
            owner.alive!=Liveness::Live || owner.discarded_range || owner.storage_ended || owner.native_exposed || owner.native_global_publication_blocked || !record(owner.object_type))
            fail(span,"native creation context has no complete live typed object lifetime");
        thread_access(state,backing,true,span);thread_access(state,object,true,span);
        frame.abstract_window_class_token=token->second;
        frame.abstract_window_creation_backing=backing;frame.abstract_window_creation_object=object;
        return single_outcome({std::move(state),{}});
    }
    if (operation==IN::AbstractRequireWindowClassUse) {
        if (frame.abstract_observation || frame.abstract_window_class_token || args.size()!=2 ||
            frame.abstract_native_arguments.size()!=2 || !original(0,args[0]) || !original(1,args[1]))
            fail(span,"window-class retirement needs the original atom encoding and instance");
        const auto encoded=state.native_window_class_encodings.find(args[0].symbol);
        if (encoded==state.native_window_class_encodings.end() || args[0].address.kind!=AddressKind::Unknown)
            fail(span,"window-class retirement requires an exact native class atom representation, not an arbitrary pointer");
        const auto retained=state.native_window_classes.find(encoded->second);
        if (retained==state.native_window_classes.end() || retained->second.instance_symbol!=args[1].symbol ||
            retained->second.instance_type!=args[1].type)
            fail(span,"window-class retirement requires the live original callback registration and instance");
        frame.abstract_window_class_token=encoded->second;
        return single_outcome({std::move(state),{}});
    }
    if (!frame.abstract_observation || frame.abstract_window_class_transition || args.size()!=1 ||
        !args[0].symbol || args[0].symbol!=frame.abstract_observation->symbol || args[0].type!=frame.abstract_observation->type)
        fail(span,"window-class transition requires the actual successful native observation");
    if (creating) {
        if (!frame.abstract_window_class_token || !frame.abstract_window_creation_backing || !frame.abstract_window_creation_object)
            fail(span,"native creation callback replay requires its checked original owner and class context");
        const auto registration=state.native_window_classes.find(frame.abstract_window_class_token);
        if (registration==state.native_window_classes.end()) fail(span,"native creation lost its retained exact callback registration");
        const auto* entry=program.find(registration->second.entry);
        auto window=args[0];
        if (!entry || entry->external || entry->blocks.empty() || entry->parameters.size()!=4 ||
            window.type!=entry->parameters[0].type || window.address.kind!=AddressKind::Region ||
            window.address.offset_symbol || !window.address.offset.exact() || window.address.offset.low!=0)
            fail(span,"native creation callback needs the actual native HWND observation and exact retained function");
        auto& handle=state.regions.at(window.address.region);
        if (handle.kind!=RegionKind::External || !handle.requires_explicit_backing || handle.nullness==Nullness::Null ||
            handle.alive==Liveness::Dead || handle.has_objects() || handle.parent || handle.backing)
            fail(span,"native creation callback replay requires a fresh possible nonnull opaque HWND result");
        // Replay one genuine WM_NCCREATE message on the actual possible
        // success identity. The callback's LPARAM remains opaque scalar bits;
        // its checked OS snapshot/token comparison supplies no pointer backing.
        // A failed native create can also dispatch cleanup messages, so this
        // message probe must not certify the whole CreateWindowEx call. Other
        // messages may precede WM_NCCREATE as well as follow it.
        handle.nullness=Nullness::NonNull;handle.alive=Liveness::Live;
        handle.readable=false;handle.read_only=true;handle.extent=Interval::constant(0);
        handle.object_type=window.type;
        Value message;message.type=entry->parameters[1].type;message.range=Interval::constant(0x81);
        Value wparam;wparam.type=entry->parameters[2].type;wparam.range=numeric_type_range(wparam.type);
        Value lparam;lparam.type=entry->parameters[3].type;lparam.range=numeric_type_range(lparam.type);
        auto callback_args=std::vector<Value>{window,state.remember(message),state.remember(wparam),state.remember(lparam)};
        state.native_window_callback_loans.insert(frame.abstract_window_creation_backing);
        state.native_window_callback_loans.insert(frame.abstract_window_creation_object);
        // A hook can already have altered GWLP_USERDATA; do not assume the
        // current value or grant backing from its representation. Only this
        // actual temporary HWND identity belongs to the replay scope.
        if (!state.native_window_userdata.empty() || !state.native_window_userdata_observations.empty() ||
            !state.native_window_retainable_scalars.empty() || state.native_window_last_error)
            fail(span,"native creation callback requires a fresh scalar interference scope");
        state.native_window_userdata.emplace(window.address.region,0);
        const auto verify_owner=[&](const State& path) {
            for (auto id:{frame.abstract_window_creation_backing,frame.abstract_window_creation_object}) {
                const auto found=path.regions.find(id);
                if (found==path.regions.end() || found->second.alive!=Liveness::Live || found->second.discarded_range ||
                    found->second.storage_ended || !path.native_window_callback_loans.contains(id))
                    fail(span,"native creation callback did not preserve its scoped retained owner loan");
            }
            const auto& backing=path.regions.at(frame.abstract_window_creation_backing);
            const auto& object=path.regions.at(frame.abstract_window_creation_object);
            const auto installed=backing.object_regions.find(0);
            if (!object.placement_object || object.backing!=frame.abstract_window_creation_backing || installed==backing.object_regions.end() ||
                installed->second!=frame.abstract_window_creation_object)
                fail(span,"native callback changed the complete retained owner identity");
        };
        auto results=invoke(*entry,state,callback_args,frame.id,span);
        const Outcome* successful=nullptr; const Outcome* failed=nullptr;
        for (const auto& result:results) if (!result.terminated) {
            verify_owner(result.state);
            const auto status=result.state.interval(result.result);
            if (!successful && (!status.low_known || !status.high_known || status.low<0 || status.high>0)) successful=&result;
            if (!failed && (!status.low_known || status.low<=0) && (!status.high_known || status.high>=0)) failed=&result;
        }
        // Diagnostic-only fixed-graph candidate. Replay arbitrary messages
        // in an actual source state from the phase, infer mutable concrete
        // scalar owner members and widen those members before another
        // replay. Preserve complete region/lifetime and pointer metadata.
        // This is a necessary recurrence check, not permission to return
        // from the native call: alternatives, dynamic owned graphs and
        // synchronous reentry still need an inductive transition proof.
        const auto probe_phase=[&](const State& incoming,const Value& hwnd,bool allow_nccreate,std::string_view phase) {
            using Key=std::pair<Id,i64>;
            std::set<Key> widened,generalized;
            const auto under_owner=[&](Id id) {
                std::set<Id> visited;
                while (id && visited.insert(id).second) {
                    if (id==frame.abstract_window_creation_object) return true;
                    const auto found=incoming.regions.find(id);
                    if (found==incoming.regions.end()) break;
                    id=found->second.parent?found->second.parent:found->second.backing;
                }
                return false;
            };
            const auto scalar_cell=[&](Id id,const Region& region,const Cell& cell) {
                return under_owner(id) && region.alive==Liveness::Live && !region.read_only && !cell.type.pointer_depth &&
                    !cell.type.reference_access && integer_width(builtin(cell.type),program.target_layout.pointer_size) && !cell.value.function && !cell.value.payload &&
                    !cell.value.array_elements && !cell.value.record_elements && !cell.value.integral_array_run;
            };
            const auto message_abi=numeric_type_range(entry->parameters[1].type);
            if (!message_abi.bounded()) fail(span,"native recurring callback needs its exact bounded message ABI");
            // Fixed-point candidate expands only its finite scalar-member
            // set. The small cap is diagnostic; failure never permits a
            // native operation or extends the global proof budget.
            for (usize round=0; round<3; ++round) {
                auto probe=incoming;
                probe.native_window_last_error.reset();
                probe.native_window_userdata_observations.clear();
                probe.native_window_retainable_scalars.clear();
                for (auto& [id,slot]:probe.native_window_userdata) slot=0;
                auto inputs=generalized; inputs.insert(widened.begin(),widened.end());
                for (const auto& [id,offset]:inputs) {
                    auto& cell=probe.regions.at(id).cells.at(offset);
                    Value arbitrary; arbitrary.type=cell.type; arbitrary.range=numeric_type_range(cell.type);
                    cell.value=probe.remember(std::move(arbitrary));
                }
                auto expanded=widened; auto expanded_inputs=inputs;
                const auto replay=[&](i64 lo,i64 hi) {
                    lo=std::max(lo,message_abi.low); hi=std::min(hi,message_abi.high);
                    if (lo>hi) return;
                    Value arbitrary_message; arbitrary_message.type=entry->parameters[1].type; arbitrary_message.range={lo,hi};
                    Value arbitrary_w; arbitrary_w.type=entry->parameters[2].type; arbitrary_w.range=numeric_type_range(arbitrary_w.type);
                    Value arbitrary_l; arbitrary_l.type=entry->parameters[3].type; arbitrary_l.range=numeric_type_range(arbitrary_l.type);
                    auto message_args=std::vector<Value>{hwnd,probe.remember(arbitrary_message),probe.remember(arbitrary_w),probe.remember(arbitrary_l)};
                    if (native_window_recurrence) fail(span,"nested phase induction has no established owner relation");
                    NativeWindowRecurrence relation{&probe,&widened,&expanded_inputs,message_args,frame.abstract_window_creation_object,hwnd.address.region};
                    native_window_recurrence=&relation;
                    struct RestoreRecurrence { NativeWindowRecurrence*& current; ~RestoreRecurrence(){current=nullptr;} } restore{native_window_recurrence};
                    auto possible=invoke(*entry,probe,message_args,frame.id,span);
                    for (const auto& outcome:possible) if (!outcome.terminated) {
                        const auto& after=outcome.state;
                        verify_owner(after);
                        if (after.global_slots!=probe.global_slots || after.global_cleanup.size()!=probe.global_cleanup.size() ||
                            after.pending_relinquish!=probe.pending_relinquish || after.native_window_classes!=probe.native_window_classes ||
                            after.native_window_callback_loans!=probe.native_window_callback_loans || after.native_window_userdata.size()!=probe.native_window_userdata.size() ||
                            after.native_unknown_global_observer!=probe.native_unknown_global_observer || after.compact_array_unknown_observer!=probe.compact_array_unknown_observer ||
                            after.native_abort_observer!=probe.native_abort_observer || after.has_children())
                            fail(span,"native recurring callback changes global or interference graph in "+std::string(phase));
                        for (const auto& [id,slot]:probe.native_window_userdata) if (!after.native_window_userdata.contains(id))
                            fail(span,"native recurring callback changes scoped HWND identities in "+std::string(phase));
                        for (usize index=0; index<probe.global_cleanup.size(); ++index) {
                            const auto& before=probe.global_cleanup[index]; const auto& later=after.global_cleanup[index];
                            if (before.function!=later.function || before.slot!=later.slot)
                                fail(span,"native recurring callback changes global cleanup in "+std::string(phase));
                        }
                        for (const auto& [id,before]:probe.regions) {
                            budget(span);
                            const auto found=after.regions.find(id);
                            if (before.alive==Liveness::Dead) {
                                if (found!=after.regions.end() && found->second.alive!=Liveness::Dead)
                                    fail(span,"native recurring callback revives a retired source lifetime in "+std::string(phase));
                                continue;
                            }
                            if (found==after.regions.end() || before.cells.size()!=found->second.cells.size())
                                fail(span,"native recurring callback changes the owned allocation/lifetime graph in "+std::string(phase));
                            auto later=found->second;
                            if (id==hwnd.address.region) later.alive=before.alive; // possible default destruction: no source backing
                            for (const auto& [offset,cell]:before.cells) {
                                const auto value=later.cells.find(offset);
                                if (value==later.cells.end() || value->second.type!=cell.type)
                                    fail(span,"native recurring callback changes an initialized member slot in "+std::string(phase));
                                if (value->second==cell) continue;
                                if (!scalar_cell(id,before,cell) || !scalar_cell(id,later,value->second))
                                    fail(span,"native recurring callback changes a pointer or nonowner graph identity in "+std::string(phase));
                                // Same affine value re-established by the real callback
                                // (for example increment/decrement of its pin) is not
                                // a persistent scalar effect of nested dispatch.
                                const auto prior=affine_value(after,cell.value), next=affine_value(after,value->second.value);
                                if (!prior || !next || !affine_equal(after,*prior,*next)) expanded.emplace(id,offset);
                                value->second=cell;
                            }
                            if (before!=later)
                                fail(span,"native recurring callback needs a richer ownership graph invariant in "+std::string(phase));
                        }
                        for (const auto& [id,region]:after.regions) if (!probe.regions.contains(id) && region.alive!=Liveness::Dead) {
                            const bool literal=region.kind==RegionKind::Literal && region.read_only;
                            const bool opaque=region.kind==RegionKind::External && region.requires_explicit_backing && !region.parent && !region.backing &&
                                !region.has_objects() && !region.declared_bytes && !region.native_module_lease && !region.borrowed_value && !region.terminated_string &&
                                region.fields.empty() && region.cells.empty() && region.symbolic_cells.empty() && region.object_regions.empty() && region.initialized_ranges.empty() && !region.initialized_all;
                            if (!literal && !opaque)
                                fail(span,"native recurring callback creates a surviving owner allocation; a dynamic ownership invariant is required in "+std::string(phase));
                        }
                    }
                };
                if (allow_nccreate) replay(message_abi.low,message_abi.high);
                else { replay(message_abi.low,0x80); replay(0x82,message_abi.high); }
                expanded_inputs.insert(expanded.begin(),expanded.end());
                if (expanded==widened && expanded_inputs==generalized) return;
                if (expanded_inputs.size()>4096) fail(span,"native recurring callback exceeds the bounded scalar-member diagnostic domain");
                widened=std::move(expanded); generalized=std::move(expanded_inputs);
            }
            fail(span,"native recurring callback scalar invariant did not converge in the bounded diagnostic probe");
        };
        // Probe successful and zero-return source states independently. An
        // incomplete probe remains a failure, even if a simple callback's
        // fixed graph is stable. A failed native create can also dispatch
        // against a temporary HWND before it returns nullptr, so the
        // precreation state is checked without assuming its registration.
        if (successful) probe_phase(successful->state,window,true,"post-NCCREATE success phase");
        if (failed && failed!=successful) probe_phase(failed->state,window,true,"post-NCCREATE zero-return phase");
        probe_phase(state,window,false,"pre-NCCREATE phase");
        // Native failure returns a null HWND, but may have dispatched on a
        // distinct temporary native HWND before cleaning it up. Do not
        // equate that identity with either null or the successful result.
        auto failure_phase=state;
        auto& returned=failure_phase.regions.at(window.address.region);
        returned.nullness=Nullness::Null; returned.alive=Liveness::Unknown;
        failure_phase.native_window_userdata.clear();
        failure_phase.native_window_userdata_observations.clear();
        failure_phase.native_window_retainable_scalars.clear();
        failure_phase.native_window_last_error.reset();
        const auto temporary=failure_phase.fresh();
        Region transient; transient.kind=RegionKind::External; transient.alive=Liveness::Live; transient.nullness=Nullness::NonNull;
        transient.requires_explicit_backing=true; transient.read_only=true; transient.readable=false;
        transient.object_type=window.type; transient.extent=Interval::constant(0);
        failure_phase.regions.emplace(temporary,std::move(transient));
        Value failed_window; failed_window.type=window.type; failed_window.address={AddressKind::Region,temporary,{0,0}};
        failed_window=failure_phase.remember(failed_window);
        failure_phase.native_window_userdata.emplace(temporary,0);
        auto failure_args=std::vector<Value>{failed_window,failure_phase.remember(message),failure_phase.remember(wparam),failure_phase.remember(lparam)};
        auto failure_results=invoke(*entry,failure_phase,failure_args,frame.id,span);
        const Outcome* cleanup_candidate=nullptr;
        for (const auto& result:failure_results) if (!result.terminated) {
            verify_owner(result.state);
            if (!cleanup_candidate || (result.state.interval(result.result).exact() && result.state.interval(result.result).low!=0)) cleanup_candidate=&result;
        }
        if (cleanup_candidate) probe_phase(cleanup_candidate->state,failed_window,true,"failed-create temporary HWND cleanup phase");
        probe_phase(failure_phase,failed_window,false,"failed-create pre-NCCREATE phase");
        // Explicitly remain fail-closed. The diagnostic probes above do not
        // establish all creation/failure sequences, a complete dynamic owner
        // invariant, native synchronous reentry, or destruction transitions.
        fail(span,"native creation checked a WM_NCCREATE callback; complete creation and reentrant dispatch effects remain unmodeled");
    }
    const auto observed=state.interval(args[0]);
    const auto abi=numeric_type_range(args[0].type);
    if (!abi.bounded()) fail(span,"window-class status lacks its exact integral ABI domain");
    const auto low=observed.low_known?std::max(observed.low,abi.low):abi.low;
    const auto high=observed.high_known?std::min(observed.high,abi.high):abi.high;
    if (low>high) fail(span,"window-class status contradicts the actual observation");
    if (registering && (!frame.abstract_window_registration || abi.low!=0 || abi.high!=65535))
        fail(span,"window-class registration requires checked callback identity and native ATOM result");
    if (!registering && (!frame.abstract_window_class_token || !state.native_window_classes.contains(frame.abstract_window_class_token)))
        fail(span,"window-class retirement requires its checked original live registration");
    std::vector<Outcome> results;
    const auto branch=[&](i64 lo,i64 hi,bool success) {
        lo=std::max(lo,low);hi=std::min(hi,high);
        if (lo>hi) return;
        auto next=state;
        next.intervals[args[0].symbol]={lo,hi};
        if (success && registering) {
            if (!next.native_window_classes.emplace(args[0].symbol,*frame.abstract_window_registration).second)
                fail(span,"native atom observation must introduce one exact callback registration");
            next.native_window_class_encodings.emplace(args[0].symbol,args[0].symbol);
            next.effects.push_back("retain exact callback identity under actual native window class atom");
        } else if (success) {
            next.native_window_classes.erase(frame.abstract_window_class_token);
            next.effects.push_back("retire actual native window class callback registration");
        }
        next.native_window_class_effect=true;
        results.push_back({std::move(next),{}});
    };
    branch(abi.low,-1,true);branch(0,0,false);branch(1,abi.high,true);
    frame.abstract_window_class_transition=true;
    return results;
}
void Engine::native_opaque_object(State& state,Frame& frame,const Function& operation,const std::vector<Value>& args,SourceSpan span) {
    using IN=core::Intrinsic;
    const auto kind=core::find_intrinsic(identifiers.find(operation.name));
    const auto original=[&](const Value& value) {
        return value.symbol && std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& argument){
            return value.type==argument.type && value.symbol==argument.symbol;
        });
    };
    const auto checked_input=[&](const Value& value) {
        return original(value) || (!frame.abstract_observation && frame.abstract_native_field_values.contains(value.symbol));
    };
    if (kind==IN::AbstractRequireNativeRecord) {
        if (frame.abstract_observation || args.size()!=1 || !original(args[0]))
            fail(span,"native record inspection requires an original argument before observation");
        auto type=args[0].type;type.remove_pointers();type.reference_access=0;
        if (!record(type) || !native_size(type)) fail(span,"native input requires a complete native record");
        const auto walk=[&](auto&& self,const Value& target,Type t)->void {
            if (scalar(t)) {
                if (!native_size(t) || t.reference_access) fail(span,"unsupported native input record scalar");
                (void)load(state,target,t,span);return;
            }
            const auto* cls=program.find(t.class_type);
            if (!cls || !record(t) || !native_size(t) || cls->result_type || cls->array_element.class_type)
                fail(span,"native input record requires complete scalar fields");
            for (usize index=0;index<cls->fields.size();++index) {
                budget(span);self(self,field_address(state,target,t,index,span),cls->fields[index].type);
            }
        };
        walk(walk,args[0],type);
        return;
    }
    if (kind==IN::AbstractRequireHandleArray) {
        if (frame.abstract_observation || args.size()!=2 || !original(args[0]) || !original(args[1]))
            fail(span,"retained native handle array must designate original arguments before observation");
        const auto& address=args[0].address;const auto bytes=state.interval(args[1]);
        const i64 stride=program.target_layout.pointer_size;
        if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() ||
            address.offset.low<0 || address.offset.low%stride || !bytes.exact() || bytes.low<=0 || bytes.low%stride || bytes.low/stride>4096)
            fail(span,"native retained handle array requires a bounded integral number of exact pointer slots");
        thread_access(state,address.region,false,span);
        const auto& region=state.regions.at(address.region);
        auto element=region.object_type;
        if (const auto* cls=program.find(element.class_type);cls && cls->array_element.class_type) element=cls->array_element;
        const auto end=add(address.offset.low,bytes.low);const auto extent=state.extent(region);
        if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || !region.readable ||
            element.pointer_depth!=1 || element.reference_access || size(element)!=stride || !end || !extent.low_known || *end>extent.low)
            fail(span,"native retained handle array exceeds its live typed pointer storage");
        std::set<Id> handles;
        for (i64 offset=address.offset.low;offset<*end;offset+=stride) {
            budget(span);auto at=args[0];at.type=element;++at.type.pointer_depth;
            at.address.offset=Interval::constant(offset);
            const auto handle=load(state,at,element,span);
            if (handle.address.kind!=AddressKind::Region || handle.address.sum_member || handle.address.offset_symbol ||
                !handle.address.offset.exact() || handle.address.offset.low!=0)
                fail(span,"native retained handle array includes an unresolved handle");
            const auto& resource=state.regions.at(handle.address.region);
            if (resource.kind!=RegionKind::Resource || resource.family!="native_handle" || resource.alive!=Liveness::Live ||
                resource.nullness!=Nullness::NonNull || !resource.native_inheritable)
                fail(span,"native retained handle array requires live owned inheritable handles");
            handles.insert(handle.address.region);
        }
        frame.abstract_handle_array_inputs.insert_or_assign({args[0].symbol,args[1].symbol},std::pair{address.region,std::move(handles)});
        return;
    }
    if (args.empty() || (!(kind==IN::AbstractRequireOpaqueLifetime || kind==IN::AbstractRequireOpaqueRetainedHandle) ? !original(args[0]) : !checked_input(args[0])) || operation.template_arguments.size()!=1 ||
        operation.template_arguments[0].kind!=instantiation::TemplateArgument::Kind::Type)
        fail(span,"native opaque object requires its original backing and nominal domain");
    const auto domain=operation.template_arguments[0].type.class_type;
    const auto& address=args[0].address;
    if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low!=0)
        fail(span,"native opaque object requires a complete allocation base");
    auto& region=state.regions.at(address.region);
    if (region.kind!=RegionKind::Resource || region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
        region.parent || region.backing || region.read_only || region.storage_ended || region.foreign_consumed || region.discarded_range ||
        !region.possible_releases.empty())
        fail(span,"native opaque object requires an independently owned live writable backing allocation");
    const auto key=std::pair{args[0].symbol,domain.index()};
    if (kind==IN::AbstractRequireOpaqueStorage) {
        if (frame.abstract_observation || args.size()!=3 || !original(args[1]) || region.has_objects() || region.declared_bytes)
            fail(span,"native opaque construction requires vacant checked backing before observation");
        thread_access(state,address.region,true,span,false,AccessMode::NativeOpaque);
        auto type=args[1].type;type.remove_pointers();type.reference_access=0;
        const auto amount=load(state,args[1],type,span);
        const auto extent=affine_value(state,amount);
        const auto alignment=state.interval(args[2]);
        const auto proved=proved_alignment(state,region);
        if (builtin(type)!=K::kw_usize || !extent || !affine_order(state,{},*extent,true) ||
            !counted_extent_fits(state,region,*extent,1) || !alignment.exact() || alignment.low<=0 ||
            (alignment.low&(alignment.low-1)) || !proved || *proved<alignment.low)
            fail(span,"native opaque construction exceeds its proved nonempty aligned backing extent");
        frame.abstract_opaque_storage_inputs.insert(key);
        return;
    }
    if (kind==IN::AbstractObserveOpaqueStorage) {
        if (!frame.abstract_observation || args.size()!=1 || !frame.abstract_opaque_storage_inputs.contains(key) || region.has_objects() || region.declared_bytes)
            fail(span,"native opaque construction requires the checked vacant backing and actual observation");
        thread_access(state,address.region,true,span,false,AccessMode::NativeOpaque);
        region.native_opaque=Region::NativeOpaqueObject{domain,state.fresh()};
        state.effects.push_back("begin native opaque object lifetime in existing allocation backing");
        return;
    }
    if (!region.native_opaque || region.native_opaque->domain!=domain)
        fail(span,"native opaque operation requires a live object of its established domain");
    if (kind==IN::AbstractRequireOpaqueRetainedHandle) {
        if (frame.abstract_observation || args.size()!=2 || !checked_input(args[1]) || !region.native_opaque->handles_installed ||
            args[1].address.kind!=AddressKind::Region || args[1].address.sum_member || args[1].address.offset_symbol ||
            !args[1].address.offset.exact() || args[1].address.offset.low!=0 ||
            !region.native_opaque->retained_handles.contains(args[1].address.region))
            fail(span,"native inherited handle must be a member of its retained live handle array");
        const auto& handle=state.regions.at(args[1].address.region);
        if (handle.kind!=RegionKind::Resource || handle.family!="native_handle" || handle.alive!=Liveness::Live ||
            !handle.native_inheritable || !same_object_type(handle.object_type,args[1].type))
            fail(span,"native inherited handle must be a live inheritable ownership identity");
        thread_access(state,address.region,false,span,false,AccessMode::NativeOpaque);
        return;
    }
    if (kind==IN::AbstractRequireOpaqueLifetime) {
        if (frame.abstract_observation || args.size()!=2) fail(span,"native opaque lifetime requirement must precede observation");
        const auto installed=state.interval(args[1]);
        if (!installed.exact() || (installed.low!=0 && installed.low!=1)) fail(span,"native opaque retained array requirement must be established");
        if (installed.low && !region.native_opaque->handles_installed)
            fail(span,"native opaque object has no successfully installed retained handle array");
        for (auto storage:region.native_opaque->retained_storage) if (state.regions.at(storage).alive!=Liveness::Live)
            fail(span,"native opaque object retains an ended storage lifetime");
        for (auto handle:region.native_opaque->retained_handles) if (state.regions.at(handle).alive!=Liveness::Live)
            fail(span,"native opaque object retains an ended handle lifetime");
        thread_access(state,address.region,false,span,false,AccessMode::NativeOpaque);
        frame.abstract_opaque_lifetime_inputs.insert(key);
        return;
    }
    if (!frame.abstract_observation || !frame.abstract_opaque_lifetime_inputs.contains(key))
        fail(span,"native opaque transition requires its pre-observation live object proof");
    thread_access(state,address.region,true,span,false,AccessMode::NativeOpaque);
    if (kind==IN::AbstractObserveOpaqueEnd) {
        if (args.size()!=1) fail(span,"invalid native opaque lifetime endpoint");
        region.native_opaque.reset();
        state.effects.push_back("end native opaque object lifetime and release retained borrow obligations");
        return;
    }
    if (kind==IN::AbstractObserveOpaqueHandleArray) {
        if (args.size()!=4 || !original(args[1]) || !original(args[2])) fail(span,"native opaque retained array must designate original values");
        const auto found=frame.abstract_handle_array_inputs.find({args[1].symbol,args[2].symbol});
        const auto installed=state.interval(args[3]);
        if (found==frame.abstract_handle_array_inputs.end() || !installed.exact() || (installed.low!=0 && installed.low!=1) ||
            !region.native_opaque->retained_storage.empty() || !region.native_opaque->retained_handles.empty())
            fail(span,"native opaque retained array requires a checked original array and no unsupported replacement");
        // Even failure does not prove that the foreign object did not retain
        // the address during partial mutation. Hold dependencies until its
        // checked destruction; only success establishes installed state.
        region.native_opaque->retained_storage.insert(found->second.first);
        region.native_opaque->retained_handles=found->second.second;
        region.native_opaque->handles_installed=installed.low==1;
        state.effects.push_back("retain native array backing and handle identities until opaque object destruction");
        return;
    }
    fail(span,"unsupported native opaque object transition");
}

void Engine::native_synchronous_handle(State& state,Frame& frame,const Value& handle,core::Intrinsic operation,SourceSpan span) {
    using IN=core::Intrinsic;
    const auto& address=handle.address;
    if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low!=0)
        fail(span,"native synchronous I/O requires an exact handle identity");
    auto& region=state.regions.at(address.region);
    if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.parent || region.backing || region.storage_ended)
        fail(span,"native synchronous I/O requires a live handle identity");
    const auto owned=region.kind==RegionKind::Resource && region.family=="native_handle";
    if (operation==IN::AbstractObserveSynchronousInputHandle) {
        const bool borrowed=region.kind==RegionKind::External && region.family=="native_borrowed_handle";
        const bool original=std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& value) {
            return value.type==handle.type && value.symbol==handle.symbol;
        });
        if (!frame.abstract_observation || !original || (!owned && !borrowed) ||
            region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.all_ones_address.value_or(false))
            fail(span,"synchronous input guarantee must designate the original live native handle after observation");
        // A trusted native query can establish a capability on its original
        // live input, without manufacturing an address or transferring ownership.
        region.native_synchronous=true;
        state.effects.push_back("establish blocking native I/O capability on queried handle identity");
        return;
    }
    if (operation==IN::AbstractObserveSynchronousHandle) {
        if (!frame.abstract_observation || frame.abstract_observation->type!=handle.type ||
            frame.abstract_observation->address.kind!=AddressKind::Region || frame.abstract_observation->address.region!=address.region ||
            region.nullness!=Nullness::NonNull || (!owned && (region.kind!=RegionKind::External || !region.requires_explicit_backing)))
            fail(span,"synchronous handle guarantee must designate the actual successful native handle observation");
        // Blocking I/O is a resource capability, not a byte extent or an
        // ownership transfer. Borrowed native handles remain borrowed.
        region.native_synchronous=true;region.alive=Liveness::Live;
        state.effects.push_back("establish blocking native I/O capability on observed handle identity");
        return;
    }
    if (frame.abstract_observation || !std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original){
        return original.type==handle.type && original.symbol==handle.symbol;
    })) fail(span,"synchronous handle requirement must designate an original native argument before observation");
    if (region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements && !region.native_exposed) {
        state.require(describe_region(state,address.region)+" requires a live synchronous native I/O handle",span);
        region.native_synchronous=true;region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
    }
    if (!region.native_synchronous || region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
        (!owned && region.kind!=RegionKind::External && region.kind!=RegionKind::Parameter))
        fail(span,"native file I/O requires a proved synchronous handle; an arbitrary inherited or asynchronous handle is insufficient");
}

void Engine::native_scalar_resource(State& state,Frame& frame,const Function& operation,const std::vector<Value>& args,SourceSpan span) {
    const auto kind=core::find_intrinsic(identifiers.find(operation.name));
    using IN=core::Intrinsic;
    if (args.empty() || !args[0].symbol || operation.template_arguments.size()!=1 ||
        operation.template_arguments[0].kind!=instantiation::TemplateArgument::Kind::Type)
        fail(span,"native scalar resource requires a nominal domain and symbolic handle identity");
    const auto domain=operation.template_arguments[0].type.class_type;
    const auto symbol=args[0].symbol;
    const auto rights=[&](usize index)->bool {
        if (index>=args.size()) fail(span,"native scalar resource lacks explicit access mode");
        const auto value=state.interval(args[index]);
        if (!value.exact() || (value.low!=0 && value.low!=1)) fail(span,"native scalar resource access mode must be established on this path");
        return value.low!=0;
    };
    const auto original=[&] {
        return std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& value) {
            return value.type==args[0].type && value.symbol==symbol;
        });
    };
    auto found=state.native_scalar_resources.find(symbol);
    if (kind==IN::AbstractAcquireScalarResource) {
        const auto handle=state.interval(args[0]);
        if (!frame.abstract_observation || frame.abstract_observation->symbol!=symbol || args.size()!=3 ||
            !handle.low_known || handle.low<0 || found!=state.native_scalar_resources.end())
            fail(span,"native scalar resource acquisition requires a fresh successful observed handle");
        state.native_scalar_resources.emplace(symbol,State::NativeScalarResource{domain,frame.id,true,rights(1),rights(2),0,span});
        state.effects.push_back("acquire owned native scalar resource identity");
        return;
    }
    if (!original()) fail(span,"native scalar resource effect must designate an original native argument");
    if (kind==IN::AbstractRequireScalarResource) {
        if (frame.abstract_observation || args.size()!=1) fail(span,"native resource ownership must be required before observation");
        if (found==state.native_scalar_resources.end() && state.infer_requirements && state.parameter_symbols.contains(symbol)) {
            // Infer an actual caller obligation, never mint a concrete owned
            // handle from an integer value or permit numeric resurrection.
            state.require("argument "+std::to_string(state.parameter_symbols.at(symbol)+1)+" requires ownership of a live native resource in this domain",span);
            found=state.native_scalar_resources.emplace(symbol,State::NativeScalarResource{domain,0,true,false,false,0,span}).first;
        }
        if (found==state.native_scalar_resources.end() || found->second.domain!=domain || !found->second.live)
            fail(span,"release requires a live owned native scalar resource identity");
        frame.abstract_resource_requirements.insert(symbol);
        return;
    }
    if (kind==IN::AbstractReleaseScalarResource) {
        if (!frame.abstract_observation || args.size()!=1 || !frame.abstract_resource_requirements.contains(symbol) ||
            found==state.native_scalar_resources.end() || found->second.domain!=domain || !found->second.live)
            fail(span,"native resource release requires pre-observation ownership and a live native scalar resource identity");
        found->second.live=false;++found->second.revision;
        state.effects.push_back("consume native scalar resource ownership");
        return;
    }
    if (kind==IN::AbstractAccessScalarResource) {
        if (frame.abstract_observation || args.size()!=3) fail(span,"native scalar resource access must precede observation");
        const auto read=rights(1),write=rights(2);
        if (found!=state.native_scalar_resources.end() && (found->second.domain!=domain || !found->second.live ||
            (read && !found->second.readable) || (write && !found->second.writable)))
            fail(span,"native resource use requires a live identity with the requested access mode");
        // Unowned raw descriptors (e.g. process console descriptors) may
        // fail natively. They gain no ownership, success, or position fact.
        // All possibly shared open-file-description state becomes unknown.
        for (auto& [id,resource]:state.native_scalar_resources) if (resource.live && resource.domain==domain) ++resource.revision;
        state.effects.push_back("observe potentially changing native resource access, without assuming success or position");
        return;
    }
    fail(span,"unknown native scalar resource proof operation");
}

// Counted native effects designate existing integral element lifetimes.
// A count is in elements, not bytes; a converted pointer proves neither
// backing nor element type. This is separate from construction.
void Engine::require_native_elements(State& state,const Value& pointer,const Value& count,bool write,SourceSpan span) {
    const auto length=state.interval(count);
    if (!length.low_known || length.low<0) fail(span,"native element count must be proved nonnegative");
    if (length.exact() && length.low==0) return;
    check_scalar_lifetime(state,pointer,span);
    const auto& address=pointer.address;
    if (address.kind!=AddressKind::Region || address.sum_member) fail(span,"native counted access requires proved element provenance");
    thread_access(state,address.region,write,span);
    auto& region=state.regions.at(address.region);
    auto type=pointer.type;type.remove_pointers();type.reference_access=0;
    const auto stride=size(type),alignment=native_alignment(type);
    const auto start=stride?typed_prefix_index(state,address,*stride):std::optional<AffineBound>{};
    const auto amount=affine_value(state,count);
    const auto finish=start && amount?affine_add(*start,*amount):std::optional<AffineBound>{};
    if (!stride || *stride<=0 || native_size(type)!=stride || !alignment || !start || !finish ||
        !affine_order(state,{},*start) || region.alive==Liveness::Dead || region.nullness==Nullness::Null ||
        region.retired_typed_prefix || region.class_tail || region.discarded_range || region.storage_ended ||
        region.foreign_consumed || region.borrowed_value || region.terminated_string || region.parent || region.backing ||
        state.quantified_read_input(address.region) || (write?region.read_only:!region.readable))
        fail(span,"native counted access requires compatible live aligned scalar storage");
    const bool incoming=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements;
    for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
        if (!incoming) fail(span,"native counted access may designate an invalidated allocation");
        state.require("native element storage must be distinct from an invalidated identity",span);
        state.disjoint.insert(pair(address.region,killed));
    }
    if (incoming && !address.offset_symbol && address.offset.exact() && address.offset.low==0 &&
        !region.typed_prefix && !region.has_objects() && !region.declared_bytes &&
        !region.native_exposed && !region.initialization_forgotten && !region.requires_explicit_backing &&
        !region.occupant && !region.placement_object && region.fields.empty() && region.object_regions.empty() &&
        region.scalar_lifetimes.empty() && region.ended_objects.empty() && region.retired_prefixes.empty() &&
        same_object_type(region.object_type,type)) {
        // The original typed argument is the only inferable designation:
        // a cast or an interior pointer cannot manufacture element lifetimes.
        // Record its actual count; source-body replay checks the entire
        // live/initialized prefix against concrete caller storage.
        state.require(describe_region(state,address.region)+" requires live aligned "+
            (write?"writable":"readable initialized")+" counted scalar elements of its declared pointee type, count "+
            (length.exact()?std::to_string(length.low):"symbol #"+std::to_string(count.symbol)),span);
        for (const auto& [other_id,other]:state.regions) if (other_id!=address.region &&
            other.kind==RegionKind::Parameter && (other.parent || other.has_objects() || record(other.object_type)) &&
            !state.disjoint.contains(pair(address.region,other_id))) {
            state.require("native counted scalar backing must not overlap incompatible incoming object lifetimes",span);
            state.disjoint.insert(pair(address.region,other_id));
        }
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;region.alignment=*alignment;
        region.typed_prefix=Region::TypedPrefix{type,*finish,write?AffineBound{}:*finish,state.fresh()};
    }
    if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull)
        fail(span,"native counted access requires established live element backing");
    if (!region.typed_prefix && region.kind==RegionKind::Resource && !region.objects.empty() &&
        region.object_regions.empty() && !region.declared_bytes && region.ended_objects.empty()) {
        // Exact small placements retain independent generation witnesses.
        // Promote only a fully verified contiguous integral prefix.
        i64 elements=0,initialized=0;bool homogeneous=true;
        for (const auto& [offset,object]:region.objects) {
            const auto expected=multiply_nonnegative(elements,*stride);
            if (!expected || offset!=*expected || !same_object_type(object,type) || !region.scalar_lifetimes.contains(offset)) {
                homogeneous=false;break;
            }
            if (initialized==elements && (region.initialized_all || (region.cells.contains(offset) &&
                same_object_type(region.cells.at(offset).type,type)))) ++initialized;
            ++elements;
        }
        if (homogeneous) region.typed_prefix=Region::TypedPrefix{type,AffineBound{{},elements},AffineBound{{},initialized},state.fresh()};
    }
    if (region.typed_prefix) {
        const auto& prefix=*region.typed_prefix;
        if (!same_object_type(prefix.type,type) || !affine_order(state,*finish,prefix.count) ||
            (!write && !affine_order(state,*finish,prefix.initialized)))
            fail(span,"native counted access exceeds its live or initialized typed prefix");
        return;
    }
    // Fixed scalar arrays and individual complete scalar objects may also
    // be used. No overlapping placement objects, union payloads or padding.
    Type element=region.object_type; i64 total=1;
    if (region.kind==RegionKind::Literal && region.extent.exact() && region.extent.low>=0 && region.extent.low%*stride==0)
        total=region.extent.low / *stride;
    if (const auto* cls=program.find(element.class_type);cls && cls->array_element.class_type) {
        element=cls->array_element;
        if (cls->array_count>static_cast<u64>(std::numeric_limits<i64>::max())) fail(span,"native scalar array count exceeds proof range");
        total=static_cast<i64>(cls->array_count);
    }
    if (!same_object_type(element,type) || region.has_objects() || !region.ended_objects.empty() || !region.fields.empty() ||
        !(region.kind==RegionKind::Stack || region.kind==RegionKind::Literal || region.kind==RegionKind::Global) ||
        !affine_order(state,*finish,AffineBound{{},total}))
        fail(span,"native counted access exceeds the proved complete scalar array");
    if (write || region.initialized_all) return;
    const auto byte_start=affine_scale(*start,*stride),byte_end=affine_scale(*finish,*stride);
    if (byte_start && byte_end) for (const auto& range:region.initialized_ranges) {
        const auto length=affine_interval(state,range.count,range.count_symbol);
        const auto initialized_end=length?affine_add(*length,AffineBound{{},range.offset}):std::optional<AffineBound>{};
        if (initialized_end && affine_order(state,AffineBound{{},range.offset},*byte_start) &&
            affine_order(state,*byte_end,*initialized_end)) return;
    }
    if (!address.offset.exact() || address.offset_symbol || !length.high_known || length.high>4096)
        fail(span,"native counted input is not proved initialized");
    for (i64 index=0;index<length.high;++index) {
        budget(span);auto at=pointer;at.address.offset=Interval::constant(address.offset.low+index**stride);
        (void)load(state,at,type,span);
    }
}

void Engine::observe_element_output(State& state,const Value& pointer,const Value& requested,const Value& actual,bool query,SourceSpan span) {
    const auto capacity=state.interval(requested);
    if (!capacity.low_known || capacity.low<0 || (query && (!capacity.exact() || capacity.low!=0)))
        fail(span,"native counted output has an invalid capacity or query mode");
    auto returned=state.interval(actual);
    returned.low=returned.low_known?std::max<i64>(0,returned.low):0;returned.low_known=true;
    if (!query && capacity.high_known) {
        returned.high=returned.high_known?std::min(returned.high,capacity.high):capacity.high;returned.high_known=true;
    }
    if (returned.bounded() && returned.low>returned.high) fail(span,"native output count contradicts the observed result");
    state.intervals[actual.symbol]=returned;
    if (!query && requested.symbol) state.less_equal.emplace(actual.symbol,requested.symbol);
    if (query || (capacity.exact() && capacity.low==0)) return;
    require_native_elements(state,pointer,requested,true,span);
    const auto id=pointer.address.region;
    auto& region=state.regions.at(id);
    auto type=pointer.type;type.remove_pointers();type.reference_access=0;
    const auto stride=*size(type);
    const auto start=affine_interval(state,pointer.address.offset,pointer.address.offset_symbol);
    const auto amount=affine_value(state,requested),actual_elements=affine_value(state,actual);
    const auto bytes=amount?affine_scale(*amount,stride):std::optional<AffineBound>{};
    const auto finish=start && bytes?affine_add(*start,*bytes):std::optional<AffineBound>{};
    if (!start || !finish || !actual_elements) fail(span,"native counted output has no mathematical storage range");
    // The entire supplied writable capacity may have changed, even on
    // failure. Preserve exact values only outside that potential interval.
    const auto unaffected=[&](const AffineBound& offset) {
        auto end=affine_add(offset,AffineBound{{},stride});
        return (end && affine_order(state,*end,*start)) || affine_order(state,*finish,offset);
    };
    const auto forget_value=[&](Cell& cell) {
        if (!same_object_type(cell.type,type)) return false;
        Value unknown;unknown.type=type;unknown.range=numeric_type_range(type);
        cell.value=state.remember(std::move(unknown));return true;
    };
    // For a large fixed scalar array, every exact cell offset is a
    // nonnegative constant. The same affine_order(finish, offset) solver
    // is monotone in this constant when normalized subtraction cannot
    // overflow: direct-edge and pair/endpoints proofs add the offset as
    // a constant; the fallback compares an upper endpoint with it.
    // If even the largest offset has no such proof, repeatedly asking
    // the solver for smaller offsets establishes no extra preservation.
    //
    // During this fixed-cell pass the only State mutations are fresh
    // full-domain scalar symbols with no origin, exact value or order
    // edge. They cannot change prior normalized expressions or establish
    // a new comparison with them; the bounded reverse symbol scan can
    // only lose old candidates. Check the fresh-id ordering explicitly.
    // Otherwise (including any successful maximum-offset proof) retain
    // the original per-cell queries, including all symbolic cells.
    bool no_fixed_tail=false;
    const auto unknown_range=numeric_type_range(type);
    if (region.cells.size()>=64 && !type.pointer_depth && !type.reference_access &&
        !unknown_range.exact() && region.cells.begin()->first>=0 &&
        start->terms.empty() && start->constant>=0 &&
        (state.symbols.empty() || state.next_id>state.symbols.rbegin()->first) &&
        region.cells.size()<=std::numeric_limits<Id>::max()-state.next_id) {
        const auto normalized_finish=affine_normalize(state,*finish);
        if (!normalized_finish.terms.empty() && normalized_finish.constant>=0) {
            // Difference constant = offset - normalized_finish.constant;
            // both are nonnegative i64, so every queried difference fits.
            no_fixed_tail=!affine_order(state,*finish,AffineBound{{},region.cells.rbegin()->first});
        }
    }
    const auto fixed_unaffected=[&](i64 raw_offset) {
        const AffineBound offset{{},raw_offset};
        if (!no_fixed_tail) return unaffected(offset);
        const auto end=affine_add(offset,AffineBound{{},stride});
        return end && affine_order(state,*end,*start);
    };
    for (auto it=region.cells.begin();it!=region.cells.end();)
        if (fixed_unaffected(it->first) || forget_value(it->second)) ++it;
        else it=region.cells.erase(it);
    for (auto it=region.symbolic_cells.begin();it!=region.symbolic_cells.end();) {
        const auto offset=affine_interval(state,{},it->first);
        if ((offset && unaffected(*offset)) || forget_value(it->second)) ++it;
        else it=region.symbolic_cells.erase(it);
    }
    region.literal_first_nul.reset();
    // Integral elements cannot become an invalid representation from a
    // partial native write. Retain prior initialization; add only complete
    // elements covered by the actual observed successful count.
    if (region.typed_prefix) {
        const auto index=typed_prefix_index(state,pointer.address,stride);
        const auto end=index?affine_add(*index,*actual_elements):std::optional<AffineBound>{};
        auto& initialized=region.typed_prefix->initialized;
        if (index && end && affine_order(state,*index,initialized) && !affine_order(state,*end,initialized))
            initialized=*end;
    } else if (!region.initialized_all && pointer.address.offset.exact() && !pointer.address.offset_symbol) {
        // A fixed existing array has no placement lifetime debt. Record
        // only its actual observed initialized byte prefix, using the
        // mathematical scaled count (not a synthetic integer conversion).
        const auto written=affine_scale(*actual_elements,stride);
        if (!written) fail(span,"native counted output cannot represent its initialized prefix extent");
        Interval initialized_bytes;initialized_bytes.low_known=true;
        if (returned.low_known) if (auto low=multiply_nonnegative(returned.low,stride)) initialized_bytes.low=*low;
        if (returned.high_known) if (auto high=multiply_nonnegative(returned.high,stride)) {
            initialized_bytes.high=*high;initialized_bytes.high_known=true;
        }
        if (region.initialized_ranges.size()>=256) region.initialized_ranges.erase(region.initialized_ranges.begin());
        region.initialized_ranges.push_back({pointer.address.offset.low,initialized_bytes,state.remember_offset(*written)});
    }
    // Unknown parameter aliases cannot retain an earlier exact observation.
    if (region.kind==RegionKind::Parameter) for (auto& [other_id,other]:state.regions)
        if (other_id!=id && other.kind==RegionKind::Parameter && !state.disjoint.contains(pair(id,other_id))) {
            other.cells.clear();other.symbolic_cells.clear();other.initialized_ranges.clear();other.initialized_all=false;
            if (other.typed_prefix) other.typed_prefix->initialized={};
        }
    state.effects.push_back("observe initialized native scalar element output prefix");
}

void Engine::require_native_disjoint(State& state,const Value& first,const Value& second,SourceSpan span) {
    if (first.address.kind!=AddressKind::Region || second.address.kind!=AddressKind::Region)
        fail(span,"native transfer requires designated source and destination backing");
    const auto physical=[&](Id id) {
        while (state.regions.at(id).parent || state.regions.at(id).backing) {
            const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
        } return id;
    };
    const auto a=physical(first.address.region),b=physical(second.address.region);
    const auto& left=state.regions.at(a);const auto& right=state.regions.at(b);
    const auto concrete=[](const Region& r){return r.kind==RegionKind::Stack || r.kind==RegionKind::Resource || r.kind==RegionKind::Literal;};
    if (a==b || (!state.disjoint.contains(pair(a,b)) && !(concrete(left)&&concrete(right)))) {
        if (a==b || !state.infer_requirements || (left.kind!=RegionKind::Parameter && right.kind!=RegionKind::Parameter))
            fail(span,"native element transfer requires distinct source and destination backing");
        state.require("native element transfer requires disjoint source and destination backing",span);
        state.disjoint.insert(pair(a,b));
    }
}

std::optional<AffineBound> Engine::require_terminated_elements(State& state,const Value& pointer,bool write,SourceSpan span) {
    check_scalar_lifetime(state,pointer,span);
    const auto& address=pointer.address;
    if (address.kind!=AddressKind::Region || address.sum_member) fail(span,"terminated native element access requires proved provenance");
    thread_access(state,address.region,write,span);
    auto& region=state.regions.at(address.region);
    auto type=pointer.type;type.remove_pointers();type.reference_access=0;
    const auto stride=size(type),alignment=native_alignment(type);
    const auto start=affine_interval(state,address.offset,address.offset_symbol);
    if (!stride || *stride<=0 || native_size(type)!=stride || !alignment || !start || !typed_prefix_index(state,address,*stride) ||
        !affine_order(state,{},*start) || region.alive==Liveness::Dead || region.nullness==Nullness::Null ||
        region.all_ones_address.value_or(false) || region.retired_typed_prefix || region.class_tail ||
        region.discarded_range || region.storage_ended || region.foreign_consumed || region.borrowed_value ||
        region.parent || region.backing || state.quantified_read_input(address.region) || !region.readable || (write && region.read_only))
        fail(span,"terminated native access requires compatible live initialized integral elements");
    const bool incoming=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements;
    for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
        if (!incoming) fail(span,"terminated native access may designate an invalidated allocation");
        state.require("terminated native storage must be distinct from an invalidated identity",span);
        state.disjoint.insert(pair(address.region,killed));
    }
    if (incoming && !region.typed_prefix && !region.has_objects() && !region.declared_bytes && !region.native_exposed &&
        region.ended_objects.empty() && same_object_type(region.object_type,type)) {
        state.require(describe_region(state,address.region)+" requires readable initialized terminated scalar elements"+
            (write?" and writable through the terminator":""),span);
        if (write) for (const auto& [other_id,other]:state.regions) if (other_id!=address.region &&
            other.kind==RegionKind::Parameter && (other.parent || other.has_objects() || record(other.object_type)) &&
            !state.disjoint.contains(pair(address.region,other_id))) {
            state.require("terminated native backing must not overlap incompatible incoming object lifetimes",span);
            state.disjoint.insert(pair(address.region,other_id));
        }
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
        return {}; // explicit requirement, not a fabricated length or lifetime
    }
    if (region.terminated_string && !write && builtin(type)==K::kw_char) {
        (void)read_string(state,pointer,span);return {};
    }
    if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull)
        fail(span,"terminated native access requires established live element backing");
    Type element=region.object_type;
    if (const auto* cls=program.find(element.class_type);cls && cls->array_element.class_type) element=cls->array_element;
    const auto candidate=[&](const AffineBound& offset,const Cell& cell)->std::optional<AffineBound> {
        const auto value=state.interval(cell.value);
        if (!same_object_type(cell.type,type) || !value.exact() || value.low!=0 || !affine_order(state,*start,offset)) return {};
        Address designation=address;designation.offset={};designation.offset_symbol=0;
        if (offset.constant%*stride) return {};
        for (const auto& [symbol,coefficient]:offset.terms) if (coefficient%*stride) return {};
        const auto end=affine_add(offset,AffineBound{{},*stride});
        if (!end) return {};
        if (region.typed_prefix) {
            const auto& prefix=*region.typed_prefix;
            const auto live=affine_scale(prefix.count,*stride),initialized=affine_scale(prefix.initialized,*stride);
            if (same_object_type(prefix.type,type) && live && initialized && affine_order(state,*end,*live) &&
                affine_order(state,*end,*initialized)) return end;
            return {};
        }
        const bool fixed=(region.kind==RegionKind::Stack || region.kind==RegionKind::Literal || region.kind==RegionKind::Global) &&
            same_object_type(element,type) && !region.has_objects() && region.fields.empty() && region.ended_objects.empty();
        if (fixed) {
            const auto extent=state.extent(region);
            if (!extent.low_known || !affine_order(state,*end,AffineBound{{},extent.low})) return {};
            if (region.initialized_all) return end;
            for (const auto& range:region.initialized_ranges) {
                const auto length=affine_interval(state,range.count,range.count_symbol);
                const auto initialized_end=length?affine_add(*length,AffineBound{{},range.offset}):std::optional<AffineBound>{};
                if (initialized_end && affine_order(state,AffineBound{{},range.offset},*start) &&
                    affine_order(state,*end,*initialized_end)) return end;
            }
        }
        // Bounded exact scalar placements may carry initialized cells before
        // being promoted to a counted prefix. Check every live element.
        if (!start->terms.empty() || !end->terms.empty() || start->constant<0 || end->constant<start->constant ||
            (end->constant-start->constant)/ *stride>4096 || (!fixed && region.kind!=RegionKind::Resource)) return {};
        const auto extent=state.extent(region);
        if (!extent.low_known || end->constant>extent.low) return {};
        for (i64 at=start->constant;at<end->constant;at+=*stride) {
            if (!fixed && (!region.objects.contains(at) || !same_object_type(region.objects.at(at),type) ||
                !region.scalar_lifetimes.contains(at))) return {};
            if (auto existing=region.cells.find(at);existing!=region.cells.end() && same_object_type(existing->second.type,type)) continue;
            Address exact=address;exact.offset=Interval::constant(at);exact.offset_symbol=0;
            if (!initialized_range(state,region,exact,*stride)) return {};
        }
        return end;
    };
    // A compact snapshot is a typed whole-array cell, not a scalar zero
    // at byte offset zero. Use the same live/exclusive/initialized marker
    // validation as ordinary exact element loads. The candidate must still
    // satisfy the original aligned reachable-prefix and extent obligations.
    if (!write && same_object_type(element,type)) if (const auto* compact=compact_integral_array(state,region)) {
        if (compact->array_elements) for (const auto& [offset,value]:*compact->array_elements)
            if (auto end=candidate(AffineBound{{},offset},Cell{value.type,value})) return end;
        const auto& run=*compact->integral_array_run;
        const auto at=[&](i64 t)->std::optional<AffineBound> {
            if (t<0 || t>=run.count) return {};
            const auto displacement=multiply_nonnegative(run.index_step,t);
            if (!displacement || *displacement>run.first_index) return {};
            const auto index=run.first_index-*displacement;
            const auto offset=multiply_nonnegative(index,*stride);
            if (!offset || (compact->array_elements && compact->array_elements->contains(*offset))) return {};
            const auto number=integral_array_run_value(region.object_type,run,index);
            if (!number || *number!=0) return {};
            Value zero;zero.type=type;zero.range=Interval::constant(0);
            return candidate(AffineBound{{},*offset},Cell{type,zero});
        };
        if (run.value_step==0 && run.first_value==0) {
            // Descending physical indices: the highest unoverridden zero
            // is sufficient for any reachable prefix. At most the bounded
            // number of overrides can hide candidates, never iterate the
            // potentially enormous array itself.
            const i64 limit=static_cast<i64>(compact->array_elements?compact->array_elements->size():0)+1;
            for (i64 t=0;t<std::min(run.count,limit);++t) if (auto end=at(t)) return end;
        } else if (run.value_step>0 && run.first_value<=0 && run.first_value%run.value_step==0) {
            // A monotone nonconstant run has at most one exact zero.
            // Divide before negation to avoid overflow for INT64_MIN.
            const auto quotient=run.first_value/run.value_step;
            if (quotient!=std::numeric_limits<i64>::min()) if (auto end=at(-quotient)) return end;
        }
    }
    for (const auto& [offset,cell]:region.cells)
        if (auto end=candidate(AffineBound{{},offset},cell)) return end;
    for (const auto& [symbol,cell]:region.symbolic_cells)
        if (auto offset=affine_interval(state,{},symbol)) if (auto end=candidate(*offset,cell)) return end;
    fail(span,"terminated native access requires a proved reachable zero within initialized live scalar storage");
}

void Engine::observe_terminated_mutation(State& state,const Value& pointer,const std::optional<AffineBound>& end,SourceSpan span) {
    if (pointer.address.kind!=AddressKind::Region) fail(span,"terminated mutation lacks checked original storage");
    const auto id=pointer.address.region;thread_access(state,id,true,span);
    auto& region=state.regions.at(id);
    auto type=pointer.type;type.remove_pointers();type.reference_access=0;
    const auto stride=*size(type);
    const auto start=affine_interval(state,pointer.address.offset,pointer.address.offset_symbol);
    if (!start || region.alive!=Liveness::Live || region.read_only)
        fail(span,"terminated native mutation requires unchanged live writable backing");
    const auto unaffected=[&](const AffineBound& offset) {
        const auto finish=affine_add(offset,AffineBound{{},stride});
        return (finish && affine_order(state,*finish,*start)) || (end && affine_order(state,*end,offset));
    };
    const auto forget=[&](Cell& cell) {
        if (!same_object_type(cell.type,type)) return false;
        Value unknown;unknown.type=type;unknown.range=numeric_type_range(type);
        cell.value=state.remember(std::move(unknown));return true;
    };
    for (auto it=region.cells.begin();it!=region.cells.end();)
        if (unaffected(AffineBound{{},it->first}) || forget(it->second)) ++it;else it=region.cells.erase(it);
    for (auto it=region.symbolic_cells.begin();it!=region.symbolic_cells.end();) {
        const auto offset=affine_interval(state,{},it->first);
        if ((offset && unaffected(*offset)) || forget(it->second)) ++it;else it=region.symbolic_cells.erase(it);
    }
    region.literal_first_nul.reset();
    if (region.kind==RegionKind::Parameter) for (auto& [other_id,other]:state.regions)
        if (other_id!=id && other.kind==RegionKind::Parameter && !state.disjoint.contains(pair(id,other_id))) {
            other.cells.clear();other.symbolic_cells.clear();other.initialized_ranges.clear();other.initialized_all=false;
            if (other.typed_prefix) other.typed_prefix->initialized={};
        }
    // The string was writable through a known initialized zero. Native
    // mutation may change that terminator, but not end object lifetimes or
    // make an initialized integral representation uninitialized.
    state.effects.push_back("forget values of native mutable terminated representation");
}

void Engine::register_primitives() {
    native_borrows_available=std::any_of(program.functions.begin(),program.functions.end(),[&](const auto& fn) {
        if (fn.function_abi!=core::intrinsic_binding) return false;
        const auto operation=core::find_intrinsic(identifiers.find(fn.name));
        // Module isolation relies on the same monotone native exposure tracking,
        // even in a program which never observes borrowed native storage.
        return operation==core::Intrinsic::AbstractObserveCString || operation==core::Intrinsic::AbstractObserveBorrowedValue ||
            operation==core::Intrinsic::AbstractRequireModuleIsolation;
    });
    native_abort_isolation_available=std::any_of(program.functions.begin(),program.functions.end(),[&](const auto& fn) {
        auto name=identifiers.find(fn.name);
        if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
        return fn.external && fn.abstract_contract && fn.function_abi=="\"C\"" && name=="abort" &&
            fn.parameters.empty() && !fn.c_variadic && !fn.dynamic_import &&
            (fn.native_symbol.empty() || fn.native_symbol==name);
    });
    if (!test_diagnostics.reporters.empty()) {
        // IDs and the private slot originate from the same generator that
        // rewrites the native bindings. Check the projection's structure as
        // a second boundary; never identify a reporter by its spelling.
        if (!test_entry || !program.find(test_entry) || !test_diagnostics.slot ||
            *test_diagnostics.slot>=program.globals.size() ||
            !program.thread_local_slots.contains(*test_diagnostics.slot))
            fail({}, "invalid compiler-owned test diagnostic projection");
        const auto state_type=program.globals[*test_diagnostics.slot];
        if (state_type.pointer_depth || state_type.reference_access || builtin(state_type)!=K::kw_u08)
            fail({}, "invalid compiler-owned test diagnostic state");
        for (auto index:test_diagnostics.reporters) {
            if (index>=program.functions.size()) fail({},"invalid compiler-owned test reporter identity");
            const auto& fn=program.functions[index];
            if (!fn.external || fn.dynamic_import || fn.c_variadic || fn.function_abi!="\"C\"" ||
                fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_void ||
                fn.parameters.size()!=5)
                fail(fn.span,"invalid compiler-owned test reporter ABI");
            for (usize i=0;i<5;++i) {
                auto type=fn.parameters[i].type;
                const bool text=i==0 || i==1 || i==4;
                if (type.reference_access || (text ? (type.pointer_depth!=1 || type.mutable_pointee()) : type.pointer_depth!=0))
                    fail(fn.span,"invalid compiler-owned test reporter parameter type");
                if (text) type.remove_pointers();
                if (builtin(type)!=(text?K::kw_char:K::kw_usize))
                    fail(fn.span,"invalid compiler-owned test reporter parameter type");
            }
        }
    } else if (test_diagnostics.slot) fail({}, "compiler-owned diagnostic state has no reporter");
    using Kind = frontend::ast::EntitySite::Kind;
    for (const auto& fn : program.functions) {
        if (!fn.id) continue;
        std::map<std::string, const AttributeValue*> attrs;
        bool structured=false,legacy=false;
        const auto named_parameter=[&](std::string_view name)->usize {
            for (usize index=0;index<fn.parameters.size();++index)
                if (identifiers.find(fn.parameters[index].name)==name) return index;
            fail(fn.span,"unknown foreign contract parameter: "+std::string(name));
        };
        const auto add_attribute=[&](std::string key,const AttributeValue* value,SourceSpan span) {
            if (!attrs.emplace(std::move(key),value).second) fail(span,"duplicate foreign state contract field");
        };
        for (const auto& a : program.entity_attributes) {
            if (a.entity.kind != Kind::Function || a.entity.declaration.kind != fn.declaration.kind ||
                a.entity.declaration.index != fn.declaration.index) continue;
            const auto& key = program.attribute_values.at(a.key.index());
            if (key.kind != AttributeValue::Kind::String) continue;
            if (key.content=="state") {
                structured=true;
                if (!a.value || program.attribute_values.at(a.value.index()).kind!=AttributeValue::Kind::Table)
                    fail(a.span,"state attribute must be a table");
                const auto& table=program.attribute_values.at(a.value.index());
                for (const auto& [key_id,value_id]:table.entries) {
                    const auto& field=program.attribute_values.at(key_id.index());
                    const auto& value=program.attribute_values.at(value_id.index());
                    if (field.kind!=AttributeValue::Kind::String) fail(a.span,"foreign state contract field names must be strings");
                    if (field.content=="arguments") {
                        if (value.kind!=AttributeValue::Kind::Table) fail(a.span,"foreign state arguments must be a table");
                        for (const auto& [name_id,arg_id]:value.entries) {
                            const auto& name=program.attribute_values.at(name_id.index());
                            if (name.kind!=AttributeValue::Kind::String) fail(a.span,"foreign argument name must be a string");
                            add_attribute("state.argument."+std::to_string(named_parameter(name.content)),&program.attribute_values.at(arg_id.index()),a.span);
                        }
                    } else add_attribute("state."+field.content,&value,a.span);
                }
            } else if (key.content.starts_with("state.")) {
                legacy=true;add_attribute(key.content,a.value?&program.attribute_values.at(a.value.index()):nullptr,a.span);
            }
        }
        if (structured && legacy) fail(fn.span,"cannot mix a state table with individual state attributes");
        if (test_diagnostics.reporters.contains(fn.id.index())) {
            if (!attrs.empty()) fail(fn.span,"the compiler-owned test diagnostic ABI cannot be redefined by user state attributes");
            continue;
        }
        if (attrs.empty()) continue;
        // A trusted state contract may describe an actual foreign primitive,
        // never override the compiler's analysis of a Cinnabar body.
        if (!fn.external || (!fn.native_extern && fn.function_abi != "\"C\"" && fn.function_abi != "\"system\"") || fn.c_variadic)
            fail(fn.span, "trusted state primitive metadata requires a fixed-signature foreign declaration");
        const auto string = [&](const char* name, bool required = true) -> std::string {
            auto at = attrs.find(name);
            if (at == attrs.end()) {
                if (required) fail(fn.span, std::string("missing primitive attribute ") + name);
                return {};
            }
            if (!at->second || at->second->kind != AttributeValue::Kind::String)
                fail(fn.span, std::string("primitive attribute must be a string: ") + name);
            auto value = at->second->content; attrs.erase(at); return value;
        };
        const auto parameter = [&](const char* name, bool required = true) -> std::optional<usize> {
            auto at = attrs.find(name);
            if (at == attrs.end()) {
                if (required) fail(fn.span, std::string("missing primitive parameter index ") + name);
                return {};
            }
            usize index{};
            const auto* value = at->second;
            if (structured) {
                if (!value || value->kind!=AttributeValue::Kind::String) fail(fn.span,std::string("state role must name a declared parameter: ")+name);
                index=named_parameter(value->content);attrs.erase(at);return index;
            }
            if (!value || value->kind != AttributeValue::Kind::Number)
                fail(fn.span, std::string("primitive parameter index must be a number: ") + name);
            auto [end,error] = std::from_chars(value->content.data(), value->content.data()+value->content.size(), index);
            if (error != std::errc{} || end != value->content.data()+value->content.size() || index >= fn.parameters.size())
                fail(fn.span, std::string("primitive parameter index out of range: ") + name);
            attrs.erase(at); return index;
        };
        Primitive p;
        const auto operation = string("state.operation");
        if (operation=="terminate") {
            const auto cleanup=string("state.cleanup",false);
            if (!cleanup.empty() && cleanup!="program")
                fail(fn.span,"termination cleanup must be program");
            p.program_cleanup=cleanup=="program";
            const auto status=parameter("state.status",false);
            if (status) {
                const auto type=fn.parameters[*status].type;
                if (type.pointer_depth || type.reference_access || !integer_width(builtin(type),program.target_layout.pointer_size))
                    fail(fn.span,"termination status must be an integral value");
            }
            if (builtin(fn.return_type)!=K::kw_void || fn.return_type.pointer_depth ||
                fn.parameters.size()!=(status?1:0) || !attrs.empty())
                fail(fn.span,"termination contract requires a void result and at most one integral status parameter");
            p.kind=Primitive::Kind::Terminate;
            primitives.emplace(fn.id.index(),std::move(p));
            continue;
        }
        if (operation=="read_string") {
            p.kind=Primitive::Kind::ReadString;
            p.address_parameter=*parameter("state.address");
            const auto result=string("state.result");
            if (result!="opaque" && result!="length") fail(fn.span,"string read result must be opaque or length");
            p.length_result=result=="length";
            auto type=fn.parameters[p.address_parameter].type;
            if (fn.parameters.size()!=1 || type.pointer_depth!=1 || type.reference_access || type.mutable_pointee())
                fail(fn.span,"string read requires one read-only char pointer");
            type.remove_pointers();
            if (builtin(type)!=K::kw_char || (!scalar(fn.return_type) && builtin(fn.return_type)!=K::kw_void) || fn.return_type.pointer_depth ||
                (p.length_result && builtin(fn.return_type)!=K::kw_usize) || !attrs.empty())
                fail(fn.span,"string read contract requires a char pointer and scalar or void result; length returns usize");
            primitives.emplace(fn.id.index(),std::move(p));
            continue;
        }
        if (operation=="fill" || operation=="compare_bytes") {
            p.kind=operation=="fill"?Primitive::Kind::Fill:Primitive::Kind::CompareBytes;
            const bool fill=p.kind==Primitive::Kind::Fill;
            p.address_parameter=*parameter(fill?"state.destination":"state.left");
            p.source_parameter=*parameter(fill?"state.value":"state.right");
            p.extent_parameter=parameter("state.extent");
            const auto first=fn.parameters[p.address_parameter].type;
            const auto second=fn.parameters[p.source_parameter].type;
            const auto count=fn.parameters[*p.extent_parameter].type;
            if (fn.parameters.size()!=3 || p.address_parameter==p.source_parameter || p.address_parameter==*p.extent_parameter ||
                p.source_parameter==*p.extent_parameter || !first.pointer_depth || count.pointer_depth ||
                (builtin(count)!=K::kw_usize && builtin(count)!=K::kw_u64 && builtin(count)!=K::kw_u32) ||
                (fill?(!first.mutable_pointee() || builtin(second)!=K::kw_i32 || (fn.return_type!=first && builtin(fn.return_type)!=K::kw_void)):
                    (!second.pointer_depth || builtin(fn.return_type)!=K::kw_i32)) || !attrs.empty())
                fail(fn.span,"byte range primitive signature does not match its contract");
            primitives.emplace(fn.id.index(),std::move(p));
            continue;
        }
        if (operation=="copy") {
            p.kind=Primitive::Kind::Copy;
            p.address_parameter=*parameter("state.destination");
            p.source_parameter=*parameter("state.source");
            p.extent_parameter=parameter("state.extent");
            if (structured) {
                auto at=attrs.find("state.overlap");
                if (at==attrs.end() || !at->second || at->second->kind!=AttributeValue::Kind::Boolean)
                    fail(fn.span,"copy overlap permission must be Boolean");
                p.may_overlap=at->second->content=="1" || at->second->content=="true";attrs.erase(at);
            } else {
                const auto overlap=string("state.overlap");
                if (overlap!="allow" && overlap!="forbid") fail(fn.span,"copy overlap must be allow or forbid");
                p.may_overlap=overlap=="allow";
            }
            const auto dst=fn.parameters[p.address_parameter].type;
            const auto src=fn.parameters[p.source_parameter].type;
            const auto count=fn.parameters[*p.extent_parameter].type;
            if (p.address_parameter==p.source_parameter || p.address_parameter==*p.extent_parameter ||
                p.source_parameter==*p.extent_parameter || fn.parameters.size()!=3 || !dst.pointer_depth ||
                !dst.mutable_pointee() || !src.pointer_depth || count.pointer_depth ||
                (builtin(count)!=K::kw_usize && builtin(count)!=K::kw_u64 && builtin(count)!=K::kw_u32) ||
                (fn.return_type!=dst && builtin(fn.return_type)!=K::kw_void) || !attrs.empty())
                fail(fn.span,"copy contract requires writable destination, source, unsigned byte size and void or destination result");
            primitives.emplace(fn.id.index(),std::move(p));
            continue;
        }
        const bool output=operation=="output";
        const bool scalar_only=operation=="scalar";
        if (!output && !scalar_only) {
            p.family = string("state.family");
            if (p.family.empty()) fail(fn.span, "resource family must not be empty");
        }
        std::string failure="none";
        const auto status_value=[&](const AttributeValue* value)->i64 {
            if (!value || (value->kind!=AttributeValue::Kind::Number && value->kind!=AttributeValue::Kind::Enumeration && value->kind!=AttributeValue::Kind::Boolean))
                fail(fn.span,"state result condition must be an actual integral or Boolean value");
            i64 number{};const auto& content=value->content;
            const auto [end,error]=std::from_chars(content.data(),content.data()+content.size(),number);
            if (error!=std::errc{} || end!=content.data()+content.size()) fail(fn.span,"state result condition is not a representable integer");
            return number;
        };
        if (structured) {
            if (auto at=attrs.find("state.success");at!=attrs.end()) {
                if (attrs.contains("state.failure")) fail(fn.span,"state contract cannot specify both success and failure values");
                p.status_literal=status_value(at->second);p.status_exact_success=true;failure="status";attrs.erase(at);
            } else if (auto at=attrs.find("state.failure");at!=attrs.end()) {
                if (at->second && at->second->kind==AttributeValue::Kind::Null) failure="null";
                else if (operation=="acquire" && status_value(at->second)==-1) failure="minus_one";
                else {p.status_literal=status_value(at->second);p.status_exact_success=false;failure="status";}
                attrs.erase(at);
            }
        } else if (!output && !scalar_only) {
            failure=string("state.failure");
            if (failure=="nonzero" || failure=="zero") {p.status_literal=0;p.status_exact_success=failure=="nonzero";failure="status";}
        }
        const auto checked_status=[&]() {
            const auto range=numeric_type_range(fn.return_type);
            if (fn.return_type.pointer_depth || !range.bounded() || p.status_literal<range.low || p.status_literal>range.high)
                fail(fn.span,"foreign status contract requires a bounded integral result and representable condition");
        };
        if (output || scalar_only) {
            p.kind=output?Primitive::Kind::Output:Primitive::Kind::Scalar;
            if (fn.return_type.pointer_depth || fn.return_type.reference_access ||
                (!scalar(fn.return_type) && builtin(fn.return_type)!=K::kw_void))
                fail(fn.span,"synchronous scalar call requires scalar or void result");
            if (output) {
                p.address_parameter=*parameter("state.destination");
                auto type=fn.parameters[p.address_parameter].type;
                if (type.pointer_depth!=1 || type.reference_access || !type.mutable_pointee())
                    fail(fn.span,"output contract requires a writable typed pointer");
                type.remove_pointers();
                const auto supported=[&](auto&& self,Type t)->bool {
                    if (t.pointer_depth || t.reference_access) return false;
                    if (scalar(t)) return size(t).has_value();
                    if (!record(t)) return false;
                    const auto* cls=program.find(t.class_type);
                    return std::all_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field){return self(self,field.type);});
                };
                if (!supported(supported,type)) fail(fn.span,"output contract requires a complete scalar or record without embedded pointer lifetimes");
                if (failure=="status") { checked_status(); p.failure=Primitive::FailureKind::NonZero; }
                else if (failure!="none") fail(fn.span,"output contract requires an optional integral success or failure condition");
            } else if (failure!="none") fail(fn.span,"scalar contract does not describe status-dependent state");
            for (usize index=0;index<fn.parameters.size();++index) {
                const auto t=fn.parameters[index].type;
                if (output && index==p.address_parameter) continue;
                if (t.pointer_depth || t.reference_access || !scalar(t))
                    fail(fn.span,"synchronous scalar and output calls permit only scalar input values");
            }
        } else if (operation == "acquire") {
            p.kind = Primitive::Kind::Acquire;
            p.extent_parameter = parameter("state.extent");
            if (!fn.return_type.pointer_depth) fail(fn.span, "acquire primitive must return a pointer");
            if (failure == "null") p.failure = Primitive::FailureKind::Null;
            else if (failure == "minus_one") p.failure = Primitive::FailureKind::MinusOne;
            else if (failure == "none") p.failure = Primitive::FailureKind::None;
            else fail(fn.span, "acquire failure must be null, minus_one or none");
            const auto boolean = [&](const char* name, bool required, bool fallback) {
                auto at=attrs.find(name);
                if (at==attrs.end()) {
                    if (required) fail(fn.span,std::string("missing primitive attribute ")+name);
                    return fallback;
                }
                if (!at->second || at->second->kind!=AttributeValue::Kind::Boolean)
                    fail(fn.span,std::string("primitive attribute must be Boolean: ")+name);
                const bool value=at->second->content=="1" || at->second->content=="true";
                attrs.erase(at); return value;
            };
            p.writable=boolean("state.writable",true,false);
            p.readable=boolean("state.readable",false,true);
            p.nonnull=boolean("state.nonnull",false,p.failure==Primitive::FailureKind::Null);
            p.alignment_by_extent=boolean("state.alignment_by_extent",false,false);
            p.extent_multiple_of_alignment=boolean("state.extent_multiple_of_alignment",false,false);
            p.nonzero_extent=boolean("state.nonzero_extent",false,false);
            if (auto at=attrs.find("state.alignment");at!=attrs.end()) {
                if (structured && at->second && at->second->kind==AttributeValue::Kind::String) {
                    p.alignment_parameter=parameter("state.alignment");
                    const auto type=fn.parameters[*p.alignment_parameter].type;
                    const auto kind=builtin(type);
                    if (type.pointer_depth || type.reference_access || (kind!=K::kw_usize && kind!=K::kw_u32 && kind!=K::kw_u64) ||
                        *p.alignment_parameter==*p.extent_parameter)
                        fail(fn.span,"alignment role requires a distinct unsigned integer parameter");
                } else {
                    i64 alignment{};
                    if (!at->second || at->second->kind!=AttributeValue::Kind::Number)
                        fail(fn.span,"state.alignment must be a positive power of two or a named unsigned parameter");
                    const auto& text=at->second->content;
                    const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),alignment);
                    if (error!=std::errc{} || end!=text.data()+text.size() || alignment<=0 || (alignment & (alignment-1)))
                        fail(fn.span,"state.alignment must be a positive power of two");
                    p.alignment=alignment;attrs.erase(at);
                }
            }
            if (p.alignment_by_extent && (!p.alignment || p.alignment_parameter))
                fail(fn.span,"extent-dependent alignment needs a fixed maximum alignment contract");
            if (p.extent_multiple_of_alignment && (!p.alignment_parameter ||
                !same_object_type(fn.parameters[*p.alignment_parameter].type,fn.parameters[*p.extent_parameter].type)))
                fail(fn.span,"extent multiple requires named alignment and extent of the same unsigned type");
            if (auto at = attrs.find("state.zero_initialized"); at != attrs.end()) {
                if (!at->second || at->second->kind != AttributeValue::Kind::Boolean)
                    fail(fn.span, "state.zero_initialized must be Boolean");
                p.zero_initialized = at->second->content == "true" || at->second->content == "1";
                attrs.erase(at);
            }
        } else if (operation == "release") {
            p.kind = Primitive::Kind::Release;
            p.address_parameter = *parameter("state.address");
            p.extent_parameter = parameter("state.extent", false);
            if (auto at=attrs.find("state.null_allowed");at!=attrs.end()) {
                if (!at->second || at->second->kind!=AttributeValue::Kind::Boolean)
                    fail(fn.span,"state.null_allowed must be Boolean");
                p.null_allowed=at->second->content=="true" || at->second->content=="1";
                attrs.erase(at);
            }
            if (!fn.parameters[p.address_parameter].type.pointer_depth)
                fail(fn.span, "release address parameter must be a pointer");
            if (failure == "none") {
                if (builtin(fn.return_type) != K::kw_void) fail(fn.span, "infallible release must return void");
                p.failure = Primitive::FailureKind::None;
            } else if (failure == "status") {
                checked_status();p.failure = Primitive::FailureKind::NonZero;
            } else fail(fn.span, "release needs void or a declared numeric status condition");
            if (p.null_allowed && (p.failure!=Primitive::FailureKind::None || p.extent_parameter))
                fail(fn.span,"null no-op release requires an infallible base-address release");
        } else if (operation=="spawn" || operation=="join") {
            p.kind=operation=="spawn"?Primitive::Kind::Spawn:Primitive::Kind::Join;
            const bool spawn=p.kind==Primitive::Kind::Spawn;
            const auto handle=parameter("state.handle",!spawn);
            if (handle) p.address_parameter=*handle;
            if (spawn) {
                p.source_parameter=*parameter("state.entry");
                p.context_parameter=*parameter("state.context");
                const auto entry=fn.parameters[p.source_parameter].type;
                const auto context=fn.parameters[p.context_parameter].type;
                const auto* signature=program.find(entry.class_type);
                if (entry.pointer_depth!=1 || !signature || !signature->function_signature ||
                    signature->signature_types.size()!=2 || signature->signature_types[1]!=context ||
                    p.source_parameter==p.context_parameter || !context.pointer_depth)
                    fail(fn.span,"thread spawn requires a callback with a matching context parameter");
                p.thread_output_parameter=parameter("state.output",false);
                if (p.thread_output_parameter) {
                    const auto index=*p.thread_output_parameter;
                    auto output=fn.parameters[index].type;
                    const bool writable=output.pointer_depth==1 && !output.reference_access && output.mutable_pointee();
                    if (output.pointer_depth) output.remove_pointers();
                    if (!writable || !integer_width(builtin(output),program.target_layout.pointer_size) ||
                        !scalar(output) || index==p.source_parameter || index==p.context_parameter || (handle && index==*handle))
                        fail(fn.span,"optional thread output requires a distinct writable integral pointer parameter");
                }
                p.thread_pointer_handle=!handle;
                if (p.thread_pointer_handle) {
                    if (failure!="null" || !fn.return_type.pointer_depth)
                        fail(fn.span,"returned thread handle requires a pointer result with null failure");
                } else {
                    const auto output=fn.parameters[*handle].type;
                    auto value=output;if (value.pointer_depth) value.remove_pointers();
                    if (failure!="status" || output.pointer_depth!=1 || !output.mutable_pointee() ||
                        !scalar(value) || !numeric_type_range(value).low_known || *handle==p.source_parameter || *handle==p.context_parameter)
                        fail(fn.span,"output thread handle requires writable integral output and status condition");
                    checked_status();
                }
            } else {
                const auto type=fn.parameters[*handle].type;
                p.thread_pointer_handle=type.pointer_depth!=0;
                if (failure!="status" || (!p.thread_pointer_handle && (!scalar(type) || !numeric_type_range(type).low_known)))
                    fail(fn.span,"thread join requires a handle and status condition");
                checked_status();
            }
            p.failure=p.thread_pointer_handle && spawn?Primitive::FailureKind::Null:Primitive::FailureKind::NonZero;
        } else fail(fn.span, "unknown state primitive operation");
        if (p.extent_parameter) {
            auto type = fn.parameters[*p.extent_parameter].type;
            if (type.pointer_depth || (builtin(type) != K::kw_usize && builtin(type) != K::kw_u64 &&
                builtin(type) != K::kw_u32)) fail(fn.span, "extent parameter must be an unsigned byte length");
        }
        // Fixed-argument conditions let an annotated foreign primitive
        // express a restricted safe subset (e.g. mmap without MAP_FIXED).
        for (auto at=attrs.begin();at!=attrs.end();) {
            constexpr std::string_view prefix="state.argument.";
            if (!at->first.starts_with(prefix)) fail(fn.span,"unknown primitive contract attribute "+at->first);
            auto text=std::string_view(at->first).substr(prefix.size());
            usize index{};
            const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),index);
            if (error!=std::errc{} || end!=text.data()+text.size() || index>=fn.parameters.size() || !at->second)
                fail(fn.span,"invalid fixed primitive argument contract");
            Primitive::ArgumentCondition condition{.index=index};
            if (at->second->kind==AttributeValue::Kind::Null && fn.parameters[index].type.pointer_depth)
                condition.null=true;
            else if ((at->second->kind==AttributeValue::Kind::Number || at->second->kind==AttributeValue::Kind::Enumeration ||
                      at->second->kind==AttributeValue::Kind::Boolean) && !fn.parameters[index].type.pointer_depth) {
                const auto& value=at->second->content;
                const auto [last,ec]=std::from_chars(value.data(),value.data()+value.size(),condition.number);
                if (ec!=std::errc{} || last!=value.data()+value.size()) fail(fn.span,"fixed primitive argument must be a representable integer");
            } else fail(fn.span,"fixed primitive argument type does not match its contract");
            p.conditions.push_back(condition);
            at=attrs.erase(at);
        }
        if (p.kind==Primitive::Kind::Spawn || p.kind==Primitive::Kind::Join) {
            const bool spawn=p.kind==Primitive::Kind::Spawn;
            for (usize index=0;index<fn.parameters.size();++index) {
                if ((!(spawn && p.thread_pointer_handle) && index==p.address_parameter) ||
                    (spawn && (index==p.source_parameter || index==p.context_parameter ||
                        (p.thread_output_parameter && index==*p.thread_output_parameter)))) {
                    if (std::any_of(p.conditions.begin(),p.conditions.end(),[&](const auto& c){return c.index==index;}))
                        fail(fn.span,"modeled thread parameter cannot also have a fixed argument contract");
                    continue;
                }
                if (std::none_of(p.conditions.begin(),p.conditions.end(),[&](const auto& c){return c.index==index;}))
                    fail(fn.span,"unmodeled native thread arguments must be fixed by contract");
            }
        }
        primitives.emplace(fn.id.index(), std::move(p));
    }
}

void Engine::release(State& state, const Primitive& primitive, const std::vector<Value>& args, SourceSpan span) {
    const auto& pointer = args.at(primitive.address_parameter);
    if (primitive.null_allowed && (pointer.address.kind==AddressKind::Null ||
        (pointer.address.kind==AddressKind::Region && pointer.address.offset.exact() && pointer.address.offset.low==0 &&
            !pointer.address.offset_symbol && state.regions.at(pointer.address.region).nullness==Nullness::Null))) return;
    if (pointer.address.kind != AddressKind::Region || pointer.address.sum_member || pointer.address.offset_symbol || !pointer.address.offset.exact() ||
        pointer.address.offset.low != 0)
        fail(span, "release requires the base address of an owned " + primitive.family + " resource");
    auto& region = state.regions.at(pointer.address.region);
    if (region.native_module_lease) fail(span,"module leases require their own checked native loader release");
    if (state.inferred_array_subobject(pointer.address.region))
        fail(span,"release requires the original allocation, not an inferred typed array element");
    if (region.nullness == Nullness::Null || region.alive == Liveness::Dead)
        fail(span, "release requires a live resource, not a null or dangling address");
    if (region.kind == RegionKind::Parameter && state.infer_requirements && region.parameter) {
        if (!region.family.empty() && region.family != primitive.family)
            fail(span, "incompatible resource release contract for parameter");
        region.family = primitive.family;
        state.require(describe_region(state,pointer.address.region) + " requires ownership of live " + primitive.family,span);
        if (primitive.extent_parameter) state.require(describe_region(state,pointer.address.region) +
            " requires exact release extent supplied by argument " + std::to_string(*primitive.extent_parameter + 1),span);
        for (const auto id : region.possible_releases)
            if (!state.disjoint.contains(pair(id,pointer.address.region))) {
                state.require("distinct allocation identities: " + describe_region(state,id) + " and " +
                    describe_region(state,pointer.address.region),span);
                state.disjoint.insert(pair(id,pointer.address.region));
            }
    } else {
        if (region.kind != RegionKind::Resource || region.alive != Liveness::Live || region.family != primitive.family)
            fail(span, "release requires " + primitive.family + " provenance; got " + describe(state,pointer));
        if (primitive.extent_parameter) {
            const auto& length = args.at(*primitive.extent_parameter);
            const auto extent = state.extent(region);
            auto actual = state.interval(length);
            if (!(region.extent_symbol && region.extent_symbol == length.symbol) &&
                !(extent.exact() && actual.exact() && actual.low == extent.low))
                fail(span, "release length does not prove the entire original mapped region");
        }
    }
    if (region.typed_prefix) {
        if (affine_equal(state,region.typed_prefix->count,{})) region.typed_prefix.reset();
    }
    if (region.declared_bytes || region.has_objects())
        fail(span,"destroy all placement-constructed objects and discard byte lifetimes before releasing storage");
    invalidate(state,pointer.address.region,span);
}

std::vector<Outcome> Engine::primitive_call(const Function& fn, State state, const std::vector<Value>& args,
    Id caller_frame, SourceSpan span) {
    for (const auto& arg:args) check_scalar_lifetime(state,arg,span);
    const auto at = primitives.find(fn.id.index());
    // Only compiler-recognized native integral operations qualify as
    // atomic. An identically named foreign function remains opaque.
    using Atomic = core::Intrinsic;
    const auto intrinsic=fn.function_abi==core::intrinsic_binding?core::find_intrinsic(identifiers.find(fn.name)):core::Intrinsic::None;
    const bool atomic_intrinsic=intrinsic>=Atomic::AtomicLoad && intrinsic<=Atomic::AtomicFetchXor;
    if (core::checked_proof_intrinsic(intrinsic)) {
        checked_mutex_operation(fn,state,args,span);
        return single_outcome({std::move(state),{}});
    }
    if (atomic_intrinsic || intrinsic==Atomic::AtomicFence) {
        const auto valid_order=[&](i64 order) {
            if (order<0 || order>4) return false;
            if (intrinsic==Atomic::AtomicLoad) return order==0 || order==1 || order==4;
            if (intrinsic==Atomic::AtomicStore) return order==0 || order==2 || order==4;
            if (intrinsic==Atomic::AtomicFence) return order!=0;
            return true;
        };
        const bool compare_exchange=intrinsic==Atomic::AtomicCompareExchange;
        const auto success=state.interval(args.at(compare_exchange?3:args.size()-1));
        if (!success.bounded() || success.low<0 || success.high>4)
            fail(span,"atomic operation requires a proved valid memory order");
        for (i64 order=success.low;order<=success.high;++order)
            if (!valid_order(order)) fail(span,"atomic operation requires a proved valid memory order");
        if (compare_exchange) {
            const auto failure=state.interval(args.at(4));
            if (!failure.bounded() || failure.low<0 || failure.high>4)
                fail(span,"compare-exchange requires valid success and failure memory orders");
            for (i64 a=success.low;a<=success.high;++a)
                for (i64 b=failure.low;b<=failure.high;++b)
                    if (!(b==0 || (b==1 && (a==1 || a==3 || a==4)) || (b==4 && a==4)))
                        fail(span,"compare-exchange requires valid success and failure memory orders");
        }
    }
    if (state.child_first_id && !atomic_intrinsic && (at==primitives.end() || at->second.kind!=Primitive::Kind::Release ||
        args.at(at->second.address_parameter).address.kind!=AddressKind::Region ||
        !state.child_graph_roots.contains(args.at(at->second.address_parameter).address.region) ||
        std::any_of(args.begin(),args.end(),[&](const Value& arg) {
            return &arg!=&args.at(at->second.address_parameter) && arg.type.pointer_depth;
        })))
        fail(span,"foreign effects are outside the initial child thread proof slice");
    if (!state.child_first_id && state.has_children() && !atomic_intrinsic &&
        (at==primitives.end() || (at->second.kind!=Primitive::Kind::Join &&
          at->second.kind!=Primitive::Kind::Spawn && at->second.kind!=Primitive::Kind::Terminate)))
        fail(span,"foreign effects while a child thread is active need an interference contract");
    if (fn.function_abi==core::intrinsic_binding &&
        core::find_intrinsic(identifiers.find(fn.name))==core::Intrinsic::AtomicFence) {
        // The native intrinsic itself traps for unsupported orderings. No
        // memory state or cross-thread permission is published by a fence.
        state.effects.push_back("atomic fence without inter-thread proof");
        return single_outcome({std::move(state),{}});
    }
    if (fn.function_abi==core::intrinsic_binding) {
        using Atomic = core::Intrinsic;
        const auto operation=core::find_intrinsic(identifiers.find(fn.name));
        if (operation>=Atomic::AtomicLoad && operation<=Atomic::AtomicFetchXor) {
            // These are actual compiler-generated integral operations, not
            // native effects inferred from a similarly named user function.
            // For a shared exact scalar context, every access records its
            // mode. No acquire/release, fence or lock proof is inferred.
            auto type=fn.parameters.at(0).type;
            type.remove_pointers();type.reference_access=0;
            const auto pointer=resolve_designation(state,args.at(0),type);
            const auto width=native_alignment(type);
            const auto guard=pointer.address.kind==AddressKind::Region &&
                state.mutexes.contains(pointer.address.region)?pointer.address.region:0;
            if (guard) {
                if (pointer.address.sum_member || pointer.address.offset_symbol || !pointer.address.offset.exact() ||
                    pointer.address.offset.low!=0 || builtin(type)!=K::kw_u32)
                    fail(span,"registered mutex operation requires its exact u32 guard identity");
                if (operation==Atomic::AtomicExchange) {
                    const auto desired=state.interval(args.at(1)),order=state.interval(args.back());
                    if (!desired.exact() || desired.low!=1 || !order.exact() ||
                        (order.low!=1 && order.low!=3 && order.low!=4) || state.held_mutexes.contains(guard))
                        fail(span,"mutex acquisition requires exchange of one with acquire ordering and no held permission");
                    for (auto at=state.pending_mutex_acquires.begin();at!=state.pending_mutex_acquires.end();) {
                        if (at->second!=guard) {++at;continue;}
                        auto prior=state.interval(state.symbols.at(at->first));
                        if (!prior.low_known || prior.low<=0)
                            fail(span,"a previous possible successful mutex acquisition remains unclaimed");
                        at=state.pending_mutex_acquires.erase(at);
                    }
                } else if (operation==Atomic::AtomicStore) {
                    const auto desired=state.interval(args.at(1)),order=state.interval(args.back());
                    if (!desired.exact() || desired.low!=0 || !order.exact() ||
                        (order.low!=2 && order.low!=4) || !state.held_mutexes.contains(guard))
                        fail(span,"mutex unlock requires this thread's held permission and a release store of zero");
                } else if (operation!=Atomic::AtomicLoad)
                    fail(span,"registered mutex word only supports its checked exchange/acquire, load and release/store protocol");
            }
            access(state,pointer,type,operation!=Atomic::AtomicLoad,span,AccessMode::Atomic);
            if (retry_trace && operation==Atomic::AtomicLoad) {
                const auto& address=pointer.address;
                retry_trace->loads.push_back(address.kind==AddressKind::Region && !address.sum_member &&
                    !address.offset_symbol && address.offset.exact() && address.offset.low==0 ? address.region : 0);
            }
            const auto& region=state.regions.at(pointer.address.region);
            const bool shared_child=state.child_first_id && pointer.address.region==state.child_context;
            const auto* shared_parent=state.child_first_id?nullptr:state.shared_context(pointer.address.region);
            if ((shared_child || shared_parent) &&
                (region.kind!=RegionKind::Stack || region.backing || region.parent || region.declared_bytes ||
                 pointer.address.sum_member || pointer.address.offset_symbol || !pointer.address.offset.exact() ||
                 pointer.address.offset.low!=0 || !same_object_type(region.object_type,type)))
                fail(span,"shared atomic access requires an exact complete integral stack object");
            if (!width || pointer.address.offset_symbol || !pointer.address.offset.exact())
                fail(span,"atomic access requires a proved aligned object address");
            if (const auto alignment=proved_alignment(state,region);
                alignment && *alignment>=*width && pointer.address.offset.low%*width==0) {
                // Concrete native storage has the required alignment.
            } else if (region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements &&
                pointer.address.offset.low==0 && !region.declared_bytes) {
                // This is an incoming obligation, rechecked when the
                // contextual reference-taking function is invoked.
                state.require(describe_region(state,pointer.address.region)+" requires atomic alignment "+std::to_string(*width),span);
            } else fail(span,"atomic access requires a proved aligned object address");

            // Validity of memory orders was proved above; no runtime
            // trap is relied on. We do not infer synchronization here.
            // An unknown observation
            // represents arbitrary interleavings. A later successful join
            // ends the interference but does not restore stale values.
            if (operation==Atomic::AtomicStore) {
                if (guard) {
                    for (auto object:state.mutexes.at(guard).protected_regions) {
                        auto& protected_region=state.regions.at(object);
                        if (protected_region.alive!=Liveness::Live || !protected_region.cells.contains(0) ||
                            protected_region.cells.size()!=1 ||
                            !same_object_type(protected_region.object_type,protected_region.cells.at(0).type))
                            fail(span,"mutex unlock must preserve the protected live initialized scalar invariant");
                    }
                }
                store(state,pointer,args.at(1),type,span,AccessMode::Atomic);
                if (guard) {
                    state.held_mutexes.erase(guard);
                    if (state.shared_mutex_region(guard))
                        for (auto object:state.mutexes.at(guard).protected_regions) widen_mutex_region(state,object,span);
                    state.effects.push_back("release exclusive protected-region permission through actual atomic release");
                }
                return single_outcome({std::move(state),{}});
            }
            auto observed=load(state,pointer,type,span,AccessMode::Atomic);
            if (guard && (operation==Atomic::AtomicExchange || state.shared_mutex_region(guard))) {
                // A fresh symbol proves this exact RMW observation, not an
                // earlier equal-valued load. Shared guard states are 0 or 1
                // by the checked protocol, independently of interleaving.
                const auto range=state.shared_mutex_region(guard)?Interval{0,1}:state.interval(observed);
                observed={};observed.type=type;observed.range=range;
                observed=state.remember(std::move(observed));
            } else if (shared_child || (shared_parent && shared_parent->atomic_writes)) {
                // In the child the parent may write at any point, including
                // between two atomic reads. In the parent, only a potential
                // child write introduces this uncertainty.
                observed={};observed.type=type;observed.range=numeric_type_range(type);
                observed=state.remember(std::move(observed));
            }
            if (operation==Atomic::AtomicLoad)
                return single_outcome({std::move(state),observed});
            if (operation==Atomic::AtomicExchange) {
                store(state,pointer,args.at(1),type,span,AccessMode::Atomic);
                if (guard) state.pending_mutex_acquires.emplace(observed.symbol,guard);
                return single_outcome({std::move(state),observed});
            }
            if (operation==Atomic::AtomicCompareExchange) {
                // A strong compare-exchange returns the old value whether
                // or not it writes. Unknown equality has two outcomes, not
                // an unconditional write or a fabricated successful result.
                const auto equal=compare(state,K::punc_equalequal,observed,args.at(1));
                std::vector<Outcome> outcomes;
                if (!equal || *equal) {
                    auto success=state;
                    store(success,pointer,args.at(2),type,span,AccessMode::Atomic);
                    outcomes.push_back({std::move(success),args.at(1)});
                }
                if (!equal || !*equal) outcomes.push_back({std::move(state),observed});
                return outcomes;
            }
            // LLVM atomic integer RMW arithmetic wraps at its actual bit
            // width even for signed integers, unlike checked source-level
            // arithmetic. Preserve exact bit results; otherwise forget the
            // value while retaining the established object's lifetime.
            Value next;next.type=type;next.range=numeric_type_range(type);
            const auto kind=builtin(type);
            const auto pointer_size=program.target_layout.pointer_size;
            const auto old=exact_integer(observed,state.interval(observed),kind,pointer_size);
            const auto operand=exact_integer(args.at(1),state.interval(args.at(1)),kind,pointer_size);
            if (old && operand) {
                auto bits=*old;
                switch (operation) {
                case Atomic::AtomicFetchAdd:bits+=*operand;break;
                case Atomic::AtomicFetchSub:bits-=*operand;break;
                case Atomic::AtomicFetchAnd:bits&=*operand;break;
                case Atomic::AtomicFetchOr:bits|=*operand;break;
                case Atomic::AtomicFetchXor:bits^=*operand;break;
                default:fail(span,"unsupported atomic integer operation");
                }
                set_exact_integer(next,bits,signed_integer_kind(kind));
            }
            next=state.remember(std::move(next));
            store(state,pointer,next,type,span,AccessMode::Atomic);
            return single_outcome({std::move(state),observed});
        }
    }
    if (at == primitives.end())
        fail(span,"foreign call has no trusted state-transition contract: "+std::string(identifiers.find(fn.name)));
    guard_native_stack(span);
    return apply_primitive(fn,at->second,std::move(state),args,caller_frame,span);
}

Interval Engine::read_string(State& state, const Value& text, SourceSpan span) {
    check_scalar_lifetime(state,text,span);
    const auto& address=text.address;
    if (address.kind!=AddressKind::Region || address.sum_member)
        fail(span,"string read requires proved readable null-terminated character storage");
    auto& region=state.regions.at(address.region);
    if (region.all_ones_address.value_or(false)) fail(span,"string read uses an all-ones native address sentinel");
    if (address.offset_symbol) {
        if (region.terminated_string && region.alive==Liveness::Live && region.nullness==Nullness::NonNull) {
            bool zero=equal_symbols(state,address.offset_symbol,region.terminated_string->length);
            for (const auto& [start,suffix]:region.terminated_string->suffixes) zero|=equal_symbols(state,address.offset_symbol,suffix.terminator);
            if (zero) {thread_access(state,address.region,false,span);return Interval::constant(0);}
        }
        fail(span,"string read requires a bounded suffix offset or a proved zero position");
    }
    if (!address.offset.exact() || address.offset.low<0)
        fail(span,"string read requires proved readable null-terminated character storage");
    if (region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements && !region.typed_prefix &&
        !region.retired_typed_prefix && !region.has_objects() && !region.initialization_forgotten && address.offset.low==0 &&
        region.alive!=Liveness::Dead && region.nullness!=Nullness::Null && !region.discarded_range) {
        for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
            state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,address.region),span);
            state.disjoint.insert(pair(address.region,killed));
        }
        state.require(describe_region(state,address.region)+" requires readable initialized null-terminated character storage",span);
        region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
        return {};
    }
    if (region.terminated_string) {
        if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.discarded_range || !region.readable)
            fail(span,"string read requires a live borrowed string representation");
        thread_access(state,address.region,false,span);
        const auto n=state.interval(state.symbols.at(region.terminated_string->length));
        if (!n.low_known || address.offset.low>n.low)
            fail(span,"string read offset may exceed the guaranteed terminator");
        return {region.terminated_string->first?n.low-address.offset.low:0,
            n.high_known?n.high-address.offset.low:std::numeric_limits<i64>::max(),true,n.high_known};
    }
    const auto extent=state.extent(region);
    if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.discarded_range || !region.readable ||
        !extent.low_known || address.offset.low>=extent.low)
        fail(span,"string read requires live readable storage containing a terminator");
    Interval length;
    if (region.kind==RegionKind::Literal && region.literal_first_nul) {
        if (address.offset.low<=*region.literal_first_nul) length=Interval::constant(*region.literal_first_nul-address.offset.low);
        else length={0,extent.low-1-address.offset.low};
    } else {
        auto byte=text.type;byte.remove_pointers();
        auto object=region.object_type;const auto* cls=program.find(object.class_type);
        if (!object.pointer_depth && cls && cls->array_element.class_type) object=cls->array_element;
        if (builtin(object)==K::kw_u08 || region.declared_bytes)
            for (const auto& candidate:program.classes) if (candidate.builtin_type==K::kw_u08) {byte.class_type=candidate.id;break;}
        std::optional<i64> earliest;
        const auto available=extent.low-address.offset.low;
        for (i64 index=0;index<std::min<i64>(available,4096);++index) {
            budget(span);
            auto pointer=text;pointer.address.offset=Interval::constant(address.offset.low+index);
            auto character=state.interval(load(state,pointer,byte,span));
            if (!earliest && (!character.low_known || character.low<=0) && (!character.high_known || character.high>=0)) earliest=index;
            if (character.exact() && character.low==0) {length={earliest.value_or(index),index};break;}
        }
        if (!length.bounded()) fail(span,"string read has no proved null terminator within the initialized region");
    }
    state.effects.push_back("read initialized null-terminated character representation");
    return length;
}


// Only IDs assigned by the validated native test-runner generator reach
// this projection. An ordinary foreign state annotation cannot mint one.
// Runtime prints with %s for message/file/function; reuse precisely the
// bounded initialized-character scan used by the foreign read-string
// primitive before modeling its private diagnostic flag write.
std::vector<Outcome> Engine::report_test_diagnostic(const Function& fn, State state, const std::vector<Value>& args, SourceSpan span) {
    if (!test_entry || !test_diagnostics.slot ||
        std::find(call_stack.begin(),call_stack.end(),test_entry)==call_stack.end() ||
        state.child_first_id || state.has_children())
        fail(span,"test diagnostic requires an active verified test execution context");
    const auto slot=*test_diagnostics.slot;
    const auto found=state.global_slots.find(slot);
    if (slot>=program.globals.size() || found==state.global_slots.end() || args.size()!=5)
        fail(span,"test diagnostic requires its compiler-owned runtime state");
    const auto type=program.globals[slot];
    Value pointer;pointer.type=type;++pointer.type.pointer_depth;
    pointer.address={AddressKind::Region,found->second,{0,0}};
    const auto status=state.interval(load(state,pointer,type,span));
    if (!status.exact() || (status.low!=1 && status.low!=2))
        fail(span,"test diagnostic called outside an active test or harness lifecycle step");
    for (usize index : {0u,1u,4u}) {
        const auto length=read_string(state,args.at(index),span);
        if (!length.bounded())
            fail(span,"test diagnostic cannot infer string storage requirements outside the closed execution context");
    }
    Value failed;failed.type=type;failed.range=Interval::constant(2);
    failed=state.remember(std::move(failed));
    store(state,pointer,failed,type,span);
    state.effects.push_back("compiler-owned test diagnostic report (user storage unchanged)");
    Value result;result.type=fn.return_type;
    return single_outcome({std::move(state),std::move(result)});
}

void Engine::widen_mutex_region(State& state,Id id,SourceSpan span) {
    auto& region=state.regions.at(id);
    const auto cell=region.cells.find(0);
    if (region.alive!=Liveness::Live || cell==region.cells.end() || region.cells.size()!=1 ||
        !same_object_type(region.object_type,cell->second.type))
        fail(span,"protected scalar invariant requires its complete live initialized object");
    Value unknown;unknown.type=cell->second.type;unknown.range=numeric_type_range(unknown.type);
    cell->second.value=state.remember(std::move(unknown));
}

void Engine::validate_mutex_exit(const State& state,SourceSpan span) {
    if (!state.held_mutexes.empty())
        fail(span,"thread exits with an outstanding exclusive mutex permission");
    for (const auto& [symbol,guard]:state.pending_mutex_acquires) {
        const auto value=state.symbols.at(symbol);
        const auto range=state.interval(value);
        Value zero;zero.type=value.type;zero.range=Interval::constant(0);
        if ((!range.low_known || range.low<=0) && !compare(state,K::punc_exclamationequal,value,zero).value_or(false))
            fail(span,"thread exits with an unclaimed possible successful mutex acquisition (observed "+describe(state,value)+")");
    }
}

void Engine::checked_mutex_operation(const Function& helper,State& state,const std::vector<Value>& args,SourceSpan span) {
    const auto operation=core::find_intrinsic(identifiers.find(helper.name));
    const auto exact_region=[&](const Value& pointer)->Id {
        const auto& address=pointer.address;
        if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
            !address.offset.exact() || address.offset.low!=0)
            fail(span,"mutex association or permission requires an exact complete storage identity");
        const auto& region=state.regions.at(address.region);
        const auto type=region.object_type;
        const bool stack=region.kind==RegionKind::Stack && region.owner_frame && region.storage_frame;
        bool global=false;
        if (region.kind==RegionKind::Global && executable_target && !static_contracts && program.library_name.empty() &&
            state.running_program && !state.independent_library_globals) {
            for (const auto& [slot,id]:state.global_slots) if (id==address.region &&
                slot<program.named_storage.size() && !program.thread_local_slots.contains(slot)) {
                const auto& named=program.named_storage[slot];
                if (named.external || !named.native_symbol.empty() || !named.import_library.empty()) continue;
                // The startup IR, not spelling or a cast qualifier,
                // identifies an actually declared immutable global.
                const bool immutable=std::any_of(program.startup_functions.begin(),program.startup_functions.end(),[&](auto function) {
                    const auto* startup=program.find(function);
                    return startup && std::any_of(startup->blocks.begin(),startup->blocks.end(),[&](const auto& block) {
                        return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& ins) {
                            return ins.kind==I::Kind::GlobalAddress && ins.boolean && ins.field_index==slot && ins.operation==K::kw_const;
                        });
                    });
                });
                if (!immutable) global=true;
            }
        }
        if ((!stack && !global) || region.alive!=Liveness::Live || region.parent || region.backing ||
            region.storage_ended || region.placement_object || region.read_only || region.native_exposed || type.pointer_depth || type.reference_access ||
            !scalar(type) || !integer_width(builtin(type),program.target_layout.pointer_size) || region.declared_bytes)
            fail(span,"initial mutex proof requires a complete live integral stack or closed-program global object");
        return address.region;
    };
    const auto guard=exact_region(args.at(0));
    if (builtin(state.regions.at(guard).object_type)!=K::kw_u32)
        fail(span,"checked mutex protocol requires a u32 lock word");
    if (operation==core::Intrinsic::AssociateMutex) {
        if (state.child_first_id || state.has_children() || state.held_mutexes.contains(guard))
            fail(span,"mutex association requires an exclusive pre-sharing context");
        const auto protected_id=exact_region(args.at(1));
        if (state.regions.at(guard).kind!=state.regions.at(protected_id).kind)
            fail(span,"initial mutex association requires a common stack or closed-program global lifetime domain");
        const auto extent=state.interval(args.at(2));
        if (!extent.exact() || size(state.regions.at(protected_id).object_type)!=extent.low)
            fail(span,"mutex association requires the full exact protected scalar extent");
        if (guard==protected_id || state.protected_by.contains(guard) || state.protected_by.contains(protected_id) ||
            state.mutexes.contains(protected_id))
            fail(span,"overlapping or duplicate exclusive mutex association is not permitted");
        // A registered word must start unlocked, and every protected
        // scalar has an inductive live, initialized full-value invariant.
        if (!state.mutexes.contains(guard)) {
            const auto type=state.regions.at(guard).object_type;
            auto pointer=args.at(0);
            const auto word=state.interval(load(state,pointer,type,span));
            if (!word.exact() || word.low!=0) fail(span,"mutex association requires an initialized unlocked word equal to zero");
        }
        auto pointer=args.at(1);const auto type=state.regions.at(protected_id).object_type;
        pointer.type=type;++pointer.type.pointer_depth;
        (void)load(state,pointer,type,span);
        const auto aliases=[&](auto&& self,const Value& value)->bool {
            if (value.address.kind==AddressKind::Region &&
                (value.address.region==guard || value.address.region==protected_id)) return true;
            if (value.payload && self(self,*value.payload)) return true;
            if (value.record_elements) for (const auto& [slot,member]:*value.record_elements) if (self(self,member)) return true;
            if (value.array_elements) for (const auto& [offset,element]:*value.array_elements) if (self(self,element)) return true;
            return false;
        };
        for (const auto& [id,region]:state.regions) {
            if (region.alive!=Liveness::Live || (region.owner_frame && region.kind!=RegionKind::Global &&
                region.kind!=RegionKind::External && region.kind!=RegionKind::Parameter)) continue;
            for (const auto& [offset,cell]:region.cells) if (aliases(aliases,cell.value))
                fail(span,"mutex association has an externally reachable alias");
            for (const auto& [offset,cell]:region.symbolic_cells) if (aliases(aliases,cell.value))
                fail(span,"mutex association has an externally reachable alias");
        }
        for (const auto& [key,fact]:state.abstract_fields) if (aliases(aliases,fact.value))
            fail(span,"mutex association has an externally reachable abstract alias");
        state.mutexes[guard].protected_regions.insert(protected_id);
        state.protected_by.emplace(protected_id,guard);
        state.effects.push_back("associate exact allocation identity with one mutex");
        return;
    }
    const auto& observed=args.at(1);
    const auto witness=state.pending_mutex_acquires.find(observed.symbol);
    const auto value=state.interval(observed);
    if (!state.mutexes.contains(guard) || witness==state.pending_mutex_acquires.end() || witness->second!=guard ||
        !value.exact() || value.low!=0 || state.held_mutexes.contains(guard))
        fail(span,"exclusive mutex permission requires this guard's actual successful atomic acquisition");
    if (state.child_first_id && !state.child_shared_mutex_regions.contains(guard))
        fail(span,"child cannot acquire permission for an unshared mutex identity");
    // All acquisition edges are actual held-lock identities, including
    // earlier verified sibling effects. Reject an order cycle, not a
    // hypothetical lockset guess.
    for (auto held:state.held_mutexes) {
        std::vector<Id> pending{guard};std::set<Id> visited;
        for (usize index=0;index<pending.size();++index) {
            const auto id=pending[index];if (!visited.insert(id).second) continue;
            if (id==held) fail(span,"mutex acquisition forms a cyclic lock order");
            for (const auto& [from,to]:state.lock_order) if (from==id) pending.push_back(to);
        }
        state.lock_order.emplace(held,guard);
    }
    state.pending_mutex_acquires.erase(witness);
    state.held_mutexes.insert(guard);
    if (state.shared_mutex_region(guard))
        for (auto object:state.mutexes.at(guard).protected_regions) widen_mutex_region(state,object,span);
    state.effects.push_back("acquire exclusive protected-region permission through actual atomic success");
}

void Engine::abstract_address_sync(const Function& helper,State& state,Frame& frame,
    const std::vector<Value>& args,SourceSpan span) {
    const bool wait=core::find_intrinsic(identifiers.find(helper.name))==core::Intrinsic::AbstractWaitAddress;
    if (frame.abstract_observation || args.size()!=(wait?3:1))
        fail(span,"native address synchronization requires original inputs before observation");
    for (const auto& value:args)
        if (std::none_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original) {
            return value.type==original.type && compare(state,K::punc_equalequal,value,original).value_or(false);
        })) fail(span,"native address synchronization must designate original native arguments");
    const auto exact_scalar=[&](Value pointer,AccessMode mode,bool read)->i64 {
        const auto& address=pointer.address;
        if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
            !address.offset.exact() || address.offset.low!=0)
            fail(span,"native address synchronization requires an exact live integral object");
        const auto& region=state.regions.at(address.region);
        const auto type=region.object_type;
        const auto width=size(type);
        const auto alignment=proved_alignment(state,region);
        if (!type.class_type || type.pointer_depth || type.reference_access || !scalar(type) ||
            !integer_width(builtin(type),program.target_layout.pointer_size) ||
            !width || (*width!=1 && *width!=2 && *width!=4 && *width!=8) || !alignment || *alignment<*width)
            fail(span,"native address synchronization requires an aligned integral object of 1, 2, 4 or 8 bytes");
        pointer.type=type;++pointer.type.pointer_depth;
        access(state,pointer,type,false,span,mode);
        if (read) (void)load(state,pointer,type,span,mode);
        return *width;
    };
    if (wait) {
        const auto count=state.interval(args[2]);
        if (!count.exact() || (count.low!=1 && count.low!=2 && count.low!=4 && count.low!=8))
            fail(span,"native wait address size must be proved 1, 2, 4 or 8 bytes");
        const auto target=exact_scalar(args[0],AccessMode::Atomic,true);
        const auto expected=exact_scalar(args[1],AccessMode::Ordinary,true);
        if (target!=count.low || expected!=count.low)
            fail(span,"native wait requires two initialized objects of its actual requested width");
        // The native API may wake spuriously. No new value, ordering,
        // lock ownership or actual change fact is established.
        state.effects.push_back("observe native synchronized wait on an exact live scalar address");
    } else {
        // Notification uses the address as a key and does not read bytes.
        (void)exact_scalar(args[0],AccessMode::Binding,false);
        state.effects.push_back("notify exact live native address without publishing a value");
    }
}

std::vector<Outcome> Engine::abstract_thread_call(const Function& helper,State state,Frame& frame,
    const std::vector<Value>& args,SourceSpan span) {
    if (!frame.abstract_observation || frame.abstract_thread_transition || state.child_first_id)
        fail(span,"thread transition requires one actual observed native call in a parent context");
    const auto operation=core::find_intrinsic(identifiers.find(helper.name));
    const auto& observed=*frame.abstract_observation;
    const auto original=[&](const Value& value) {
        return std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& input) {
            return input.type==value.type && compare(state,K::punc_equalequal,input,value).value_or(false);
        });
    };
    static constexpr std::string_view opaque_handle_family="native_handle";
    if (operation==core::Intrinsic::AbstractAcquireHandle) {
        if (args.size()!=1 || observed.type.pointer_depth!=1 || args[0].type!=observed.type ||
            args[0].address.kind!=AddressKind::Region || args[0].address.region!=observed.address.region ||
            args[0].address.sum_member || args[0].address.offset_symbol ||
            !args[0].address.offset.exact() || args[0].address.offset.low!=0)
            fail(span,"opaque handle acquisition requires the actual observed native result");
        auto& region=state.regions.at(observed.address.region);
        if (region.kind!=RegionKind::External || region.owner_frame!=frame.id ||
            region.alive!=Liveness::Unknown || region.all_ones_address.value_or(false) ||
            (region.nullness!=Nullness::NonNull && region.all_ones_address!=false))
            fail(span,"opaque handle acquisition requires a fresh native success identity");
        // The native contract explicitly establishes a new opaque handle.
        // This is an ownership/lifetime token, not an allocated byte buffer.
        region.kind=RegionKind::Resource;region.alive=Liveness::Live;
        region.nullness=Nullness::NonNull;region.family=opaque_handle_family;
        region.object_type=observed.type;region.read_only=true;region.readable=false;
        region.extent=Interval::constant(0);
        frame.abstract_thread_transition=true;
        state.effects.push_back("acquire actual observed opaque native handle identity");
        return single_outcome({std::move(state),{}});
    }
    Primitive effect;
    effect.family="abstract native thread";
    effect.address_parameter=0;
    Function signature;
    signature.name=helper.name;signature.return_type=observed.type;
    for (const auto& value:args) signature.parameters.push_back({.type=value.type});
    if (operation==core::Intrinsic::AbstractThreadSpawn) {
        if (args.size()!=3 && args.size()!=4)
            fail(span,"thread spawn requires handle, actual callback, context and optional native output");
        effect.kind=Primitive::Kind::Spawn;effect.source_parameter=1;effect.context_parameter=2;
        effect.thread_pointer_handle=observed.type.pointer_depth!=0;
        if (effect.thread_pointer_handle) effect.family=opaque_handle_family;
        if (!original(args[1]) || !original(args[2]) || (args.size()==4 && !original(args[3])))
            fail(span,"thread transition arguments must designate original native arguments");
        if (args.size()==4) effect.thread_output_parameter=3;
        if (effect.thread_pointer_handle) {
            if (args[0].type!=observed.type || args[0].address.kind!=AddressKind::Region ||
                args[0].address.region!=observed.address.region ||
                args[0].address.sum_member || args[0].address.offset_symbol ||
                !args[0].address.offset.exact() || args[0].address.offset.low!=0 ||
                state.regions.at(observed.address.region).nullness!=Nullness::NonNull)
                fail(span,"thread spawn requires the actual proved non-null native result");
        } else {
            if (!original(args[0]) || !state.interval(observed).exact())
                fail(span,"thread spawn requires checked native success and the original handle output");
            auto output=args[0].type;
            if (output.pointer_depth!=1 || !output.mutable_pointee() || output.reference_access)
                fail(span,"thread handle output requires writable scalar storage");
            output.remove_pointers();
            if (!scalar(output) || !integer_width(builtin(output),program.target_layout.pointer_size))
                fail(span,"thread handle output requires writable scalar storage");
        }
    } else {
        if (args.size()!=1 || !original(args[0]) || observed.type.pointer_depth ||
            (builtin(observed.type)!=K::kw_void && !state.interval(observed).exact() &&
             !(operation==core::Intrinsic::AbstractReleaseHandle && frame.abstract_thread_guarded)))
            fail(span,"thread join or close requires checked native success and the original native handle");
        if (operation==core::Intrinsic::AbstractThreadJoin || operation==core::Intrinsic::AbstractWaitHandle) {
            effect.kind=Primitive::Kind::Join;effect.thread_pointer_handle=args[0].type.pointer_depth!=0;
            if (effect.thread_pointer_handle) effect.family=opaque_handle_family;
            if (operation==core::Intrinsic::AbstractWaitHandle) {
                const auto& address=args[0].address;
                if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
                    !address.offset.exact() || address.offset.low!=0)
                    fail(span,"native wait requires an exact live opaque handle");
                const auto& region=state.regions.at(address.region);
                const bool owned=region.kind==RegionKind::Resource && region.family==opaque_handle_family;
                const bool borrowed=region.kind==RegionKind::External && region.family=="native_borrowed_handle";
                // Independent source-body analysis may infer the incoming
                // handle requirement in the pre-observation contract above.
                // Keep it a Parameter: actual callers must establish an
                // owned or borrowed live handle by replaying the native
                // contract. No concrete child or its permission is inferred.
                const bool inferred=state.infer_requirements && !state.has_children() &&
                    region.kind==RegionKind::Parameter && region.parameter &&
                    region.family==opaque_handle_family && args[0].symbol &&
                    frame.abstract_resource_requirements.contains(args[0].symbol) &&
                    !region.parent && !region.backing && !region.placement_object && !region.storage_ended &&
                    !region.parameter_typed_lifetime && !region.has_objects() && !region.declared_bytes &&
                    !region.initialization_forgotten && !region.foreign_consumed && !region.discarded_range && !region.quantified_read_origin &&
                    !region.all_ones_address.value_or(false) && region.possible_releases.empty();
                if ((!owned && !borrowed && !inferred) || region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
                    (region.object_type.class_type && region.object_type!=args[0].type))
                    fail(span,"native wait requires an exact live owned or observed borrowed opaque handle");
                if (std::none_of(state.children.begin(),state.children.end(),[&](const auto& child) {
                    return child->handle_region==address.region;
                })) {
                    // A process/event/other opaque handle's signaled state
                    // does not mint a local thread or protected capability.
                    frame.abstract_thread_transition=true;
                    state.effects.push_back("observe successful wait on an opaque native handle without local permission effect");
                    return single_outcome({std::move(state),{}});
                }
            }
        } else {
            effect.family=opaque_handle_family;
            if (args[0].address.kind!=AddressKind::Region ||
                std::any_of(state.children.begin(),state.children.end(),[&](const auto& child) {
                    return child->handle_region==args[0].address.region;
                }))
                fail(span,"cannot close a native thread handle while its child remains outstanding");
            const auto& region=state.regions.at(args[0].address.region);
            if (region.object_type.class_type && region.object_type!=args[0].type)
                fail(span,"opaque handle release requires its original handle type");
            effect.kind=Primitive::Kind::Release;
            release(state,effect,args,span);
            frame.abstract_thread_transition=true;
            return single_outcome({std::move(state),{}});
        }
    }
    frame.abstract_thread_transition=true;
    guard_native_stack(span);
    return apply_primitive(signature,effect,std::move(state),args,frame.id,span,&observed);
}

std::vector<Outcome> Engine::apply_primitive(const Function& fn,const Primitive& p,State state,const std::vector<Value>& args,
    Id caller_frame,SourceSpan span,const Value* observed) {
    guard_native_stack(span);
    for (const auto& arg:args) {
        check_scalar_lifetime(state,arg,span);
        if ((arg.address.kind==AddressKind::Sentinel || (arg.address.kind==AddressKind::Region &&
            state.regions.at(arg.address.region).all_ones_address.value_or(false))) &&
            (p.kind==Primitive::Kind::Copy || p.kind==Primitive::Kind::Fill || p.kind==Primitive::Kind::CompareBytes ||
             p.kind==Primitive::Kind::ReadString || p.kind==Primitive::Kind::Output))
            fail(span,"foreign memory operation uses an all-ones native address sentinel");
        if (arg.address.kind==AddressKind::Region && (p.kind==Primitive::Kind::Copy || p.kind==Primitive::Kind::Fill ||
            p.kind==Primitive::Kind::CompareBytes || p.kind==Primitive::Kind::ReadString || p.kind==Primitive::Kind::Output))
            native_retained_storage(state,arg.address.region,false,false,span,AccessMode::Ordinary);
        if (arg.address.kind==AddressKind::Region && state.regions.at(arg.address.region).class_tail &&
            (p.kind==Primitive::Kind::Copy || p.kind==Primitive::Kind::Fill || p.kind==Primitive::Kind::CompareBytes ||
             p.kind==Primitive::Kind::ReadString || p.kind==Primitive::Kind::Output))
            fail(span,"foreign raw-memory operation cannot bypass a summarized class lifetime range");
    }
    if ((p.kind==Primitive::Kind::Copy || p.kind==Primitive::Kind::Fill || p.kind==Primitive::Kind::Output) &&
        p.address_parameter<args.size() && args[p.address_parameter].address.kind==AddressKind::Region)
        native_retained_storage(state,args[p.address_parameter].address.region,true,false,span,AccessMode::Ordinary);
    if (p.kind==Primitive::Kind::Spawn && std::any_of(state.regions.begin(),state.regions.end(),[](const auto& entry){
        return entry.second.alive==Liveness::Live && entry.second.native_opaque.has_value();
    })) fail(span,"thread spawn requires no outstanding native opaque object or retained foreign storage");
    if (p.kind!=Primitive::Kind::Scalar && p.kind!=Primitive::Kind::ReadString && p.kind!=Primitive::Kind::CompareBytes)
        state.quantified_read_ok=false;
    if (p.kind==Primitive::Kind::Terminate) {
        if (p.program_cleanup) {
            // A normal process exit runs registered program cleanup, but
            // does not unwind automatic objects in the active call stack.
            if (state.normal_termination) fail(span,"program cleanup cannot recursively request normal termination");
            if (state.has_children()) fail(span,"normal process exit leaves an unjoined child thread");
            validate_mutex_exit(state,span);
            if (!state.pending_relinquish.empty()) fail(span,"normal process exit leaves an incomplete lifetime transfer");
            for (const auto& [id,region]:state.regions) if (region.owner_frame && region.alive==Liveness::Live &&
                ((region.kind==RegionKind::Stack && (region.placement_object ||
                    (!region.parent && (record(region.object_type) || structured_array(region.object_type))))) ||
                 (region.failure_storage && !region.failure_released)))
                undestroyed(span,state,id,"normal process exit leaves an automatic construction obligation outstanding");
            state.normal_termination=true;
            state.effects.push_back("normal process termination with program cleanup, without local unwinding");
        } else {
            state.normal_termination=false;
            state.children.clear(); // abnormal termination ends the entire process
            state.effects.push_back("explicit process termination");
        }
        return single_outcome({std::move(state),{},true,span});
    }
    for (const auto& condition:p.conditions) {
        const auto& value=args.at(condition.index);
        bool proved=false;
        if (condition.null) {
            proved=value.address.kind==AddressKind::Null ||
                (value.address.kind==AddressKind::Region &&
                 state.regions.at(value.address.region).nullness==Nullness::Null &&
                 value.address.offset.exact() && value.address.offset.low==0);
        } else {
            auto current=state.interval(value);
            proved=current.exact() && current.low==condition.number;
        }
        // Do not silently specialize a foreign call whose flags or other
        // externally significant inputs have not been established.
        if (!proved) fail(span,"call to '"+std::string(identifiers.find(fn.name))+"' requires parameter '"+
            std::string(identifiers.find(fn.parameters[condition.index].name))+"' to be "+(condition.null?"nullptr":std::to_string(condition.number)));
    }
    const auto statuses=[&](std::vector<Outcome>& outcomes,State path,bool success) {
        const auto domain=numeric_type_range(fn.return_type);
        const auto append=[&](State next,Interval range) {
            Value result;result.type=fn.return_type;result.range=range;result=next.remember(std::move(result));
            outcomes.push_back({std::move(next),std::move(result)});
        };
        if (success==p.status_exact_success) append(std::move(path),Interval::constant(p.status_literal));
        else {
            if (domain.low<p.status_literal) append(path,{domain.low,p.status_literal-1});
            if (p.status_literal<domain.high) append(std::move(path),{p.status_literal+1,domain.high});
        }
    };
    if (p.kind==Primitive::Kind::Output || p.kind==Primitive::Kind::Scalar) {
        const auto unknown=[&](auto&& self,State& path,Type type)->Value {
            Value value;value.type=type;
            if (record(type)) {
                value.record_elements=std::make_shared<std::map<usize,Value>>();
                const auto* cls=program.find(type.class_type);
                for (usize index=0;index<cls->fields.size();++index) {
                    budget(span);
                    value.record_elements->emplace(index,self(self,path,cls->fields[index].type));
                }
            } else {
                value.range=numeric_type_range(type);
                value=path.remember(std::move(value));
            }
            return value;
        };
        if (p.kind==Primitive::Kind::Output) {
            auto type=fn.parameters[p.address_parameter].type;type.remove_pointers();
            const auto& address=args.at(p.address_parameter);
            // The destination is required on every outcome. The foreign
            // operation never begins a lifetime or grants ownership.
            access(state,address,type,true,span);
            if (p.failure==Primitive::FailureKind::NonZero) {
                std::vector<Outcome> outcomes;
                // Failure may still modify the destination: conservatively
                // drop its known values without promising initialization.
                // The contract only guarantees a complete write on success.
                auto failed=state;
                // Use the ordinary write transfer to invalidate possibly
                // aliasing parameter value facts before forgetting output.
                auto unspecified=unknown(unknown,failed,type);
                store(failed,address,unspecified,type,span);
                const auto forget=[&](auto&& self,const Value& target,Type t)->void {
                    if (record(t)) {
                        const auto* cls=program.find(t.class_type);
                        for (usize index=0;index<cls->fields.size();++index)
                            self(self,field_address(failed,target,t,index,span),cls->fields[index].type);
                    } else {
                        const auto resolved=resolve_designation(failed,target,t);
                        auto& region=failed.regions.at(resolved.address.region);
                        region.cells.clear();region.symbolic_cells.clear();region.initialized_all=false;
                    }
                };
                forget(forget,address,type);
                statuses(outcomes,std::move(failed),false);
                auto value=unknown(unknown,state,type);
                store(state,address,value,type,span);
                state.effects.push_back("synchronous foreign output initializes its designated value");
                statuses(outcomes,std::move(state),true);
                return outcomes;
            }
            auto value=unknown(unknown,state,type);
            store(state,address,value,type,span);
            state.effects.push_back("synchronous foreign output initializes its designated value");
        }
        Value result;
        if (builtin(fn.return_type)!=K::kw_void) result=unknown(unknown,state,fn.return_type);
        return single_outcome({std::move(state),std::move(result)});
    }
    if (p.kind==Primitive::Kind::Spawn || p.kind==Primitive::Kind::Join) {
        std::vector<Outcome> outcomes;
        if (p.kind==Primitive::Kind::Join) {
            // Select the outstanding original identity, never an arbitrary
            // equal numeric handle or a sibling's effect.
            const auto& argument=args.at(p.address_parameter);
            const auto at=std::find_if(state.children.begin(),state.children.end(),[&](const auto& candidate) {
                if (candidate->family!=p.family) return false;
                return p.thread_pointer_handle
                    ? candidate->handle_region && argument.address.kind==AddressKind::Region &&
                        argument.address.region==candidate->handle_region
                    : !candidate->handle_region && argument.symbol==candidate->handle_symbol;
            });
            if (at==state.children.end())
                fail(span,"join requires the outstanding thread's original handle identity");
            const auto child=*at;
            for (auto held:state.held_mutexes) if (child->shared_mutex_regions.contains(held))
                fail(span,"cannot join a child while holding a mutex it may acquire");
            if (p.thread_pointer_handle) {
                const auto& handle=args.at(p.address_parameter);
                if (!child->handle_region || handle.address.kind!=AddressKind::Region || handle.address.region!=child->handle_region ||
                    handle.address.sum_member || handle.address.offset_symbol || !handle.address.offset.exact() || handle.address.offset.low!=0 ||
                    state.regions.at(child->handle_region).alive!=Liveness::Live)
                    fail(span,"join requires the outstanding thread's original handle identity");
                if (!observed) statuses(outcomes,state,false);
            } else {
                if (child->handle_region || args.at(p.address_parameter).symbol!=child->handle_symbol)
                    fail(span,"join requires the outstanding thread's original handle identity");
                if (!observed) statuses(outcomes,state,false);
            }
            state.children.erase(at);
            // Shared guarded storage was not transferred exclusively.
            // Any participating thread may have changed it while holding
            // permission; never copy a child's hypothetical snapshot.
            for (auto id:child->shared_mutex_regions) {
                if (state.protected_by.contains(id)) widen_mutex_region(state,id,span);
                else if (state.mutexes.contains(id)) {
                    auto& region=state.regions.at(id);
                    Value word;word.type=region.object_type;
                    word.range=state.shared_mutex_region(id)?Interval{0,1}:Interval::constant(0);
                    region.cells.at(0).value=state.remember(std::move(word));
                }
            }
            if (child->writes || child->atomic_writes) {
                auto after=child->after;
                for (auto& [offset,cell]:after.cells) {
                    if (child->atomic_writes) {
                        // Parent and child stores may be interleaved;
                        // preserve initialization, not an unsound final value.
                        cell.value={};cell.value.type=cell.type;cell.value.range=numeric_type_range(cell.type);
                    }
                    cell.value=state.remember(std::move(cell.value));
                }
                after.compact_array_blocked|=state.regions.at(child->context).compact_array_blocked;
                after.native_entry_argv_invalidated|=state.regions.at(child->context).native_entry_argv_invalidated;
                if (state.compact_array_unknown_observer || after.compact_array_blocked)
                    if (const auto marker=after.cells.find(0);marker!=after.cells.end() &&
                        marker->second.value.integral_array_run) after.cells.erase(marker);
                state.regions.at(child->context)=std::move(after);
            }
            if (!child->graph_after.empty()) {
                const auto rebind=[&](auto&& self,Value value)->Value {
                    value.symbol=0;value.condition.reset();value.numeric_origin.reset();
                    if (value.payload) value.payload=std::make_shared<Value>(self(self,*value.payload));
                    if (value.record_elements) {
                        auto fresh=std::make_shared<std::map<usize,Value>>();
                        for (const auto& [slot,member]:*value.record_elements) fresh->emplace(slot,self(self,member));
                        value.record_elements=std::move(fresh);
                    }
                    if (value.array_elements) {
                        auto fresh=std::make_shared<std::map<i64,Value>>();
                        for (const auto& [offset,element]:*value.array_elements) fresh->emplace(offset,self(self,element));
                        value.array_elements=std::move(fresh);
                    }
                    return state.remember(std::move(value));
                };
                for (const auto& [id,snapshot]:child->graph_after) {
                    auto after=snapshot;
                    for (auto& [offset,cell]:after.cells) cell.value=rebind(rebind,std::move(cell.value));
                    after.compact_array_blocked|=state.regions.at(id).compact_array_blocked;
                    after.native_entry_argv_invalidated|=state.regions.at(id).native_entry_argv_invalidated;
                    if (state.compact_array_unknown_observer || after.compact_array_blocked)
                        if (const auto marker=after.cells.find(0);marker!=after.cells.end() &&
                            marker->second.value.integral_array_run) after.cells.erase(marker);
                    state.regions.at(id)=std::move(after);
                }
            }
            state.effects.push_back("successful join publishes the child's checked state");
            if (observed) outcomes.push_back({std::move(state),{}});
            else statuses(outcomes,std::move(state),true);
            return outcomes;
        }
        const auto context=args.at(p.context_parameter);
        Value handle_address;
        Type handle_type=fn.return_type;
        if (!p.thread_pointer_handle) {handle_address=args.at(p.address_parameter);handle_type=fn.parameters[p.address_parameter].type;handle_type.remove_pointers();}
        const auto complete_stack=[&](const Value& value)->Id {
            const auto& a=value.address;
            if (a.kind!=AddressKind::Region || a.sum_member || a.offset_symbol || !a.offset.exact() || a.offset.low!=0)
                fail(span,"thread contract requires an exact complete local storage identity");
            const auto& region=state.regions.at(a.region);
            if (region.kind!=RegionKind::Stack || region.parent || region.backing || region.occupant || region.storage_ended ||
                !region.storage_frame || region.failure_storage || region.alive!=Liveness::Live ||
                !scalar(region.object_type) || region.object_type.pointer_depth || region.declared_bytes || region.has_objects())
                fail(span,"initial thread proof supports complete scalar stack storage only");
            return a.region;
        };
        const auto handle_id=p.thread_pointer_handle?0:complete_stack(handle_address);
        const auto physical=[&](Id id) {
            while (state.regions.at(id).backing || state.regions.at(id).parent) {
                const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
            }
            return id;
        };
        Id context_id{};
        std::set<Id> graph_roots,graph_regions,shared_mutex_regions;
        if (context.address.kind!=AddressKind::Null) {
            const auto& a=context.address;
            const auto root=a.kind==AddressKind::Region?physical(a.region):0;
            if (root && state.regions.at(root).kind==RegionKind::Resource) {
                if (a.sum_member || a.offset_symbol || !a.offset.exact() || a.offset.low!=0 ||
                    (a.region!=root && state.regions.at(a.region).backing!=root) ||
                    (a.region!=root && state.regions.at(a.region).backing_offset!=0) ||
                    state.regions.at(a.region).alive!=Liveness::Live)
                    fail(span,"heap thread context requires an exact original allocation base or its complete object");
                const auto owner=state.regions.at(root).owner_frame;
                // No fabricated ownership for a global, external, borrowed,
                // potentially aliased parameter, or unresolved native address.
                if (!owner) fail(span,"heap thread context requires an owned allocation graph");
                std::vector<Id> pending{root};
                std::map<Id,std::vector<Id>> members;
                for (const auto& [id,region]:state.regions) members[physical(id)].push_back(id);
                const auto inspect=[&](auto&& self,const Value& value)->void {
                    budget(span);
                    if (value.type.pointer_depth && !value.function && value.address.kind!=AddressKind::Null) {
                        if (value.address.kind!=AddressKind::Region || value.address.offset_symbol || !value.address.offset.exact())
                            fail(span,"heap thread context contains unresolved pointer provenance");
                        const auto linked=physical(value.address.region);
                        const auto& region=state.regions.at(linked);
                        if (region.kind==RegionKind::Literal && region.read_only) return;
                        if (state.mutexes.contains(linked) || state.protected_by.contains(linked)) {
                            if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) || region.alive!=Liveness::Live || region.native_exposed ||
                                value.address.region!=linked || value.address.offset.low!=0 || value.address.sum_member)
                                fail(span,"child needs the exact live mutex-associated scalar identity");
                            shared_mutex_regions.insert(linked);
                            if (region.kind==RegionKind::Global) {
                                const auto guard=state.protected_by.contains(linked)?state.protected_by.at(linked):linked;
                                shared_mutex_regions.insert(guard);
                                const auto& group=state.mutexes.at(guard).protected_regions;
                                shared_mutex_regions.insert(group.begin(),group.end());
                            }
                            return;
                        }
                        if (region.kind!=RegionKind::Resource || region.owner_frame!=owner || region.alive!=Liveness::Live ||
                            region.nullness!=Nullness::NonNull)
                            fail(span,"heap thread context references storage outside its owned graph");
                        pending.push_back(linked);
                    }
                    if (value.payload) self(self,*value.payload);
                    if (value.record_elements) for (const auto& [slot,member]:*value.record_elements) self(self,member);
                    if (value.array_elements) for (const auto& [offset,element]:*value.array_elements) self(self,element);
                };
                for (usize index=0;index<pending.size();++index) {
                    budget(span);
                    const auto id=pending[index];
                    if (!graph_roots.insert(id).second) continue;
                    for (const auto& child:state.children)
                        if (child->graph_roots.contains(id))
                            fail(span,"thread spawn context overlaps an outstanding child's exclusive heap graph");
                    const auto& resource=state.regions.at(id);
                    if (resource.kind!=RegionKind::Resource || resource.owner_frame!=owner || resource.alive!=Liveness::Live ||
                        resource.nullness!=Nullness::NonNull || resource.parent || resource.backing || resource.storage_ended)
                        fail(span,"heap thread context requires live, completely owned resource roots");
                    for (auto member:members.at(id)) {
                        budget(span);
                        const auto& region=state.regions.at(member);
                        graph_regions.insert(member);
                        if (state.pending_relinquish.contains(member)) fail(span,"heap thread context contains a pending lifetime transfer");
                        if (region.alive!=Liveness::Live) continue;
                        if (!region.symbolic_cells.empty() || region.typed_prefix || region.retired_typed_prefix || region.class_tail || region.quantified_read_origin || region.native_exposed)
                            fail(span,"heap thread context contains unresolved symbolic cells or quantified lifetime ranges");
                        for (const auto& [offset,cell]:region.cells) inspect(inspect,cell.value);
                    }
                }
                // A shared protected set is deliberate and complete:
                // each member and its one guard are reachable by this
                // child. Distinct guards never duplicate a capability.
                for (auto id:shared_mutex_regions) {
                    const auto guard=state.protected_by.contains(id)?state.protected_by.at(id):id;
                    if (!shared_mutex_regions.contains(guard))
                        fail(span,"shared protected region requires its actual mutex identity in the callback context");
                    for (auto protected_id:state.mutexes.at(guard).protected_regions)
                        if (!shared_mutex_regions.contains(protected_id))
                            fail(span,"initial shared mutex proof requires its complete protected scalar set");
                }
                // A global or opaque alias can be accessed by an unobserved
                // native caller; do not infer exclusivity from a local handle.
                const auto aliases=[&](auto&& self,const Value& value)->bool {
                    if (value.address.kind==AddressKind::Region &&
                        (graph_roots.contains(physical(value.address.region)) ||
                         shared_mutex_regions.contains(physical(value.address.region)))) return true;
                    if (value.payload && self(self,*value.payload)) return true;
                    if (value.record_elements) for (const auto& [slot,member]:*value.record_elements) if (self(self,member)) return true;
                    if (value.array_elements) for (const auto& [offset,element]:*value.array_elements) if (self(self,element)) return true;
                    return false;
                };
                for (const auto& [key,fact]:state.abstract_fields) if (aliases(aliases,fact.value))
                    fail(span,"heap thread context has an externally reachable abstract alias");
                for (const auto& [id,region]:state.regions) {
                    if (graph_regions.contains(id) || region.alive!=Liveness::Live) continue;
                    const auto& backing=state.regions.at(physical(id));
                    if (backing.kind!=RegionKind::Global && backing.kind!=RegionKind::External && backing.kind!=RegionKind::Parameter && backing.owner_frame) continue;
                    for (const auto& [offset,cell]:region.cells) if (aliases(aliases,cell.value))
                        fail(span,"heap thread context has an externally reachable alias");
                    for (const auto& [offset,cell]:region.symbolic_cells) if (aliases(aliases,cell.value))
                        fail(span,"heap thread context has an externally reachable alias");
                }
            } else {
                context_id=complete_stack(context);
                if (state.mutexes.contains(context_id) || state.protected_by.contains(context_id))
                    fail(span,"mutex-associated callback context requires its complete shared guard and protected set");
            }
        }
        if (state.shared_context(context_id))
            fail(span,"thread spawn context overlaps an outstanding child's scalar context");
        if (handle_id && context_id==handle_id) fail(span,"thread handle storage must be distinct from child context");
        if (handle_id && (state.mutexes.contains(handle_id) || state.protected_by.contains(handle_id)))
            fail(span,"native thread handle output cannot replace a mutex-associated scalar");
        if (handle_id) access(state,handle_address,handle_type,true,span);
        Value output_address;Type output_type;Id output_id{};
        if (p.thread_output_parameter) {
            output_address=args.at(*p.thread_output_parameter);
            output_type=fn.parameters[*p.thread_output_parameter].type;output_type.remove_pointers();
            // A null optional output is not written. Every non-null output
            // must refer to a complete live scalar stack object and cannot
            // alias either the context or the handle's output storage.
            if (output_address.address.kind!=AddressKind::Null) {
                output_id=complete_stack(output_address);
                if (output_id==context_id || output_id==handle_id)
                    fail(span,"thread output storage must be distinct from child context and handle storage");
                if (state.mutexes.contains(output_id) || state.protected_by.contains(output_id))
                    fail(span,"native thread output cannot replace a mutex-associated scalar");
                access(state,output_address,output_type,true,span);
            }
        }
        const auto* entry=program.find(args.at(p.source_parameter).function);
        const auto* signature=program.find(fn.parameters[p.source_parameter].type.class_type);
        if (!entry || entry->external || entry->inline_imported || !signature || entry->function_abi!=signature->function_abi || entry->parameters.size()!=1 ||
            entry->parameters[0].type!=context.type || entry->return_type!=signature->signature_types[0])
            fail(span,"thread spawn requires a known native callback with available matching body");
        // Failed creation provides no usable handle. Model its output as
        // uninitialized instead of assuming preservation of the old value.
        auto failed=state;
        const auto child_identity=state.fresh();
        if (output_id) {
            // The native API may modify its output even on failure. Forget
            // all value/initialization evidence on that path; success only
            // initializes an unknown scalar, never a resource identity.
            auto& output=failed.regions.at(output_id);
            output.cells.clear();output.symbolic_cells.clear();output.initialized_all=false;
            output.initialized_ranges.clear();
            Value id;id.type=output_type;id.range=numeric_type_range(output_type);
            id=state.remember(std::move(id));
            if (builtin(output_type)==K::kw_u32) state.native_thread_observations.emplace(id.symbol,child_identity);
            store(state,output_address,id,output_type,span);
        }
        Value handle;handle.type=handle_type;handle.range=numeric_type_range(handle_type);
        Id handle_region{};
        if (p.thread_pointer_handle) {
            if (observed) {
                handle=*observed;handle_region=handle.address.region;
                auto& region=state.regions.at(handle_region);
                if (region.kind!=RegionKind::External || region.owner_frame!=caller_frame ||
                    region.alive!=Liveness::Unknown || region.nullness!=Nullness::NonNull)
                    fail(span,"thread acquisition requires the fresh actual non-null native handle");
                // Opaque identity and release responsibility only, never
                // readable backing or a fabricated byte lifetime.
                region.kind=RegionKind::Resource;region.alive=Liveness::Live;
                region.family=p.family;region.object_type=handle.type;
                region.read_only=true;region.readable=false;
                region.extent=Interval::constant(0);
            } else {
                Value null;null.type=fn.return_type;null.address.kind=AddressKind::Null;
                null=failed.remember(null);outcomes.push_back({std::move(failed),null});
                handle_region=state.fresh();
                Region region;region.kind=RegionKind::Resource;region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
                region.family=p.family;region.read_only=true;region.readable=false;region.extent=Interval::constant(0);region.owner_frame=caller_frame;
                state.regions.emplace(handle_region,std::move(region));
                handle.address={AddressKind::Region,handle_region,{0,0}};handle=state.remember(handle);
            }
        } else {
            failed.regions.at(handle_id).cells.clear();failed.regions.at(handle_id).symbolic_cells.clear();
            failed.regions.at(handle_id).initialized_all=false;
            if (!observed) statuses(outcomes,std::move(failed),false);
            handle=state.remember(handle);store(state,handle_address,handle,handle_type,span);
        }
        auto child_state=state;
        // TLS is not inherited: keep the parent's region identities for
        // alias checks, but detach its slot bindings from the child. Lazy
        // accessor guards now build independent child-local scalar regions.
        for (auto slot:program.thread_local_slots) child_state.global_slots.erase(slot);
        child_state.child_first_id=state.next_id;
        child_state.current_thread_identity=child_identity;
        child_state.child_context=context_id;
        child_state.child_entry=entry->id;
        child_state.child_graph_roots=graph_roots;child_state.child_graph_regions=graph_regions;
        child_state.child_shared_mutex_regions=shared_mutex_regions;
        // A newly started thread has its own permission set. It cannot
        // inherit a lock held by the creating thread.
        child_state.held_mutexes.clear();child_state.pending_mutex_acquires.clear();
        child_state.infer_requirements=false;
        guard_native_stack(span);
        auto children=call(*entry,std::move(child_state),{context},caller_frame,span);
        if (children.empty()) fail(span,"child has no established returning path");
        for (auto& child:children) {
            if (child.terminated || (entry->return_type.pointer_depth && child.result.address.kind!=AddressKind::Null) ||
                (!entry->return_type.pointer_depth && !scalar(entry->return_type) && builtin(entry->return_type)!=K::kw_void))
                fail(span,"initial thread proof requires a normally returning callback with supported result");
            validate_mutex_exit(child.state,span);
            auto parent=state;
            // A child may make an observer reachable before it completes.
            // Retain that possibility in this parent path immediately, not
            // merely after a successful join.
            parent.native_abort_observer|=child.state.native_abort_observer;
            parent.compact_array_unknown_observer|=child.state.compact_array_unknown_observer;
            for (auto& [id,region]:parent.regions) {
                if (const auto newer=child.state.regions.find(id);newer!=child.state.regions.end()) {
                    region.compact_array_blocked|=newer->second.compact_array_blocked;
                    region.native_entry_argv_invalidated|=newer->second.native_entry_argv_invalidated;
                }
                if (parent.compact_array_unknown_observer || region.compact_array_blocked)
                    if (const auto marker=region.cells.find(0);marker!=region.cells.end() &&
                        marker->second.value.integral_array_run) region.cells.erase(marker);
            }
            parent.next_id=child.state.next_id;
            parent.lock_order.insert(child.state.lock_order.begin(),child.state.lock_order.end());
            auto effect=std::make_shared<State::ChildEffect>();
            effect->handle_symbol=handle.symbol;effect->handle_region=handle_region;effect->context=context_id;effect->family=p.family;effect->spawn_span=span;
            effect->reads=child.state.child_reads;effect->writes=child.state.child_writes;
            effect->atomic_reads=child.state.child_atomic_reads;effect->atomic_writes=child.state.child_atomic_writes;
            effect->shared_mutex_regions=child.state.child_shared_mutex_regions;
            if (context_id) {
                effect->after=child.state.regions.at(context_id);
                // No pointer-valued or aggregate escape from the child. New
                // aliases to child locals are never published at the join.
                if (!effect->after.symbolic_cells.empty()) fail(span,"child context contains unsupported symbolic cells");
                for (auto& [offset,cell]:effect->after.cells) {
                    if (cell.value.type.pointer_depth || cell.value.payload || cell.value.record_elements || cell.value.array_elements)
                        fail(span,"child context contains unsupported escaping provenance");
                    cell.value.range=child.state.interval(cell.value);
                    cell.value.symbol=0;cell.value.condition.reset();
                }
            }
            if (!graph_roots.empty()) {
                // A modeled native release may conservatively invalidate
                // opaque facts. They are never published from child-only state.
                parent.abstract_fields.clear();
                effect->graph_roots=graph_roots;
                // Never publish a child-local pointer, a new untracked
                // subobject identity, or a child-only symbolic offset.
                const auto rebind=[&](auto&& self,Value value)->Value {
                    if (value.type.pointer_depth && !value.function && value.address.kind!=AddressKind::Null) {
                        if (value.address.kind!=AddressKind::Region || value.address.offset_symbol || !value.address.offset.exact())
                            fail(span,"child heap context contains unsupported escaping provenance");
                        const auto found=parent.regions.find(value.address.region);
                        const bool literal=found!=parent.regions.end() && found->second.kind==RegionKind::Literal && found->second.read_only;
                        if (!graph_regions.contains(value.address.region) &&
                            !effect->shared_mutex_regions.contains(value.address.region) && !literal)
                            fail(span,"child heap context contains unsupported escaping provenance");
                    }
                    value.range=child.state.interval(value);value.symbol=0;value.condition.reset();value.numeric_origin.reset();
                    if (value.payload) value.payload=std::make_shared<Value>(self(self,*value.payload));
                    if (value.record_elements) {
                        auto fresh=std::make_shared<std::map<usize,Value>>();
                        for (const auto& [slot,member]:*value.record_elements) fresh->emplace(slot,self(self,member));
                        value.record_elements=std::move(fresh);
                    }
                    if (value.array_elements) {
                        auto fresh=std::make_shared<std::map<i64,Value>>();
                        for (const auto& [offset,element]:*value.array_elements) fresh->emplace(offset,self(self,element));
                        value.array_elements=std::move(fresh);
                    }
                    return value;
                };
                for (auto id:graph_regions) {
                    auto snapshot=child.state.regions.at(id);
                    if (child.state.pending_relinquish.contains(id)) fail(span,"child leaves a pending heap lifetime transfer");
                    if (snapshot.occupant && !graph_regions.contains(snapshot.occupant)) fail(span,"child created unsupported heap object identity");
                    for (const auto& [slot,member]:snapshot.fields) if (!graph_regions.contains(member)) fail(span,"child created unsupported heap member identity");
                    for (const auto& [offset,object]:snapshot.object_regions) if (!graph_regions.contains(object)) fail(span,"child created unsupported heap object identity");
                    if (!snapshot.symbolic_cells.empty()) fail(span,"child heap context contains unsupported symbolic cells");
                    if (snapshot.extent_symbol && !parent.symbols.contains(snapshot.extent_symbol)) {
                        snapshot.extent=child.state.extent(snapshot);snapshot.extent_symbol=0;
                    }
                    if (snapshot.alignment_symbol && !parent.symbols.contains(snapshot.alignment_symbol)) {
                        snapshot.alignment=proved_alignment(child.state,snapshot);snapshot.alignment_symbol=0;
                    }
                    for (auto& range:snapshot.initialized_ranges) if (range.count_symbol && !parent.symbols.contains(range.count_symbol)) {
                        range.count=child.state.intervals.at(range.count_symbol);range.count_symbol=0;
                    }
                    for (auto& [offset,cell]:snapshot.cells) cell.value=rebind(rebind,std::move(cell.value));
                    effect->graph_after.emplace(id,std::move(snapshot));
                }
            }
            parent.children.push_back(std::move(effect));
            parent.effects.push_back("start checked child; overlapping conflicting accesses require join");
            if (observed) outcomes.push_back({std::move(parent),{}});
            else if (p.thread_pointer_handle) outcomes.push_back({std::move(parent),handle});
            else statuses(outcomes,std::move(parent),true);
        }
        return outcomes;
    }
    const auto infer_byte_effect=[&](const Value& first,const Value& second,const Value& count) {
        if (!p.conditions.empty() || !count.symbol || !state.parameter_symbols.contains(count.symbol)) return;
        const auto f=state.regions.at(first.address.region).parameter;
        if (!f) return;
        ByteEffect effect;effect.first=*f;effect.count=state.parameter_symbols.at(count.symbol);
        if (p.kind==Primitive::Kind::Fill) {
            effect.kind=ByteEffect::Kind::Fill;
            const auto v=state.interval(second);
            if (v.exact()) effect.fill_literal=static_cast<u08>(v.low);
        } else {
            const auto other=state.regions.at(second.address.region).parameter;
            if (!other) return;
            effect.second=*other;
            effect.kind=p.kind==Primitive::Kind::Copy?ByteEffect::Kind::Copy:ByteEffect::Kind::Compare;
            effect.overlap=p.kind==Primitive::Kind::Copy && p.may_overlap;
        }
        state.inferred_byte_effects.push_back(std::move(effect));
    };
    if (p.kind==Primitive::Kind::ReadString) {
        const auto length=read_string(state,args.at(p.address_parameter),span);
        Value result;result.type=fn.return_type;result.range=numeric_type_range(result.type);
        if (p.length_result && length.bounded()) result.range=length;
        result=state.remember(result);
        if (p.length_result && builtin(result.type)==K::kw_usize) observe_cstring_length(state,args.at(p.address_parameter),result,span);
        return single_outcome({std::move(state),std::move(result)});
    }
    if (p.kind==Primitive::Kind::Fill || p.kind==Primitive::Kind::CompareBytes || p.kind==Primitive::Kind::Copy) {
        const bool fill=p.kind==Primitive::Kind::Fill, copy=p.kind==Primitive::Kind::Copy;
        const auto first=args.at(p.address_parameter), second=args.at(p.source_parameter);
        const auto count_value=args.at(*p.extent_parameter);
        // Every representation branch (including bulk symbolic effects)
        // must respect existing lifetime and interference facts. The bulk
        // paths do not call store/load once per byte, so enforce the same
        // enclosing-lifetime and mutation gate here.
        const auto preflight=[&](const Value& pointer,bool write) {
            if (pointer.address.kind!=AddressKind::Region || pointer.address.sum_member)
                fail(span,"representation operation requires proved storage provenance");
            const auto id=pointer.address.region;
            const auto& region=state.regions.at(id);
            const bool incoming=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements;
            if (region.alive==Liveness::Dead || region.storage_ended || region.discarded_range || region.retired_typed_prefix || region.foreign_consumed ||
                region.nullness==Nullness::Null || (write?region.read_only:!region.readable) ||
                (!incoming && (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull)))
                fail(span,"representation operation requires live accessible storage");
            for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(id,killed))) {
                if (!incoming) fail(span,"representation operation may use an invalidated allocation lifetime");
                state.require("distinct allocation identities: "+describe_region(state,id)+" and "+describe_region(state,killed),span);
                state.disjoint.insert(pair(id,killed));
            }
            std::set<Id> visited;
            const auto enclosing=[&](auto&& self,Id owner)->void {
                if (!owner || !visited.insert(owner).second) return;
                const auto& item=state.regions.at(owner);
                if (item.alive!=Liveness::Live || item.storage_ended || item.discarded_range || item.foreign_consumed ||
                    (write?item.read_only:!item.readable)) fail(span,"representation operation requires a live enclosing lifetime");
                thread_access(state,owner,write,span);
                self(self,item.parent);self(self,item.backing);
            };
            thread_access(state,id,write,span);
            enclosing(enclosing,region.parent);enclosing(enclosing,region.backing);
        };
        // Read checks occur before a mutation can invalidate borrowed facts.
        if (!fill) preflight(second,false);
        preflight(first,fill||copy);
        // A small exact placement can be promoted when a representation
        // operation needs a contiguous integral object range. Every live
        // scalar and every generation witness is checked before promotion.
        if ((fill || copy) && first.address.kind==AddressKind::Region) {
            auto& target=state.regions.at(first.address.region);
            if (!target.typed_prefix && !target.declared_bytes && target.kind==RegionKind::Resource &&
                !target.objects.empty() && target.object_regions.empty()) {
                const auto type=target.objects.begin()->second;
                const auto stride=size(type);const auto kind=builtin(type);
                bool homogeneous=stride && *stride>0 && !type.pointer_depth && kind!=K::kw_bool && kind!=K::kw_u08 &&
                    integer_width(kind,program.target_layout.pointer_size);
                i64 elements=0,initialized=0;
                if (homogeneous) for (const auto& [offset,object]:target.objects) {
                    const auto byte=multiply_nonnegative(elements,*stride);
                    if (!byte || offset!=*byte || !same_object_type(object,type) || !target.scalar_lifetimes.contains(offset)) {
                        homogeneous=false;break;
                    }
                    if (initialized==elements && (target.initialized_all ||
                        (target.cells.contains(offset) && same_object_type(target.cells.at(offset).type,type)))) ++initialized;
                    ++elements;
                }
                if (homogeneous) target.typed_prefix=Region::TypedPrefix{type,AffineBound{{},elements},
                    AffineBound{{},initialized},state.fresh()};
            }
        }
        // A homogeneous live scalar prefix permits representation writes
        // over any proved range of its live integral members. Initialization
        // is contiguous and advances only when all intervening bytes are
        // known initialized; writing a disjoint tail does not fill a hole.
        if ((fill || copy) && first.address.kind==AddressKind::Region &&
            state.regions.at(first.address.region).typed_prefix) {
            const auto count=affine_value(state,count_value);
            const auto extent=[&](const Value& pointer)->std::optional<std::pair<AffineBound,AffineBound>> {
                if (pointer.address.kind!=AddressKind::Region || pointer.address.sum_member || !count ||
                    !affine_order(state,{},*count)) return {};
                const auto start=affine_interval(state,pointer.address.offset,pointer.address.offset_symbol);
                if (!start || !affine_order(state,{},*start)) return {};
                const auto finish=affine_add(*start,*count);
                if (!finish) return {};
                return std::pair{*start,*finish};
            };
            const auto checked=[&](const Value& pointer,bool write) {
                if (pointer.address.kind!=AddressKind::Region) fail(span,"typed prefix operation requires designated live representation");
                auto& region=state.regions.at(pointer.address.region);
                const bool incoming=region.kind==RegionKind::Parameter && region.parameter && state.infer_requirements;
                if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range ||
                    region.retired_typed_prefix || region.foreign_consumed || (write?region.read_only:!region.readable) ||
                    (!incoming && (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull)))
                    fail(span,"typed prefix representation operation requires live accessible storage");
                for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(pointer.address.region,killed))) {
                    if (!incoming) fail(span,"typed prefix representation may use an invalidated allocation lifetime");
                    state.require("distinct allocation identities: "+describe_region(state,pointer.address.region)+" and "+
                        describe_region(state,killed),span);state.disjoint.insert(pair(pointer.address.region,killed));
                }
            };
            checked(first,true);
            auto& destination=state.regions.at(first.address.region);
            auto& prefix=*destination.typed_prefix;
            const auto kind=builtin(prefix.type);
            const auto stride=size(prefix.type);
            const auto dest_range=extent(first);
            const auto dest_bytes=stride?affine_scale(prefix.count,*stride):std::optional<AffineBound>{};
            if (!stride || !dest_range || !dest_bytes || kind==K::kw_bool ||
                !integer_width(kind,program.target_layout.pointer_size))
                fail(span,"typed prefix representation operation requires a live accessible scalar range");
            if (!affine_order(state,dest_range->second,*dest_bytes) &&
                !infer_affine_at_most(state,dest_range->second,*dest_bytes,count_value.type,span))
                fail(span,"typed prefix representation operation requires a live accessible scalar range");
            const auto elements=[&](AffineBound bytes)->std::optional<AffineBound> {
                if (bytes.constant%*stride) return {};
                bytes.constant/=*stride;
                for (auto& [id,coefficient]:bytes.terms) {
                    if (coefficient%*stride) return {};
                    coefficient/=*stride;
                }
                return bytes;
            };
            std::optional<std::pair<i64,i64>> exact_destination_range;
            std::vector<std::pair<i64,Cell>> exact_byte_snapshot;
            if (copy) {
                checked(second,false);
                auto& source=state.regions.at(second.address.region);
                const auto source_range=extent(second);
                if (!source_range) fail(span,"typed prefix copy requires a proved source byte range");
                if (source.typed_prefix) {
                    const auto source_kind=builtin(source.typed_prefix->type);
                    if (source_kind==K::kw_bool || !integer_width(source_kind,program.target_layout.pointer_size))
                        fail(span,"typed prefix copy requires integral scalar source representation");
                    const auto width=size(source.typed_prefix->type);
                    const auto bytes=width?affine_scale(source.typed_prefix->initialized,*width):std::optional<AffineBound>{};
                    if (!bytes || !affine_order(state,source_range->second,*bytes))
                        fail(span,"typed prefix copy requires initialized scalar source lifetimes");
                } else {
                    const bool input=source.kind==RegionKind::Parameter && source.parameter && state.infer_requirements &&
                        !source.declared_bytes && !source.has_objects() && source.ended_objects.empty();
                    const auto backing=source.extent_symbol?affine_symbol(state,source.extent_symbol):
                        (source.extent.low_known?std::optional<AffineBound>{AffineBound{{},source.extent.low}}:std::nullopt);
                    if (input) {
                        if ((source.parent || source.backing) && (!backing ||
                            (!affine_order(state,source_range->second,*backing) &&
                             !infer_affine_at_most(state,source_range->second,*backing,count_value.type,span))))
                            fail(span,"typed prefix copy source exceeds its proved backing");
                        state.require(describe_region(state,second.address.region)+" requires complete live initialized source representation",span);
                        source.alive=Liveness::Live;source.nullness=Nullness::NonNull;
                    } else {
                        if (!backing || !affine_order(state,source_range->second,*backing))
                            fail(span,"typed prefix copy source exceeds its proved backing");
                        // Existing initialized cells establish exact mixed
                        // sources, e.g. a stack character or a literal.
                        const auto offsets=state.interval(count_value);
                        if (!source.initialized_all && !(offsets.high_known && initialized_range(state,source,second.address,offsets.high))) {
                            if (!offsets.high_known || offsets.high>4096 || second.address.offset_symbol || !second.address.offset.exact())
                                fail(span,"typed prefix copy requires initialized scalar source lifetimes");
                            for (i64 index=0;index<offsets.high;++index) {
                                budget(span);
                                const auto offset=add(second.address.offset.low,index);
                                if (!offset) fail(span,"typed prefix copy source offset overflows");
                                auto cell=source.cells.upper_bound(*offset);
                                if (cell==source.cells.begin()) fail(span,"typed prefix copy requires initialized scalar source lifetimes");
                                --cell;
                                const auto width=size(cell->second.type);
                                const auto last=width?add(cell->first,*width):std::optional<i64>{};
                                if (!last || *last<=*offset || cell->second.type.pointer_depth || !scalar(cell->second.type))
                                    fail(span,"typed prefix copy requires initialized scalar source lifetimes");
                                auto at=second;at.address.offset=Interval::constant(cell->first);
                                access(state,at,cell->second.type,false,span);
                            }
                        }
                    }
                }
                const auto a=first.address.region,b=second.address.region;
                if (a==b && !p.may_overlap &&
                    !affine_order(state,dest_range->second,source_range->first) &&
                    !affine_order(state,source_range->second,dest_range->first))
                    fail(span,"copy requires disjoint typed prefix backing");
                if (a!=b && !p.may_overlap && !(destination.kind==RegionKind::Resource && source.kind==RegionKind::Resource) &&
                    !state.disjoint.contains(pair(a,b))) {
                    if (!state.infer_requirements || (destination.kind!=RegionKind::Parameter && source.kind!=RegionKind::Parameter)) {
                        // Different complete live native allocation/stack/
                        // literal roots are independently identified.
                        const auto root=[&](Id id) {
                            while (state.regions.at(id).parent || state.regions.at(id).backing) {
                                const auto& region=state.regions.at(id);
                                id=region.backing?region.backing:region.parent;
                            }
                            return id;
                        };
                        const auto independent=[&](Id id) {
                            const auto& region=state.regions.at(id);
                            return region.kind==RegionKind::Resource || region.kind==RegionKind::Stack ||
                                region.kind==RegionKind::Literal || region.kind==RegionKind::Global;
                        };
                        const auto d=root(a),s=root(b);
                        if (d==s || !independent(d) || !independent(s)) fail(span,"cannot prove disjoint typed prefix backing");
                    } else {
                        state.require("copy arguments require disjoint typed prefix backing",span);
                        state.disjoint.insert(pair(a,b));
                    }
                }
                // The range transition above has proved complete readable
                // and writable lifetimes. Preserve actual byte values for
                // a small exact copy between complete concrete roots. This
                // is a snapshot (including memmove overlap), not a claim
                // that an arbitrary symbolic/native source has known bytes.
                const auto dst_begin=affine_normalize(state,dest_range->first);
                const auto dst_end=affine_normalize(state,dest_range->second);
                const auto src_begin=affine_normalize(state,source_range->first);
                const auto concrete_root=[](const Region& region) {
                    return !region.parent && !region.backing && !region.occupant && !region.class_tail &&
                        (region.kind==RegionKind::Resource || region.kind==RegionKind::Stack || region.kind==RegionKind::Literal);
                };
                if (*stride==1 && byte_type(prefix.type) && concrete_root(destination) && concrete_root(source) &&
                    dst_begin.terms.empty() && dst_end.terms.empty() && src_begin.terms.empty() &&
                    dst_begin.constant>=0 && dst_end.constant>=dst_begin.constant && src_begin.constant>=0 &&
                    dst_end.constant-dst_begin.constant<=4096) {
                    exact_destination_range=std::pair{dst_begin.constant,dst_end.constant};
                    const auto amount=dst_end.constant-dst_begin.constant;
                    for (i64 index=0;index<amount;++index) {
                        budget(span);
                        const auto source_offset=add(src_begin.constant,index);
                        if (!source_offset) fail(span,"typed byte snapshot offset overflows");
                        const auto cell=source.cells.find(*source_offset);
                        if (cell!=source.cells.end() && same_object_type(cell->second.type,prefix.type))
                            exact_byte_snapshot.emplace_back(dst_begin.constant+index,cell->second);
                    }
                }
            }
            const auto start=elements(dest_range->first),end=elements(dest_range->second);
            if (start && end && affine_order(state,*start,prefix.initialized) &&
                affine_order(state,prefix.initialized,*end)) prefix.initialized=*end;
            if (exact_destination_range) {
                const auto [low,high]=*exact_destination_range;
                for (auto cell=destination.cells.begin();cell!=destination.cells.end();) {
                    const auto width=size(cell->second.type);
                    const auto last=width?add(cell->first,*width):std::optional<i64>{};
                    if (!last || (*last>low && cell->first<high)) cell=destination.cells.erase(cell);
                    else ++cell;
                }
                for (auto& [offset,cell]:exact_byte_snapshot) destination.cells.insert_or_assign(offset,std::move(cell));
                state.effects.push_back("preserve exact initialized byte snapshot");
            } else destination.cells.clear();
            destination.symbolic_cells.clear();
            // A zero byte fill of a nonempty whole-integral-element range
            // establishes one exact zero at its actual final element. Keep
            // that ordinary scalar cell rather than inventing a uniform
            // value for the entire symbolic prefix. This is sufficient for
            // a later native counted write that leaves the zero untouched.
            // Existing scalar stores, placement/release and representation
            // writes invalidate the same cell through their normal paths.
            const auto fill_value=state.interval(second);
            const auto* element_class=program.find(prefix.type.class_type);
            if (fill && fill_value.exact() && fill_value.low==0 && start && end && *stride>0 &&
                element_class && !element_class->scoped_enum && !element_class->unscoped_enum &&
                state.running_program && !state.infer_requirements && !state.has_children() && !state.child_first_id &&
                destination.kind==RegionKind::Resource && destination.alive==Liveness::Live && destination.nullness==Nullness::NonNull &&
                !destination.parent && !destination.backing && !destination.occupant && !destination.native_exposed &&
                !destination.native_global_publication_blocked && !destination.compact_array_blocked &&
                !destination.native_opaque && !destination.borrowed_value && !destination.failure_storage && destination.object_regions.empty() &&
                destination.possible_releases.empty() && !destination.foreign_consumed && !destination.storage_ended && !destination.retired_typed_prefix &&
                !destination.discarded_range && !destination.read_only && !prefix.type.pointer_depth && !prefix.type.reference_access) {
                const auto next=affine_add(*start,AffineBound{{},1});
                const auto last=affine_add(dest_range->second,AffineBound{{},-*stride});
                if (next && last && affine_order(state,*next,*end) && affine_order(state,*end,prefix.initialized) &&
                    affine_order(state,dest_range->first,*last) && affine_order(state,dest_range->second,*dest_bytes)) {
                    const auto byte_offset=affine_normalize(state,*last);
                    // The preceding checked whole-element range proves
                    // alignment and bounds without assuming an exact count.
                    if (byte_offset.constant%*stride==0 && std::all_of(byte_offset.terms.begin(),byte_offset.terms.end(),[&](const auto& term) {
                        return term.second%*stride==0;
                    })) {
                        Value zero; zero.type=prefix.type; zero.range=Interval::constant(0);
                        zero=state.remember(std::move(zero));
                        if (byte_offset.terms.empty()) destination.cells.insert_or_assign(byte_offset.constant,Cell{prefix.type,zero});
                        else destination.symbolic_cells.insert_or_assign(state.remember_offset(byte_offset),Cell{prefix.type,zero});
                        state.effects.push_back("retain exact final integral zero from checked whole-element fill");
                    }
                }
            }
            if (destination.kind==RegionKind::Parameter) for (auto& [id,other]:state.regions)
                if (id!=first.address.region && other.kind==RegionKind::Parameter && !state.disjoint.contains(pair(id,first.address.region))) {
                    other.cells.clear();other.symbolic_cells.clear();
                }
            Value result;
            if (fn.return_type.pointer_depth) {result=first;result.type=fn.return_type;}
            else {result.type=fn.return_type;result.range=numeric_type_range(result.type);result=state.remember(result);}
            state.effects.push_back(fill?"initialize typed scalar prefix representation range":"copy initialized typed scalar prefix representation range");
            return single_outcome({std::move(state),std::move(result)});
        }
        if ((first.address.kind==AddressKind::Region && state.regions.at(first.address.region).typed_prefix) ||
            (!fill && second.address.kind==AddressKind::Region && state.regions.at(second.address.region).typed_prefix))
            fail(span,"typed prefix representation operation needs a supported range transition");
        const auto abstract=[&](const Value& pointer) {
            return state.infer_requirements && pointer.address.kind==AddressKind::Region &&
                state.regions.at(pointer.address.region).kind==RegionKind::Parameter && !state.regions.at(pointer.address.region).initialization_forgotten && state.regions.at(pointer.address.region).parameter.has_value();
        };
        const auto base=[&](const Value& pointer) {return abstract(pointer) && pointer.address.offset.exact() &&
            !pointer.address.offset_symbol && !pointer.address.sum_member && pointer.address.offset.low==0;};
        const auto length=state.interval(count_value);
        // Keep the exact typed-copy path (including pointer provenance) and
        // existing independent abstract-parameter inference. Use symbolic
        // range effects for nonconstant or large counts and mixed regions.
        const bool symbolic=(!length.exact() || length.low>4096 || abstract(first) || (!fill && abstract(second))) &&
            !(base(first) && (fill || base(second)));
        if (symbolic) {
            if (!length.low_known || length.low<0) fail(span,"byte count may be negative or unproved");
            const auto checked=[&](const Value& pointer,bool write) {
                const auto& address=pointer.address;
                if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low<0)
                    fail(span,"cannot prove the start of the byte range");
                auto& region=state.regions.at(address.region);
                const auto count=state.interval(count_value);
                if (abstract(pointer)) {
                    if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range)
                        fail(span,"byte range designates ended or null storage");
                    for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(address.region,killed))) {
                        state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,address.region),span);
                        state.disjoint.insert(pair(address.region,killed));
                    }
                    const auto amount=count.exact()?std::to_string(count.low):"symbol #"+std::to_string(count_value.symbol);
                    state.require(describe_region(state,address.region)+" requires live "+(write?"writable":"readable initialized")+
                        " byte representation from offset "+std::to_string(address.offset.low)+" for "+amount+" bytes",span);
                    region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
                    return;
                }
                const auto extent=state.extent(region);
                if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.discarded_range ||
                    (write?region.read_only:!region.readable)) fail(span,"byte range is not live and accessible on this path");
                auto type=region.object_type;const auto* cls=program.find(type.class_type);
                if (!type.pointer_depth && cls && cls->array_element.class_type) type=cls->array_element;
                if (region.has_objects() || !region.object_regions.empty() || !region.fields.empty() ||
                    !(region.declared_bytes || region.kind==RegionKind::Resource || byte_type(type)))
                    fail(span,"symbolic byte-range operation requires byte storage without overlapping typed objects");
                const bool relational=address.offset.low==0 && count_value.symbol && region.extent_symbol &&
                    state.proves_order(count_value.symbol,region.extent_symbol,false);
                const auto end=count.high_known?add(address.offset.low,count.high):std::optional<i64>{};
                if (relational || (end && extent.low_known && *end<=extent.low)) return;
                // Derive an actual caller precondition when a symbolic root
                // parameter size controls access to a known concrete buffer.
                if (state.infer_requirements && count_value.symbol && state.parameter_symbols.contains(count_value.symbol) &&
                    extent.low_known && extent.low>=address.offset.low) {
                    const auto limit=extent.low-address.offset.low;
                    if (!count.low_known || count.low>limit) fail(span,"byte count exceeds the accessible storage range");
                    state.require("argument "+std::to_string(state.parameter_symbols.at(count_value.symbol)+1)+" must not exceed "+
                        std::to_string(limit)+" bytes for this buffer",span);
                    auto refined=count;refined.high=limit;refined.high_known=true;
                    if (count.high_known) refined.high=std::min(refined.high,count.high);
                    state.intervals.insert_or_assign(count_value.symbol,refined);
                    return;
                }
                fail(span,"cannot prove the byte count fits within this storage range");
            };
            checked(first,fill||copy);if (!fill) checked(second,false);
            const auto count=state.interval(count_value);
            const auto root=[&](Id id) {
                while (state.regions.at(id).backing || state.regions.at(id).parent) {
                    const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
                }
                return id;
            };
            if (copy && !(count.exact() && count.low==0)) {
                const auto d=first.address.region,s=second.address.region;
                const auto dr=root(d),sr=root(s);
                if (d==s) {
                    const auto a=first.address.offset.low,b=second.address.offset.low;
                    if (!p.may_overlap && (!count.high_known || count.high>std::max(a,b)-std::min(a,b)))
                        fail(span,"copy ranges may overlap for the runtime byte count; use a non-overlapping range or memmove");
                } else {
                    const auto independent=[&](Id id) {
                        const auto& r=state.regions.at(id);
                        return r.kind!=RegionKind::Parameter && r.kind!=RegionKind::External && r.alive==Liveness::Live;
                    };
                    if (!(dr!=sr && independent(dr) && independent(sr)) && !state.disjoint.contains(pair(d,s))) {
                        const auto safe_symbolic_root=[&](Id id) {
                            const auto& r=state.regions.at(id);
                            return r.kind==RegionKind::Parameter || r.kind==RegionKind::Stack || r.kind==RegionKind::Resource || r.kind==RegionKind::Literal;
                        };
                        if (!(abstract(first)||abstract(second)) || !safe_symbolic_root(dr) || !safe_symbolic_root(sr))
                            fail(span,"cannot prove provenance of distinct byte ranges");
                        if (!p.may_overlap) state.require("copy arguments require disjoint byte ranges for the runtime byte count",span);
                        // Unknown abstract aliases may share contents; the
                        // write transition forgets all potentially affected facts.
                    }
                }
            }
            const auto require_initialized=[&](const Value& pointer) {
                const auto& region=state.regions.at(pointer.address.region);
                if (abstract(pointer) || region.initialized_all || (count.exact() && count.low==0)) return;
                for (const auto& range:region.initialized_ranges)
                    if (range.offset==pointer.address.offset.low && count_value.symbol && range.count_symbol==count_value.symbol) return;
                if (count.high_known && initialized_range(state,region,pointer.address,count.high)) return;
                // A bounded possible range can be checked against individual
                // initialized cells without guessing the actual runtime count.
                if (!count.high_known || count.high>4096)
                    fail(span,"cannot prove all bytes in the runtime source range are initialized");
                Type byte=region.object_type;
                if (const auto* cls=program.find(byte.class_type);cls && cls->array_element.class_type) byte=cls->array_element;
                if (!byte_type(byte)) for (const auto& cls:program.classes) if (cls.builtin_type==K::kw_u08) {byte={cls.id};break;}
                for (i64 i=0;i<count.high;++i) {
                    budget(span);auto address=pointer;address.address.offset=Interval::constant(pointer.address.offset.low+i);
                    (void)load(state,address,byte,span);
                }
            };
            if (!fill) require_initialized(second);
            if (!fill && !copy) require_initialized(first);
            if (fill || copy) {
                auto& region=state.regions.at(first.address.region);
                // Only byte storage reaches this path, so every write leaves
                // the affected bytes initialized. Forget possibly changed
                // values instead of conjuring a typed pointer representation.
                if (!(count.exact() && count.low==0)) {
                    region.cells.clear();region.symbolic_cells.clear();
                    if (region.initialized_ranges.size()>=256) region.initialized_ranges.erase(region.initialized_ranges.begin());
                    region.initialized_ranges.push_back({first.address.offset.low,count,count_value.symbol});
                    const auto extent=state.extent(region);
                    if (first.address.offset.low==0 && ((count_value.symbol && count_value.symbol==region.extent_symbol) ||
                        (count.low_known && extent.high_known && count.low>=extent.high))) region.initialized_all=true;
                    if (abstract(first)) for (auto& [id,other]:state.regions)
                        if (id!=first.address.region && other.kind==RegionKind::Parameter && !state.disjoint.contains(pair(id,first.address.region))) {
                            other.cells.clear();other.symbolic_cells.clear();
                        }
                }
            }
            Value result;
            if (fn.return_type.pointer_depth) {result=first;result.type=fn.return_type;}
            else {result.type=fn.return_type;result.range=numeric_type_range(result.type);result=state.remember(result);}
            state.effects.push_back(fill?"initialize symbolic byte range":copy?"copy initialized symbolic byte range":"compare initialized symbolic byte ranges");
            return single_outcome({std::move(state),std::move(result)});
        }
    }
    if (p.kind==Primitive::Kind::Fill || p.kind==Primitive::Kind::CompareBytes) {
        const bool fill=p.kind==Primitive::Kind::Fill;
        const auto first=args.at(p.address_parameter), second=args.at(p.source_parameter);
        const auto count_value=args.at(*p.extent_parameter);
        const auto count_range=state.interval(count_value);
        const auto is_parameter=[&](const Value& pointer) {
            const auto& address=pointer.address;
            return address.kind==AddressKind::Region && !address.sum_member && !address.offset_symbol && address.offset.exact() &&
                address.offset.low==0 && state.regions.at(address.region).kind==RegionKind::Parameter && !state.regions.at(address.region).initialization_forgotten && state.regions.at(address.region).parameter.has_value();
        };
        Value result;result.type=fn.return_type;result.range=numeric_type_range(result.type);
        const auto finish=[&]() {
            if (fill && fn.return_type.pointer_depth) {result=first;result.type=fn.return_type;}
            else result=state.remember(result);
            return single_outcome({std::move(state),std::move(result)});
        };
        if (state.infer_requirements && is_parameter(first) && (fill || is_parameter(second)) && count_range.low_known && count_range.low>=0) {
            const auto require_range=[&](const Value& pointer,bool write) {
                auto& region=state.regions.at(pointer.address.region);
                if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range)
                    fail(span,"byte range operation requires live non-null parameter storage");
                for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(pointer.address.region,killed))) {
                    state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,pointer.address.region),span);
                    state.disjoint.insert(pair(pointer.address.region,killed));
                }
                const auto amount=count_range.exact()?std::to_string(count_range.low):"symbol #"+std::to_string(count_value.symbol);
                state.require(describe_region(state,pointer.address.region)+" requires live "+(write?"writable":"readable initialized")+" representation of "+amount+" bytes",span);
                region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
            };
            require_range(first,fill);
            if (!fill) require_range(second,false);
            else for (auto& [id,region]:state.regions) if (region.kind==RegionKind::Parameter &&
                (id==first.address.region || !state.disjoint.contains(pair(id,first.address.region)))) {
                region.cells.clear();region.symbolic_cells.clear();
            }
            infer_byte_effect(first,second,count_value);
            state.effects.push_back(fill?"fill representation":"compare initialized representations");
            return finish();
        }
        if (!count_range.exact() || count_range.low<0 || count_range.low>4096)
            fail(span,"byte range operation requires a proved bounded exact count");
        const auto count=count_range.low;
        const auto check=[&](const Value& pointer,bool write) {
            const auto& address=pointer.address;
            if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low<0)
                fail(span,"byte range operation requires proved storage provenance");
            const auto& region=state.regions.at(address.region);
            const auto end=add(address.offset.low,count); const auto extent=state.extent(region);
            if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.discarded_range || !end ||
                !extent.low_known || *end>extent.low || (write?region.read_only:!region.readable))
                fail(span,"byte range operation is not proved in live accessible storage");
        };
        check(first,fill);if (!fill) check(second,false);
        Type byte;
        for (const auto& cls:program.classes) if (cls.builtin_type==K::kw_u08) {byte.class_type=cls.id;break;}
        if (!byte.class_type) fail(span,"byte type unavailable for range contract");
        Value value;value.type=byte;value.range=numeric_type_range(byte);
        if (fill) {
            const auto number=state.interval(second);
            if (number.exact()) value.range=Interval::constant(static_cast<u08>(number.low));
            value=state.remember(value);
        }
        bool equal=true;
        for(i64 index=0;index<count;++index) {
            budget(span);
            auto left=first;left.address.offset=Interval::constant(first.address.offset.low+index);
            if (fill) store(state,left,value,byte,span);
            else {
                auto right=second;right.address.offset=Interval::constant(second.address.offset.low+index);
                const auto a=load(state,left,byte,span),b=load(state,right,byte,span);
                if (equal) {
                    const auto x=state.interval(a),y=state.interval(b);
                    if (a.symbol && a.symbol==b.symbol) continue;
                    if (x.exact() && y.exact() && x.low==y.low) continue;
                    if (x.high_known && y.low_known && x.high<y.low)
                        result.range={std::numeric_limits<i32>::min(),-1};
                    else if (x.low_known && y.high_known && x.low>y.high)
                        result.range={1,std::numeric_limits<i32>::max()};
                    equal=false;
                }
            }
        }
        if (!fill && equal) result.range=Interval::constant(0);
        state.effects.push_back(fill?"fill byte representation":"compare initialized byte representations");
        return finish();
    }
    if (p.kind==Primitive::Kind::Copy) {
        const auto destination=args.at(p.address_parameter), source=args.at(p.source_parameter);
        const auto count_value=args.at(*p.extent_parameter);
        const auto length=state.interval(count_value);
        const auto symbolic_base=[&](const Value& pointer) {
            return pointer.address.kind==AddressKind::Region && !pointer.address.sum_member &&
                !pointer.address.offset_symbol && pointer.address.offset.exact() && pointer.address.offset.low==0 &&
                state.regions.at(pointer.address.region).kind==RegionKind::Parameter &&
                state.regions.at(pointer.address.region).parameter.has_value();
        };
        if (state.infer_requirements && symbolic_base(destination) && symbolic_base(source) && length.low_known && length.low>=0) {
            // Infer the exact relational obligation for callers. Actual calls
            // instantiate the transition using their concrete regions, rather
            // than trusting an invented postcondition about pointer bytes.
            const auto d=destination.address.region,s=source.address.region;
            const auto amount=length.exact()?std::to_string(length.low):"symbol #"+std::to_string(count_value.symbol);
            for (const auto& [id,write]:{std::pair{d,true},std::pair{s,false}}) {
                auto& region=state.regions.at(id);
                if (region.alive==Liveness::Dead || region.nullness==Nullness::Null || region.discarded_range)
                    fail(span,"copy requires a live non-null parameter region");
                for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(id,killed))) {
                    state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,id),span);
                    state.disjoint.insert(pair(id,killed));
                }
                state.require(describe_region(state,id)+" requires live "+(write?"writable":"readable initialized")+" representation of "+amount+" bytes",span);
                region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
            }
            if (!p.may_overlap && (!length.exact() || length.low!=0)) {
                if (d==s) fail(span,"copy source and destination overlap unless the count is proved zero");
                state.require("disjoint copy ranges of "+amount+" bytes: "+describe_region(state,d)+" and "+describe_region(state,s),span);
            }
            // Until the caller supplies the range and its precise typed
            // representation, do not manufacture initialization or pointer
            // provenance. Forget facts that an unresolved alias could change.
            for (auto& [id,region]:state.regions) if (region.kind==RegionKind::Parameter &&
                (id==d || !state.disjoint.contains(pair(id,d)))) {
                region.cells.clear();region.symbolic_cells.clear();
            }
            infer_byte_effect(destination,source,count_value);
            state.effects.push_back("copy representation into "+describe_region(state,d));
            Value result;
            if (fn.return_type.pointer_depth) {result=destination;result.type=fn.return_type;}
            return single_outcome({std::move(state),std::move(result)});
        }
        if (!length.exact() || length.low<0) fail(span,"copy requires a proved exact byte count");
        const auto count=length.low;
        const auto checked=[&](const Value& pointer,bool write)->const Region& {
            const auto& address=pointer.address;
            if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low<0)
                fail(span,"copy requires proved source and destination storage ranges");
            const auto& region=state.regions.at(address.region);
            auto end=add(address.offset.low,count);
            auto extent=state.extent(region);
            if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.discarded_range || !end ||
                !extent.low_known || *end>extent.low || (write?region.read_only:!region.readable))
                fail(span,"copy range is not proven live, in bounds and accessible");
            return region;
        };
        const auto& dst=checked(destination,true);
        const auto& src=checked(source,false);
        const auto d=destination.address.region,s=source.address.region;
        const auto root=[&](Id id) {
            while (state.regions.at(id).backing || state.regions.at(id).parent) {
                const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
            }
            return id;
        };
        if (d==s) {
            const auto a=destination.address.offset.low,b=source.address.offset.low;
            if (!p.may_overlap && count && a<b+count && b<a+count)
                fail(span,"copy source and destination overlap");
        } else {
            const auto independent=[&](Id id) {
                const auto& r=state.regions.at(id);
                return r.kind!=RegionKind::Parameter && r.kind!=RegionKind::External && r.alive==Liveness::Live;
            };
            const auto dr=root(d),sr=root(s);
            if (!(dr!=sr && independent(dr) && independent(sr)) && !state.disjoint.contains(pair(d,s)))
                fail(span,"copy ranges may alias without a proved overlap relationship");
        }
        const bool scalar_copy=dst.object_type==src.object_type && scalar(dst.object_type) &&
            destination.address.offset.low==0 && source.address.offset.low==0 && count==size(dst.object_type).value_or(-1) &&
            (dst.kind==RegionKind::Stack || dst.kind==RegionKind::Global) && (src.kind==RegionKind::Stack || src.kind==RegionKind::Global);
        if (scalar_copy) {
            // A complete typed copy preserves the semantic pointer value,
            // including provenance. It never creates a second allocation.
            const auto type=src.object_type;
            const auto value=load(state,source,type,span);
            store(state,destination,value,type,span);
        } else if (count) {
            if (count>4096) fail(span,"copy range needs a symbolic initialization proof beyond the bounded byte domain");
            Type byte;
            for (const auto& cls:program.classes) if (cls.builtin_type==K::kw_u08) {byte.class_type=cls.id;break;}
            if (!byte.class_type) fail(span,"byte type unavailable for copy contract");
            // Snapshot before stores, including the permitted-overlap case.
            std::vector<Value> values;
            for (i64 i=0;i<count;++i) {
                budget(span);
                auto pointer=source;pointer.address.offset=Interval::constant(source.address.offset.low+i);
                values.push_back(load(state,pointer,byte,span));
            }
            for (i64 i=0;i<count;++i) {
                budget(span);
                auto pointer=destination;pointer.address.offset=Interval::constant(destination.address.offset.low+i);
                store(state,pointer,values.at(static_cast<usize>(i)),byte,span);
            }
        }
        state.effects.push_back("copy initialized representation with preserved typed provenance");
        Value result;
        if (fn.return_type.pointer_depth) {result=destination;result.type=fn.return_type;}
        return single_outcome({std::move(state),std::move(result)});
    }
    if (p.kind == Primitive::Kind::Acquire) {
        const auto& length = args.at(*p.extent_parameter);
        auto extent = state.interval(length);
        if (!extent.low_known || extent.low < 0)
            fail(span, "acquisition size is not a proven nonnegative byte count");
        if (p.nonzero_extent && extent.low<=0)
            fail(span,"acquisition requires a proved nonzero byte count");
        auto alignment=p.alignment;
        Id alignment_symbol{};
        if (p.alignment_parameter) {
            const auto& requested=args.at(*p.alignment_parameter);
            const auto kind=builtin(requested.type);
            const auto pointer_size=program.target_layout.pointer_size;
            if (!positive_power_of_two(state,requested,kind,pointer_size))
                fail(span,"acquisition alignment must be proved a positive power of two");
            if (p.extent_multiple_of_alignment && !aligned_extent(state,length,requested,kind,pointer_size))
                fail(span,"acquisition byte count must be proved an exact multiple of its alignment");
            alignment=lower_power_of_two_alignment(state.interval(requested));
            alignment_symbol=requested.symbol;
        }
        std::vector<Outcome> outcomes;
        if (p.failure != Primitive::FailureKind::None) {
            auto failed = state;
            Value result; result.type = fn.return_type;
            result.address.kind = p.failure == Primitive::FailureKind::Null ? AddressKind::Null : AddressKind::Sentinel;
            failed.assumptions.push_back(p.family + " acquisition failed");
            outcomes.push_back({std::move(failed), result});
        }
        const auto id = state.fresh();
        Region region;
        region.kind = RegionKind::Resource; region.alive = Liveness::Live;
        region.nullness = p.nonnull ? Nullness::NonNull : Nullness::Unknown;
        region.read_only = !p.writable;
        region.readable = p.readable;
        region.owner_frame = caller_frame; region.family = p.family;
        region.extent = extent; region.extent_symbol = length.symbol;
        region.alignment=alignment;region.alignment_symbol=alignment_symbol;region.alignment_by_extent=p.alignment_by_extent;
        region.initialized_all = p.zero_initialized;
        state.regions.emplace(id, std::move(region));
        state.effects.push_back("acquire " + describe_region(state,id));
        Value result; result.type = fn.return_type; result.address = {AddressKind::Region,id,{0,0}};
        result = state.remember(result);
        outcomes.push_back({std::move(state), result});
        return outcomes;
    }
    // An infallible release has only its actual transition. A fallible
    // release must retain the pre-release state for the failure path.
    if (p.failure == Primitive::FailureKind::None) {
        release(state,p,args,span);
        return single_outcome({std::move(state),{}});
    }
    auto released = state;
    release(released,p,args,span);
    // The failed path inherits preconditions, not destruction effects.
    state.requirements = released.requirements;
    state.requirement_origins = released.requirement_origins;
    state.assumptions.push_back(p.family + " release failed");
    std::vector<Outcome> outcomes;
    statuses(outcomes,std::move(state),false);
    statuses(outcomes,std::move(released),true);
    return outcomes;
}

} // namespace intermediate::proof
