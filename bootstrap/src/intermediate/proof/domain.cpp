#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace intermediate::proof {

K Engine::builtin(Type type) const {
    if (type.pointer_depth) return K::none;
    const auto* cls = program.find(type.class_type);
    return cls ? cls->builtin_type : K::none;
}

std::optional<i64> Engine::native_size(Type type) const {
    if (type.pointer_depth) return static_cast<i64>(program.target_layout.pointer_size);
    if (!type.class_type || type.class_type.index()>=layouts.size() || !layouts[type.class_type.index()]) return {};
    const auto bytes=layouts[type.class_type.index()]->bytes;
    return bytes<=static_cast<u64>(std::numeric_limits<i64>::max())?std::optional<i64>(bytes):std::nullopt;
}
std::optional<i64> Engine::native_alignment(Type type) const {
    if (type.pointer_depth) return static_cast<i64>(program.target_layout.pointer_alignment);
    if (!type.class_type || type.class_type.index()>=layouts.size() || !layouts[type.class_type.index()]) return {};
    const auto alignment=layouts[type.class_type.index()]->alignment;
    return alignment<=static_cast<u64>(std::numeric_limits<i64>::max())?std::optional<i64>(alignment):std::nullopt;
}

std::optional<i64> Engine::proved_alignment(const State& state,const Region& region) const {
    if (!region.alignment) return {};
    if (region.alignment_symbol) {
        if (auto at=state.intervals.find(region.alignment_symbol);at!=state.intervals.end())
            return std::max(*region.alignment,lower_power_of_two_alignment(at->second));
        return region.alignment;
    }
    if (!region.alignment_by_extent) return region.alignment;
    // Weak allocation alignment guarantees any fundamental object that
    // fits in the requested extent, not the maximum for a tiny allocation.
    const auto extent=state.extent(region);
    if (!extent.low_known || extent.low<=0) return 1;
    i64 alignment=1;
    while (alignment<=*region.alignment/2 && alignment<=extent.low/2) alignment*=2;
    return alignment;
}

std::optional<i64> Engine::size(Type type) const {
    if (type.pointer_depth) return static_cast<i64>(program.target_layout.pointer_size);
    const auto* cls = program.find(type.class_type);
    if (!cls) return {};
    if (record(type)) return native_size(type);
    if (cls->array_element.class_type) {
        auto element = size(cls->array_element);
        if (!element || cls->array_count > static_cast<usize>(std::numeric_limits<i64>::max())) return {};
        return multiply_nonnegative(*element, static_cast<i64>(cls->array_count));
    }
    switch (builtin(type)) {
    case K::kw_bool: case K::kw_i08: case K::kw_u08: case K::kw_char: return 1;
    case K::kw_i16: case K::kw_u16: case K::kw_wchar: return 2;
    case K::kw_i32: case K::kw_u32: case K::kw_f32: case K::kw_dchar: return 4;
    case K::kw_i64: case K::kw_u64: case K::kw_f64: return 8;
    case K::kw_i128: case K::kw_u128: return 16;
    case K::kw_ptrdiff: case K::kw_usize: return static_cast<i64>(program.target_layout.pointer_size);
    default: return {};
    }
}

bool Engine::scalar(Type type) const {
    if (type.pointer_depth) return true;
    const auto* cls = program.find(type.class_type);
    return cls && !cls->array_element.class_type && cls->builtin_type!=K::none && cls->builtin_type!=K::kw_void;
}
// Non-overlapping records preserve semantic constituent identities even when
// the ABI uses padding, empty members or nested non-virtual base objects.
bool Engine::record(Type type) const {
    std::set<usize> visiting;
    const auto supported=[&](auto&& self,Type t)->bool {
        if (scalar(t)) return true;
        if (t.pointer_depth || t.reference_access) return false;
        const auto* cls=program.find(t.class_type);
        if (cls && cls->array_element.class_type) {
            if (!visiting.insert(t.class_type.index()).second) return false;
            const bool ok=cls->array_count==0 || self(self,cls->array_element);
            visiting.erase(t.class_type.index());
            return ok;
        }
        // A non-overlapping record can contain a semantic tagged union.
        // Its payload is not a second ordinary field: only the active
        // alternative can be accessed by the tagged-union model below.
        if (cls && cls->result_type && !cls->failure_transport) {
            if (!visiting.insert(t.class_type.index()).second) return false;
            const bool ok=std::all_of(cls->result_alternatives.begin(),cls->result_alternatives.end(),
                [&](Type alternative){return !alternative.reference_access &&
                    (builtin(alternative)==K::kw_void || self(self,alternative));});
            visiting.erase(t.class_type.index());
            return ok;
        }
        if (!cls || !cls->layout_complete || cls->incomplete || cls->untagged_union ||
            cls->result_type || cls->function_signature || cls->scoped_enum || cls->unscoped_enum ||
            (!cls->declaration.index && !cls->lambda_closure && !cls->initializer_list_element.class_type) || cls->array_element.class_type ||
            !cls->virtual_slots.empty() || cls->builtin_type!=K::none || !visiting.insert(t.class_type.index()).second) return false;
        const bool ok=std::all_of(cls->fields.begin(),cls->fields.end(),
            [&](const auto& field){return !field.type.reference_access && (cls->lambda_closure ? scalar(field.type) : self(self,field.type));});
        visiting.erase(t.class_type.index());
        return ok;
    };
    const auto* cls=program.find(type.class_type);
    return cls && !cls->result_type && !cls->array_element.class_type && !scalar(type) && supported(supported,type);
}
bool Engine::generated_sum_payload_record(Type type) const {
    // Match the narrow structural subset of the generated move lowering.
    // The lowering separately verifies that every selected move is defaulted
    // or compiler-generated; here check only the actual represented shape.
    usize nodes=0;
    const auto supported=[&](auto&& self,Type t,usize depth)->bool {
        if (++nodes>64 || depth>16 || t.reference_access) return false;
        if (scalar(t)) return true;
        const auto* cls=program.find(t.class_type);
        if (!cls || !cls->layout_complete || cls->incomplete || cls->untagged_union || cls->result_type ||
            cls->array_element.class_type || cls->function_signature || !cls->virtual_slots.empty() ||
            cls->builtin_type!=K::none || !record(t)) return false;
        for (const auto& field:cls->fields)
            if (!self(self,field.type,depth+1)) return false;
        return true;
    };
    return supported(supported,type,0);
}

void Engine::check_generated_sum_payload_destination(State& state,Id source,const Value& destination,Id frame,SourceSpan span,bool lexical_transfer) {
    const auto& address=destination.address;
    if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() ||
        address.offset.low!=0 || address.region==source || !destination.type.pointer_depth)
        fail(span,"generated nested payload relocation needs its actual distinct complete destination");
    const auto target=state.regions.find(address.region);
    const auto& original=state.regions.at(source);
    if (target==state.regions.end() || target->second.kind!=RegionKind::Stack || target->second.parent ||
        (lexical_transfer ? !target->second.lexical_replacement_storage : bool(target->second.backing)) ||
        target->second.owner_frame!=frame || !generated_sum_payload_record(original.object_type))
        fail(span,"generated nested payload relocation needs its actual live construction storage");
    // Equality of machine addresses alone is not evidence that relocation
    // preserved the same owned pointer capability. Compare its designation
    // identity (including every generation witness) and the function target.
    // Floating representations likewise require copied identity or exact bits,
    // not numerical comparison (NaNs and signed zeros differ there).
    const auto copied_scalar=[&](const Value& from,const Value& into) {
        if (from.type!=into.type) return false;
        const bool same_symbol=from.symbol && from.symbol==into.symbol;
        const auto token=[&](Id symbol) {
            return symbol && (state.native_window_classes.contains(symbol) || state.native_window_class_encodings.contains(symbol) ||
                state.native_scalar_resources.contains(symbol) || state.native_thread_observations.contains(symbol) ||
                state.pending_mutex_acquires.contains(symbol));
        };
        if ((token(from.symbol) || token(into.symbol)) && !same_symbol) return false;
        if (from.type.pointer_depth) {
            const auto& a=from.address;const auto& b=into.address;
            const bool same_prefix=(!a.prefix_origin && !b.prefix_origin) ||
                (a.prefix_origin && b.prefix_origin && *a.prefix_origin==*b.prefix_origin);
            if (from.function!=into.function || a.kind!=b.kind || a.region!=b.region || a.offset!=b.offset ||
                a.sum_member!=b.sum_member || a.sum_generation!=b.sum_generation || a.offset_symbol!=b.offset_symbol ||
                a.scalar_lifetime!=b.scalar_lifetime || a.scalar_origin!=b.scalar_origin || !same_prefix) return false;
            return same_symbol || a.kind==AddressKind::Null ||
                (a.kind==AddressKind::Region && (a.offset.exact() || a.offset_symbol)) || bool(from.function);
        }
        if (same_symbol) return true;
        if (from.float_bits && into.float_bits) return *from.float_bits==*into.float_bits;
        if (builtin(from.type)==K::kw_f32 || builtin(from.type)==K::kw_f64) return false;
        if (from.integer_bits && into.integer_bits) return *from.integer_bits==*into.integer_bits;
        const auto a=state.interval(from),b=state.interval(into);
        return a.exact() && b.exact() && a.low==b.low;
    };
    std::set<Id> sources,targets;
    usize nodes=0;
    const auto verify=[&](auto&& self,Id from,Id into,Type type,usize depth)->void {
        if (++nodes>64 || depth>16 || !sources.insert(from).second || !targets.insert(into).second ||
            sources.contains(into) || targets.contains(from))
            fail(span,"generated payload relocation requires distinct acyclic member identities");
        const auto from_at=state.regions.find(from),into_at=state.regions.find(into);
        if (from_at==state.regions.end() || into_at==state.regions.end())
            fail(span,"generated payload relocation has an absent source or destination member");
        const auto& before=from_at->second;const auto& after=into_at->second;
        const auto live=[&](const Region& object) {
            return object.alive==Liveness::Live && object.nullness==Nullness::NonNull && !object.storage_ended &&
                !object.discarded_range && !object.foreign_consumed && !object.declared_bytes && !object.has_objects() &&
                !object.occupant && !object.failure_released && object.owner_frame==frame && same_object_type(object.object_type,type);
        };
        if (lexical_transfer && (before.native_exposed || before.native_global_publication_blocked || before.read_only ||
            !before.possible_releases.empty() || before.placement_object || before.backing))
            fail(span,"transferred temporary must retain its exact unescaped owned member lifetimes");
        if (!live(before) || !live(after) || (from!=source && state.pending_relinquish.contains(from)) ||
            state.pending_relinquish.contains(into))
            fail(span,"generated payload relocation must preserve occupied member lifetimes and discharge only the matching source");
        if (scalar(type)) {
            const auto prior=before.cells.find(0),next=after.cells.find(0);
            if (!before.fields.empty() || !after.fields.empty() || prior==before.cells.end() || next==after.cells.end() ||
                !same_object_type(prior->second.type,type) || !same_object_type(next->second.type,type) ||
                !copied_scalar(prior->second.value,next->second.value))
                fail(span,"generated payload relocation destination must contain the actual transferred scalar member value");
            return;
        }
        const auto* cls=program.find(type.class_type);
        if (!cls || before.fields.size()!=cls->fields.size() || after.fields.size()!=cls->fields.size())
            fail(span,"generated payload relocation requires every occupied nested member at the actual destination");
        for (usize index=0;index<cls->fields.size();++index) {
            const auto old_member=before.fields.find(index),new_member=after.fields.find(index);
            if (old_member==before.fields.end() || new_member==after.fields.end() ||
                state.regions.at(old_member->second).parent!=from || state.regions.at(new_member->second).parent!=into)
                fail(span,"generated payload relocation must preserve the corresponding semantic nested member");
            self(self,old_member->second,new_member->second,cls->fields[index].type,depth+1);
        }
    };
    verify(verify,source,address.region,original.object_type,0);
}
bool Engine::structured_array(Type type) const {
    if (type.pointer_depth || type.reference_access) return false;
    const auto* cls=program.find(type.class_type);
    if (!cls || !cls->array_element.class_type || scalar(cls->array_element)) return false;
    return cls->array_count==0 || record(cls->array_element) || structured_array(cls->array_element) || size(cls->array_element).has_value();
}
Value Engine::array_element_address(State& state,const Value& pointer,Type array,usize index,SourceSpan span) {
    const auto* cls=program.find(array.class_type);
    if (!structured_array(array) || !cls || index>=cls->array_count || pointer.address.kind!=AddressKind::Region ||
        pointer.address.sum_member || pointer.address.offset_symbol || !pointer.address.offset.exact() || pointer.address.offset.low!=0)
        fail(span,"structured array access requires a proved element index and array provenance");
    auto& parent=state.regions.at(pointer.address.region);
    if ((parent.kind!=RegionKind::Stack && parent.kind!=RegionKind::Global) || parent.alive!=Liveness::Live ||
        !same_object_type(parent.object_type,array)) fail(span,"structured array access requires its live array lifetime");
    auto it=parent.fields.find(index);
    if (it==parent.fields.end()) {
        const auto id=state.fresh();
        Region child; child.kind=parent.kind; child.alive=Liveness::Live; child.nullness=Nullness::NonNull;
        child.parent=pointer.address.region; child.owner_frame=parent.owner_frame;
        child.object_type=cls->array_element; child.extent=Interval::constant(size(child.object_type).value_or(0));
        child.alignment=native_alignment(child.object_type);
        child.read_only=parent.read_only;
        state.regions.emplace(id,std::move(child));
        it=parent.fields.emplace(index,id).first;
    }
    Value result; result.type=cls->array_element; ++result.type.pointer_depth;
    result.address={AddressKind::Region,it->second,{0,0}};
    return state.remember(std::move(result));
}
void Engine::check_scalar_lifetime(const State& state,const Value& pointer,SourceSpan span) const {
    const auto& address=pointer.address;
    if (!address.scalar_lifetime) return;
    if (address.kind!=AddressKind::Region) fail(span,"scalar object designation has no backing provenance");
    const auto& region=state.regions.at(address.region);
    if (address.prefix_origin) {
        if (region.alive!=Liveness::Live || !region.typed_prefix)
            fail(span,"memory access uses an invalidated lifetime of a scalar prefix element");
        // Formation proved this origin live. Growth preserves all existing
        // origins, and every shrink records its exact retired interval.
        // Rechecking a numerically widened live-count bound would reject a
        // preserved alias despite its unchanged lifetime witness.
        for (const auto& retired:region.retired_prefixes) if (retired.generation>address.scalar_lifetime &&
            !affine_order(state,*address.prefix_origin,retired.first,true) &&
            !affine_order(state,retired.last,*address.prefix_origin))
            fail(span,"memory access uses an invalidated lifetime of a scalar prefix element");
        return;
    }
    const auto found=region.scalar_lifetimes.find(address.scalar_origin);
    if (region.alive!=Liveness::Live || found==region.scalar_lifetimes.end() || found->second!=address.scalar_lifetime)
        fail(span,"memory access uses an invalidated lifetime of a scalar placement object");
}

Value Engine::bind_scalar_lifetime(const State& state,Value pointer,Type type) const {
    auto& address=pointer.address;
    if (address.scalar_lifetime || !scalar(type) || address.kind!=AddressKind::Region || address.sum_member) return pointer;
    const auto& region=state.regions.at(address.region);
    if (region.alive!=Liveness::Live) return pointer;
    const auto width=size(type);
    if (region.typed_prefix && width && same_object_type(region.typed_prefix->type,type) &&
        typed_prefix_covers(state,region,address,*width)) {
        if (auto origin=typed_prefix_index(state,address,*width)) {
            address.scalar_lifetime=region.typed_prefix->generation;
            address.prefix_origin=std::make_shared<const AffineBound>(*origin);
            return pointer;
        }
    }
    if (address.offset_symbol || !address.offset.exact()) return pointer;
    const auto last=width?add(address.offset.low,*width):std::optional<i64>{};
    if (!last) return pointer;
    auto containing=region.scalar_lifetimes.upper_bound(address.offset.low);
    if (containing==region.scalar_lifetimes.begin()) return pointer;
    --containing;
    const auto found=region.objects.find(containing->first);
    if (found==region.objects.end()) return pointer;
    const auto extent=size(found->second);
    const auto end=extent?add(found->first,*extent):std::optional<i64>{};
    if (!end || *last>*end || (!same_object_type(found->second,type) && !byte_type(type))) return pointer;
    address.scalar_origin=containing->first;
    address.scalar_lifetime=containing->second;
    return pointer;
}

Value Engine::resolve_designation(const State& state,const Value& pointer,Type type) const {
    if (pointer.address.kind!=AddressKind::Region || pointer.address.offset_symbol ||
        !pointer.address.offset.exact()) return pointer;
    const auto& region=state.regions.at(pointer.address.region);
    if (pointer.address.sum_member) {
        const auto slot=*pointer.address.sum_member;
        if (!slot || pointer.address.offset.low!=0 || region.alive!=Liveness::Live ||
            region.sum_generation!=pointer.address.sum_generation || !region.cells.contains(0)) return pointer;
        const auto& sum=region.cells.at(0).value;
        const auto found=region.fields.find(slot);
        const auto* cls=program.find(region.object_type.class_type);
        if (!sum.alternative || *sum.alternative+1!=slot || !cls || !cls->result_type ||
            *sum.alternative>=cls->result_alternatives.size() ||
            !same_object_type(program.result_storage_type(region.object_type,*sum.alternative),type) || found==region.fields.end()) return pointer;
        const auto& object=state.regions.at(found->second);
        if (object.parent!=pointer.address.region || !same_object_type(object.object_type,type)) return pointer;
        // A materialized payload has one physical identity. A dead child
        // stays dead; access must never fall back to the old value snapshot.
        auto resolved=pointer;resolved.address={AddressKind::Region,found->second,{0,0}};return resolved;
    }
    if (!record(type)) return pointer;
    // Only storage-based designations may bind to the current overlay. An
    // old object identity, even after a cast, never acquires new provenance.
    if (region.backing || region.alive!=Liveness::Live) return pointer;
    auto found=region.object_regions.find(pointer.address.offset.low);
    if (found==region.object_regions.end()) return pointer;
    const auto& object=state.regions.at(found->second);
    if (object.alive!=Liveness::Live || !same_object_type(object.object_type,type)) return pointer;
    auto result=pointer;result.address={AddressKind::Region,found->second,{0,0}};
    return result;
}

Value Engine::field_address(State& state,const Value& designation,Type parent_type,usize slot,SourceSpan span) {
    auto pointer=resolve_designation(state,designation,parent_type);
    access(state,pointer,parent_type,false,span);
    if (pointer.address.sum_member) {
        // Field-wise observation of a class alternative establishes its
        // concrete subobject identity once, shared by every member alias.
        auto& parent=state.regions.at(pointer.address.region);
        const auto alternative=*pointer.address.sum_member;
        const auto width=size(parent_type);
        if (!alternative || !record(parent_type) || !width || parent.fields.contains(alternative) ||
            !parent.cells.at(0).value.payload)
            fail(span,"nested payload fields require their own checked object identity");
        const auto value=*parent.cells.at(0).value.payload;
        const auto id=state.fresh();
        Region object;object.kind=parent.kind;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
        object.parent=pointer.address.region;object.owner_frame=parent.owner_frame;object.object_type=parent_type;
        object.extent=Interval::constant(*width);object.alignment=native_alignment(parent_type);
        state.regions.emplace(id,std::move(object));
        parent.fields.emplace(alternative,id);
        pointer.address={AddressKind::Region,id,{0,0}};
        store(state,pointer,value,parent_type,span);
        state.regions.at(id).read_only=parent.read_only;
        // Newly established semantic field regions inherit read-only status.
        const auto inherit=[&](auto&& self,Id child)->void {
            auto& field=state.regions.at(child);field.read_only=parent.read_only;
            for (const auto& [slot,nested]:field.fields) self(self,nested);
        };
        inherit(inherit,id);
    }
    const auto* cls=program.find(parent_type.class_type);
    if (!record(parent_type) || !cls || slot>=cls->fields.size()) fail(span,"field index is not part of this class");
    auto& parent=state.regions.at(pointer.address.region);
    auto it=parent.fields.find(slot);
    const auto type=cls->fields.at(slot).type;
    if (it==parent.fields.end()) {
        const auto id=state.fresh();
        Region field; field.kind=parent.kind; field.alive=Liveness::Live;
        field.nullness=Nullness::NonNull; field.parent=pointer.address.region;
        field.owner_frame=parent.owner_frame; field.object_type=type;
        field.extent=Interval::constant(size(type).value_or(0));
        field.alignment=native_alignment(type);
        field.read_only=parent.read_only;
        field.parameter=parent.parameter;
        if (parent.parameter) {
            field.parameter_path=parent.parameter_path+"."+std::string(identifiers.find(cls->fields[slot].name));
            // An enclosing lifetime alone does not establish that a member
            // was not explicitly destroyed. Infer that member's requirement.
            field.alive=Liveness::Unknown;
        }
        state.regions.emplace(id,std::move(field));
        it=parent.fields.emplace(slot,id).first;
        // Exact nonoverlapping fields of one established object do not
        // alias merely because their containing object is a parameter.
        // This is a layout proof, never a statement about pointees stored
        // in two pointer-valued members or two unrelated receiver roots.
        if (cls->id.index()<layouts.size() && layouts[cls->id.index()] &&
            layouts[cls->id.index()]->field_offsets.size()==cls->fields.size()) {
            const auto& offsets=layouts[cls->id.index()]->field_offsets;
            const auto width=size(type);
            const auto start=offsets[slot];
            if (width && *width>0) for (const auto& [other_slot,other_id]:parent.fields) {
                if (other_slot==slot || other_slot>=cls->fields.size()) continue;
                const auto other_width=size(cls->fields[other_slot].type);
                const auto other_start=offsets[other_slot];
                if (!other_width || *other_width<=0) continue;
                if ((start<=other_start && static_cast<u64>(*width)<=other_start-start) ||
                    (other_start<=start && static_cast<u64>(*other_width)<=start-other_start)) {
                    // Materialization order must not matter: a previously
                    // established sibling may already have nested fields.
                    // Every actual semantic descendant is inside that
                    // disjoint member range (not a pointee stored there).
                    const auto separate=[&](auto&& self,Id sibling)->void {
                        state.disjoint.insert(pair(id,sibling));
                        for (const auto& [slot,child]:state.regions.at(sibling).fields) self(self,child);
                    };
                    separate(separate,other_id);
                }
            }
        }
        std::vector<Id> distinct;
        for (const auto& [a,b]:state.disjoint) {
            if (a==pointer.address.region) distinct.push_back(b);
            else if (b==pointer.address.region) distinct.push_back(a);
        }
        for (auto other:distinct) state.disjoint.insert(pair(id,other));
    }
    Value out;out.type=type;++out.type.pointer_depth;
    out.address={AddressKind::Region,it->second,{0,0}};
    return state.remember(std::move(out));
}
bool Engine::contextual(const Function& fn) const {
    return std::any_of(fn.parameters.begin(),fn.parameters.end(),[&](const auto& parameter){
        auto type=parameter.type;
        if (type.reference_access==3) return true;
        if (type.pointer_depth) type.remove_pointers();
        type.reference_access=0;
        return record(type);
    });
}
void Engine::native_retained_storage(State& state,Id id,bool write,bool lifetime,SourceSpan span,AccessMode mode) {
    const auto& startup=state.regions.at(id);
    if (startup.native_entry_argv_count || startup.native_entry_string_source) {
        if (write || lifetime) fail(span,"native executable argument storage is borrowed readonly startup input, not owned mutable storage");
        if (startup.native_entry_argv_invalidated || startup.native_exposed || startup.native_global_publication_blocked)
            fail(span,"native executable argument storage escaped its readonly startup contract");
        if (startup.native_entry_string_source) {
            const auto vector=state.regions.find(startup.native_entry_string_source);
            if (vector==state.regions.end() || !vector->second.native_entry_argv_count || vector->second.native_entry_argv_invalidated || vector->second.native_exposed ||
                vector->second.native_global_publication_blocked)
                fail(span,"native executable argument string lost its original readonly argv contract");
        }
    }
    if (state.regions.at(id).native_opaque && mode!=AccessMode::NativeOpaque)
        fail(span,"ordinary memory access cannot bypass a live native opaque object lifetime");
    if (!write && !lifetime) return;
    const auto contains=[&](Id ancestor,Id child) {
        while (child) {
            if (ancestor==child) return true;
            const auto& region=state.regions.at(child);
            child=region.parent?region.parent:region.backing;
        }
        return false;
    };
    for (const auto& [owner_id,owner]:state.regions) if (owner.alive==Liveness::Live && owner.native_opaque) {
        for (auto retained:owner.native_opaque->retained_storage)
            if (contains(id,retained) || contains(retained,id))
                fail(span,"mutation or lifetime end conflicts with storage retained by a live native opaque object");
        for (auto retained:owner.native_opaque->retained_handles)
            if (id==retained)
                fail(span,"handle mutation or release conflicts with a live native opaque object's retained handle");
    }
}

bool Engine::valid_integral_array_run(Type array,const Value::IntegralArrayRun& run) const {
    const auto* cls=program.find(array.class_type);
    if (!cls || array.pointer_depth || array.reference_access || !cls->array_element.class_type ||
        cls->array_element.pointer_depth || cls->array_element.reference_access ||
        !integer_width(builtin(cls->array_element),program.target_layout.pointer_size) ||
        cls->array_count>static_cast<usize>(std::numeric_limits<i64>::max()) ||
        run.first_index<0 || run.first_index>=static_cast<i64>(cls->array_count) ||
        run.index_step<=0 || run.count<=0 || run.first_value<0 || run.value_step<0) return false;
    const auto indexes=multiply_nonnegative(run.count-1,run.index_step);
    const auto values=multiply_nonnegative(run.count-1,run.value_step);
    const auto last_value=values?add(run.first_value,*values):std::optional<i64>{};
    return indexes && *indexes<=run.first_index && last_value &&
        within_math(MathRange{math_integer(run.first_value),math_integer(*last_value)},
            integer_domain(builtin(cls->array_element),integer_width(builtin(cls->array_element),
                program.target_layout.pointer_size)));
}

std::optional<i64> Engine::integral_array_run_value(Type array,const Value::IntegralArrayRun& run,i64 index) const {
    if (!valid_integral_array_run(array,run) || index<0 || index>run.first_index) return {};
    const auto displacement=run.first_index-index;
    if (displacement%run.index_step) return {};
    const auto t=displacement/run.index_step;
    if (t>=run.count) return {};
    const auto change=multiply_nonnegative(t,run.value_step);
    return change?add(run.first_value,*change):std::optional<i64>{};
}

bool Engine::compact_integral_array_storage(const State& state,const Region& region) const {
    const auto* cls=program.find(region.object_type.class_type);
    const auto width=size(region.object_type),alignment=native_alignment(region.object_type);
    // Initial version: exact complete frame-local scalar arrays only.
    // No parent/backing/placement/native observer can reinterpret the
    // marker as a different object or mutate it through hidden authority.
    return !state.compact_array_unknown_observer && !region.compact_array_blocked &&
        region.kind==RegionKind::Stack && region.alive==Liveness::Live &&
        region.nullness==Nullness::NonNull && region.storage_frame && region.owner_frame==region.storage_frame &&
        !region.parent && !region.backing && !region.occupant && !region.placement_object && !region.storage_ended &&
        !region.discarded_range && !region.foreign_consumed && !region.declared_bytes && !region.has_objects() &&
        !region.native_exposed && !region.native_global_publication_blocked && !region.native_opaque &&
        !region.native_module_lease && !region.borrowed_value && !region.initialization_forgotten &&
        !region.parameter && !region.failure_storage && !region.object_type.reference_access &&
        region.fields.empty() && region.ended_objects.empty() && region.scalar_lifetimes.empty() &&
        region.object_regions.empty() && region.retired_prefixes.empty() && !region.retired_typed_prefix &&
        region.possible_releases.empty() && cls && !region.object_type.pointer_depth &&
        cls->array_element.class_type && !cls->array_element.pointer_depth && !cls->array_element.reference_access &&
        integer_width(builtin(cls->array_element),program.target_layout.pointer_size) &&
        width && region.extent.exact() && region.extent.low==*width && alignment &&
        region.alignment && *region.alignment>=*alignment;
}

void Engine::check_complete_integral_array_access(State& state,const Value& pointer,Type array,
    bool write,SourceSpan span,AccessMode mode) {
    const auto* cls=program.find(array.class_type);
    if (!cls || !cls->array_count || !cls->array_element.class_type || cls->array_element.pointer_depth ||
        cls->array_element.reference_access ||
        !integer_width(builtin(cls->array_element),program.target_layout.pointer_size))
        return; // unrelated existing aggregate domains keep their own checks
    const auto width=size(array),stride=size(cls->array_element);
    const auto alignment=native_alignment(cls->array_element);
    const auto count=cls->array_count;
    const auto bytes=stride && *stride>0 && count<=static_cast<usize>(std::numeric_limits<i64>::max())?
        multiply_nonnegative(static_cast<i64>(count),*stride):std::optional<i64>{};
    const auto& address=pointer.address;
    if (!width || !bytes || *bytes!=*width || native_size(array)!=width || native_size(cls->array_element)!=stride || !alignment ||
        address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
        address.scalar_lifetime || address.prefix_origin || !address.offset.exact() || address.offset.low!=0)
        fail(span,"complete integral array access requires its actual exact layout and designation");
    const auto& region=state.regions.at(address.region);
    // Exact aggregate transfer must never hide an independently placed or
    // ended element. Endpoint checks are sufficient only for this single
    // homogeneous complete object; interior lifetimes cannot differ.
    if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) ||
        region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
        !same_object_type(region.object_type,array) || region.storage_ended ||
        region.discarded_range || region.foreign_consumed || region.declared_bytes ||
        region.has_objects() || !region.ended_objects.empty() || !region.scalar_lifetimes.empty() ||
        !region.fields.empty() || !region.object_regions.empty() || region.typed_prefix ||
        region.retired_typed_prefix || !region.retired_prefixes.empty() ||
        region.occupant || region.placement_object || region.backing ||
        !region.alignment || *region.alignment<*alignment ||
        !region.possible_releases.empty() || !covered(state,region,address,*width))
        fail(span,"complete integral array access requires live homogeneous full-range storage");
    // Run the existing actual scalar access gate on the exact first and
    // final objects. This retains thread access, accessible enclosing
    // lifetime, read/write permission, alignment and provenance checks.
    auto endpoint=pointer;
    endpoint.type=cls->array_element;++endpoint.type.pointer_depth;
    access(state,endpoint,cls->array_element,write,span,mode);
    if (count>1) {
        endpoint.address.offset=Interval::constant(*bytes-*stride);
        access(state,endpoint,cls->array_element,write,span,mode);
    }
}

const Value* Engine::compact_integral_array(const State& state,const Region& region) const {
    if (!region.initialized_all || region.cells.size()!=1 || !region.symbolic_cells.empty() ||
        !compact_integral_array_storage(state,region)) return nullptr;
    const auto marker=region.cells.find(0);
    if (marker==region.cells.end() || marker->second.type!=region.object_type ||
        marker->second.value.type!=region.object_type || !marker->second.value.array_initialized ||
        !marker->second.value.integral_array_run ||
        !valid_integral_array_run(region.object_type,*marker->second.value.integral_array_run))
        return nullptr;
    const auto& value=marker->second.value;
    if (value.array_elements) {
        const auto* cls=program.find(region.object_type.class_type);
        const auto width=size(cls->array_element);
        if (!width || *width<=0 || value.array_elements->size()>Value::IntegralArrayRun::override_limit) return nullptr;
        for (const auto& [offset,element]:*value.array_elements)
            if (offset<0 || offset%*width || offset/ *width>=static_cast<i64>(cls->array_count) ||
                !same_object_type(element.type,cls->array_element) || element.type.pointer_depth ||
                element.address.kind!=AddressKind::Unknown || element.function ||
                element.payload || element.record_elements || element.array_elements || element.integral_array_run)
                return nullptr;
    }
    return &value;
}

void Engine::thread_access(State& state,Id id,bool write,SourceSpan span,bool lifetime,AccessMode mode) {
    if (lifetime && state.native_window_callback_loans.contains(id))
        fail(span,"native window callback cannot end its retained owner lifetime before returning");
    native_retained_storage(state,id,write,lifetime,span,mode);
    if (state.regions.at(id).all_ones_address.value_or(false))
        fail(span,"memory access uses an all-ones native address sentinel");
    const auto access_kind=state.regions.at(id).kind;
    if ((write || lifetime) && (access_kind==RegionKind::Parameter || access_kind==RegionKind::Global || access_kind==RegionKind::External))
        state.quantified_read_ok=false;
    // Every ordinary write/lifetime transfer passes through this gate,
    // including typed-prefix changes and direct destruction/relocation paths.
    // A native borrowed address is not assumed disjoint from that storage.
    if (write || lifetime) {
        invalidate_native_borrow_aliases(state,id,span);
        // Compact exact values are an actual whole-array typed cell. Drop
        // it centrally on any write/lifetime access as well as ordinary
        // overlap erasure, including modeled native writes.
        auto& cells=state.regions.at(id).cells;
        if (const auto marker=cells.find(0);marker!=cells.end() && marker->second.value.integral_array_run)
            cells.erase(marker);
    }
    if (state.independent_library_globals && (write || lifetime) && state.regions.at(id).kind==RegionKind::Global) {
        if (state.regions.at(id).read_only)
            fail(span,"independent library entry cannot change immutable global storage or its lifetime");
        if (lifetime)
            fail(span,"independent library entry cannot end or replace a retained global lifetime");
    }
    auto root=id;
    while (state.regions.at(root).backing || state.regions.at(root).parent) {
        const auto& region=state.regions.at(root);
        root=region.backing?region.backing:region.parent;
    }
    if ((write || lifetime) && root!=id) {
        auto& cells=state.regions.at(root).cells;
        if (const auto marker=cells.find(0);marker!=cells.end() && marker->second.value.integral_array_run)
            cells.erase(marker);
    }
    const auto protected_region=state.protected_by.find(root);
    const auto mutex=state.mutexes.find(root);
    if (protected_region!=state.protected_by.end() || mutex!=state.mutexes.end()) {
        const auto guard=protected_region!=state.protected_by.end()?protected_region->second:root;
        if (state.child_first_id && root<state.child_first_id && !state.child_shared_mutex_regions.contains(root))
            fail(span,"child has no permission to this mutex-associated region");
        if (lifetime) {
            for (auto pending=state.pending_mutex_acquires.begin();pending!=state.pending_mutex_acquires.end();) {
                if (pending->second==guard) {
                    const auto range=state.interval(state.symbols.at(pending->first));
                    if (range.low_known && range.low>0) {pending=state.pending_mutex_acquires.erase(pending);continue;}
                }
                ++pending;
            }
            if (state.shared_mutex_region(root) || state.shared_mutex_region(guard) || state.held_mutexes.contains(guard) ||
                std::any_of(state.pending_mutex_acquires.begin(),state.pending_mutex_acquires.end(),[&](const auto& pending){return pending.second==guard;}))
                fail(span,"mutex-associated lifetime cannot end while permission or sharing is outstanding");
            // With no sharing/acquisition left, ordinary physical lifetime
            // end retires the association; it never creates another owner.
            if (mutex!=state.mutexes.end()) {
                for (auto object:mutex->second.protected_regions) state.protected_by.erase(object);
                state.mutexes.erase(mutex);
            } else {
                state.mutexes.at(guard).protected_regions.erase(root);
                state.protected_by.erase(protected_region);
            }
            return;
        }
        if (mode==AccessMode::Binding) return;
        if (mutex!=state.mutexes.end()) {
            if (mode!=AccessMode::Atomic)
                fail(span,"registered mutex word may only be accessed by its checked atomic protocol");
        } else if (!state.held_mutexes.contains(guard))
            fail(span,"access to protected region requires this thread's exclusive mutex permission");
        return;
    }
    if (!state.child_first_id && !state.has_children()) return;
    if (state.child_first_id) {
        const auto& shared=state.regions.at(root);
        if (shared.kind==RegionKind::Literal && shared.read_only && !write && !lifetime) return;
        if (root>=state.child_first_id) return;
        if (state.child_graph_roots.contains(root) && state.child_graph_regions.contains(id)) return;
        if (root!=state.child_context || id!=root || lifetime)
            fail(span,"child accessed storage outside its supported scalar context");
        // Binding a reference proves it designates live storage, but does
        // not itself read or write bytes. The called body must prove its
        // actual access mode on each path.
        if (mode==AccessMode::Binding) return;
        if (mode==AccessMode::Atomic) {
            if (state.child_reads || state.child_writes)
                fail(span,"mixed atomic and ordinary accesses to shared thread context");
            if (write) state.child_atomic_writes=true; else state.child_atomic_reads=true;
        } else {
            if (state.child_atomic_reads || state.child_atomic_writes)
                fail(span,"mixed atomic and ordinary accesses to shared thread context");
            if (write) state.child_writes=true; else state.child_reads=true;
        }
        return;
    }
    const auto kind=state.regions.at(root).kind;
    if (kind==RegionKind::External || kind==RegionKind::Parameter)
        fail(span,"access with unresolved provenance while a child thread is active");
    for (const auto& current:state.children) {
        const auto& child=*current;
        if (child.graph_roots.contains(root)) {
            try {fail(span,"access conflicts with an outstanding child thread holding exclusive heap context; wait for successful join before this operation");}
            catch (Failure& failure) {failure.error.add_label(child.spawn_span,"heap context handed to child here");throw;}
        }
        if (root==child.context && mode==AccessMode::Binding && !lifetime) continue;
        if (root==child.context) {
            if (mode==AccessMode::Atomic && (child.reads || child.writes))
                fail(span,"mixed atomic and ordinary accesses to shared thread context");
            if (mode!=AccessMode::Atomic && (child.atomic_reads || child.atomic_writes))
                fail(span,lifetime?"shared atomic context lifetime cannot end while child is outstanding":
                    "mixed atomic and ordinary accesses to shared thread context");
        }
        if (root==child.context && (child.reads || child.writes) && (write || lifetime || child.writes)) {
            const std::string action=lifetime?"lifetime-ending":write?"write":"read";
            try {fail(span,action+" access conflicts with an outstanding child thread that "+(child.writes?"writes":"reads")+" the same object; wait for successful join before this operation");}
            catch (Failure& failure) {failure.error.add_label(child.spawn_span,"child started here");throw;}
        }
    }
}
void Engine::end_stack(State& state,Id id,SourceSpan span) {
    thread_access(state,id,true,span,true);
    auto& region=state.regions.at(id);
    for (const auto& [index,field]:region.fields) end_stack(state,field,span);
    region.alive=Liveness::Dead;
    region.cells.clear(); region.symbolic_cells.clear(); region.initialized_ranges.clear();
}
bool Engine::byte_type(Type type) const {
    return !type.pointer_depth && (builtin(type) == K::kw_u08 || builtin(type) == K::kw_i08 || builtin(type) == K::kw_char);
}

Interval Engine::numeric_type_range(Type type) const {
    switch (builtin(type)) {
    case K::kw_bool: return {0, 1};
    case K::kw_i08: return {-128, 127};
    case K::kw_u08: case K::kw_char: return {0, 255};
    case K::kw_i16: return {-32768, 32767};
    case K::kw_u16: case K::kw_wchar: return {0, 65535};
    case K::kw_i32: return {std::numeric_limits<i32>::min(), std::numeric_limits<i32>::max()};
    case K::kw_i64: return {std::numeric_limits<i64>::min(), std::numeric_limits<i64>::max()};
    case K::kw_ptrdiff: return program.target_layout.pointer_size == 8
        ? Interval{std::numeric_limits<i64>::min(),std::numeric_limits<i64>::max()}
        : Interval{std::numeric_limits<i32>::min(),std::numeric_limits<i32>::max()};
    case K::kw_u32: case K::kw_dchar: return {0, std::numeric_limits<u32>::max()};
    case K::kw_usize: case K::kw_u64: case K::kw_u128: return {0, std::numeric_limits<i64>::max(), true, false};
    default: return {};
    }
}

std::string Engine::describe_region(const State& state, Id id) const {
    const auto& region = state.regions.at(id);
    if (region.parameter) return "parameter " + std::to_string(*region.parameter + 1)+region.parameter_path;
    const char* kind = region.kind == RegionKind::Stack ? "stack" :
        region.kind == RegionKind::Resource ? "resource" : region.kind == RegionKind::Global ? "global" :
        region.kind == RegionKind::External ? "external-address" : "literal";
    return std::string(kind) + " #" + std::to_string(id) +
        (region.family.empty() ? "" : " (" + region.family + ")");
}

std::string Engine::describe(const State& state, const Value& value) const {
    if (value.alternative) return "result alternative " + std::to_string(*value.alternative) +
        (value.payload ? ": " + describe(state,*value.payload) : "");
    if (value.function) return "known function " + std::string(identifiers.find(program.find(value.function)->name));
    if (value.type.pointer_depth) {
        switch (value.address.kind) {
        case AddressKind::Null: return "null";
        case AddressKind::Sentinel: return "failure sentinel (-1)";
        case AddressKind::Unknown: return "unproven address";
        case AddressKind::Region: {
            const auto& region = state.regions.at(value.address.region);
            const auto live = region.alive == Liveness::Live ? "live" :
                region.alive == Liveness::Dead ? "dead" : "lifetime unknown";
            const auto offset = value.address.offset;
            return describe_region(state, value.address.region) + " " + live +
                " offset [" + std::to_string(offset.low) + ", " + std::to_string(offset.high) +
                "], extent [" + std::to_string(state.extent(region).low) + ", " +
                std::to_string(state.extent(region).high) + "]";
        }
        }
    }
    const auto interval = state.interval(value);
    return interval.exact() ? std::to_string(interval.low) :
        "[" + (interval.low_known ? std::to_string(interval.low) : std::string("?")) + ", " +
        (interval.high_known ? std::to_string(interval.high) : std::string("?")) + "]";
}

// Physical pointer slots retain their declared nested access capabilities.
// A read may safely weaken qualification, but a write must preserve the
// exact designated pointer type seen by every other alias.
static bool compatible_scalar_object(Type actual,Type requested,bool write) {
    if (!same_object_type(actual,requested)) return false;
    if (!requested.pointer_depth) return true;
    return write ? actual.mutable_pointers==requested.mutable_pointers :
        actual.permits_pointer_qualification(requested);
}

void Engine::access(State& state, const Value& designation, Type type, bool write, SourceSpan span, AccessMode mode) {
    check_scalar_lifetime(state,designation,span);
    const auto pointer=resolve_designation(state,designation,type);
    if (pointer.address.kind==AddressKind::Region) {
        if (state.regions.at(pointer.address.region).native_module_lease)
            fail(span,"native module lease is an ownership token, not Cinnabar storage");
        thread_access(state,pointer.address.region,write,span,false,mode);
        if (state.quantified_read_input(pointer.address.region) && (!state.quantified_read_ok || write))
            fail(span,"quantified input read requires unchanged incoming memory");
        // Field pointers do not outlive their complete object. Releases of
        // potentially aliased abstract roots remain caller requirements.
        const auto& designated=state.regions.at(pointer.address.region);
        for (auto ancestor=designated.parent;ancestor;ancestor=state.regions.at(ancestor).parent) {
            const auto& owner=state.regions.at(ancestor);
            if ((owner.alive==Liveness::Dead || owner.discarded_range) &&
                designated.alive!=Liveness::Dead && !designated.discarded_range) {
                try { fail(span,"memory access uses an invalidated lifetime of the enclosing object"); }
                catch (Failure& failure) {
                    if (owner.invalidating_call.file) failure.error.add_label(owner.invalidating_call,"lifetime invalidated by this call");
                    else if (owner.explicit_end_origin.file) failure.error.add_label(owner.explicit_end_origin,"lifetime ended by this operation");
                    throw;
                }
            }
            if (owner.kind==RegionKind::Parameter) for (auto killed:owner.possible_releases)
                if (!state.disjoint.contains(pair(ancestor,killed))) {
                    if (!state.infer_requirements) fail(span,"enclosing object may have been invalidated by an aliased release");
                    state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,ancestor),span);
                    state.disjoint.insert(pair(ancestor,killed));
                }
        }
    }
    if (pointer.address.sum_member) {
        if (pointer.address.kind!=AddressKind::Region)
            fail(span,"tagged-union member requires its parent storage");
        const auto& storage=state.regions.at(pointer.address.region);
        auto parent=pointer;
        parent.address.sum_member.reset();
        access(state,parent,storage.object_type,write,span);
        if (pointer.address.sum_generation!=storage.sum_generation ||
            !storage.cells.contains(0) || !storage.cells.at(0).value.alternative)
            fail(span,"tagged-union member pointer has an invalidated lifetime");
        const auto& sum=storage.cells.at(0).value;
        if (*pointer.address.sum_member==0) {
            if (write || (builtin(type)!=K::kw_u32 && builtin(type)!=K::kw_i32))
                fail(span,"tag access requires its actual read-only tag type");
        } else if (*pointer.address.sum_member!=*sum.alternative+1 || !sum.payload ||
            !compatible_scalar_object(sum.payload->type,type,write))
            fail(span,"tagged-union member pointer does not designate the active payload");
        return;
    }
    const auto* sum_class=program.find(type.class_type);
    if (!type.pointer_depth && !type.reference_access && sum_class && sum_class->result_type) {
        if (pointer.address.kind!=AddressKind::Region || pointer.address.offset_symbol ||
            !pointer.address.offset.exact() || pointer.address.offset.low!=0)
            fail(span,"tagged result access requires intact designated storage");
        const auto& region=state.regions.at(pointer.address.region);
        if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) ||
            region.alive!=Liveness::Live || region.discarded_range ||
            !same_object_type(region.object_type,type))
            fail(span,"tagged result access requires a live object of its exact type");
        if (write && region.read_only) fail(span,"write requires writable storage");
        return;
    }
    if (record(type)) {
        const auto* cls=program.find(type.class_type);
        const auto name=cls?std::string(identifiers.find(cls->name)):std::string("class");
        if (pointer.address.kind==AddressKind::Null) fail(span,"cannot access '"+name+"' through a null pointer");
        if (pointer.address.kind==AddressKind::Sentinel) fail(span,"cannot access '"+name+"' through a failure result");
        if (pointer.address.kind!=AddressKind::Region) fail(span,"cannot prove that this pointer refers to a constructed '"+name+"' object");
        if (pointer.address.offset_symbol || !pointer.address.offset.exact() || pointer.address.offset.low!=0)
            fail(span,"pointer does not provably address the start of a '"+name+"' object");
        auto& region=state.regions.at(pointer.address.region);
        if (region.alive==Liveness::Dead) {
            try {fail(span,"class access uses an invalidated lifetime: "+describe_region(state,pointer.address.region));}
            catch (Failure& failure) {
                if (region.invalidating_call.file) failure.error.add_label(region.invalidating_call,"lifetime invalidated by this call");
                else if (region.explicit_end_origin.file) failure.error.add_label(region.explicit_end_origin,"lifetime ended by this operation");
                throw;
            }
        }
        if (region.nullness==Nullness::Null) fail(span,"cannot access '"+name+"' through a null pointer on this path");
        if (region.kind==RegionKind::Parameter) {
            // Private/source function inference may ask its caller for a
            // real typed lifetime. This is not an exported unconditional
            // guarantee, and each concrete call still replays the body.
            const bool established_loop_input=!state.loop_read_bounds.empty() && !write &&
                region.parameter_typed_lifetime && region.alive==Liveness::Live && region.nullness==Nullness::NonNull &&
                std::all_of(region.possible_releases.begin(),region.possible_releases.end(),[&](Id killed){
                    return state.disjoint.contains(pair(pointer.address.region,killed));});
            const bool quantified_member=!write && !state.loop_read_bounds.empty() &&
                state.quantified_read_input(pointer.address.region) &&
                std::all_of(region.possible_releases.begin(),region.possible_releases.end(),[&](Id killed) {
                    return state.disjoint.contains(pair(pointer.address.region,killed));
                });
            if ((!state.infer_requirements && !established_loop_input && !quantified_member) || !region.parameter || !same_object_type(region.object_type,type))
                fail(span,"cannot prove that the argument refers to a live '"+name+"' object");
            for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(pointer.address.region,killed))) {
                state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+describe_region(state,pointer.address.region),span);
                state.disjoint.insert(pair(pointer.address.region,killed));
            }
            if (!region.parameter_typed_lifetime) {
                state.require(describe_region(state,pointer.address.region)+" must designate a live '"+name+"' object",span);
                region.parameter_typed_lifetime=true;
                region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
                region.extent=Interval::constant(size(type).value_or(0));region.alignment=native_alignment(type);
            }
            if (write && region.read_only) fail(span,"write requires writable storage");
            return;
        }
        if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) || region.alive!=Liveness::Live)
            fail(span,"no live constructed '"+name+"' object is known at this address");
        if (!same_object_type(region.object_type,type)) {
            const auto* actual=program.find(region.object_type.class_type);
            fail(span,"cannot access storage as '"+name+"'; it contains '"+(actual?std::string(identifiers.find(actual->name)):std::string("another type"))+"'");
        }
        if (write && region.read_only) fail(span,"write requires writable storage");
        return;
    }
    const auto width = size(type);
    if (!width || !scalar(type)) fail(span, "memory access has no supported object-lifetime proof");
    if (pointer.address.kind != AddressKind::Region)
        fail_input_predicate(state,designation,span,"memory access requires a live region; " + describe(state,pointer) + " has no such proof",
            "pointer must designate live storage for the accessed object",
            "Check for nullptr and pass the address of a live object or valid backing storage before this call.");
    auto& region = state.regions.at(pointer.address.region);
    if (region.class_tail) fail(span,"raw memory access cannot bypass a summarized class lifetime range");
    const auto offset = region.terminated_string && pointer.address.offset_symbol
        ? state.interval(state.symbols.at(pointer.address.offset_symbol)) : pointer.address.offset;
    const auto end = offset.bounded() ? add(offset.high, *width) : std::optional<i64>{};
    const auto offset_kind=pointer.address.offset_symbol && state.symbols.contains(pointer.address.offset_symbol)
        ? builtin(state.symbols.at(pointer.address.offset_symbol).type):K::none;
    const bool offset_nonnegative=(offset.low_known && offset.low>=0) ||
        (integer_width(offset_kind,program.target_layout.pointer_size) && !signed_integer_kind(offset_kind));
    const bool terminated_bound=region.terminated_string && pointer.address.offset_symbol &&
        offset_nonnegative && *width==1 &&
        state.proves_order(pointer.address.offset_symbol,region.terminated_string->length,false);
    const auto loop_bound=!write && !type.pointer_depth?inferred_loop_read_bound(state,region,pointer.address,*width):std::optional<AffineBound>{};
    const bool infer_symbolic = region.kind==RegionKind::Parameter && region.parameter && !region.parent && !region.backing && !region.declared_bytes &&
        state.infer_requirements && pointer.address.offset_symbol && !type.pointer_depth && offset.low_known && offset.low>=0 &&
        (*width==1 || typed_prefix_index(state,pointer.address,*width).has_value());
    if ((!offset.bounded() || offset.low < 0 || !end) && !infer_symbolic && !loop_bound && !terminated_bound && !covered(state,region,pointer.address,*width))
        fail_input_predicate(state,designation,span,"memory access range is not proven to be in bounds",
            "the accessed range must lie within the live storage extent",
            "Prove the accessed byte range lies inside the supplied allocation before calling.");
    if (region.alive == Liveness::Dead || region.discarded_range) {
        try { fail_input_predicate(state,designation,span,"memory access uses an invalidated lifetime: " + describe_region(state,pointer.address.region),
                "the accessed object lifetime must still be live",
                "Pass a live object address; do not release or destroy the object before calling."); }
        catch (Failure& failure) {
            if (region.invalidating_call.file) failure.error.add_label(region.invalidating_call,"lifetime invalidated by this call");
            else if (region.explicit_end_origin.file) failure.error.add_label(region.explicit_end_origin,"lifetime ended by this operation");
            throw;
        }
    }
    if (region.nullness == Nullness::Null && region.kind == RegionKind::Parameter)
        fail_input_predicate(state,designation,span,"memory access on a path proven to contain a null pointer with no live region",
            "pointer != nullptr and points to a live object",
            "Check for nullptr before the call and pass a live object address.");
    if (region.typed_prefix) {
        const auto stride=size(region.typed_prefix->type);
        if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
            !stride || !compatible_scalar_object(region.typed_prefix->type,type,write) ||
            !typed_prefix_covers(state,region,pointer.address,*width) ||
            (*stride>1 && !typed_prefix_index(state,pointer.address,*stride)))
            fail(span,"access requires a live element of the proved typed prefix");
        if (write?region.read_only:!region.readable) fail(span,"typed prefix access lacks the required storage permission");
        for (const auto killed:region.possible_releases) if (!state.disjoint.contains(pair(pointer.address.region,killed))) {
            if (!state.infer_requirements || region.kind!=RegionKind::Parameter || !region.parameter)
                fail(span,"typed prefix access may use an invalidated allocation lifetime");
            state.require("distinct allocation identities: "+describe_region(state,pointer.address.region)+" and "+
                describe_region(state,killed),span);state.disjoint.insert(pair(pointer.address.region,killed));
        }
        return;
    }
    if (region.retired_typed_prefix) fail(span,"memory access uses an invalidated lifetime of a retired scalar prefix");
    if (region.kind == RegionKind::Parameter && !region.declared_bytes) {
        if (type.pointer_depth && region.object_type.class_type &&
            !compatible_scalar_object(region.object_type,type,write))
            fail(span,"pointer slot access changes its declared nested mutability");
        // Independent input-lifetime inference never resurrects a retired
        // slot or assumes access to a potentially overlapping old object.
        for (const auto& [start,retired]:region.ended_objects) {
            const auto finish=add(start,size(retired).value_or(0));
            if (!finish || !offset.bounded() || !end || (offset.low<*finish && start<*end))
                fail(span,"memory access uses an invalidated lifetime");
        }
        if (loop_bound) {
            // This is a quantified incoming-state obligation, not a
            // fabricated allocation. Concrete call contexts have no
            // inference flag and must establish the same read normally.
            std::string end=std::to_string(loop_bound->constant);
            for (const auto& [symbol,coefficient]:loop_bound->terms)
                end+=" + "+std::to_string(coefficient)+" * symbol #"+std::to_string(symbol);
            state.require(describe_region(state,pointer.address.region)+" requires live readable initialized typed elements of the actual access type throughout byte range [0, "+end+")",span);
            region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
            return;
        }
        if (write && region.read_only) fail(span,"write requires writable storage");
        if (region.parent && (!end || offset.low<0 || !region.extent.low_known || *end>region.extent.low))
            fail(span,"access exceeds the designated parameter member");
        if (!state.infer_requirements && !state.loop_read_bounds.empty() && !write && region.parent &&
            region.parameter && region.alive==Liveness::Live && region.nullness==Nullness::NonNull && region.readable &&
            offset.exact() && !pointer.address.offset_symbol && region.cells.contains(offset.low) &&
            same_object_type(region.cells.at(offset.low).type,type) &&
            std::all_of(region.possible_releases.begin(),region.possible_releases.end(),[&](Id killed){
                return state.disjoint.contains(pair(pointer.address.region,killed));}))
            return;
        const bool quantified_member=!write && !state.loop_read_bounds.empty() && region.parent &&
            state.quantified_read_input(pointer.address.region) && offset.exact() && !pointer.address.offset_symbol &&
            std::all_of(region.possible_releases.begin(),region.possible_releases.end(),[&](Id killed) {
                return state.disjoint.contains(pair(pointer.address.region,killed));
            });
        if ((!state.infer_requirements && !quantified_member) || !region.parameter || (!end && !infer_symbolic)) fail(span, "caller has not established a live region");
        for (const auto killed : region.possible_releases) {
            if (state.disjoint.contains(pair(killed, pointer.address.region))) continue;
            state.require("distinct allocation identities: " + describe_region(state, killed) + " and " +
                describe_region(state, pointer.address.region),span);
            state.disjoint.insert(pair(killed, pointer.address.region));
        }
        auto range_description=infer_symbolic ? " typed element of "+std::to_string(*width)+" bytes at symbolic offset #" + std::to_string(pointer.address.offset_symbol) :
            " bytes [" + std::to_string(offset.low) + ", " + std::to_string(*end) + ")";
        state.require(describe_region(state, pointer.address.region) +
            " requires live " + (write ? "writable" : "readable and initialized") + range_description,span);
        region.alive = Liveness::Live;
        region.nullness = Nullness::NonNull;
        return;
    }
    if (region.alive != Liveness::Live) fail(span, "region lifetime is not proven");
    if (region.borrowed_value) {
        if (write || !offset.exact() || pointer.address.offset_symbol || offset.low!=0 || !compatible_scalar_object(region.object_type,type,write))
            fail(span,"borrowed native value requires a read of its exact live scalar type");
        return;
    }
    if (region.terminated_string) {
        const auto n=state.interval(state.symbols.at(region.terminated_string->length));
        if (write || !byte_type(type) || *width!=1 || !offset_nonnegative ||
            (!terminated_bound && (!offset.high_known || !n.low_known || offset.high>n.low)))
            fail(span,"access requires readable initialized bytes through the borrowed string terminator");
        return;
    }
    if (!covered(state,region,pointer.address,*width)) fail_input_predicate(state,designation,span,end ? "access ends at byte " + std::to_string(*end) +
        " but only " + std::to_string(state.extent(region).low) + " bytes are proven available" :
        "symbolic access is not proven within the declared lifetime range",
        "the full accessed byte range must fit the supplied live storage",
        "Pass storage large enough for the accessed object or check the range before calling.");
    if (write && region.read_only) fail(span, "write requires writable storage");
    if (write && !region.object_regions.empty()) for (const auto& [start,object]:region.object_regions) {
        const auto finish=add(start,size(state.regions.at(object).object_type).value_or(0));
        if (!offset.bounded() || !end || !finish || (offset.low<*finish && start<*end))
            fail(span,"write through byte backing overlaps a live class representation");
    }
    if (!write && !region.readable) fail(span, "read requires readable storage");
    if (type.pointer_depth && offset.exact() && !pointer.address.offset_symbol && region.objects.contains(offset.low) &&
        !compatible_scalar_object(region.objects.at(offset.low),type,write))
        fail(span,"pointer slot access changes its declared nested mutability");
    const auto placed = offset.exact() && !pointer.address.offset_symbol && region.objects.contains(offset.low) &&
        compatible_scalar_object(region.objects.at(offset.low), type,write);
    if (byte_type(type) && !region.declared_bytes)
        for (const auto& [start,ended]:region.ended_objects) {
            const auto finish=add(start,size(ended).value_or(0));
            if (!offset.bounded() || !end || !finish || (offset.low<*finish && start<*end))
                fail(span,"byte access uses an invalidated lifetime");
        }
    if (region.kind == RegionKind::External || region.declared_bytes) {
        if (!placed && !(region.declared_bytes && builtin(type) == K::kw_u08 && !type.pointer_depth))
            fail(span,"access has no live placement-constructed object of the requested type");
    } else if (region.kind==RegionKind::Literal && !byte_type(type) && !placed) {
        const bool aligned=offset.exact()?offset.low%*width==0:typed_prefix_index(state,pointer.address,*width).has_value();
        if (!same_object_type(region.object_type,type) || !aligned)
            fail(span,"literal access requires its actual code-unit type and alignment");
    } else if (region.kind == RegionKind::Resource && !byte_type(type) && !placed)
        fail(span, "allocated bytes do not establish a typed object lifetime; only byte access is supported in this proof slice");
    if ((region.kind == RegionKind::Stack || region.kind == RegionKind::Global) && !placed && !region.declared_bytes) {
        auto object = region.object_type;
        const auto* cls = program.find(object.class_type);
        if (!object.pointer_depth && cls && cls->array_element.class_type) object = cls->array_element;
        if (!same_object_type(object,type)) fail(span, "memory access lacks a live object of the requested type");
        if (!compatible_scalar_object(object,type,write)) fail(span,"pointer slot access changes its declared nested mutability");
        if (*width > 1 && !(offset.exact()?offset.low%*width==0:
            typed_prefix_index(state,pointer.address,*width).has_value()))
            fail(span, "memory access alignment is not proven");
    }
}

Value Engine::load(State& state, const Value& pointer, Type type, SourceSpan span, AccessMode mode) {
    if (receiver_trace) {
        const auto& address=pointer.address;
        const auto& trace=*receiver_trace;
        const auto found=address.kind==AddressKind::Region?state.regions.find(address.region):state.regions.end();
        if (found==state.regions.end() || address.sum_member ||
            (mode!=AccessMode::Ordinary && mode!=AccessMode::Binding))
            fail(span,"receiver induction has an untracked or nonordinary read designation");
        const auto& region=found->second;
        const bool local=address.region>=trace.first_new_id && region.kind==RegionKind::Stack &&
            !region.parent && !region.backing && !region.placement_object;
        if (!local && address.region!=trace.length && address.region!=trace.capacity &&
            address.region!=trace.data && address.region!=trace.backing)
            fail(span,"receiver induction has an unrelated observable read");
    }

    if (pointer.address.kind==AddressKind::Region) thread_access(state,pointer.address.region,false,span,false,mode);
    if (pointer.address.sum_member) {
        access(state,pointer,type,false,span,mode);
        const auto& sum=state.regions.at(pointer.address.region).cells.at(0).value;
        if (*pointer.address.sum_member==0) {
            Value tag;tag.type=type;tag.range=Interval::constant(static_cast<i64>(*sum.alternative));
            return state.remember(std::move(tag));
        }
        auto child=resolve_designation(state,pointer,type);
        if (!child.address.sum_member) return load(state,child,type,span);
        auto value=*sum.payload;
        if (type.pointer_depth) value.type=type;
        return value;
    }
    const auto* cls=program.find(type.class_type);
    if (!type.pointer_depth && !type.reference_access && cls && cls->result_type) {
        access(state,pointer,type,false,span,mode);
        const auto& region=state.regions.at(pointer.address.region);
        if (!region.cells.contains(0) || !region.cells.at(0).value.alternative)
            fail(span,"tagged result has no live initialized alternative");
        auto sum=region.cells.at(0).value;
        if (*sum.alternative>=cls->result_alternatives.size()) fail(span,"tagged result has an invalid alternative");
        const auto payload_type=program.result_storage_type(type,*sum.alternative);
        if (auto at=region.fields.find(*sum.alternative+1);at!=region.fields.end()) {
            Value child;child.type=payload_type;++child.type.pointer_depth;
            child.address={AddressKind::Region,at->second,{0,0}};
            auto payload=load(state,child,payload_type,span);
            sum.payload=std::make_shared<Value>(std::move(payload));
            return state.remember(std::move(sum));
        }
        if (builtin(payload_type)!=K::kw_void && (!sum.payload || !same_object_type(sum.payload->type,payload_type)))
            fail(span,"tagged result has an uninitialized active payload");
        return sum;
    }
    if (structured_array(type)) {
        if (pointer.address.kind!=AddressKind::Region || pointer.address.offset_symbol || pointer.address.sum_member ||
            !pointer.address.offset.exact() || pointer.address.offset.low!=0)
            fail(span,"structured array value requires its designated storage");
        const auto& region=state.regions.at(pointer.address.region);
        if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) || region.alive!=Liveness::Live ||
            !same_object_type(region.object_type,type) || cls->array_count>4096)
            fail(span,"structured array value requires a live array with bounded proof size");
        Value value;value.type=type;value.record_elements=std::make_shared<std::map<usize,Value>>();
        for (usize index=0;index<cls->array_count;++index) {
            budget(span);
            auto address=array_element_address(state,pointer,type,index,span);
            value.record_elements->emplace(index,load(state,address,cls->array_element,span));
        }
        return state.remember(std::move(value));
    }
    if (record(type)) {
        access(state,pointer,type,false,span,mode);
        Value value;value.type=type;
        value.record_elements=std::make_shared<std::map<usize,Value>>();
        for (usize index=0;index<cls->fields.size();++index) {
            const auto field=field_address(state,pointer,type,index,span);
            value.record_elements->emplace(index,load(state,field,cls->fields[index].type,span));
        }
        return state.remember(std::move(value));
    }
    if (!type.pointer_depth && cls && cls->array_element.class_type && scalar(cls->array_element)) {
        if (pointer.address.kind!=AddressKind::Region || !pointer.address.offset.exact() ||
            pointer.address.offset.low!=0) fail(span,"array value requires its designated storage");
        auto& storage=state.regions.at(pointer.address.region);
        if ((storage.kind!=RegionKind::Stack && storage.kind!=RegionKind::Global &&
                !(storage.kind==RegionKind::Literal && storage.read_only)) || storage.alive!=Liveness::Live ||
            !same_object_type(storage.object_type,type)) fail(span,"array value has no live object");
        if (storage.kind==RegionKind::Stack || storage.kind==RegionKind::Global)
            check_complete_integral_array_access(state,pointer,type,false,span,mode);
        if (!storage.initialized_all) {
            if (cls->array_count>4096) fail(span,"array initialization coverage exceeds proof budget");
            const auto width=*size(cls->array_element);
            for (usize i=0;i<cls->array_count;++i) {
                auto at=storage.cells.find(static_cast<i64>(i)*width);
                if (at==storage.cells.end() || !same_object_type(at->second.type,cls->array_element))
                    fail(span,"array value includes uninitialized elements");
            }
        }
        Value value;value.type=type;value.array_initialized=true;
        if (const auto* compact=compact_integral_array(state,storage)) {
            value.integral_array_run=compact->integral_array_run;
            value.array_elements=compact->array_elements; // immutable until copy-on-write update
        } else {
            value.array_elements=std::make_shared<std::map<i64,Value>>();
            for (const auto& [offset,cell]:storage.cells)
                if (same_object_type(cell.type,cls->array_element) && !cell.value.integral_array_run)
                    value.array_elements->emplace(offset,cell.value);
        }
        return state.remember(value);
    }
    access(state, pointer, type, false, span,mode);
    auto& region = state.regions.at(pointer.address.region);
    if (region.native_entry_argv_count) {
        if (!region.typed_prefix || region.native_entry_argv_invalidated || region.native_exposed || region.native_global_publication_blocked ||
            !same_object_type(region.typed_prefix->type,type) || type.pointer_depth!=1 || type.reference_access || type.mutable_pointee() ||
            builtin(Type{type.class_type})!=K::kw_char)
            fail(span,"native executable argument vector no longer has its exact borrowed readonly pointer representation");
        const auto stride=size(type);
        const auto index=stride?typed_prefix_index(state,pointer.address,*stride):std::optional<AffineBound>{};
        const auto argc=affine_symbol(state,region.native_entry_argv_count);
        if (!index || !argc || !affine_order(state,{},*index) || !affine_order(state,*index,*argc))
            fail(span,"native executable argument index is not proved within argc and its null sentinel");
        Value value;value.type=type;
        if (affine_order(state,*argc,*index) && affine_order(state,*index,*argc)) {
            value.address.kind=AddressKind::Null;return state.remember(std::move(value));
        }
        const auto following=affine_add(*index,AffineBound{{},1});
        if (!following || !affine_order(state,*following,*argc))
            return state.remember(std::move(value)); // nullable pointer; do not invent string backing
        const auto id=state.fresh();Region text;text.kind=RegionKind::External;text.nullness=Nullness::NonNull;
        text.requires_explicit_backing=true;text.native_entry_string_source=pointer.address.region;
        state.regions.emplace(id,std::move(text));value.address={AddressKind::Region,id,{0,0}};
        value=state.remember(std::move(value));
        // The CRT supplies a nonnull NUL-terminated character sequence for
        // every index strictly below argc, valid through this program.
        // Use the ordinary checked borrowed string representation, not a
        // fabricated constant length or allocation ownership.
        observe_cstring(state,value,{value},span);
        state.borrowed_native_regions.erase(id); // runtime startup lifetime, not a transient API borrow
        return value;
    }
    if (region.terminated_string) {
        const auto length=state.interval(state.symbols.at(region.terminated_string->length));
        Value value;value.type=type;value.range=numeric_type_range(type);
        const auto offset=pointer.address.offset_symbol?state.interval(state.symbols.at(pointer.address.offset_symbol)):pointer.address.offset;
        const auto zero_at=[&](Id terminator) {
            const auto n=state.interval(state.symbols.at(terminator));
            return (offset.exact() && n.exact() && offset.low==n.low) || equal_symbols(state,pointer.address.offset_symbol,terminator);
        };
        bool zero=zero_at(region.terminated_string->length);
        for (const auto& [start,suffix]:region.terminated_string->suffixes) zero|=zero_at(suffix.terminator);
        if (zero) value.range=Interval::constant(0);
        else if (region.terminated_string->first && ((offset.high_known && length.low_known && offset.high<length.low) ||
            (pointer.address.offset_symbol && state.proves_order(pointer.address.offset_symbol,region.terminated_string->length,true))) && value.range.low_known && value.range.low==0)
            value.range.low=1;
        return state.remember(std::move(value));
    }
    // A scaled symbolic index into a complete homogeneous scalar array
    // denotes a set of aligned cells, not every intervening byte. Check
    // initialization of each possible actual element; an unknown index
    // never initializes or fabricates the whole array.
    const auto initialized_array=[&] {
        if (!pointer.address.offset_symbol || type.pointer_depth || !scalar(type) ||
            (region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) ||
            !region.objects.empty() || !region.ended_objects.empty() || !region.object_regions.empty()) return false;
        const auto* cls=program.find(region.object_type.class_type);
        const auto width=size(type);
        if (!cls || !cls->array_element.class_type || !same_object_type(cls->array_element,type) ||
            !width || *width<=0 || !typed_prefix_index(state,pointer.address,*width) || cls->array_count>4096) return false;
        const auto range=pointer.address.offset;
        for (usize index=0;index<cls->array_count;++index) {
            const auto offset=multiply_nonnegative(static_cast<i64>(index),*width);
            if (!offset) return false;
            if ((range.low_known && *offset<range.low) || (range.high_known && *offset>range.high)) continue;
            budget(span);
            const auto found=region.cells.find(*offset);
            if (found==region.cells.end() || !same_object_type(found->second.type,type)) return false;
        }
        return true;
    };
    const bool initialized=region.initialized_all || (region.typed_prefix && same_object_type(region.typed_prefix->type,type) &&
        typed_prefix_initialized(state,region,pointer.address,*size(type))) ||
        (!type.pointer_depth && integer_width(builtin(type),program.target_layout.pointer_size) && builtin(type)!=K::kw_bool &&
            size(type) && native_size(type)==size(type) && initialized_range(state,region,pointer.address,*size(type))) ||
        initialized_array();
    if (pointer.address.offset_symbol) {
        if (auto at=region.symbolic_cells.find(pointer.address.offset_symbol);
            at!=region.symbolic_cells.end() && same_object_type(at->second.type,type)) {
            if (type.pointer_depth && (!compatible_scalar_object(at->second.type,type,false) ||
                !compatible_scalar_object(at->second.value.type,type,false)))
                fail(span,"pointer load would grant unestablished nested mutability");
            auto value=at->second.value; value.type=type; return value;
        }
        if (!initialized && (region.kind!=RegionKind::Parameter || region.declared_bytes || region.typed_prefix || region.initialization_forgotten))
            fail(span,"load requires initialization of this symbolic object or byte");
    }
    // A checked bounded integral array index selects one of the actual
    // initialized element values. Join their numeric intervals; never
    // assign the identity of any arbitrarily chosen element to the load.
    // Missing/stale representation falls back to the ordinary full-type
    // range. Both explicit cells and compact runs use current values only.
    if (initialized && pointer.address.offset_symbol && !pointer.address.scalar_lifetime &&
        !pointer.address.prefix_origin && !type.pointer_depth && !type.reference_access &&
        integer_width(builtin(type),program.target_layout.pointer_size) &&
        compact_integral_array_storage(state,region)) {
        const auto* cls=program.find(region.object_type.class_type);
        const auto width=size(type);
        if (cls && same_object_type(cls->array_element,type) && width && *width>0 &&
            cls->array_count<=4096 && typed_prefix_index(state,pointer.address,*width)) {
            const auto* compact=compact_integral_array(state,region);
            auto offsets=pointer.address.offset;
            if (const auto actual=state.symbols.find(pointer.address.offset_symbol);actual!=state.symbols.end()) {
                const auto refined=state.interval(actual->second);
                if (refined.low_known && (!offsets.low_known || refined.low>offsets.low)) {
                    offsets.low_known=true;offsets.low=refined.low;
                }
                if (refined.high_known && (!offsets.high_known || refined.high<offsets.high)) {
                    offsets.high_known=true;offsets.high=refined.high;
                }
            }
            std::optional<Interval> joined;
            bool complete=true;
            for (usize index=0;index<cls->array_count;++index) {
                const auto offset=multiply_nonnegative(static_cast<i64>(index),*width);
                if (!offset) {complete=false;break;}
                if ((offsets.low_known && *offset<offsets.low) || (offsets.high_known && *offset>offsets.high)) continue;
                budget(span);
                std::optional<Interval> element;
                if (compact) {
                    if (compact->array_elements) {
                        if (const auto at=compact->array_elements->find(*offset);at!=compact->array_elements->end())
                            element=state.interval(at->second);
                    }
                    if (!element) if (const auto number=integral_array_run_value(region.object_type,*compact->integral_array_run,static_cast<i64>(index)))
                        element=Interval::constant(*number);
                } else if (const auto at=region.cells.find(*offset);at!=region.cells.end() &&
                    same_object_type(at->second.type,type) && same_object_type(at->second.value.type,type) && !at->second.value.integral_array_run)
                    element=state.interval(at->second.value);
                if (!element || !element->bounded() || element->low>element->high) {complete=false;break;}
                if (!joined) joined=*element;
                else {joined->low=std::min(joined->low,element->low);joined->high=std::max(joined->high,element->high);}
            }
            if (complete && joined) {
                Value value;value.type=type;value.range=*joined;
                return state.remember(std::move(value));
            }
        }
    }
    if (pointer.address.offset.exact() && !pointer.address.offset_symbol) {
        auto at = region.cells.find(pointer.address.offset.low);
        if (at != region.cells.end() && same_object_type(at->second.type, type)) {
            if (type.pointer_depth && (!compatible_scalar_object(at->second.type,type,false) ||
                !compatible_scalar_object(at->second.value.type,type,false)))
                fail(span,"pointer load would grant unestablished nested mutability");
            auto value = at->second.value;
            value.type = type;
            return value;
        }
    }
    // An ordinary scalar load can recover an exact value from the
    // compact complete array only through its actual checked aligned slot.
    if (pointer.address.offset.exact() && !pointer.address.offset_symbol && !type.pointer_depth &&
        !type.reference_access && !pointer.address.scalar_lifetime && !pointer.address.prefix_origin) {
        const auto* cls=program.find(region.object_type.class_type);
        const auto width=size(type);
        if (cls && same_object_type(cls->array_element,type) && width && *width>0 &&
            pointer.address.offset.low>=0 && pointer.address.offset.low%*width==0)
            if (const auto* compact=compact_integral_array(state,region)) {
                if (compact->array_elements)
                    if (const auto found=compact->array_elements->find(pointer.address.offset.low);
                        found!=compact->array_elements->end()) return found->second;
                if (const auto number=integral_array_run_value(region.object_type,*compact->integral_array_run,
                    pointer.address.offset.low/ *width)) {
                    Value value;value.type=type;value.range=Interval::constant(*number);
                    return state.remember(std::move(value));
                }
            }
    }
    // A typed write initializes its object representation. A byte view may
    // read that representation without learning an invented numeric value.
    if (builtin(type)==K::kw_u08 && !type.pointer_depth && pointer.address.offset.exact() && !pointer.address.offset_symbol) {
        const auto at=pointer.address.offset.low;
        for (const auto& [start,cell]:region.cells) if (auto last=add(start,size(cell.type).value_or(0));
            last && start<=at && at<*last) {
            Value value; value.type=type; value.range=numeric_type_range(type);
            if (size(cell.type)==1 && byte_type(cell.type)) {
                const auto bits=state.interval(cell.value);
                if (bits.exact()) value.range=Interval::constant(static_cast<u08>(bits.low));
            }
            return state.remember(value);
        }
    }
    if (!initialized && (region.kind != RegionKind::Parameter || region.declared_bytes || region.typed_prefix || region.initialization_forgotten ||
        (pointer.address.offset.exact() && region.objects.contains(pointer.address.offset.low)))) {
        const auto offsets=pointer.address.offset;
        // A variable byte index can read a set of initialized elements.
        // Establish every member of that bounded range; never infer that
        // writing one element initialized the whole allocation.
        if (!offsets.bounded() || !byte_type(type) ||
            offsets.high-offsets.low > 4096)
            fail_input_predicate(state,pointer,span,"load requires initialized bytes; storage exists but the object or byte has not been initialized",
                "the accessed object bytes must be initialized",
                "Initialize the required live object before passing its address.");
        Interval contents;
        bool first=true;
        for (auto offset=offsets.low;;++offset) {
            const auto at=region.cells.find(offset);
            if (at==region.cells.end() || !same_object_type(at->second.type,type))
                fail(span,"load requires initialized bytes throughout the proven index range");
            const auto r=state.interval(at->second.value);
            if (first) { contents=r;first=false; }
            else {
                contents.low_known&=r.low_known;contents.high_known&=r.high_known;
                contents.low=std::min(contents.low,r.low);
                contents.high=std::max(contents.high,r.high);
            }
            if (offset==offsets.high) break;
        }
        Value value;value.type=type;value.range=contents;
        return state.remember(value);
    }
    // A semantic input member has a symbolic value, not invented
    // pointee liveness. Preserve its identity until a possibly aliasing
    // write clears the cell; actual calls check the required initialization.
    if (region.kind==RegionKind::Parameter && region.parent && region.parameter && !region.initialization_forgotten &&
        same_object_type(region.object_type,type) && pointer.address.offset.exact() &&
        pointer.address.offset.low==0 && !pointer.address.offset_symbol &&
        (state.infer_requirements || (!state.loop_read_bounds.empty() && state.quantified_read_input(pointer.address.region)))) {
        auto value=symbolic_input(state,type,*region.parameter,region.parameter_path,span);
        if (!type.pointer_depth && integer_width(builtin(type),program.target_layout.pointer_size))
            state.parameter_member_symbols.insert(value.symbol);
        if (state.quantified_read_input(pointer.address.region)) {
            if (value.address.kind==AddressKind::Region) {
                auto& pointee=state.regions.at(value.address.region);
                pointee.quantified_read_origin=true;pointee.read_only=true;
            } else if (integer_width(builtin(type),program.target_layout.pointer_size) &&
                state.interval(value).low_known && state.interval(value).low>=0) {
                // A field value of this representative is fixed while
                // proving its own nested read-only scan.
                state.loop_read_bounds.insert(value.symbol);
            }
        }
        region.cells.insert_or_assign(0,Cell{type,value});
        return value;
    }
    // Previously initialized bytes are not proof of pointer provenance.
    Value value;
    value.type = type;
    value.range = numeric_type_range(type);
    return state.remember(value);
}

bool Engine::internal_source_global(const State& state,Id id) const {
    if (!id || !executable_target || !state.running_program || state.independent_library_globals) return false;
    const auto at=state.regions.find(id);
    if (at==state.regions.end() || at->second.kind!=RegionKind::Global ||
        at->second.alive!=Liveness::Live || at->second.parent || at->second.backing ||
        at->second.owner_frame || at->second.storage_ended) return false;
    std::optional<usize> slot;
    for (const auto& [index,region]:state.global_slots) if (region==id) {
        if (slot) return false;
        slot=index;
    }
    if (!slot || *slot>=program.named_storage.size() || *slot>=program.globals.size() ||
        program.thread_local_slots.contains(*slot)) return false;
    const auto& named=program.named_storage[*slot];
    return !named.external && !named.dynamic_import && named.native_symbol.empty() &&
        (named.import_library.empty() || program.materialized_source_global_slots.contains(*slot));
}

void Engine::store(State& state, const Value& pointer, const Value& value, Type type, SourceSpan span, AccessMode mode) {
    // Capture a pure value snapshot only for a precisely designated
    // scalar assignment. Central write invalidation still removes the
    // existing compact fact before the ordinary checked operation; only
    // a successful actual single-slot write may install an updated one.
    std::optional<Value> compact_before;
    if (mode==AccessMode::Ordinary && pointer.address.kind==AddressKind::Region &&
        pointer.address.offset.exact() && !pointer.address.offset_symbol && !pointer.address.sum_member &&
        !pointer.address.scalar_lifetime && !pointer.address.prefix_origin && !type.pointer_depth &&
        !type.reference_access && state.regions.contains(pointer.address.region)) {
        const auto& storage=state.regions.at(pointer.address.region);
        if (const auto* compact=compact_integral_array(state,storage)) {
            const auto* cls=program.find(storage.object_type.class_type);
            const auto width=size(type);
            const auto offset=pointer.address.offset.low;
            if (same_object_type(cls->array_element,type) && width && *width>0 && offset>=0 &&
                offset%*width==0 && offset/ *width<static_cast<i64>(cls->array_count))
                compact_before=*compact;
        }
    }
    if (receiver_trace) {
        const auto& address=pointer.address;
        auto& trace=*receiver_trace;
        const auto found=address.kind==AddressKind::Region?state.regions.find(address.region):state.regions.end();
        if (found==state.regions.end() || address.sum_member || mode!=AccessMode::Ordinary)
            fail(span,"receiver induction has an untracked or nonordinary write");
        const auto& region=found->second;
        const bool local=address.region>=trace.first_new_id && region.kind==RegionKind::Stack &&
            !region.parent && !region.backing && !region.placement_object && !region.native_exposed;
        if (!local) {
            if (address.region==trace.length && !address.offset_symbol &&
                address.offset.exact() && address.offset.low==0 && same_object_type(type,region.object_type)) {
                if (++trace.length_writes!=1) fail(span,"receiver induction changes its length more than once");
            } else if (address.region==trace.backing && !type.pointer_depth && builtin(type)==K::kw_u08 &&
                region.declared_bytes) {
                const auto actual=affine_interval(state,address.offset,address.offset_symbol);
                const auto rank=affine_symbol(state,trace.rank);
                if (!actual || !rank || !affine_equal(state,*actual,*rank) || ++trace.byte_writes!=1)
                    fail(span,"receiver induction requires exactly one actual byte initialization at its current length");
            } else fail(span,"receiver induction has an unrelated observable write");
        }
    }

    if (pointer.address.kind==AddressKind::Region) {
        thread_access(state,pointer.address.region,true,span,false,mode);
        if (!state.mutexes.empty()) {
            const auto physical=[&](Id region) {
                while (state.regions.at(region).backing || state.regions.at(region).parent) {
                    const auto& item=state.regions.at(region);region=item.backing?item.backing:item.parent;
                }
                return region;
            };
            const auto& target=state.regions.at(physical(pointer.address.region));
            if (target.kind==RegionKind::Global || target.kind==RegionKind::External ||
                target.kind==RegionKind::Parameter || !target.owner_frame) {
                const auto aliases=[&](auto&& self,const Value& source)->bool {
                    if (source.address.kind==AddressKind::Region &&
                        (state.mutexes.contains(physical(source.address.region)) || state.protected_by.contains(physical(source.address.region)))) return true;
                    if (source.payload && self(self,*source.payload)) return true;
                    if (source.record_elements) for (const auto& [slot,member]:*source.record_elements) if (self(self,member)) return true;
                    if (source.array_elements) for (const auto& [offset,element]:*source.array_elements) if (self(self,element)) return true;
                    return false;
                };
                if (aliases(aliases,value)) fail(span,"cannot publish an externally reachable alias to a mutex-associated region");
            }
        }
        for (const auto& child:state.children) if (!child->graph_roots.empty()) {
            const auto physical=[&](Id id) {
                while (state.regions.at(id).backing || state.regions.at(id).parent) {
                    const auto& item=state.regions.at(id);id=item.backing?item.backing:item.parent;
                }
                return id;
            };
            const auto& target=state.regions.at(physical(pointer.address.region));
            // Exclusivity would be lost if the parent published a fresh
            // alias through arbitrary external/global storage during handoff.
            if (target.kind==RegionKind::Global || target.kind==RegionKind::External || target.kind==RegionKind::Parameter || !target.owner_frame) {
                const auto aliases=[&](auto&& self,const Value& source)->bool {
                    if (source.address.kind==AddressKind::Region && child->graph_roots.contains(physical(source.address.region))) return true;
                    if (source.payload && self(self,*source.payload)) return true;
                    if (source.record_elements) for (const auto& [slot,member]:*source.record_elements) if (self(self,member)) return true;
                    if (source.array_elements) for (const auto& [offset,element]:*source.array_elements) if (self(self,element)) return true;
                    return false;
                };
                if (aliases(aliases,value)) fail(span,"cannot publish an externally reachable alias to an outstanding child's exclusive heap context");
            }
        }
        if (value.address.kind==AddressKind::Region || value.payload || value.record_elements || value.array_elements) {
            auto root=pointer.address.region;
            while (state.regions.at(root).parent || state.regions.at(root).backing) {
                const auto& r=state.regions.at(root);root=r.parent?r.parent:r.backing;
            }
            const auto& r=state.regions.at(root);
            // The final consumer's compiler-owned private TLS accessor
            // returns the actual current-thread slot. Retaining a source
            // alias there is not handing its storage to native code. Keep
            // the publication witness so later unknown observations revoke
            // it, and still traverse actual cells if the TLS address escapes.
            const auto private_tls=[&] {
                const bool trace=std::getenv("CRUCIBLE_WINDOW_OWNER_TRACE")!=nullptr;
                if (trace && r.kind==RegionKind::Global) std::fprintf(stderr,"WINDOW_OWNER_TRACE tls candidate root=%llu direct=%d pointerdepth=%d same=%d child=%d borrow=%d exposed=%d blocked=%d\n",
                    static_cast<unsigned long long>(root),pointer.address.region==root,type.pointer_depth,same_object_type(type,r.object_type),state.has_children(),native_borrows_available,r.native_exposed,r.native_global_publication_blocked);
                if (!native_borrows_available || !executable_target || !state.running_program || state.independent_library_globals ||
                    state.child_first_id || state.has_children() || state.native_unknown_global_observer || r.native_exposed ||
                    r.native_global_publication_blocked || r.kind!=RegionKind::Global || r.alive!=Liveness::Live ||
                    r.owner_frame || r.storage_ended || r.parent || r.backing || pointer.address.region!=root ||
                    pointer.address.offset_symbol || pointer.address.sum_member || !pointer.address.offset.exact() || pointer.address.offset.low!=0 ||
                    type.pointer_depth!=1 || !same_object_type(type,r.object_type)) return false;
                std::optional<usize> slot;
                for (const auto& [index,id]:state.global_slots) if (id==root) {
                    if (slot) return false;
                    slot=index;
                }
                if (!slot || *slot>=program.named_storage.size() || *slot>=program.globals.size() ||
                    !program.thread_local_slots.contains(*slot) || !program.materialized_source_global_slots.contains(*slot)) return false;
                const auto& named=program.named_storage[*slot];
                if (trace) std::fprintf(stderr,"WINDOW_OWNER_TRACE tls named slot=%zu external=%d dynamic=%d symbol=%s import=%s\n",*slot,named.external,named.dynamic_import,named.native_symbol.c_str(),named.import_library.c_str());
                if (named.external || named.dynamic_import || !named.native_symbol.empty()) return false;
                const auto at=program.thread_local_accessors.find(*slot);
                const auto* accessor=at==program.thread_local_accessors.end()?nullptr:program.find(at->second);
                if (trace) std::fprintf(stderr,"WINDOW_OWNER_TRACE tls accessor slot=%zu private=%d replay=%d external=%d extern=%d ABI=%s symbol=%s blocks=%zu\n",
                    *slot,accessor?accessor->source_private_tls_accessor:0,accessor?accessor->source_replayed_caller_requirements:0,
                    accessor?accessor->external:0,accessor?accessor->native_extern:0,accessor?accessor->function_abi.c_str():"none",
                    accessor?accessor->native_symbol.c_str():"none",accessor?accessor->blocks.size():0);
                return accessor && accessor->source_private_tls_accessor && accessor->source_replayed_caller_requirements &&
                    !accessor->external && !accessor->native_extern && !accessor->exported && accessor->function_abi.empty() &&
                    accessor->native_symbol=="$tls::"+named.import_library+"::"+std::string(identifiers.find(named.name)) &&
                    !accessor->blocks.empty();
            }();
            // A scoped native HWND is an opaque identity, not a pointer to
            // accessible Cinnabar bytes. A checked callback may store its
            // actual handle into a live field of the already retained owner
            // without granting native code a new source address. Never
            // infer this from an incomplete pointee type or arbitrary bits.
            const auto scoped_handle_value=[&] {
                if (state.native_window_callback_loans.empty() || !state.native_window_callback_loans.contains(root) ||
                    state.child_first_id || state.has_children() || state.native_unknown_global_observer || r.native_exposed ||
                    r.kind!=RegionKind::Resource || r.alive!=Liveness::Live || mode!=AccessMode::Ordinary ||
                    pointer.address.offset_symbol || pointer.address.sum_member || !pointer.address.offset.exact() || pointer.address.offset.low!=0 ||
                    value.type!=type || type.pointer_depth!=1 || type.reference_access || value.function || value.payload ||
                    value.record_elements || value.array_elements || value.address.kind!=AddressKind::Region || value.address.offset_symbol ||
                    value.address.sum_member || value.address.scalar_lifetime || value.address.prefix_origin ||
                    !value.address.offset.exact() || value.address.offset.low!=0 || !state.native_window_userdata.contains(value.address.region)) return false;
                const auto& destination=state.regions.at(pointer.address.region);
                if (destination.alive!=Liveness::Live || destination.storage_ended || destination.discarded_range ||
                    destination.native_exposed || !same_object_type(destination.object_type,type)) return false;
                const auto& handle=state.regions.at(value.address.region);
                const auto extent=state.extent(handle);
                const auto* cls=program.find(type.class_type);
                return cls && cls->incomplete && handle.object_type==value.type && handle.kind==RegionKind::External &&
                    handle.requires_explicit_backing && handle.alive==Liveness::Live && handle.nullness==Nullness::NonNull &&
                    handle.read_only && !handle.readable && extent.exact() && extent.low==0 && !handle.parent && !handle.backing &&
                    !handle.placement_object && !handle.has_objects() && handle.fields.empty() && handle.cells.empty() && handle.symbolic_cells.empty();
            }();
            if (scoped_handle_value) {
                // The ordinary checked store below preserves the exact
                // opaque identity; it neither grants bytes nor clears any
                // existing exposure/publication flag on the owner.
            } else if (private_tls) {
                // Record sticky publication provenance without manufacturing
                // actual native exposure. The existing unknown observer and
                // exact address traversal paths still invalidate this alias.
                expose_native_arguments(state,{value},root,true);
            } else if (r.native_exposed || r.native_global_publication_blocked || (native_borrows_available &&
                (r.kind==RegionKind::Global || r.kind==RegionKind::Resource || r.kind==RegionKind::External)) ||
                (!native_borrows_available && (r.kind==RegionKind::External ||
                    (r.kind==RegionKind::Global && !internal_source_global(state,root))))) {
                // Publication into an actual internal source-global slot is
                // still conservative native reachability. Unlike passing an
                // argument to native code, it has no actual foreign observer.
                // A previously observed root may retain aliases: never
                // classify subsequent publication through that root as pure.
                const bool publication=internal_source_global(state,root) &&
                    !state.native_unknown_global_observer && !r.native_global_publication_blocked &&
                    (!r.native_exposed || r.native_global_publication==root);
                expose_native_arguments(state,{value},publication?root:0);
            }
        }
    }
    if (pointer.address.sum_member) {
        if (*pointer.address.sum_member==0) {
            if (pointer.address.kind!=AddressKind::Region) fail(span,"tag construction requires its exact union storage");
            auto& region=state.regions.at(pointer.address.region);
            auto parent=pointer;parent.address.sum_member.reset();
            access(state,parent,region.object_type,true,span,mode);
            const auto* cls=program.find(region.object_type.class_type);
            const auto tag=state.interval(value);
            if (!cls || !cls->result_type || cls->failure_transport ||
                (builtin(type)!=K::kw_u32 && builtin(type)!=K::kw_i32) || !same_object_type(value.type,type) ||
                pointer.address.sum_generation!=region.sum_generation || !region.cells.empty() || !region.fields.empty() ||
                !tag.exact() || tag.low<0 || static_cast<u64>(tag.low)>=cls->result_alternatives.size())
                fail(span,"tag construction requires a vacant union and an exact valid alternative");
            Value sum;sum.type=region.object_type;sum.alternative=static_cast<usize>(tag.low);
            ++region.sum_generation;
            region.cells.emplace(0,Cell{sum.type,state.remember(std::move(sum))});
            return;
        }
        access(state,pointer,type,true,span,mode);
        if (!compatible_scalar_object(value.type,type,false)) fail(span,"store requires the active tagged-union payload type");
        auto child=resolve_designation(state,pointer,type);
        if (!child.address.sum_member) { store(state,child,value,type,span);return; }
        auto& sum=state.regions.at(pointer.address.region).cells.at(0).value;
        sum.payload=std::make_shared<Value>(value);
        return;
    }
    const auto* sum_class=program.find(type.class_type);
    if (!type.pointer_depth && !type.reference_access && sum_class && sum_class->result_type) {
        access(state,pointer,type,true,span,mode);
        if (!same_object_type(value.type,type) || !value.alternative ||
            *value.alternative>=sum_class->result_alternatives.size())
            fail(span,"tagged result store requires an established alternative of its exact type");
        const auto payload_type=program.result_storage_type(type,*value.alternative);
        if (builtin(payload_type)!=K::kw_void && (!value.payload || !same_object_type(value.payload->type,payload_type)))
            fail(span,"tagged result store requires an initialized active payload");
        auto& region=state.regions.at(pointer.address.region);
        // A compiler materialized relocation payload may not silently be
        // replaced while its responsibility is still outstanding.
        for (const auto& [slot,id]:region.fields)
            if (state.regions.at(id).alive!=Liveness::Dead || state.pending_relinquish.contains(id))
                fail(span,"tagged result replacement leaves a live relocated payload");
        region.fields.clear();
        ++region.sum_generation;
        region.cells.insert_or_assign(0,Cell{type,value});
        return;
    }
    if (structured_array(type)) {
        const auto* cls=program.find(type.class_type);
        if (pointer.address.kind!=AddressKind::Region || pointer.address.offset_symbol || pointer.address.sum_member ||
            !pointer.address.offset.exact() || pointer.address.offset.low!=0 || !same_object_type(value.type,type) ||
            !value.record_elements || value.record_elements->size()!=cls->array_count || cls->array_count>4096)
            fail(span,"structured array store requires an initialized value and designated storage");
        const auto& region=state.regions.at(pointer.address.region);
        if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) || region.alive!=Liveness::Live ||
            region.read_only || !same_object_type(region.object_type,type))
            fail(span,"structured array store requires a live writable array");
        for (usize index=0;index<cls->array_count;++index) {
            budget(span);
            auto address=array_element_address(state,pointer,type,index,span);
            store(state,address,value.record_elements->at(index),cls->array_element,span);
        }
        return;
    }
    if (record(type)) {
        access(state,pointer,type,true,span,mode);
        const auto* cls=program.find(type.class_type);
        if (!same_object_type(value.type,type) || !value.record_elements ||
            value.record_elements->size()!=cls->fields.size()) fail(span,"record store requires an initialized value of its exact type");
        for (usize index=0;index<cls->fields.size();++index) {
            const auto field=field_address(state,pointer,type,index,span);
            store(state,field,value.record_elements->at(index),cls->fields[index].type,span);
        }
        return;
    }
    // Array initialization stores a complete array value. The only supported
    // aggregate initialization is its compiler-generated zero initialization.
    if (!scalar(type)) {
        const auto* cls = program.find(type.class_type);
        if (!cls || !cls->array_element.class_type || !scalar(cls->array_element) ||
            pointer.address.kind != AddressKind::Region || pointer.address.offset_symbol || !pointer.address.offset.exact() ||
            pointer.address.offset.low != 0 || !size(type) ||
            (!value.array_initialized && (!value.range.exact() || value.range.low != 0)))
            fail(span, "aggregate store is outside the proof slice");
        auto& region = state.regions.at(pointer.address.region);
        if (!same_object_type(region.object_type,type) || !same_object_type(value.type,type) || region.read_only ||
            region.alive==Liveness::Dead || region.discarded_range)
            fail(span,"array initialization requires live writable storage of its exact type");
        if (region.kind==RegionKind::Parameter && region.parent && region.parameter && state.infer_requirements) {
            // A typed receiver's array member has an exact layout, but its
            // incoming lifetime and writability must still be established by
            // the caller. Construction initializes it rather than assuming
            // that its elements already contained values.
            const auto width=size(type);
            if (!width || !covered(state,region,pointer.address,*width))
                fail(span,"array initialization exceeds the designated parameter member");
            for (auto killed:region.possible_releases) if (!state.disjoint.contains(pair(pointer.address.region,killed))) {
                state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+
                    describe_region(state,pointer.address.region),span);
                state.disjoint.insert(pair(pointer.address.region,killed));
            }
            state.require(describe_region(state,pointer.address.region)+" requires live writable array storage",span);
            for (auto& [id,other]:state.regions)
                if (id!=pointer.address.region && other.kind==RegionKind::Parameter &&
                    !state.disjoint.contains(pair(id,pointer.address.region))) {
                    other.cells.clear();other.symbolic_cells.clear();
                }
            region.alive=Liveness::Live;region.nullness=Nullness::NonNull;
            state.effects.push_back("initialize "+describe_region(state,pointer.address.region));
        } else if ((region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) || region.alive!=Liveness::Live)
            fail(span,"array initialization requires live local or global storage");
        else check_complete_integral_array_access(state,pointer,type,true,span,mode);
        region.initialized_all = true;
        region.cells.clear();region.symbolic_cells.clear();
        bool installed_compact=false;
        // A compact snapshot is independent as a value, but an escaped
        // destination may be modified by a later native observer without
        // receiving a new pointer argument. Do not recover exact run cells
        // or overrides by falling back to the ordinary representation.
        const bool blocked_compact_copy=value.integral_array_run &&
            (region.compact_array_blocked || state.compact_array_unknown_observer ||
             region.native_exposed || region.native_global_publication_blocked);
        if (blocked_compact_copy) return; // initialized coverage established above
        if (value.integral_array_run && value.array_initialized &&
            valid_integral_array_run(type,*value.integral_array_run)) {
            if (compact_integral_array_storage(state,region)) {
                Value snapshot;snapshot.type=type;snapshot.array_initialized=true;
                snapshot.integral_array_run=value.integral_array_run;
                snapshot.array_elements=value.array_elements;
                region.cells.emplace(0,Cell{type,state.remember(std::move(snapshot))});
                installed_compact=compact_integral_array(state,region)!=nullptr;
                if (!installed_compact) region.cells.clear();
            }
            if (!installed_compact && value.integral_array_run->count<=4096) {
                // Older nonlocal/semantic array storage retains its exact
                // bounded scalar-cell representation. Larger complete
                // arrays still retain initialization, not invented values.
                const auto& run=*value.integral_array_run;
                const auto width=size(cls->array_element);
                if (width && *width>0) for (i64 t=0;t<run.count;++t) {
                    budget(span);
                    const auto delta=multiply_nonnegative(t,run.index_step);
                    const auto index=delta?add(run.first_index,-*delta):std::optional<i64>{};
                    const auto position=index?multiply_nonnegative(*index,*width):std::optional<i64>{};
                    const auto number=index?integral_array_run_value(type,run,*index):std::optional<i64>{};
                    if (!position || !number) fail(span,"compact array snapshot exceeds its proved scalar layout");
                    Value element;element.type=cls->array_element;element.range=Interval::constant(*number);
                    region.cells.emplace(*position,Cell{element.type,state.remember(std::move(element))});
                }
            }
        }
        if (!installed_compact && value.array_elements)
            for (const auto& [offset,element]:*value.array_elements)
                region.cells.insert_or_assign(offset,Cell{cls->array_element,element});
        // Pointer elements of zero-initialized arrays are null, but a load
        // of untracked bytes never manufactures provenance.
        return;
    }
    access(state, pointer, type, true, span,mode);
    if (type.pointer_depth && !compatible_scalar_object(value.type,type,false))
        fail(span,"pointer store value lacks the declared nested mutability");
    auto& region = state.regions.at(pointer.address.region);
    // Symbolic parameters may alias. An unknown write invalidates knowledge
    // of all other parameter cells, even when the names differ.
    if (region.kind == RegionKind::Parameter)
        for (auto& [id, other] : state.regions)
            if (id != pointer.address.region && other.kind == RegionKind::Parameter &&
                !state.disjoint.contains(pair(id, pointer.address.region))) { other.cells.clear(); other.symbolic_cells.clear(); }
    if (region.typed_prefix) if (auto index=typed_prefix_index(state,pointer.address,*size(type));
        index && affine_equal(state,*index,region.typed_prefix->initialized))
        if (auto end=affine_add(*index,AffineBound{{},1})) region.typed_prefix->initialized=*end;
    region.symbolic_cells.clear(); // unknown overlap cannot preserve value facts
    if (const auto written_end = add(pointer.address.offset.high,*size(type));
        pointer.address.offset.bounded() && written_end) {
        for (auto at = region.cells.begin(); at != region.cells.end();) {
            auto last = add(at->first, size(at->second.type).value_or(0));
            if (!last || (*last > pointer.address.offset.low && at->first < *written_end)) at = region.cells.erase(at);
            else ++at;
        }
    } else region.cells.clear();
    if (pointer.address.offset_symbol)
        region.symbolic_cells.insert_or_assign(pointer.address.offset_symbol, Cell{type,value});
    else if (pointer.address.offset.exact())
        region.cells.insert_or_assign(pointer.address.offset.low, Cell{type, value});
    if (compact_before && region.initialized_all && compact_integral_array_storage(state,region) &&
        region.cells.size()==1 && region.symbolic_cells.empty()) {
        const auto offset=pointer.address.offset.low;
        const auto updated=region.cells.find(offset);
        if (updated!=region.cells.end() && same_object_type(updated->second.type,type) &&
            !updated->second.value.payload && !updated->second.value.record_elements &&
            !updated->second.value.array_elements && !updated->second.value.integral_array_run) {
            Value snapshot=*compact_before;snapshot.symbol=0;
            snapshot.array_elements=snapshot.array_elements?
                std::make_shared<std::map<i64,Value>>(*snapshot.array_elements):
                std::make_shared<std::map<i64,Value>>();
            const auto new_cell=updated->second;
            snapshot.array_elements->insert_or_assign(offset,new_cell.value);
            if (snapshot.array_elements->size()<=Value::IntegralArrayRun::override_limit) {
                region.cells.clear();
                region.cells.emplace(0,Cell{snapshot.type,state.remember(std::move(snapshot))});
                if (!compact_integral_array(state,region)) {
                    region.cells.clear();region.cells.emplace(offset,new_cell);
                }
            } else {
                // Precision-only fallback after many distinct checked
                // writes: keep the actual overrides. For a bounded old
                // run, retain every remaining exact value once; for a
                // larger run keep initialized coverage, not guessed data.
                const auto& run=*snapshot.integral_array_run;
                const auto width=size(type);
                for (const auto& [position,element]:*snapshot.array_elements)
                    region.cells.insert_or_assign(position,Cell{type,element});
                if (width && *width>0 && run.count<=4096) for (i64 t=0;t<run.count;++t) {
                    const auto delta=multiply_nonnegative(t,run.index_step);
                    const auto index=delta?add(run.first_index,-*delta):std::optional<i64>{};
                    const auto position=index?multiply_nonnegative(*index,*width):std::optional<i64>{};
                    if (!position || region.cells.contains(*position)) continue;
                    const auto number=integral_array_run_value(snapshot.type,run,*index);
                    if (!number) continue;
                    budget(span);Value element;element.type=type;element.range=Interval::constant(*number);
                    region.cells.emplace(*position,Cell{type,state.remember(std::move(element))});
                }
            }
        }
    }
    if (region.kind == RegionKind::Parameter)
        state.effects.push_back("write " + describe_region(state, pointer.address.region));
}

void Engine::invalidate(State& state, Id id, SourceSpan span) {
    thread_access(state,id,true,span,true);
    auto& region = state.regions.at(id);
    if (region.alive == Liveness::Dead) fail(span, "lifetime already invalidated: " + describe_region(state, id));
    region.alive = Liveness::Dead;
    region.scalar_lifetimes.clear();region.typed_prefix.reset();
    region.cells.clear(); region.symbolic_cells.clear(); region.objects.clear(); region.initialized_ranges.clear();
    if (region.kind == RegionKind::Parameter) {
        for (auto& [other_id, other] : state.regions)
            if (other_id != id && other.kind == RegionKind::Parameter && !state.disjoint.contains(pair(id, other_id))) {
                other.possible_releases.insert(id);
                // A verified semantic field's previous value is unchanged
                // if its enclosing allocation survives this release. Keep
                // that value conditional on the existing disjointness
                // obligation checked by subsequent typed field access. Raw
                // input aliases retain no such complete-object guarantee.
                if (!other.parent) other.cells.clear();
            }
    }
    state.effects.push_back("invalidate " + describe_region(state, id));
}
} // namespace intermediate::proof
